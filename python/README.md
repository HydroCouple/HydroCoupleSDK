# hydrocouplesdk

The [HydroCouple SDK](https://github.com/HydroCouple/HydroCoupleSDK), prebuilt.
The SDK provides concrete C++ base implementations of the HydroCouple v2
component interfaces: the typed hyperslab data plane, JSON/YAML argument IO,
temporal and spatial data items, NetCDF/HDF5/GeoPackage result writers and
the meshing tools library.

This wheel has no Python API of its own. It carries the SDK's headers (and the
HydroCouple interface headers they include), its shared libraries and its
CMake package, so a component can be built without compiling the SDK first:

```bash
pip install hydrocouplesdk
```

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
SDK calls `hydrocouplesdk.add_dll_directory()` first so `HydroCoupleSDK.dll`
is found.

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
(arm64 and x86_64) and Windows (x64). The package version follows the SDK's:
`2.0.0-beta.2` is published as `2.0.0b2`, so `pip install hydrocouplesdk`
skips pre-releases unless `--pre` or an explicit version is given.

MIT license. The tools library includes MeshKit (Apache-2.0); its LICENSE and
NOTICE ship in the wheel.
