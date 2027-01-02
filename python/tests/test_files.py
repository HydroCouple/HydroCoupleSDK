# SPDX-License-Identifier: MIT
# Copyright (c) 2014-2026 Caleb Buahin
"""Reads recorded runs, meshes and rasters, and writes and records files."""

from __future__ import annotations

import csv
import datetime
import gc
import json
import sqlite3
import threading
from pathlib import Path

import numpy as np
import pytest

import hydrocouplesdk
from hydrocouple.core import ComponentStatus, WorkflowStatus
from hydrocouplesdk import CompositionError, CompositionRunner, run
from hydrocouplesdk.component import TimeSteppedWorkflow
from hydrocouplesdk.io import (
    CSVWriter,
    GeoPackageWriter,
    HDF5UGRIDWriter,
    Mesh,
    ModelInitializer,
    NetCDFUGRIDWriter,
    Raster,
    RunRecorder,
    read_run,
    read_ugrid_mesh,
    read_vertical_coordinate,
    to_datetime64,
    to_julian_day,
    ugrid_mesh_names,
    write_ugrid_mesh,
)
from python_component import Multiplier
from test_composition import chain, link, stage

TUTORIAL = (Path(__file__).resolve().parents[2] / "docs" / "examples"
            / "python_composition" / "composition.json")
FORMATS = ["csv", "netcdf_ugrid", "hdf5_ugrid", "geopackage"]
NOON = np.datetime64("2001-09-15T12:00")
FIELD = {"components": [{"id": "lake", "info": {"component_info_id": "test.field"}}]}

# What the field component gives: see components/field.cpp.
STEP = np.arange(1.0, 4.0)
DEPTH = STEP[:, None] + [0.0, 10.0]
TEMPERATURE = STEP[:, None, None] + [[0.0, 100.0], [10.0, 110.0]]
NODES = {"node_x": [0, 1, 1, 0], "node_y": [0, 0, 1, 1], "node_z": [-4, -4, -8, -8],
         "faces": [[0, 1, 3], [1, 2, 3]]}


def recorded(plugins, output, format):
    """The field component's run, recorded in one format."""
    document = {**FIELD, "writers": [{"type": format, "path": "results"}]}
    return run(document, components=plugins, output=output)


def same_mesh(mesh, other):
    for name in ("node_x", "node_y", "node_z", "faces", "edges"):
        np.testing.assert_array_equal(getattr(mesh, name), getattr(other, name), name)
    assert mesh.edge_ids == other.edge_ids
    assert len(mesh.edge_lines) == len(other.edge_lines)
    for line, second in zip(mesh.edge_lines, other.edge_lines):
        np.testing.assert_array_equal(line, second)


def mixed_mesh():
    """A quadrilateral and a triangle, and two named edges that bend."""
    return Mesh([0, 1, 1, 0, 2], [0, 0, 1, 1, 0.5], [5, 5, 5, 5, 6],
                faces=[[0, 1, 2, 3], [1, 4, 2, -1]], edges=[[0, 1], [1, 4]],
                edge_ids=["pipe", "río"],
                edge_lines=[[[0, 0], [0.5, 0.1], [1, 0]], [[1, 0], [2, 0.5]]])


# ── Recorded runs ────────────────────────────────────────────────────────

@pytest.mark.parametrize("format", FORMATS)
def test_a_recorded_run_gives_back_its_values(plugins, output, format):
    result = recorded(plugins, output, format)
    np.testing.assert_array_equal(result.read("lake", "depth"), DEPTH)
    np.testing.assert_array_equal(result.read("lake", "depth", time=-1), DEPTH[-1])

    opened = read_run(output / "run.json")
    assert opened.status == "completed"
    assert opened.path == output / "run.json"
    assert [(c.id, c.status, c.errors) for c in opened.components] == [
        ("lake", "Finished", [])]
    depth = opened.result("lake", "depth")
    assert (depth.component, depth.item, depth.format) == ("lake", "depth", format)
    assert depth.shape == (3, 2)
    assert depth.dimensions == ["time", "face"]
    assert depth.dtype == np.float64
    assert depth.location == "face"
    assert depth.path == output / "results"
    assert len(depth) == 3
    np.testing.assert_array_equal(np.asarray(depth), DEPTH)
    assert np.asarray(depth, np.float32).dtype == np.float32

    assert depth.time_units == "julian_day"
    np.testing.assert_allclose(depth.times, 2461000.5 + STEP / 24, rtol=0, atol=1e-9)
    hours = np.datetime64("2025-11-21T00:00") + STEP.astype("timedelta64[h]")
    np.testing.assert_array_equal(depth.datetimes, hours)


