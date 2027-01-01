# SPDX-License-Identifier: MIT
# Copyright (c) 2014-2026 Caleb Buahin
# distutils: language = c++
# cython: language_level = 3
"""Recorded runs, meshes, result files and rasters as NumPy arrays.

Values are read straight into the array that is returned, with the
interpreter released.
"""

import datetime
import json
import operator
import os
from collections import namedtuple
from dataclasses import dataclass, field
from functools import cached_property
from pathlib import Path

import numpy as np

cimport cython
from libc.stdint cimport int64_t
from libc.string cimport memcpy
from libcpp cimport bool as cbool
from libcpp.memory cimport unique_ptr
from libcpp.string cimport string
from libcpp.vector cimport vector

from _hydrocouple._core cimport (
    CppModelComponentWrapper,
    DataKind,
    IModelComponent,
    model_component,
    python_exception,
)

from hydrocouple.helpers import JULIAN_DAY_UNIX_EPOCH, datetime_to_julian_day

from ._core import CompositionError


cdef extern from "<filesystem>" namespace "std::filesystem" nogil:
    cdef cppclass path:
        path()

cdef extern from "<array>" namespace "std" nogil:
    cdef cppclass Edge "std::array<int64_t, 2>":
        int64_t* data()

cdef extern from "file_bridge.h" namespace "HydroCouple::SDK::IO" nogil:
    cdef cppclass MeshDefinition:
        string meshName
        vector[double] nodeX, nodeY, nodeZ
        vector[int64_t] faceNodeOffsets, faceNodes
        vector[Edge] edgeNodes
        vector[string] edgeIds
        vector[int64_t] edgeLineOffsets
        vector[double] edgeLineX, edgeLineY, edgeLineZ
        cbool validate(string& message)

    cdef enum class MeshLocation:
        Node
        Edge
        Face

    cdef cppclass CppVerticalCoordinate "HydroCouple::SDK::IO::VerticalCoordinate":
        vector[double] interfaceSigma, layerSigma, depth, surface
        string surfaceVariable
        size_t timeCount
        cbool interfacesAreDerived

    vector[string] ugridMeshNames(path file, string& message) except +
    cbool readUGRIDMesh(path file, string name, MeshDefinition& mesh,
                        string& message) except +
    cbool readVerticalCoordinate(path file, string name, size_t time,
                                 CppVerticalCoordinate& vertical,
                                 string& message) except +

    cdef cppclass Snapshot:
        Snapshot(double time)

    cdef cppclass IOutputWriter:
        pass

    cdef cppclass CppCSVWriter "HydroCouple::SDK::IO::CSVWriter"(IOutputWriter):
        CppCSVWriter(path file) except +
        void setTimeUnits(string units)

    cdef cppclass CppNetCDFWriter "HydroCouple::SDK::IO::NetCDFUGRIDWriter"(IOutputWriter):
        CppNetCDFWriter(path file, MeshDefinition mesh) except +
        void addField(string item, MeshLocation location, string units,
                      string standardName, string unitsMetadata) except +
        void addLayeredField(string item, string units, string standardName,
                             string unitsMetadata) except +
        void setCoordinateUnits(string horizontal, string vertical)
        void setVerticalCoordinate(vector[double] interfaceSigma,
                                   vector[double] depth,
                                   vector[double] surface) except +

    cdef cppclass CppHDF5Writer "HydroCouple::SDK::IO::HDF5UGRIDWriter"(IOutputWriter):
        CppHDF5Writer(path file, MeshDefinition mesh) except +
        void addField(string item, MeshLocation location, string units,
                      string standardName) except +
        void setCoordinateUnits(string horizontal, string vertical)

    cdef cppclass CppGeoPackageWriter "HydroCouple::SDK::IO::GeoPackageWriter"(IOutputWriter):
        CppGeoPackageWriter(path file, string simulation) except +
        void setMesh(MeshDefinition mesh) except +
        void addField(string item, string units, string description) except +

    cdef cppclass WriterSpec:
        pass

    cdef enum class RunStatus:
        Completed
        Failed
        Stopped

    cdef cppclass CppRunRecorder "HydroCouple::SDK::IO::RunRecorder":
        void setCaption(string caption)
        void addComponent(IModelComponent* component) except +

    cdef cppclass CppOutputRecorder "HydroCouple::SDK::IO::OutputRecorder":
        CppOutputRecorder(vector[IModelComponent*] components, path directory,
                          string id) except +
        CppRunRecorder& run()
        bint open(const vector[WriterSpec]& writers, string& message) except +
        bint record(string& message) except +
        vector[string] close() except +
        bint writeManifest(path file, RunStatus status, string& message) except +
        path manifestPath()

cdef extern from "file_bridge.h" namespace "HydroCouple::SDK::Spatial" nogil:
    cdef cppclass CppRasterBand "HydroCouple::SDK::Spatial::RasterBand":
        string dataTypeName()
        cbool getNoDataValue(double& value)

    cdef cppclass CppRaster "HydroCouple::SDK::Spatial::Raster":
        cbool isOpen()
        int xSize()
        int ySize()
        int bandCount()
        cbool getGeoTransform(vector[double]& transform)
        string projectionRef()
        string driverName()
        CppRasterBand band(int index)

