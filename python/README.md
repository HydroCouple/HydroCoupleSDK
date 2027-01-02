# hydrocouplesdk

The [HydroCouple SDK](https://github.com/HydroCouple/HydroCoupleSDK) for
Python, prebuilt. It runs compositions of HydroCouple v2 components from
Python, and carries what is needed to build components in C++.

```bash
pip install --pre hydrocouplesdk
```

## Running a composition

```python
import hydrocouplesdk

result = hydrocouplesdk.run("composition.json", components="plugins/", output="out/")
print(result.status, result.steps, result.manifest)
```

`components` are component libraries, or folders with component libraries in
them. The time loop runs in C++, so a run takes as long as one started from a
C++ program. From a terminal:

```bash
python -m hydrocouplesdk run composition.json --components plugins/ --output out/
```

`hydrocouplesdk.CompositionRunner` takes one step at a time, reports progress
and can be stopped. The guide has all of it: [Compositions from
Python](https://www.hydrocouple.org/HydroCoupleSDK/guide/python.html).

## Results, meshes and rasters

```python
depth = result.read("river", "depth")          # every time, as a NumPy array
last = result.read("river", "depth", time=-1)

from hydrocouplesdk.io import Raster, read_run, read_ugrid_mesh

run = read_run("out/run.json")                 # a run from before
mesh = read_ugrid_mesh("river.nc")
elevations = Raster("dem.tif").read()
```

`hydrocouplesdk.io` also writes NetCDF, HDF5, GeoPackage and CSV files, and
records a time loop of your own: [Files from
Python](https://www.hydrocouple.org/HydroCoupleSDK/guide/python_files.html).

## Components in Python

```python
from hydrocouplesdk.component import ModelComponent, Quantity

class Pond(ModelComponent):
    def __init__(self, id):
        super().__init__(id)
        self.share = self.add_argument("share_released", 0.1)

    def on_initialize(self):
        self.inflow = self.add_input("inflow", 1, Quantity.flow_in_cms())
        self.outflow = self.add_output("outflow", 1, Quantity.flow_in_cms())

    def on_prepare(self):
        self.stored = self.steps = 0

    def on_update(self):
        self.stored += self.inflow.values[0]
        self.outflow.values = self.share.value * self.stored
        self.stored -= self.outflow.values[0]
        self.steps += 1
        return self.steps == 24    # True: that was the last step

hydrocouplesdk.run("composition.json", components="plugins/",
                   instances={"pond": Pond("pond")})
```

Compiled components feed it and are fed by it. There are components with a
clock, and adapted outputs that change values on the way: [Components in
Python](https://www.hydrocouple.org/HydroCoupleSDK/guide/python_components.html).

## Building a component

The wheel carries the SDK's headers (and the HydroCouple interface headers
they include), its shared libraries and its CMake package, so a component can
be built without compiling the SDK first. The SDK provides base
implementations of the component interfaces: the typed hyperslab data plane,
JSON/YAML argument IO, temporal and spatial data items, NetCDF/HDF5/GeoPackage
result writers and the meshing tools library.

```cmake
find_package(HydroCoupleSDK 2.0 CONFIG REQUIRED)
target_link_libraries(my_component PRIVATE
    HydroCoupleSDK::HydroCoupleSDK
    HydroCoupleSDK::HydroCoupleTools)   # meshing and sigma grids, if used
```

## Finding the package

- **scikit-build-core** projects that list `hydrocouplesdk` in
  `[build-system] requires` find it automatically.
- **Any other CMake build** passes the prefix:

  ```bash
  cmake -S . -B build -DCMAKE_PREFIX_PATH="$(python -m hydrocouplesdk --prefix)"
  ```

`python -m hydrocouplesdk` also prints `--cmakedir`, `--includes`, `--libdir`
and `--schemadir`; the same paths are available as `hydrocouplesdk.get_*()`.

On Windows, a Python process that loads a component DLL linked against the
SDK imports `hydrocouplesdk` first, so that `HydroCoupleSDK.dll` is found.

## What is built in

| Feature                           | In the wheel |
|-----------------------------------|--------------|
| NetCDF-4 / UGRID output           | yes          |
| HDF5 / UGRID output               | yes          |
| GeoPackage output                 | yes          |
| YAML compositions                 | yes          |
| Tools library (MeshKit meshing)   | yes          |
| GDAL rasters                      | yes: GDAL's own formats, such as GeoTIFF and ASCII grids |
| MPI, Kokkos, LibTorch             | no: build the SDK from source |

GDAL, NetCDF, HDF5, SQLite and yaml-cpp are linked statically and privately
into the SDK libraries; no public SDK header includes them, so consumers need
none of them. Their licenses are in the wheel's `.dist-info/licenses` folder.

Wheels are built for Linux (manylinux_2_28, x86_64 and aarch64), macOS 11+
(arm64 and x86_64) and Windows (x64), each for Python 3.10 and newer. The
package version follows the SDK's:
`2.0.0-beta.4` is published as `2.0.0b4`, so `pip install hydrocouplesdk`
skips pre-releases unless `--pre` or an explicit version is given.

MIT license. The tools library includes MeshKit (Apache-2.0); its LICENSE and
NOTICE ship in the wheel.
