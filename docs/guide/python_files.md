@page sdk_guide_python_files Files from Python

[TOC]

`hydrocouplesdk.io` reads recorded runs, meshes and rasters into NumPy arrays, and writes arrays of
your own to the same formats. It uses the SDK's own readers and writers, so what a C++ program
recorded reads the same in Python, and the other way round.

The examples use the composition of @ref sdk_guide_python. A time can be given as a
`numpy.datetime64`, a `datetime` or a Julian day, and is taken as written: the files know no time
zones.

## The results of a run

@snippet python_files/files.py result

```text
recorded: (24, 3)
```

`read()` takes a component, an output and, if you like, which of the recorded times: `time=-1` is the
last. The run must have had an `output` folder and a writer.

A run from before, by whatever program, opens from its manifest (@ref sdk_guide_record):

@snippet python_files/files.py run

```text
completed ['catchment', 'channel']
<Result catchment/runoff: float64 (24, 3) unitless>
<Result channel/flow: float64 (24, 3) unitless>
```

Index a result to read a part of it, the time first. Only that part is read from NetCDF and HDF5
files, however large they are; a CSV file or a variable of a GeoPackage is read whole the first time:

@snippet python_files/files.py part

```text
last step: [0.0618 0.0353 0.0972]
reach 0: [0.8758 4.156  1.3095]
```

A result also has `times`, `datetimes`, `units`, `dimensions`, `path` and, when the output is on a
mesh, `mesh` and `location`. `run.composition()` gives a composition document in which the recorded
outputs stand in for the components, to drive others with them.

## Values on a mesh

@snippet python_files/files.py mesh

```text
<Mesh 'mesh': 5 nodes, 2 faces, 0 edges>
```

- `faces` has one row per face, with -1 after the nodes of a face that has fewer than others.
  `edges` has one row of two nodes per edge. Nodes count from 0.
- `HDF5UGRIDWriter` is used the same way. `GeoPackageWriter` and `CSVWriter` take any arrays and need no
  mesh.
- `NetCDFUGRIDWriter.set_layers()` and `add_layered_field()` write values in layers, and
  `read_vertical_coordinate()` reads where the layers are.
- `write_ugrid_mesh()` writes a mesh without values, for a component that takes one as an argument.

## Rasters

@snippet python_files/files.py raster

```text
(3, 4) (500000.0, 4070000.0, 500040.0, 4070030.0)
[[902.2 900.4 900.1 901.9]
 [901.7 899.6   nan 901.2]]
```

`read()` gives a band or a part of it as 64-bit numbers, the top row first, with NaN where the raster
has no value. Rasters are read, not written.

## Recording your own time loop

`hydrocouplesdk.run()` and `CompositionRunner` record by themselves. `RunRecorder` does it for a
workflow that you step yourself:

@snippet python_files/files.py record

```text
<Run 'My own loop': completed, 2 results>
```

`record()` takes what each component holds at that moment, at the component's own time. Leaving the
`with` block completes the files and writes the manifest; after an exception, the manifest says
"failed". The components must have different ids. `ModelInitializer` gives them the ids of the
document.

## Threads, and other libraries

Reading and writing let other Python threads go on. The package brings its own copies of NetCDF, HDF5,
SQLite and GDAL and shows them to nobody, so it can be used beside `netCDF4`, `h5py` and `rasterio` in
one process. Do not write a file with one of them while the other has it open.