cdef extern from "file_bridge.h" namespace "HydroCouple::SDK::Python" nogil:
    path pathOf(const string& utf8)
    string textOf(const path& location)
    vector[WriterSpec] writersOf(const string& blocks) except +
    void addField(Snapshot& snapshot, const string& item, DataKind kind,
                  const vector[int64_t]& shape, const void* data,
                  size_t bytes) except +

    cdef cppclass RunFile:
        cbool open(const string& file, string& message) except +
        string text() except +
        string artifact(size_t index) except +
        string composition(const string& file) except +
        cbool read(size_t index, const vector[int64_t]& start,
                   const vector[int64_t]& count, cbool asDouble, void* data,
                   string& message) except +
        cbool times(size_t index, vector[double]& times,
                    string& message) except +
        cbool mesh(size_t index, MeshDefinition& mesh,
                   string& message) except +

    cdef cppclass ValueWriter:
        ValueWriter(IOutputWriter* writer) except +
        cbool isOpen()
        cbool write(const Snapshot& snapshot, string& message) except +
        cbool close(string& message) except +

    cdef cppclass RasterFile:
        CppRaster raster
        cbool open(const string& file, string& message) except +
        void close()
        cbool read(int band, int column, int row, int columns, int rows,
                   double* out) except +


# ---------------------------------------------------------------------------
# Arrays and text
# ---------------------------------------------------------------------------

cdef string _utf8(object text) except *:
    return os.fspath(text).encode("utf-8")


cdef object _text(const string& text):
    return text.decode("utf-8", "replace")


cdef object _existing(object file):
    """``file``, or the error Python users expect when there is none."""
    if not os.path.isfile(file):
        raise FileNotFoundError(f"no file at {os.fspath(file)}")
    return file


# An array's address: the buffer protocol is not in the part of Python's C
# interface that Python 3.10 shares with later versions.
cdef void* _address(object array) except? NULL:
    return <void*><size_t>array.__array_interface__["data"][0]


cdef object _doubles(const vector[double]& values):
    array = np.empty(values.size())
    if values.size():
        memcpy(_address(array), values.data(), values.size() * sizeof(double))
    return array


cdef object _integers(const vector[int64_t]& values):
    array = np.empty(values.size(), np.int64)
    if values.size():
        memcpy(_address(array), values.data(), values.size() * sizeof(int64_t))
    return array


cdef void _take_doubles(object values, vector[double]& out) except *:
    array = np.ascontiguousarray(values, np.float64)
    cdef const double* first = <const double*>_address(array)
    if array.size:
        out.assign(first, first + <size_t>array.size)
    else:
        out.clear()


cdef void _take_integers(object values, vector[int64_t]& out) except *:
    array = np.ascontiguousarray(values, np.int64)
    cdef const int64_t* first = <const int64_t*>_address(array)
    if array.size:
        out.assign(first, first + <size_t>array.size)
    else:
        out.clear()


def to_datetime64(julian_days):
    """Julian days as ``numpy.datetime64``, to the millisecond."""
    milliseconds = (np.asarray(julian_days, float) - JULIAN_DAY_UNIX_EPOCH) * 86400e3
    return np.round(milliseconds).astype("datetime64[ms]")


def to_julian_day(time) -> float:
    """A time as a Julian day.

    :param time: a Julian day already, a ``numpy.datetime64``, or a
        ``datetime`` (without a time zone it is taken as it is).
    """
    if isinstance(time, datetime.datetime):
        return datetime_to_julian_day(time)
    if isinstance(time, np.datetime64):
        return (JULIAN_DAY_UNIX_EPOCH
                + time.astype("datetime64[us]").astype(np.int64) / 86400e6)
    return float(time)


# ---------------------------------------------------------------------------
# Meshes
# ---------------------------------------------------------------------------

@dataclass(eq=False)
class Mesh:
    """A mesh or a network, as the UGRID conventions describe one.

    Only ``node_x`` and ``node_y`` are needed: a network has no faces, and a
    set of points neither faces nor edges. Nodes are numbered from 0.
    """

    node_x: np.ndarray  #: The nodes' x coordinates.
    node_y: np.ndarray  #: Their y coordinates.
    node_z: np.ndarray | None = None  #: Their elevations.

    #: The nodes of each face, one row per face; a face with fewer nodes than
    #: the widest one has -1 behind its last.
    faces: np.ndarray | None = None
    edges: np.ndarray | None = None  #: The two nodes of each edge, one row per edge.
    edge_ids: list = field(default_factory=list)  #: The edges' names.

    #: The course of edges that bend: for each edge an array of its points, one
    #: row per point with x, y and, if known, z.
    edge_lines: list = field(default_factory=list)
    name: str = "mesh"  #: The mesh's name in a file.

    def __post_init__(self):
        self.node_x = np.asarray(self.node_x, float)
        self.node_y = np.asarray(self.node_y, float)
        if self.node_z is not None:
            self.node_z = np.asarray(self.node_z, float)
        if self.faces is not None:
            self.faces = np.asarray(self.faces, np.int64)
        if self.edges is not None:
            self.edges = np.asarray(self.edges, np.int64)

    @property
    def node_count(self) -> int:
        return len(self.node_x)

    @property
    def face_count(self) -> int:
        return 0 if self.faces is None else len(self.faces)

    @property
    def edge_count(self) -> int:
        return 0 if self.edges is None else len(self.edges)

    def __repr__(self):
        return (f"<Mesh {self.name!r}: {self.node_count} nodes, "
                f"{self.face_count} faces, {self.edge_count} edges>")


