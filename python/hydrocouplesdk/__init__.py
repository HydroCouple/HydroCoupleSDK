# SPDX-License-Identifier: MIT
# Copyright (c) 2014-2026 Caleb Buahin
"""The HydroCouple SDK: runs compositions of HydroCouple components.

::

    import hydrocouplesdk

    result = hydrocouplesdk.run("composition.json", components="plugins/",
                                output="out/")

:class:`CompositionRunner` does the same step by step.
:mod:`hydrocouplesdk.component` has the SDK's workflows and
:mod:`hydrocouplesdk.io` what reads composition documents.

The package also ships the SDK's C++ headers, shared libraries and CMake
package, and tells build tools where they are::

    find_package(HydroCoupleSDK 2.0 CONFIG REQUIRED)
    target_link_libraries(my_component PRIVATE HydroCoupleSDK::HydroCoupleSDK)

scikit-build-core projects that list ``hydrocouplesdk`` as a build requirement
find the package automatically. Other builds pass :func:`get_prefix` as
``CMAKE_PREFIX_PATH`` (``python -m hydrocouplesdk --prefix`` prints it).
"""

from __future__ import annotations

import os
from importlib import metadata
from pathlib import Path

__all__ = [
    "CompositionError",
    "CompositionRunner",
    "Progress",
    "RunResult",
    "__version__",
    "add_dll_directory",
    "get_cmake_dir",
    "get_include",
    "get_library_dir",
    "get_prefix",
    "get_schema_dir",
    "run",
]

_PREFIX = Path(__file__).resolve().parent

try:
    __version__: str = metadata.version("hydrocouplesdk")
except metadata.PackageNotFoundError:  # a source tree, not an installed wheel
    __version__ = "0+unknown"


def get_prefix() -> str:
    """The SDK's install prefix: pass it as ``CMAKE_PREFIX_PATH``."""
    return str(_PREFIX)


def get_include() -> str:
    """The include directory (SDK and HydroCouple interface headers)."""
    return str(_PREFIX / "include")


def get_cmake_dir() -> str:
    """The directory holding ``HydroCoupleSDKConfig.cmake`` (``HydroCoupleSDK_DIR``)."""
    return str(_PREFIX / "lib" / "cmake" / "HydroCoupleSDK")


def get_library_dir() -> str:
    """Where the shared libraries are loaded from at run time.

    ``bin`` on Windows (the DLLs; import libraries stay in ``lib``),
    ``lib`` elsewhere.
    """
    return str(_PREFIX / ("bin" if os.name == "nt" else "lib"))


def get_schema_dir() -> str:
    """The JSON Schemas for composition documents and run manifests."""
    return str(_PREFIX / "share" / "hydrocouplesdk" / "schema")


def add_dll_directory():
    """Let this process load components linked against the SDK.

    On Windows, adds :func:`get_library_dir` to the DLL search path and
    returns the handle from :func:`os.add_dll_directory` (close it to undo).
    Elsewhere components find the SDK through their run path, and this
    returns ``None``. Importing this package has done it already.
    """
    if os.name != "nt":
        return None
    return os.add_dll_directory(get_library_dir())


_DLL_DIRECTORY = add_dll_directory()  # for the compiled module


def __getattr__(name):
    # The compiled module and the SDK library are loaded at the first use, not
    # by a build script that only asks for a path.
    if name in ("CompositionError", "CompositionRunner", "Progress",
                "RunResult", "run"):
        from . import _core

        return getattr(_core, name)
    raise AttributeError(f"module {__name__!r} has no attribute {name!r}")


def __dir__():
    return sorted(set(globals()) | set(__all__))
