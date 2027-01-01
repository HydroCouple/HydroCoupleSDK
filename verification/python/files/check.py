# SPDX-License-Identifier: MIT
# Copyright (c) 2014-2026 Caleb Buahin
"""Reads the files the C++ tests leave behind with hydrocouplesdk, and compares
every value, time, mesh and raster with what netCDF4, h5py, sqlite3, csv and
rasterio read from the same files, all in one process.

    python check.py [FOLDER]

FOLDER is tests/artifacts unless given, filled by running the C++ tests. A
file that the SDK refuses is listed with its reason, for a person to judge.
"""
import csv
import json
import sqlite3
import sys
from collections import Counter
from pathlib import Path

import h5py
import netCDF4
import numpy as np
import rasterio

from hydrocouplesdk.io import (Raster, read_run, read_ugrid_mesh, read_vertical_coordinate,
                               ugrid_mesh_names)

ROOT = Path(__file__).resolve().parents[3]
folder = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else ROOT / "tests" / "artifacts"
MODIFIED = 2400000.5  # the Julian day of 1858-11-17, where the files' times start
counts, refused, wrong = Counter(), [], []


def check(what, same, path, name=""):
    counts[what] += 1
    if not same:
        wrong.append(f"{what}: {path.relative_to(folder)} {name}")


def equal(a, b):
    a, b = np.ma.filled(a, np.nan), np.ma.filled(b, np.nan)
    return np.shape(a) == np.shape(b) and np.array_equal(a, b, equal_nan=True)


def by_netcdf4(path, name):
    with netCDF4.Dataset(path) as data:
        time = data["time"]
        days = time[:] + (MODIFIED if time.units.startswith("days since 1858") else 0)
        return data[name][:], days


def by_h5py(path, name):
    with h5py.File(path) as data:
        units = data["time"].attrs["units"]
        units = units if isinstance(units, str) else units.decode()
        return data[name][:], data["time"][:] + (MODIFIED if units.startswith("days since 1858") else 0)


def by_sqlite3(path, name):
    with sqlite3.connect(path) as data:
        rows = data.execute("SELECT elapsed_time, value FROM result_timeseries t JOIN variables v"
                            " ON v.id = t.variable_id WHERE item_id = ? ORDER BY t.rowid",
                            (name,)).fetchall()
    return [value for _, value in rows], list(dict.fromkeys(time for time, _ in rows))


def by_csv(path, name):
    with open(path, newline="", encoding="utf-8") as file:
        rows = [(float(row[0]), float(row[3])) for row in csv.reader(file) if row[1] == name]
    return [value for _, value in rows], list(dict.fromkeys(time for time, _ in rows))


OTHERS = {"netcdf_ugrid": [by_netcdf4, by_h5py], "hdf5_ugrid": [by_netcdf4, by_h5py],
          "geopackage": [by_sqlite3], "csv": [by_csv]}

for path in sorted(folder.rglob("*.json")):
    document = json.loads(path.read_text(encoding="utf-8"))
    if "results" not in document or "run" not in document:
        continue
    for result, entry in zip(read_run(path).results, document["results"], strict=True):
        name = f"{result.component}/{result.item} ({result.format})"
        try:
            values, times = result[...], result.times
        except OSError as error:
            refused.append(f"{path.relative_to(folder)} {name}: {error}")
            continue
        for other in OTHERS[result.format]:
            expected, days = other(result.path, entry.get("variable") or result.item)
            check(f"values, {other.__name__}", equal(values, np.reshape(expected, values.shape)), path, name)
            check(f"times, {other.__name__}", np.allclose(times, days, rtol=0, atol=1e-9), path, name)
            part = (slice(None, None, -2), *[slice(1, None)] * (values.ndim - 1))
            check("a part of the values", equal(result[part], values[part]), path, name)

for path in sorted([*folder.rglob("*.nc"), *folder.rglob("*.h5")]):
    try:
        names = ugrid_mesh_names(path)
    except OSError as error:
        refused.append(f"{path.relative_to(folder)}: {error}")
        continue
    for name in names:
        try:
            mesh = read_ugrid_mesh(path, name)
        except OSError as error:
            refused.append(f"{path.relative_to(folder)} {name}: {error}")
            continue
        with netCDF4.Dataset(path) as data:
            topology = data[name]
            coordinates = [data[v][:] for v in topology.node_coordinates.split()]
            ours = [mesh.node_x, mesh.node_y, mesh.node_z][: len(coordinates)]
            check("nodes", all(equal(a, b) for a, b in zip(ours, coordinates)), path, name)
            for attribute, connectivity in [("face_node_connectivity", mesh.faces),
                                            ("edge_node_connectivity", mesh.edges)]:
                if not hasattr(topology, attribute):
                    check(attribute, connectivity is None, path, name)
                    continue
                variable = data[getattr(topology, attribute)]
                expected = np.ma.filled(variable[:] - getattr(variable, "start_index", 0), -1)
                # Columns that no face fills are left out by the SDK.
                expected = expected[:, (expected != -1).any(axis=0)]
                check(attribute, equal(connectivity, expected), path, name)
    try:
        layers = read_vertical_coordinate(path)
    except OSError as error:
        refused.append(f"{path.relative_to(folder)} layers: {error}")
        continue
    with netCDF4.Dataset(path) as data:
        sigma = [v for v in data.variables.values()
                 if getattr(v, "standard_name", "") == "ocean_sigma_coordinate"]
    check("layers are found", (layers is not None) == bool(sigma), path)

for path in sorted([*folder.rglob("*.asc"), *folder.rglob("*.tif")]):
    with Raster(path) as ours, rasterio.open(path) as theirs:
        check("raster size", (ours.shape, ours.count) == (theirs.shape, theirs.count), path)
        check("raster place", ours.transform == tuple(theirs.transform.to_gdal())
              and ours.bounds == tuple(theirs.bounds), path)
        for band in theirs.indexes:
            expected = theirs.read(band, masked=True).astype(float).filled(np.nan)
            check("raster values", equal(ours.read(band), expected), path, f"band {band}")

print(f"{folder}\n")
for what, number in sorted(counts.items()):
    print(f"{number:5}  {what}")
print(f"\n{len(refused)} refused by the SDK:", *sorted(set(refused)), sep="\n  ")
print(f"\n{len(wrong)} differ", *wrong, sep="\n  ")
sys.exit(bool(wrong) or not counts)