cdef object _mesh_from(MeshDefinition& mesh):
    cdef size_t i
    offsets = _integers(mesh.faceNodeOffsets)
    faces = edges = None
    if offsets.size:
        nodes = _integers(mesh.faceNodes)
        counts = np.diff(offsets)
        widest = int(counts.max(initial=0))
        if nodes.size == widest * counts.size:
            faces = nodes.reshape(counts.size, widest)
        else:
            faces = np.full((counts.size, widest), -1, np.int64)
            faces[np.arange(widest) < counts[:, None]] = nodes
    if mesh.edgeNodes.size():
        edges = np.empty((mesh.edgeNodes.size(), 2), np.int64)
        memcpy(_address(edges), mesh.edgeNodes.data().data(), edges.nbytes)
    lines = []
    if mesh.edgeLineOffsets.size():
        columns = [_doubles(mesh.edgeLineX), _doubles(mesh.edgeLineY)]
        if mesh.edgeLineZ.size():
            columns.append(_doubles(mesh.edgeLineZ))
        lines = np.split(np.column_stack(columns),
                         _integers(mesh.edgeLineOffsets)[1:-1])
    return Mesh(_doubles(mesh.nodeX), _doubles(mesh.nodeY),
                _doubles(mesh.nodeZ) if mesh.nodeZ.size() else None,
                faces, edges,
                [_text(mesh.edgeIds[i]) for i in range(mesh.edgeIds.size())],
                lines, _text(mesh.meshName))


cdef void _mesh_into(object mesh, MeshDefinition& out) except *:
    cdef string message
    out.meshName = _utf8(mesh.name)
    _take_doubles(mesh.node_x, out.nodeX)
    _take_doubles(mesh.node_y, out.nodeY)
    if mesh.node_z is not None:
        _take_doubles(mesh.node_z, out.nodeZ)
    if mesh.face_count:
        if mesh.faces.ndim != 2:
            raise ValueError("faces has one row per face")
        used = mesh.faces >= 0
        counts = used.sum(axis=1)
        if not np.array_equal(used, np.arange(used.shape[1]) < counts[:, None]):
            raise ValueError("a face has -1 before one of its nodes")
        _take_integers(np.concatenate([[0], np.cumsum(counts)]), out.faceNodeOffsets)
        _take_integers(mesh.faces[used], out.faceNodes)
    if mesh.edge_count:
        edges = np.ascontiguousarray(mesh.edges)
        if edges.ndim != 2 or edges.shape[1] != 2:
            raise ValueError("edges has one row per edge, with its two nodes")
        out.edgeNodes.resize(len(edges))
        memcpy(out.edgeNodes.data().data(), _address(edges), edges.nbytes)
    for id in mesh.edge_ids:
        out.edgeIds.push_back(_utf8(id))
    if len(mesh.edge_lines):
        lines = [np.asarray(line, float) for line in mesh.edge_lines]
        points = np.concatenate(lines)
        _take_integers(np.cumsum([0] + [len(line) for line in lines]),
                       out.edgeLineOffsets)
        _take_doubles(points[:, 0], out.edgeLineX)
        _take_doubles(points[:, 1], out.edgeLineY)
        if points.shape[1] > 2:
            _take_doubles(points[:, 2], out.edgeLineZ)
    if not out.validate(message):
        raise ValueError(_text(message).replace("MeshDefinition: ", "mesh: "))


def ugrid_mesh_names(file) -> list:
    """The names of the meshes in a UGRID file, in the file's order."""
    cdef string message
    cdef path source = pathOf(_utf8(_existing(file)))
    cdef vector[string] names
    with nogil:
        names = ugridMeshNames(source, message)
    if names.empty():
        raise OSError(_text(message))
    return [_text(names[i]) for i in range(names.size())]


def read_ugrid_mesh(file, name="") -> Mesh:
    """Read a mesh from a UGRID file (NetCDF).

    :param name: the mesh to read; the file's first when not given.
    """
    cdef string message, wanted = _utf8(name)
    cdef path source = pathOf(_utf8(_existing(file)))
    cdef MeshDefinition mesh
    cdef bint ok
    with nogil:
        ok = readUGRIDMesh(source, wanted, mesh, message)
    if not ok:
        raise OSError(_text(message))
    return _mesh_from(mesh)


def write_ugrid_mesh(file, mesh, *, horizontal_units="", vertical_units=""):
    """Write a mesh to a UGRID file of its own (NetCDF).

    :param horizontal_units: the unit of ``node_x`` and ``node_y``, such as
        ``"m"``; the file has none when not given.
    :param vertical_units: the unit of ``node_z``.
    """
    NetCDFUGRIDWriter(file, mesh, horizontal_units=horizontal_units,
                      vertical_units=vertical_units).close()


@dataclass(eq=False, frozen=True)
class VerticalCoordinate:
    """The layers of a layered UGRID file, as a CF sigma coordinate.

    Sigma is 0 at the surface and -1 at the bed. The elevation of a level over
    a face is ``surface + sigma * (depth + surface)``.
    """

    interface_sigma: np.ndarray  #: At the layers' boundaries, surface first.
    layer_sigma: np.ndarray  #: At their centers.
    depth: np.ndarray  #: The bed's depth at each face, positive down.
    surface: np.ndarray  #: The surface's elevation at each face, at the time read.
    surface_variable: str  #: The file's variable with the surface's elevation.
    time_count: int  #: How many times it has; 0 when it does not change.
    interfaces_are_derived: bool  #: The file has only the centers; the boundaries are halfway.

    def interface_elevations(self) -> np.ndarray:
        """The elevation of every layer boundary: one row per face, surface
        first."""
        return (self.surface[:, None]
                + self.interface_sigma * (self.depth + self.surface)[:, None])


