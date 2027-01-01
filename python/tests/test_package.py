# SPDX-License-Identifier: MIT
# Copyright (c) 2014-2026 Caleb Buahin
"""Checks the installed wheel: its layout, its version, and that a C++
consumer builds and runs against its CMake package alone."""

from __future__ import annotations

import os
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

import pytest

import hydrocouplesdk

CONSUMER = Path(__file__).resolve().parent / "consumer"


def _library_names(stem: str) -> list[str]:
    if sys.platform == "win32":
        return [f"{stem}.dll"]
    if sys.platform == "darwin":
        return [f"lib{stem}.dylib"]
    return [f"lib{stem}.so"]


def test_layout():
    include = Path(hydrocouplesdk.get_include())
    assert (include / "hydrocouple.h").is_file(), "interface headers missing"
    assert (include / "hydrocouplesdk" / "version.h").is_file()
    assert (include / "nlohmann" / "json.hpp").is_file()
    cmake = Path(hydrocouplesdk.get_cmake_dir())
    assert (cmake / "HydroCoupleSDKConfig.cmake").is_file()
    assert (cmake / "HydroCoupleSDKConfigVersion.cmake").is_file()
    libdir = Path(hydrocouplesdk.get_library_dir())
    for stem in ("HydroCoupleSDK", "HydroCoupleTools"):
        assert any((libdir / name).is_file() for name in _library_names(stem)), stem
    assert any(Path(hydrocouplesdk.get_schema_dir()).glob("*.json"))
    # MeshKit is absorbed into HydroCoupleTools; only its licenses ship.
    assert not (include / "meshkit").exists()
    assert not (Path(hydrocouplesdk.get_prefix()) / "lib" / "cmake" / "MeshKit").exists()


def test_cmake_package_needs_no_other_package():
    config = (Path(hydrocouplesdk.get_cmake_dir()) / "HydroCoupleSDKConfig.cmake").read_text()
    active = [line for line in config.splitlines()
              if line.strip().startswith("set(HYDROCOUPLESDK_WITH_")]
    flags = dict(re.match(r"\s*set\((\w+)\s*([^)]*)\)", line).groups() for line in active)
    for flag in ("HYDROCOUPLESDK_WITH_MPI", "HYDROCOUPLESDK_WITH_INTERFACE_PACKAGE",
                 "HYDROCOUPLESDK_WITH_NLOHMANN_PACKAGE"):
        assert flags.get(flag, "").upper() in ("", "OFF", "FALSE", "0"), f"{flag}={flags.get(flag)}"


def test_licenses_of_the_libraries_inside():
    from importlib.metadata import files

    texts = {path.parent.name for path in files("hydrocouplesdk") if "licenses" in path.parts}
    assert {"MeshKit", "gdal", "proj", "netcdf-c", "hdf5", "yaml-cpp"} <= texts


def test_version_matches_the_headers():
    from packaging.version import Version

    header = (Path(hydrocouplesdk.get_include()) / "hydrocouplesdk" / "version.h").read_text()
    declared = re.search(r'#define HYDROCOUPLESDK_VERSION\s+"([^"]+)"', header).group(1)
    assert Version(declared) == Version(hydrocouplesdk.__version__)


def test_command_line():
    out = subprocess.run([sys.executable, "-m", "hydrocouplesdk", "--cmakedir"],
                         check=True, capture_output=True, text=True).stdout.strip()
    assert out == hydrocouplesdk.get_cmake_dir()


def _cmake() -> str | None:
    found = shutil.which("cmake")
    if found:
        return found
    try:
        import cmake  # the PyPI cmake package
    except ImportError:
        return None
    return str(Path(cmake.CMAKE_BIN_DIR) / "cmake")


def _geotiff(epsg: int) -> bytes:
    """A GeoTIFF of 2 x 2 cells that names its projection by code."""
    tags = [(256, 3, [2]), (257, 3, [2]), (258, 3, [32]), (259, 3, [1]), (262, 3, [1]),
            (273, 4, None), (277, 3, [1]), (278, 3, [2]), (279, 4, [16]), (339, 3, [3]),
            (33550, 12, [10, 10, 0]), (33922, 12, [0, 0, 0, 400000, 4000000, 0]),
            (34735, 3, [1, 1, 0, 3, 1024, 0, 1, 1, 1025, 0, 1, 1, 3072, 0, 1, epsg])]
    code = {3: "H", 4: "I", 12: "d"}
    start = 8 + 2 + 12 * len(tags) + 4
    entries, extra = b"", struct.pack("<4f", 1, 2, 3, 4)
    for tag, kind, values in tags:
        packed = struct.pack("<I", start) if values is None else \
            struct.pack(f"<{len(values)}{code[kind]}", *values)
        if len(packed) > 4:
            packed, extra = struct.pack("<I", start + len(extra)), extra + packed
        entries += struct.pack("<HHI", tag, kind, len(values or [0])) + packed.ljust(4, b"\0")
    return (b"II*\0" + struct.pack("<IH", 8, len(tags)) + entries + struct.pack("<I", 0) + extra)


@pytest.mark.skipif(_cmake() is None, reason="CMake is not installed")
def test_consumer_builds_and_runs(tmp_path):
    cmake = _cmake()
    build = tmp_path / "build"
    configure = [cmake, "-S", str(CONSUMER), "-B", str(build),
                 f"-DCMAKE_PREFIX_PATH={hydrocouplesdk.get_prefix()}",
                 "-DCMAKE_BUILD_TYPE=Release"]
    if sys.platform != "win32" and shutil.which("ninja"):
        configure += ["-G", "Ninja"]
    if sys.platform == "darwin":
        configure.append(f"-DCMAKE_OSX_DEPLOYMENT_TARGET={os.environ.get('MACOSX_DEPLOYMENT_TARGET', '11.0')}")
    result = subprocess.run(configure, capture_output=True, text=True)
    if result.returncode and "No CMAKE_CXX_COMPILER could be found" in result.stdout + result.stderr:
        pytest.skip("no C++ compiler")
    assert result.returncode == 0, result.stdout + result.stderr
    subprocess.run([cmake, "--build", str(build), "--config", "Release"], check=True)

    exe = next(p for p in build.rglob("consumer*")
               if p.is_file() and p.suffix in ("", ".exe") and os.access(p, os.X_OK))
    env = dict(os.environ)
    if sys.platform == "win32":
        env["PATH"] = hydrocouplesdk.get_library_dir() + os.pathsep + env.get("PATH", "")
    raster = tmp_path / "utm12.tif"
    raster.write_bytes(_geotiff(26912))
    out = subprocess.run([str(exe), str(raster)], check=True, capture_output=True, text=True,
                         env=env).stdout
    first, projection = out.splitlines()
    _version, dimension, count = first.split()
    assert dimension == "time" and count == "5"
    # The file names its projection by code only, so this needs PROJ's
    # database, which is inside the library.
    assert "Transverse_Mercator" in projection
