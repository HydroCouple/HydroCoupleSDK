# SPDX-License-Identifier: MIT
# Copyright (c) 2014-2026 Caleb Buahin
"""Builds the test components once, and gives each test a folder of its own
under ``tests/output``, where its files stay for review."""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

import hydrocouplesdk

HERE = Path(__file__).resolve().parent
OUTPUT = HERE / "output" / "py{}.{}".format(*sys.version_info)


def find_cmake() -> str | None:
    found = shutil.which("cmake")
    if found:
        return found
    try:
        import cmake  # the PyPI cmake package
    except ImportError:
        return None
    return str(Path(cmake.CMAKE_BIN_DIR) / "cmake")


def build(source: Path, folder: Path) -> Path:
    """Builds a CMake project against the installed wheel."""
    cmake = find_cmake()
    if cmake is None:
        pytest.skip("CMake is not installed")
    configure = [cmake, "-S", str(source), "-B", str(folder),
                 f"-DCMAKE_PREFIX_PATH={hydrocouplesdk.get_prefix()}",
                 "-DCMAKE_BUILD_TYPE=Release"]
    if sys.platform != "win32" and shutil.which("ninja"):
        configure += ["-G", "Ninja"]
    if sys.platform == "darwin":
        configure.append("-DCMAKE_OSX_DEPLOYMENT_TARGET="
                         + os.environ.get("MACOSX_DEPLOYMENT_TARGET", "11.0"))
    result = subprocess.run(configure, capture_output=True, text=True)
    if result.returncode and "No CMAKE_CXX_COMPILER could be found" in result.stdout + result.stderr:
        pytest.skip("no C++ compiler")
    assert result.returncode == 0, result.stdout + result.stderr
    subprocess.run([cmake, "--build", str(folder), "--config", "Release",
                    "--parallel", "4"], check=True)
    return folder


@pytest.fixture(scope="session")
def built() -> Path:
    """The build folder of ``components/``."""
    folder = OUTPUT / "components"
    shutil.rmtree(folder, ignore_errors=True)  # of an earlier wheel
    return build(HERE / "components", folder)


@pytest.fixture(scope="session")
def plugins(built) -> Path:
    """The folder with the test component libraries."""
    return built / "plugins"


@pytest.fixture
def output(request) -> Path:
    """An empty folder for the files of this test."""
    folder = OUTPUT / re.sub(r"\W+", "_", request.node.name).strip("_")
    shutil.rmtree(folder, ignore_errors=True)
    folder.mkdir(parents=True)
    return folder