@pytest.mark.parametrize("format", ["csv", "netcdf_ugrid", "hdf5_ugrid"])
def test_a_result_knows_its_mesh(plugins, output, format):
    recorded(plugins, output, format)
    mesh = read_run(output / "run.json").result("lake", "depth").mesh
    for name, expected in NODES.items():
        np.testing.assert_array_equal(getattr(mesh, name), expected)


def test_layers_are_recorded_with_their_elevations(plugins, output):
    recorded(plugins, output, "netcdf_ugrid")
    temperature = read_run(output / "run.json").result("lake", "temperature")
    assert temperature.shape == (3, 2, 2)
    np.testing.assert_array_equal(temperature[...], TEMPERATURE)
    layers = read_vertical_coordinate(output / "results", time=2)
    np.testing.assert_allclose(layers.interface_elevations(),
                               [[1.5, -1.25, -4.0], [1.5, -3.25, -8.0]])


def test_a_part_is_read_as_numpy_indexes_it(plugins, output):
    recorded(plugins, output, "netcdf_ugrid")
    temperature = read_run(output / "run.json").result("lake", "temperature")
    for key in [0, -1, np.int64(1), slice(1, None), slice(None, None, 2),
                slice(None, None, -2), slice(5, 9), (1, 0, 1), (slice(None), 1),
                (Ellipsis, 1), (0, Ellipsis, 1), (slice(0, 2), slice(None), 0),
                (slice(None, None, -1), slice(1, None, -1)), Ellipsis, ()]:
        got, expected = temperature[key], TEMPERATURE[key]
        np.testing.assert_array_equal(got, expected, str(key))
        assert np.shape(got) == np.shape(expected), key
    for key, error, text in [(3, IndexError, "index 3 is out of bounds"),
                             ((0, 0, 0, 0), IndexError, "too many indices"),
                             ((Ellipsis, Ellipsis), IndexError, "one ellipsis"),
                             ([0, 1], TypeError, "integers, slices"),
                             (1.0, TypeError, "integers, slices")]:
        with pytest.raises(error, match=text):
            temperature[key]


def test_whole_numbers_and_true_or_false_keep_their_type(plugins, output):
    recorded(plugins, output, "csv")
    opened = read_run(output / "run.json")
    count = opened.result("lake", "count")
    assert count.dtype == np.int32 and count[...].dtype == np.int32
    np.testing.assert_array_equal(count[...], [[1, 2], [2, 3], [3, 4]])

    # The kinds the readers do not write into go through a double.
    document = json.loads((output / "run.json").read_text(encoding="utf-8"))
    for kind, dtype in [("Boolean", "bool"), ("UInt8", "uint8")]:
        for entry in document["results"]:
            entry["kind"] = kind
        (output / f"{kind}.json").write_text(json.dumps(document), encoding="utf-8")
        values = read_run(output / f"{kind}.json").read("lake", "count")
        assert values.dtype == dtype
        np.testing.assert_array_equal(values, count[...].astype(dtype))


