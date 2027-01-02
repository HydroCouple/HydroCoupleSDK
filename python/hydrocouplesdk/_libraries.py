# SPDX-License-Identifier: MIT
# Copyright (c) 2014-2026 Caleb Buahin
"""Finds the component library that provides a component of a document.

Only the libraries the caller gives are loaded: loading one runs its code, so
the library a document names is never loaded for that reason alone.
"""

from __future__ import annotations

import os
from pathlib import Path

_SUFFIXES = {".so", ".dylib", ".bundle", ".dll"}
#: The SDK's own libraries, which a released component carries beside its own.
_NOT_COMPONENTS = {"hydrocouplesdk", "hydrocoupletools"}


class ComponentLibraries:
    """The component libraries of the given files and directories.

    A directory gives the libraries in it and in the directories directly
    below it, which is where a downloaded component unpacks to. One that
    cannot be loaded is passed over and remembered; a file given by name must
    load. Nothing is loaded before the first component is asked for.
    """

    def __init__(self, sources):
        if isinstance(sources, (str, os.PathLike)):
            sources = [sources]
        self._sources = [Path(source) for source in sources]
        self._infos = None  # component info id -> [(info, library file)]
        self._refused = []  # (library file, exception)

    def create(self, info_id: str, component_id: str):
        """A new instance for the document's component ``component_id``, of the
        library whose info has the id ``info_id``, or the component's own id
        when the document names none."""
        info_id = info_id or component_id
        if self._infos is None:
            self._load()
        found = self._infos.get(info_id, [])
        if not found:
            raise LookupError(self._not_found(info_id, component_id))
        if len(found) > 1:
            files = " and ".join(str(path) for _, path in found)
            raise LookupError(f"component '{component_id}': {info_id} is in "
                              f"more than one library: {files}")
        return found[0][0].create_component_instance()

    def _load(self):
        from hydrocouple.core import IModelComponentInfo
        from hydrocouple.loader import load

        self._infos = {}
        for path, by_name in self._files():
            try:
                _, info, _ = load(path)
            except (OSError, RuntimeError, TypeError) as error:
                if by_name:
                    raise
                self._refused.append((path, error))
                continue
            if isinstance(info, IModelComponentInfo):
                self._infos.setdefault(info.id, []).append((info, path))

    def _files(self):
        """Every library once, with whether it was given by name."""
        seen = set()
        for source in self._sources:
            if source.is_dir():
                paths = sorted(path for pattern in ("*", "*/*")
                               for path in source.glob(pattern)
                               if _is_component_library(path))
            elif source.is_file():
                paths = [source]
            else:
                raise FileNotFoundError(f"no component library or directory "
                                        f"at {source}")
            for path in paths:
                if path.resolve() not in seen:
                    seen.add(path.resolve())
                    yield path, not source.is_dir()

    def _not_found(self, info_id, component_id):
        text = f"component '{component_id}' needs {info_id}, "
        if not self._sources:
            return text + "and no component libraries were given"
        text += "which none of the given component libraries provides"
        if self._infos:
            text += "; they provide " + ", ".join(sorted(self._infos))
        for path, error in self._refused:
            text += f"\n{path} could not be loaded: {error}"
        return text


def _is_component_library(path: Path) -> bool:
    return (path.suffix.lower() in _SUFFIXES and path.is_file()
            and path.stem.lower().removeprefix("lib") not in _NOT_COMPONENTS)