def read_vertical_coordinate(file, mesh="", size_t time=0) -> VerticalCoordinate | None:
    """Read the layers of a layered UGRID file.

    :param mesh: the name of the mesh; the file's first when not given.
    :param time: which time's surface to read, counted from 0. One past the
        end reads the last.
    :returns: ``None`` when the file's mesh has no layers.
    """
    cdef string message, wanted = _utf8(mesh)
    cdef path source = pathOf(_utf8(_existing(file)))
    cdef CppVerticalCoordinate vertical
    cdef bint ok
    with nogil:
        ok = readVerticalCoordinate(source, wanted, time, vertical, message)
    if not ok:
        if "two-dimensional" in _text(message):
            return None
        raise OSError(_text(message))
    return VerticalCoordinate(
        _doubles(vertical.interfaceSigma), _doubles(vertical.layerSigma),
        _doubles(vertical.depth), _doubles(vertical.surface),
        _text(vertical.surfaceVariable), vertical.timeCount,
        vertical.interfacesAreDerived)


# ---------------------------------------------------------------------------
# Recorded runs
# ---------------------------------------------------------------------------

ComponentOutcome = namedtuple("ComponentOutcome", ["id", "caption", "status", "errors"])
ComponentOutcome.__doc__ = """How a component ended: its status, such as
``"Finished"``, and the messages it reported."""

#: The kinds that the readers write into an array of.
_READABLE = ("Float64", "Float32", "Int32", "Int64")


cdef class _Manifest:
    """A run's manifest and the readers of its files."""

    cdef RunFile _file
    cdef readonly dict document
    cdef readonly str path

    def __cinit__(self, file):
        cdef string message, source
        cdef bint ok
        self.path = os.path.abspath(_existing(file))
        source = _utf8(self.path)
        with nogil:
            ok = self._file.open(source, message)
        if not ok:
            raise ValueError(_text(message))
        self.document = json.loads(_text(self._file.text()))

    def artifact(self, size_t index):
        return Path(_text(self._file.artifact(index)))

    def composition(self):
        return json.loads(_text(self._file.composition(_utf8(self.path))))

    def read(self, size_t index, start, count, kind):
        """The block of ``count`` values from ``start`` on, in each dimension."""
        cdef string message
        cdef vector[int64_t] first = start, extent = count
        cdef cbool as_double = kind not in _READABLE
        cdef bint ok
        array = np.empty(count, float if as_double else kind.lower())
        cdef void* data = _address(array)
        if array.size:
            with nogil:
                ok = self._file.read(index, first, extent, as_double, data, message)
            if not ok:
                raise OSError(_text(message))
        return array.astype(_dtype(kind)) if as_double else array

    def times(self, size_t index):
        cdef string message
        cdef vector[double] times
        cdef bint ok
        with nogil:
            ok = self._file.times(index, times, message)
        if not ok:
            raise OSError(_text(message))
        return _doubles(times)

    def mesh(self, size_t index):
        cdef string message
        cdef MeshDefinition mesh
        cdef bint ok
        with nogil:
            ok = self._file.mesh(index, mesh, message)
        if not ok:
            raise OSError(_text(message))
        return _mesh_from(mesh)


def _dtype(kind):
    return np.dtype("bool" if kind == "Boolean" else kind.lower())


def _block(key, shape):
    """What ``key`` selects, as NumPy has it: the block to read, by its start
    and extent, and the index that takes the selection out of that block."""
    key = key if isinstance(key, tuple) else (key,)
    dots = [i for i, k in enumerate(key) if k is Ellipsis]
    if len(dots) > 1:
        raise IndexError("an index can have one ellipsis ('...')")
    given = len(key) - len(dots)
    if given > len(shape):
        raise IndexError(f"too many indices: the values have {len(shape)} "
                         f"dimensions, and {given} were indexed")
    i = dots[0] if dots else len(key)
    key = key[:i] + (slice(None),) * (len(shape) - given) + key[i + 1:]

    start, count, rest = [], [], []
    for axis, (k, extent) in enumerate(zip(key, shape)):
        if isinstance(k, slice):
            chosen = range(*k.indices(extent))
            ends = (chosen[0], chosen[-1]) if chosen else (0, -1)
            start.append(min(ends) if chosen else 0)
            count.append(max(ends) - min(ends) + 1 if chosen else 0)
            rest.append(slice(None, None, chosen.step))
            continue
        try:
            at = operator.index(k)
        except TypeError:
            raise TypeError(f"results take integers, slices and '...', not "
                            f"{type(k).__name__}; read them first to index "
                            f"them as an array") from None
        if not -extent <= at < extent:
            raise IndexError(f"index {at} is out of bounds for dimension "
                             f"{axis} with size {extent}")
        start.append(at % extent)
        count.append(1)
        rest.append(0)
    return start, count, tuple(rest)


