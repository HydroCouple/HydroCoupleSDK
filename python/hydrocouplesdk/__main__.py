# SPDX-License-Identifier: MIT
# Copyright (c) 2014-2026 Caleb Buahin
"""``python -m hydrocouplesdk``: run a composition, or print where the SDK is,
for build scripts."""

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


def _run(args) -> int:
    from . import CompositionError, CompositionRunner

    def show(progress):
        share = "" if progress.fraction is None else f", {progress.fraction:.0%}"
        print(f"\rstep {progress.step}{share}", end="", file=sys.stderr, flush=True)

    terminal = sys.stderr.isatty()
    runner = CompositionRunner(args.components, output=args.output,
                               progress=show if terminal else None)
    try:
        runner.open(args.document)
        result = runner.run()
    except (CompositionError, OSError) as error:
        print(f"{chr(10) if terminal else ''}error: {error}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        print(f"{chr(10) if terminal else ''}stopped after {runner.steps} steps",
              file=sys.stderr)
        return 130
    if terminal:
        print(file=sys.stderr)
    print(f"{result.status} after {result.steps} steps")
    if result.manifest is not None:
        print(f"manifest  {result.manifest}")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="python -m hydrocouplesdk",
        description="Run a composition, or locate the HydroCouple SDK "
                    "installed by this wheel.",
    )
    run = parser.add_subparsers(dest="command", metavar="run").add_parser(
        "run", help="run a composition document",
        description="Run a composition document from start to end.")
    run.add_argument("document", help="the composition, .json or .yaml")
    run.add_argument("--components", action="append", default=[], metavar="PATH",
                     help="a component library, or a directory with component "
                          "libraries; may be given more than once")
    run.add_argument("--output", metavar="DIRECTORY",
                     help="where relative paths of writers and of the run "
                          "manifest start from, instead of the document's "
                          "directory")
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

    if args.command == "run":
        return _run(args)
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
