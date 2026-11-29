# SPDX-License-Identifier: MIT
# Copyright (c) 2014-2026 Caleb Buahin
"""``python -m hydrocouplesdk``: print where the SDK is, for build scripts."""

from __future__ import annotations

import argparse
import sys

from . import (
    __version__,
    get_cmake_dir,
    get_include,
    get_library_dir,
    get_prefix,
    get_schema_dir,
)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="python -m hydrocouplesdk",
        description="Locate the HydroCouple SDK installed by this wheel.",
    )
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--version", action="store_true", help="the SDK version")
    group.add_argument("--prefix", action="store_true",
                       help="the install prefix (for CMAKE_PREFIX_PATH)")
    group.add_argument("--cmakedir", action="store_true",
                       help="the directory holding HydroCoupleSDKConfig.cmake")
    group.add_argument("--includes", action="store_true", help="the include directory")
    group.add_argument("--libdir", action="store_true",
                       help="the run-time library directory (bin on Windows)")
    group.add_argument("--schemadir", action="store_true",
                       help="the composition and run-manifest JSON Schemas")
    args = parser.parse_args(argv)

    if args.prefix:
        print(get_prefix())
    elif args.cmakedir:
        print(get_cmake_dir())
    elif args.includes:
        print(get_include())
    elif args.libdir:
        print(get_library_dir())
    elif args.schemadir:
        print(get_schema_dir())
    elif args.version:
        print(__version__)
    else:
        print(f"hydrocouplesdk {__version__}")
        print(f"prefix    {get_prefix()}")
        print(f"cmake     {get_cmake_dir()}")
        print(f"include   {get_include()}")
        print(f"libraries {get_library_dir()}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