class Result:
    """The recorded values of one component's output.

    Index it like an array to read a part of the values, the time first::

        result[-1]        # the last time
        result[:, 7]      # element 7 at every time
        result[...]       # everything

    Only the part that is asked for is read. ``numpy.asarray(result)`` reads
    everything.
    """

    def __init__(self, manifest, index):
        self._manifest = manifest
        self._index = index
        self._entry = manifest.document["results"][index]

    @property
    def component(self) -> str:
        """The component's id."""
        return self._entry.get("component", "")

    @property
    def item(self) -> str:
        """The output's id."""
        return self._entry["item"]

    @property
    def units(self) -> str:
        """The values' unit, when it is known."""
        return self._entry.get("units", "")

    @property
    def description(self) -> str:
        return self._entry.get("description", "")

    @property
    def shape(self) -> tuple:
        """The extent of each dimension, the time first."""
        return tuple(self._entry["shape"])

    @property
    def dimensions(self) -> list:
        """The dimensions' names."""
        return self._entry.get("dimensions", [])

    @property
    def dtype(self) -> np.dtype:
        return _dtype(self._entry["kind"])

    @property
    def location(self) -> str:
        """What of the mesh the values belong to: ``"node"``, ``"edge"`` or
        ``"face"``; empty when they are on no mesh."""
        return self._entry.get("location", "")

    @property
    def format(self) -> str:
        """``"csv"``, ``"netcdf_ugrid"``, ``"hdf5_ugrid"`` or
        ``"geopackage"``."""
        return self._entry["format"]

    @property
    def path(self) -> Path:
        """The file that has the values."""
        return self._manifest.artifact(self._index)

    @property
    def time_units(self) -> str:
        """What :attr:`times` counts: ``"julian_day"``, or for components
        without a clock ``"step_index"``."""
        return self._entry.get("time", {}).get("units", "")

    @cached_property
    def times(self) -> np.ndarray:
        """The recorded times, in :attr:`time_units`."""
        return self._manifest.times(self._index)

    @property
    def datetimes(self) -> np.ndarray:
        """The recorded times as ``numpy.datetime64``."""
        times, units = self.times, self.time_units
        epoch = self._entry.get("time", {}).get("epoch_julian_day")
        if units in ("elapsed_s", "seconds_since_start") and epoch is not None:
            times = epoch + times / 86400.0
        elif units != "julian_day":
            raise ValueError(f"the times of '{self.item}' are in "
                             f"'{units}', which has no dates")
        return to_datetime64(times)

    @cached_property
    def mesh(self):
        """The :class:`Mesh` that the values belong to; ``None`` when they
        are on none."""
        if self._entry.get("mesh"):
            return self._manifest.mesh(self._index)
        geometry = self._entry.get("geometry")
        if not geometry:
            return None
        beside = Path(self._manifest.path).parent / geometry["artifact"]
        mesh = json.loads(beside.read_text(encoding="utf-8"))
        offsets = np.asarray(mesh["face_offsets"], np.int64)
        faces = None
        if offsets.size > 1:
            counts = np.diff(offsets)
            faces = np.full((counts.size, counts.max()), -1, np.int64)
            faces[np.arange(counts.max()) < counts[:, None]] = mesh["face_nodes"]
        edges = np.asarray(mesh["edge_nodes"], np.int64).reshape(-1, 2)
        return Mesh(mesh["node_x"], mesh["node_y"], mesh["node_z"] or None,
                    faces, edges if edges.size else None)

    def __getitem__(self, key):
        start, count, rest = _block(key, self.shape)
        return self._manifest.read(self._index, start, count,
                                   self._entry["kind"])[rest]

    def __array__(self, dtype=None, copy=None):
        values = self[...]
        return values if dtype is None else values.astype(dtype)

    def __len__(self):
        return self.shape[0]

    def __repr__(self):
        of = f"{self.component}/" if self.component else ""
        return (f"<Result {of}{self.item}: {self.dtype} {self.shape}"
                f"{' ' + self.units if self.units else ''}>")


class Run:
    """A recorded run: what its manifest says, and the values it points at.

    Made by :func:`read_run`. Values are read from the run's files when they
    are asked for.
    """

    def __init__(self, file):
        self._manifest = _Manifest(file)
        document = self._manifest.document
        self._run = document["run"]
        self.results = [Result(self._manifest, i)
                        for i in range(len(document["results"]))]
        """The recorded outputs, as :class:`Result` objects."""
        self.components = [
            ComponentOutcome(c["id"], c.get("caption", ""),
                             c.get("final_status", ""), c.get("errors", []))
            for c in document.get("components", [])]
        """How each component ended."""

    @property
    def path(self) -> Path:
        """The manifest's path."""
        return Path(self._manifest.path)

    @property
    def document(self) -> dict:
        """The manifest itself."""
        return self._manifest.document

    @property
    def id(self) -> str:
        return self._run.get("id", "")

    @property
    def caption(self) -> str:
        return self._run.get("caption", "")

    @property
    def status(self) -> str:
        """``"completed"``, ``"stopped"`` or ``"failed"``."""
        return self._run.get("status", "")

    def result(self, component, item) -> Result:
        """The values of a component's output; the first writer's, when
        several recorded it.

        :raises KeyError: when the run did not record it.
        """
        for result in self.results:
            if result.component == component and result.item == item:
                return result
        recorded = ", ".join(f"{r.component}/{r.item}" for r in self.results)
        raise KeyError(f"the run did not record {component}/{item}; "
                       f"it has {recorded or 'no results'}")

    def read(self, component, item, time=None) -> np.ndarray:
        """Read the values of a component's output.

        :param time: which of the recorded times, counted from 0 (-1 is the
            last), or a slice of them; all when not given.
        """
        return self.result(component, item)[... if time is None else time]

    def composition(self) -> dict:
        """A composition document whose components are this run's recorded
        ones. Connect others to them to drive a new composition with the
        recorded values."""
        return self._manifest.composition()

    def __repr__(self):
        return (f"<Run {self.caption or self.id!r}: {self.status}, "
                f"{len(self.results)} results>")