def test_times_since_the_start_have_dates(plugins, output):
    """As programs other than the SDK's runner record them."""
    recorded(plugins, output, "csv")
    document = json.loads((output / "run.json").read_text(encoding="utf-8"))
    rows = (output / "results").read_text(encoding="utf-8").splitlines()
    for i, row in enumerate(rows[1:], 1):
        time, rest = row.split(",", 1)
        rows[i] = f"{round((float(time) - 2461000.5) * 86400)},{rest}"
    (output / "results").write_text("\n".join(rows) + "\n", encoding="utf-8", newline="\n")
    for entry in document["results"]:
        entry["time"].update(units="elapsed_s", epoch_julian_day=2461000.5)
    (output / "elapsed.json").write_text(json.dumps(document), encoding="utf-8")
    depth = read_run(output / "elapsed.json").result("lake", "depth")
    np.testing.assert_array_equal(depth.times, STEP * 3600)
    np.testing.assert_array_equal(
        depth.datetimes, np.datetime64("2025-11-21T00:00") + STEP.astype("timedelta64[h]"))


def test_steps_without_a_clock_have_no_dates(plugins, output):
    flow = run(TUTORIAL, plugins, output=output).recorded.result("channel", "flow")
    assert flow.time_units == "step_index"
    np.testing.assert_array_equal(flow.times, np.arange(1, 25))
    with pytest.raises(ValueError, match="'step_index', which has no dates"):
        flow.datetimes


def test_what_was_not_recorded_is_named(plugins, output):
    opened = recorded(plugins, output, "hdf5_ugrid").recorded
    with pytest.raises(KeyError, match="did not record lake/flow; it has lake/depth"):
        opened.read("lake", "flow")
    with pytest.raises(FileNotFoundError, match="no file at"):
        read_run(output / "other.json")
    (output / "broken.json").write_text("{", encoding="utf-8")
    with pytest.raises(ValueError, match="not valid JSON"):
        read_run(output / "broken.json")
    (output / "results").unlink()
    with pytest.raises(OSError, match="results"):
        read_run(output / "run.json").read("lake", "depth")
    with pytest.raises(ValueError, match="give it an output folder"):
        run(FIELD, components=plugins).recorded


def test_a_run_drives_a_new_composition(plugins, output):
    first = run(chain(writers=[{"type": "csv", "path": "results.csv"}]),
                components=plugins, output=output / "first")
    document = first.recorded.composition()
    assert [c["execution"]["mode"] for c in document["components"]] == ["open", "open"]
    with CompositionRunner(plugins) as runner:
        runner.open({"components": document["components"]})
        assert sorted(runner.components) == ["down", "up"]


def test_threads_read_at_the_same_time(plugins, output):
    recorded(plugins, output, "netcdf_ugrid")
    temperature = read_run(output / "run.json").result("lake", "temperature")
    wrong = []

    def read():
        for _ in range(200):
            for i in range(3):
                if not np.array_equal(temperature[i], TEMPERATURE[i]):
                    wrong.append(i)

    threads = [threading.Thread(target=read) for _ in range(4)]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    assert not wrong


# ── Meshes ───────────────────────────────────────────────────────────────

def test_a_mesh_survives_a_file(output):
    mesh = mixed_mesh()
    write_ugrid_mesh(output / "mesh.nc", mesh, horizontal_units="m")
    assert ugrid_mesh_names(output / "mesh.nc") == ["mesh"]
    read = read_ugrid_mesh(output / "mesh.nc")
    same_mesh(read, mesh)
    assert (read.node_count, read.face_count, read.edge_count) == (5, 2, 2)
    assert repr(read) == "<Mesh 'mesh': 5 nodes, 2 faces, 2 edges>"
    assert read_vertical_coordinate(output / "mesh.nc") is None


def test_a_network_has_no_faces(output):
    write_ugrid_mesh(output / "network.nc",
                     Mesh([0, 1, 2], [0, 0, 1], edges=[[0, 1], [1, 2]], name="river"))
    network = read_ugrid_mesh(output / "network.nc", "river")
    assert network.faces is None and network.node_z is None
    np.testing.assert_array_equal(network.edges, [[0, 1], [1, 2]])


