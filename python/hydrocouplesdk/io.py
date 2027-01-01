# SPDX-License-Identifier: MIT
# Copyright (c) 2014-2026 Caleb Buahin
"""Recorded runs, meshes, result files, rasters and composition documents.

:func:`read_run` opens a run that was recorded, and :class:`RunRecorder`
records one that your own loop steps. :class:`Mesh` and :class:`Raster` are
what runs are set on. The writers put arrays of your own in files of the same
formats.
"""

from ._core import ModelInitializer
from ._files import (
    ComponentOutcome,
    CSVWriter,
    GeoPackageWriter,
    HDF5UGRIDWriter,
    Mesh,
    NetCDFUGRIDWriter,
    Raster,
    Result,
    Run,
    RunRecorder,
    VerticalCoordinate,
    read_run,
    read_ugrid_mesh,
    read_vertical_coordinate,
    to_datetime64,
    to_julian_day,
    ugrid_mesh_names,
    write_ugrid_mesh,
)

__all__ = [
    "CSVWriter",
    "ComponentOutcome",
    "GeoPackageWriter",
    "HDF5UGRIDWriter",
    "Mesh",
    "ModelInitializer",
    "NetCDFUGRIDWriter",
    "Raster",
    "Result",
    "Run",
    "RunRecorder",
    "VerticalCoordinate",
    "read_run",
    "read_ugrid_mesh",
    "read_vertical_coordinate",
    "to_datetime64",
    "to_julian_day",
    "ugrid_mesh_names",
    "write_ugrid_mesh",
]