def read_run(file) -> Run:
    """Open a recorded run.

    :param file: its manifest, usually ``run.json``.
    """
    return Run(file)


# ---------------------------------------------------------------------------
# Writers
# ---------------------------------------------------------------------------

cdef DataKind _kind_of(object dtype) except *:
    name = dtype.name
    if name == "float64": return DataKind.Float64
    if name == "float32": return DataKind.Float32
    if name == "int64": return DataKind.Int64
    if name == "int32": return DataKind.Int32
    if name == "int16": return DataKind.Int16
    if name == "int8": return DataKind.Int8
    if name == "uint64": return DataKind.UInt64
    if name == "uint32": return DataKind.UInt32
    if name == "uint16": return DataKind.UInt16
    if name == "uint8": return DataKind.UInt8
    if name == "bool": return DataKind.Boolean
    raise TypeError(f"values of type {dtype} cannot be written")


cdef MeshLocation _location_of(object name) except *:
    if name == "node": return MeshLocation.Node
    if name == "edge": return MeshLocation.Edge
    if name == "face": return MeshLocation.Face
    raise ValueError(f"location is 'node', 'edge' or 'face', not {name!r}")


cdef class _Writer:
    """What the writers have in common. Use one in a ``with`` statement, or
    close it, to complete the file."""

    cdef ValueWriter* _file
    cdef set _described  # the items a file on a mesh has room for
    cdef readonly object path  #: The file.

    def __cinit__(self, file, *args, **kwargs):
        self.path = Path(os.path.abspath(file))

    def __dealloc__(self):
        del self._file

    def __enter__(self):
        return self

    def __exit__(self, kind, value, trace):
        try:
            self.close()
        except OSError:
            if kind is None:
                raise

    def write(self, time, values):
        """Write the values of one time.

        :param time: a Julian day, a ``datetime`` or a ``numpy.datetime64``;
            later than the last one.
        :param values: ``{item: values}``, with the values as an array or
            anything NumPy makes one of.
        """
        cdef string message
        cdef vector[int64_t] shape
        cdef bint ok
        cdef unique_ptr[Snapshot] snapshot
        if self._described is not None:
            unknown = sorted(set(values) - self._described)
            if unknown:
                raise ValueError(f"{', '.join(unknown)}: not described with "
                                 f"add_field()")
        snapshot.reset(new Snapshot(to_julian_day(time)))
        for item, data in values.items():
            array = np.ascontiguousarray(data)
            shape = np.shape(data)
            addField(snapshot.get()[0], _utf8(item), _kind_of(array.dtype),
                     shape, _address(array), array.nbytes)
        with nogil:
            ok = self._file.write(snapshot.get()[0], message)
        if not ok:
            raise OSError(_text(message))

    def close(self):
        """Complete the file and close it."""
        cdef string message
        cdef bint ok
        with nogil:
            ok = self._file.close(message)
        if not ok:
            raise OSError(_text(message))

    cdef void _before_writing(self) except *:
        if self._file.isOpen():
            raise ValueError("fields are described before the first write")


cdef class CSVWriter(_Writer):
    """Writes values as text, one row per value: time, item, index, value.

    :param time_units: written in the first line; the times are Julian days
        unless it says otherwise.
    """

    def __cinit__(self, file, time_units="julian_day"):
        cdef CppCSVWriter* writer = new CppCSVWriter(pathOf(_utf8(self.path)))
        self._file = new ValueWriter(writer)
        writer.setTimeUnits(_utf8(time_units))


cdef class NetCDFUGRIDWriter(_Writer):
    """Writes values on a mesh to a NetCDF file, after the UGRID and CF
    conventions.

    ::

        with NetCDFUGRIDWriter("depth.nc", mesh) as file:
            file.add_field("depth", "face", units="m")
            for time, depth in steps:
                file.write(time, {"depth": depth})

    :param mesh: the :class:`Mesh`.
    :param horizontal_units: the unit of the nodes' x and y, such as ``"m"``.
    :param vertical_units: the unit of their elevations.
    """

    cdef CppNetCDFWriter* _netcdf

    def __cinit__(self, file, mesh, *, horizontal_units="", vertical_units=""):
        cdef MeshDefinition definition
        _mesh_into(mesh, definition)
        self._netcdf = new CppNetCDFWriter(pathOf(_utf8(self.path)), definition)
        self._file = new ValueWriter(self._netcdf)
        self._described = set()
        self._netcdf.setCoordinateUnits(_utf8(horizontal_units), _utf8(vertical_units))

    def add_field(self, item, location="face", *, units="", standard_name="",
                  units_metadata=""):
        """Describe an item, before the first :meth:`write`.

        :param location: what has a value each: ``"node"``, ``"edge"`` or
            ``"face"``.
        :param standard_name: the CF standard name.
        :param units_metadata: CF's word on a temperature's unit, such as
            ``"temperature: on_scale"``.
        """
        self._before_writing()
        self._netcdf.addField(_utf8(item), _location_of(location), _utf8(units),
                              _utf8(standard_name), _utf8(units_metadata))
        self._described.add(item)

    def set_layers(self, interface_sigma, depth, surface):
        """Give the mesh layers, before :meth:`add_layered_field`.

        :param interface_sigma: sigma at the layers' boundaries, from 0 at the
            surface to -1 at the bed.
        :param depth: the bed's depth at each face, positive down, in meters.
        :param surface: the water surface's elevation at each face, in meters;
            one row per time when it moves.
        """
        cdef vector[double] sigma, down, up
        self._before_writing()
        _take_doubles(interface_sigma, sigma)
        _take_doubles(depth, down)
        _take_doubles(surface, up)
        self._netcdf.setVerticalCoordinate(sigma, down, up)

    def add_layered_field(self, item, *, units="", standard_name="",
                          units_metadata=""):
        """Describe an item with a value for every layer of every face, one
        row per face, surface first."""
        self._before_writing()
        self._netcdf.addLayeredField(_utf8(item), _utf8(units),
                                     _utf8(standard_name), _utf8(units_metadata))
        self._described.add(item)