def test_a_mesh_that_is_none_is_refused(output):
    for mesh, text in [(Mesh([0, 1], [0]), "node"),
                       (Mesh([0, 1], [0, 1], faces=[[0, 1, 7]]), "mesh: "),
                       (Mesh([0, 1, 1], [0, 0, 1], faces=[[0, -1, 2]]), "-1 before"),
                       (Mesh([0, 1, 1], [0, 0, 1], faces=[0, 1, 2]), "one row per face"),
                       (Mesh([0, 1], [0, 1], edges=[[0, 1, 1]]), "one row per edge")]:
        with pytest.raises(ValueError, match=text):
            write_ugrid_mesh(output / "mesh.nc", mesh)
    assert not (output / "mesh.nc").exists()
    write_ugrid_mesh(output / "mesh.nc", mixed_mesh())
    with pytest.raises(OSError, match="other"):
        read_ugrid_mesh(output / "mesh.nc", "other")
    (output / "text.nc").write_text("no mesh", encoding="utf-8")
    with pytest.raises(OSError, match="could not be opened"):
        ugrid_mesh_names(output / "text.nc")


# ── Writers ──────────────────────────────────────────────────────────────

def test_times_are_taken_as_they_are_written():
    assert to_julian_day(NOON) == 2452168.0
    assert to_julian_day(datetime.datetime(2001, 9, 15, 12)) == 2452168.0
    assert to_julian_day(2452168.0) == 2452168.0
    assert to_datetime64(2452168.0) == NOON
    times = NOON + np.arange(0, 86400, 3601).astype("timedelta64[s]")
    np.testing.assert_array_equal(to_datetime64([to_julian_day(t) for t in times]), times)


def test_a_csv_has_one_row_per_value(output):
    with CSVWriter(output / "flow.csv") as file:
        for hour in range(2):
            file.write(NOON + np.timedelta64(hour, "h"),
                       {"flow": np.array([1.5, 2.5]) + hour, "open": [True, False]})
    rows = list(csv.reader((output / "flow.csv").open(encoding="utf-8")))
    assert [row[1:] for row in rows[-8:]] == [
        ["flow", "0", "1.5"], ["flow", "1", "2.5"], ["open", "0", "1"], ["open", "1", "0"],
        ["flow", "0", "2.5"], ["flow", "1", "3.5"], ["open", "0", "1"], ["open", "1", "0"]]
    assert float(rows[-1][0]) == pytest.approx(2452168 + 1 / 24, abs=1e-9)


@pytest.mark.parametrize("Writer", [NetCDFUGRIDWriter, HDF5UGRIDWriter])
def test_values_are_written_on_a_mesh(output, Writer):
    with Writer(output / "values.nc", mixed_mesh(), horizontal_units="m") as file:
        file.add_field("depth", units="m")
        file.add_field("head", "node")
        file.add_field("flow", "edge")
        file.write(NOON, {"depth": [1, 2], "head": np.arange(5.0), "flow": [9, 8]})
        with pytest.raises(ValueError, match="before the first write"):
            file.add_field("late")
        with pytest.raises(ValueError, match="depht: not described"):
            file.write(NOON, {"depht": [1, 2]})
        with pytest.raises(OSError, match="missing registered field"):
            file.write(NOON + np.timedelta64(1, "h"), {"depth": [1, 2]})
    mesh = mixed_mesh()
    if Writer is HDF5UGRIDWriter:  # which stores neither
        mesh.edge_ids, mesh.edge_lines = [], []
    same_mesh(read_ugrid_mesh(output / "values.nc"), mesh)
    with pytest.raises(OSError, match="closed"):
        file.write(NOON, {"depth": [1, 2]})


@pytest.mark.parametrize("Writer", [NetCDFUGRIDWriter, HDF5UGRIDWriter])
def test_netcdf4_reads_what_is_written(output, Writer):
    netCDF4 = pytest.importorskip("netCDF4")
    with Writer(output / "values.nc", mixed_mesh()) as file:
        file.add_field("depth", units="m")
        file.add_field("head", "node")
        file.add_field("flow", "edge")
        # A column of a larger array: its values are not next to each other.
        file.write(NOON, {"depth": [1, 2], "head": np.arange(5.0),
                          "flow": np.array([[9.0, 7.0], [8.0, 7.0]])[:, 0]})
    with netCDF4.Dataset(output / "values.nc") as data:
        np.testing.assert_array_equal(data["depth"][0], [1, 2])
        np.testing.assert_array_equal(data["head"][0], np.arange(5.0))
        np.testing.assert_array_equal(data["flow"][0], [9, 8])
        assert data["depth"].units == "m"


def test_layers_are_written(output):
    with NetCDFUGRIDWriter(output / "layers.nc", mixed_mesh()) as file:
        file.set_layers([0, -0.25, -1], [3, 4], [[0, 0], [1, 2]])
        file.add_layered_field("temperature", units="degC")
        for i in range(2):
            file.write(NOON + np.timedelta64(i, "h"), {"temperature": np.ones((2, 2)) * i})
    layers = read_vertical_coordinate(output / "layers.nc", time=1)
    np.testing.assert_array_equal(layers.interface_sigma, [0, -0.25, -1])
    np.testing.assert_array_equal(layers.surface, [1, 2])
    np.testing.assert_array_equal(layers.interface_elevations(), [[1, 0, -3], [2, 0.5, -4]])
    assert layers.time_count == 2


def test_a_geopackage_has_tables_and_points(output):
    with GeoPackageWriter(output / "flow.gpkg", simulation="flood", mesh=mixed_mesh()) as file:
        file.add_field("flow", units="m3/s", description="Discharge")
        file.write(NOON, {"flow": [1.5, 2.5]})
    database = sqlite3.connect(output / "flow.gpkg")
    assert database.execute("SELECT item_id, units, description FROM variables").fetchall() == [
        ("flow", "m3/s", "Discharge")]
    assert database.execute("SELECT name FROM simulations").fetchone() == ("flood",)
    assert database.execute("SELECT count(*) FROM mesh_nodes").fetchone() == (5,)
    database.close()


def test_what_cannot_be_written_is_refused(output):
    with pytest.raises(TypeError, match="cannot be written"):
        CSVWriter(output / "a.csv").write(0, {"name": ["a", "b"]})
    with pytest.raises(ValueError, match="'volume'"):
        NetCDFUGRIDWriter(output / "b.nc", mixed_mesh()).add_field("x", "volume")
    (output / "file").write_text("", encoding="utf-8")
    with pytest.raises(OSError):
        with CSVWriter(output / "file" / "c.csv") as file:
            file.write(0, {"a": [1]})
    with pytest.raises(KeyError):  # not the OSError that follows from it
        with CSVWriter(output / "file" / "d.csv"):
            raise KeyError("mine")


# ── Recording one's own loop ─────────────────────────────────────────────

def stepped(plugins):
    """up -> down in a workflow of one's own, ready to be updated."""
    initializer = ModelInitializer(plugins)
    initializer.initialize(chain())
    components = list(initializer.components.values())
    workflow = TimeSteppedWorkflow("own")
    for component in components:
        workflow.add_model_component(component)
    workflow.initialize()
    assert workflow.validate() == []
    workflow.prepare()
    return workflow, components


def test_a_loop_of_ones_own_is_recorded(plugins, output):
    workflow, components = stepped(plugins)
    writers = [{"type": "csv", "path": "results.csv"}, {"type": "geopackage", "path": "results.gpkg"}]
    with RunRecorder(components, writers, output=output, id="mine", caption="My run") as recorder:
        with pytest.raises(ValueError, match="not finished"):
            recorder.run
        while workflow.status != WorkflowStatus.Done:
            workflow.update()
            recorder.record()
            recorder.record()  # nothing has moved on, so nothing is added
        workflow.finish()
    opened = recorder.run
    assert (opened.id, opened.caption, opened.status) == ("mine", "My run", "completed")
    assert [c.status for c in opened.components] == ["Finished", "Finished"]
    assert len(opened.results) == 4  # two outputs in two files
    for result in opened.results:
        assert result.shape == (3, 4)
        np.testing.assert_allclose(result.times, 2461000.5 + STEP)
        np.testing.assert_array_equal(result[...], 2.0 if result.component == "up" else 2.5)
    np.testing.assert_array_equal(opened.read("down", "out", time=0), [2.5] * 4)
    assert recorder.finish() is opened
    with pytest.raises(ValueError, match="is finished"):
        recorder.record()