cdef class HDF5UGRIDWriter(_Writer):
    """Writes values on a mesh to an HDF5 file, after the UGRID conventions.

    Used like :class:`NetCDFUGRIDWriter`, without layers. The names of the
    mesh's edges and their bends are not stored.
    """

    cdef CppHDF5Writer* _hdf5

    def __cinit__(self, file, mesh, *, horizontal_units="", vertical_units=""):
        cdef MeshDefinition definition
        _mesh_into(mesh, definition)
        self._hdf5 = new CppHDF5Writer(pathOf(_utf8(self.path)), definition)
        self._file = new ValueWriter(self._hdf5)
        self._described = set()
        self._hdf5.setCoordinateUnits(_utf8(horizontal_units), _utf8(vertical_units))

    def add_field(self, item, location="face", *, units="", standard_name=""):
        """Describe an item, before the first :meth:`write`; see
        :meth:`NetCDFUGRIDWriter.add_field`."""
        self._before_writing()
        self._hdf5.addField(_utf8(item), _location_of(location), _utf8(units),
                            _utf8(standard_name))
        self._described.add(item)


cdef class GeoPackageWriter(_Writer):
    """Writes values to a GeoPackage, as tables that a GIS or SQLite reads.

    :param simulation: the name in the table of simulations.
    :param mesh: a :class:`Mesh` whose nodes become a layer of points.
    """

    cdef CppGeoPackageWriter* _geopackage

    def __cinit__(self, file, *, simulation="simulation", mesh=None):
        cdef MeshDefinition definition
        self._geopackage = new CppGeoPackageWriter(pathOf(_utf8(self.path)),
                                                   _utf8(simulation))
        self._file = new ValueWriter(self._geopackage)
        if mesh is not None:
            _mesh_into(mesh, definition)
            self._geopackage.setMesh(definition)

    def add_field(self, item, *, units="", description=""):
        """Describe an item, before the first :meth:`write`. One that is not
        described is written all the same."""
        self._before_writing()
        self._geopackage.addField(_utf8(item), _utf8(units), _utf8(description))


# ---------------------------------------------------------------------------
# Recording a run
# ---------------------------------------------------------------------------

# The recorder points at the components until it is destroyed; see _Host in
# _core.pyx for why they are held this way.
@cython.no_gc_clear
cdef class RunRecorder:
    """Records a run whose steps your own loop takes.

    :class:`~hydrocouplesdk.CompositionRunner` records by itself. This is for
    components and workflows stepped without a composition document::

        with RunRecorder(workflow.model_components, [
                {"type": "csv", "path": "results.csv"}], output="out") as recorder:
            while workflow.status != WorkflowStatus.Done:
                workflow.update()
                recorder.record()
        flow = recorder.run.read("channel", "flow")

    :param components: the components to record, prepared.
    :param writers: the files to write, as the ``writers`` of a composition
        document: ``type`` is ``"csv"``, ``"netcdf_ugrid"``, ``"hdf5_ugrid"``
        or ``"geopackage"``, and ``path`` the file.
    :param output: the folder that relative paths start from.
    :param manifest: the run's manifest.
    :param id: the run's id; a new one when not given.
    :param caption: a name for the run.
    """

    cdef CppOutputRecorder* _recorder
    cdef tuple _components
    cdef object _manifest
    cdef object _run

    def __cinit__(self, components, writers, *, output=".", manifest="run.json",
                  id="", caption=""):
        cdef vector[IModelComponent*] pointers
        cdef CppModelComponentWrapper wrapper
        cdef vector[WriterSpec] blocks = writersOf(_utf8(json.dumps(list(writers))))
        cdef string message
        cdef bint ok
        self._components = tuple([model_component(c) for c in components])
        self._manifest = manifest
        for wrapper in self._components:
            pointers.push_back(wrapper._ptr)
        self._recorder = new CppOutputRecorder(
            pointers, pathOf(_utf8(os.path.abspath(output))), _utf8(id))
        self._recorder.run().setCaption(_utf8(caption))
        for wrapper in self._components:
            self._recorder.run().addComponent(wrapper._ptr)
        with nogil:
            ok = self._recorder.open(blocks, message)
        if not ok:
            raise self._problem([_text(message)])

    def __dealloc__(self):
        with nogil:
            del self._recorder

    def __enter__(self):
        return self

    def __exit__(self, kind, value, trace):
        if kind is None:
            self.finish()
        else:
            try:
                self.finish("failed")
            except CompositionError:
                pass  # the exception that ended the run says more

    cdef object _problem(self, errors):
        problem = CompositionError(errors)
        for wrapper in self._components:
            raised = python_exception(<CppModelComponentWrapper>wrapper)
            if raised is not None:
                problem.__cause__ = raised
                break
        return problem

    def record(self):
        """Record what the components hold now, each at its own time. A
        component that has not moved on is not recorded again.

        :raises CompositionError: when an output or a file failed.
        """
        cdef string message
        cdef bint ok
        if self._run is not None:
            raise ValueError("the recorder is finished")
        with nogil:
            ok = self._recorder.record(message)
        if not ok:
            raise self._problem([_text(message)])

    def finish(self, status="completed") -> Run:
        """Complete the files and write the manifest. Call it after the
        components' ``finish()`` when the manifest is to say how they ended.

        :param status: ``"completed"``, ``"stopped"`` or ``"failed"``.
        :returns: the recorded run, as :attr:`run` has it from then on.
        :raises CompositionError: when something could not be written.
        """
        cdef string message
        cdef vector[string] problems
        cdef path file
        cdef RunStatus ended
        cdef bint ok
        if self._run is not None:
            return self._run
        if status == "completed":
            ended = RunStatus.Completed
        elif status == "stopped":
            ended = RunStatus.Stopped
        elif status == "failed":
            ended = RunStatus.Failed
        else:
            raise ValueError(f"status is 'completed', 'stopped' or 'failed', "
                             f"not {status!r}")
        file = pathOf(_utf8(self._manifest))
        with nogil:
            problems = self._recorder.close()
            if not problems.empty():
                ended = RunStatus.Failed
            ok = self._recorder.writeManifest(file, ended, message)
        errors = [_text(problems[i]) for i in range(problems.size())]
        if not ok:
            errors.append(_text(message))
        else:
            self._run = Run(_text(textOf(self._recorder.manifestPath())))
        if errors:
            raise self._problem(errors)
        return self._run

    @property
    def run(self) -> Run:
        """The recorded run, once :meth:`finish` has been called."""
        if self._run is None:
            raise ValueError("the recorder is not finished")
        return self._run