def test_an_error_in_the_loop_ends_the_record(plugins, output):
    workflow, components = stepped(plugins)
    with pytest.raises(ZeroDivisionError):
        with RunRecorder(components, [{"type": "csv", "path": "results.csv"}],
                         output=output) as recorder:
            workflow.update()
            recorder.record()
            1 / 0
    assert recorder.run.status == "failed"
    assert recorder.run.read("up", "out").shape == (1, 4)


def test_a_component_in_python_is_recorded(plugins, output):
    component = Multiplier("times")
    component.initialize()
    component.validate()
    component.prepare()
    with RunRecorder([component], [{"type": "csv", "path": "results.csv"}],
                     output=output) as recorder:
        while component.status != ComponentStatus.Done:
            component.update()
            recorder.record()
    values = recorder.run.results[0]
    assert values.component == "times" and len(values) > 1


def test_a_recorder_that_cannot_start_says_why(plugins, output):
    _, components = stepped(plugins)
    with pytest.raises(CompositionError, match="no component has a mesh"):
        RunRecorder(components, [{"type": "netcdf_ugrid", "path": "a.nc"}], output=output)
    with pytest.raises(CompositionError, match="no such writer type"):
        RunRecorder(components, [{"type": "xls", "path": "a.xls"}], output=output)
    with pytest.raises(ValueError, match="status is"):
        RunRecorder(components, [], output=output).finish("done")


def test_components_outlive_their_recorder(plugins, output):
    _, components = stepped(plugins)
    recorder = RunRecorder(components, [{"type": "csv", "path": "results.csv"}], output=output)
    del components
    gc.collect()
    recorder.record()
    recorder.finish("stopped")
    assert recorder.run.status == "stopped"


# ── Rasters ──────────────────────────────────────────────────────────────

ASCII_GRID = """ncols 3
nrows 2
xllcorner 100
yllcorner 200
cellsize 10
NODATA_value -9999
1 2 3
4 -9999 6.5
"""


def test_a_raster_is_read(output):
    (output / "dem.asc").write_text(ASCII_GRID, encoding="utf-8")
    with Raster(output / "dem.asc") as raster:
        assert raster.shape == (2, 3)
        assert raster.count == 1
        assert raster.driver == "AAIGrid"
        assert raster.transform == (100, 10, 0, 220, 0, -10)
        assert raster.bounds == (100, 200, 130, 220)
        assert raster.no_data() == -9999
        assert raster.dtype() == "Float32"
        assert raster.crs == ""
        np.testing.assert_array_equal(raster.read(), [[1, 2, 3], [4, np.nan, 6.5]])
        np.testing.assert_array_equal(raster.read(rows=slice(1, 2), columns=slice(0, 3, 2)),
                                      [[4, 6.5]])
        with pytest.raises(IndexError, match="band 2 of 1"):
            raster.read(2)
    with pytest.raises(ValueError, match="closed"):
        raster.read()
    with pytest.raises(OSError, match="Failed to open raster"):
        Raster(output / "none.tif")


def test_a_raster_is_read_in_blocks(output):
    """More values than are read at a time."""
    rows, columns = 1100, 1000
    values = np.arange(rows * columns, dtype="<f4").reshape(rows, columns)
    (output / "big.flt").write_bytes(values.tobytes())
    (output / "big.hdr").write_text(
        f"ncols {columns}\nnrows {rows}\nxllcorner 0\nyllcorner 0\ncellsize 1\n"
        "byteorder LSBFIRST\n", encoding="utf-8")
    with Raster(output / "big.flt") as raster:
        np.testing.assert_array_equal(raster.read(), values)
        np.testing.assert_array_equal(raster.read(rows=slice(1050, 1060)), values[1050:1060])


def test_the_package_lists_what_it_has():
    import hydrocouplesdk.io as io
    assert all(hasattr(io, name) for name in io.__all__)
    assert hydrocouplesdk.RunResult.read.__doc__