# ---------------------------------------------------------------------------
# Rasters
# ---------------------------------------------------------------------------

cdef class Raster:
    """A raster file: an elevation model, for example. Any format that GDAL
    reads.

    ::

        with Raster("dem.tif") as raster:
            z = raster.read()
    """

    cdef RasterFile _file
    cdef readonly object path  #: The file, as it was given.

    def __cinit__(self, file):
        cdef string message, source = _utf8(file)
        cdef bint ok
        self.path = file
        with nogil:
            ok = self._file.open(source, message)
        if not ok:
            raise OSError(_text(message))

    def __enter__(self):
        return self

    def __exit__(self, kind, value, trace):
        self.close()

    def close(self):
        """Close the file."""
        with nogil:
            self._file.close()

    @property
    def shape(self) -> tuple:
        """The number of rows and of columns."""
        return self._file.raster.ySize(), self._file.raster.xSize()

    @property
    def count(self) -> int:
        """The number of bands."""
        return self._file.raster.bandCount()

    @property
    def driver(self) -> str:
        """GDAL's name for the format, such as ``"GTiff"``."""
        return _text(self._file.raster.driverName())

    @property
    def crs(self) -> str:
        """The coordinate reference system, as WKT; empty when unknown."""
        return _text(self._file.raster.projectionRef())

    @property
    def transform(self) -> tuple:
        """Where the cells are, as GDAL's six numbers ``(x0, dx, rx, y0, ry,
        dy)``: the corner of cell (row, column) is at ``x0 + column * dx + row
        * rx`` and ``y0 + column * ry + row * dy``. ``None`` when unknown."""
        cdef vector[double] transform
        if not self._file.raster.getGeoTransform(transform):
            return None
        return tuple([transform[i] for i in range(6)])

    @property
    def bounds(self) -> tuple:
        """The extent ``(min_x, min_y, max_x, max_y)``; ``None`` when
        unknown."""
        transform = self.transform
        if transform is None:
            return None
        x0, dx, rx, y0, ry, dy = transform
        rows, columns = self.shape
        corners = [(i, j) for i in (0, rows) for j in (0, columns)]
        x = [x0 + j * dx + i * rx for i, j in corners]
        y = [y0 + j * ry + i * dy for i, j in corners]
        return min(x), min(y), max(x), max(y)

    def no_data(self, int band=1):
        """The value that stands for a missing one in the file; ``None`` when
        there is none."""
        cdef double value = 0
        self._checked(band)
        return value if self._file.raster.band(band).getNoDataValue(value) else None

    def dtype(self, int band=1) -> str:
        """GDAL's name for the type of the values in the file, such as
        ``"Float32"``."""
        self._checked(band)
        return _text(self._file.raster.band(band).dataTypeName())

    def read(self, int band=1, rows=None, columns=None) -> np.ndarray:
        """Read a band, or a part of it, as 64-bit numbers. Missing values
        are NaN.

        :param band: counted from 1.
        :param rows: a slice of the rows, the top one first; all when not
            given.
        :param columns: a slice of the columns.
        """
        cdef int row, column, height, width
        cdef bint ok
        self._checked(band)
        start, count, rest = _block((rows if rows is not None else slice(None),
                                     columns if columns is not None else slice(None)),
                                    self.shape)
        (row, column), (height, width) = start, count
        array = np.empty((height, width))
        cdef double* data = <double*>_address(array)
        if array.size:
            with nogil:
                ok = self._file.read(band, column, row, width, height, data)
            if not ok:
                raise OSError(f"band {band} of {self.path} could not be read")
        missing = self.no_data(band)
        if missing is not None:
            array[array == missing] = np.nan
        return array[rest]

    cdef void _checked(self, int band) except *:
        if not self._file.raster.isOpen():
            raise ValueError("the raster is closed")
        if not 1 <= band <= self.count:
            raise IndexError(f"band {band} of {self.count}; bands count from 1")
