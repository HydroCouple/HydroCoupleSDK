# SPDX-License-Identifier: MIT
# Copyright (c) 2014-2026 Caleb Buahin
#
# python/CMakeLists.txt — builds the hydrocouplesdk wheel (scikit-build-core).
#
# Adds the SDK one directory up and installs it into the wheel's package
# directory: headers (with the HydroCouple interface headers they include),
# the HydroCoupleSDK and HydroCoupleTools shared libraries, the CMake package
# and the composition schemas. Then builds the Python module (_core.pyx) on top
# of the library. scikit-build-core sets the install prefix to
# site-packages/hydrocouplesdk (wheel.install-dir in pyproject.toml).
#
# Environment and cache variables honoured:
#   VCPKG_ROOT                vcpkg checkout; its toolchain is loaded in
#                             manifest mode against ../vcpkg.json
#   CMAKE_ARGS                extra -D flags, e.g. -DUSE_HDF5=OFF for a local
#                             build without HDF5

cmake_minimum_required(VERSION 3.26)

# ── vcpkg (must precede project(), which loads the toolchain) ─────────────
if(NOT DEFINED CACHE{VCPKG_MANIFEST_DIR})
    set(VCPKG_MANIFEST_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.." CACHE PATH
        "Directory holding the SDK's vcpkg.json")
endif()
if(NOT DEFINED CACHE{VCPKG_MANIFEST_FEATURES})
    set(VCPKG_MANIFEST_FEATURES "hdf5;netcdf;geopackage;gdal;tools" CACHE STRING
        "vcpkg features the wheel is built with")
endif()
# Static third-party archives everywhere: they are absorbed into the SDK's
# shared libraries, so the wheel carries no other library and its CMake
# package resolves no other package. vcpkg's Linux and macOS defaults are
# already static; Windows needs the static-md triplet (static libraries, the
# DLL C runtime that the SDK itself uses).
if(NOT DEFINED VCPKG_TARGET_TRIPLET AND CMAKE_HOST_WIN32)
    set(VCPKG_TARGET_TRIPLET "x64-windows-static-md" CACHE STRING "vcpkg target triplet")
endif()
if(NOT DEFINED CMAKE_TOOLCHAIN_FILE AND DEFINED ENV{VCPKG_ROOT})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake"
        CACHE FILEPATH "vcpkg toolchain (from VCPKG_ROOT)")
endif()

project(hydrocouplesdk_wheel LANGUAGES C CXX)

# ── The SDK configuration a wheel ships ───────────────────────────────────
# Cache defaults, not FORCEd: CMAKE_ARGS can still override any of them.
set(BUILD_TESTS     OFF CACHE BOOL "Build unit tests")
set(BUILD_EXAMPLES  OFF CACHE BOOL "Build runnable examples")
set(BUILD_DOCS      OFF CACHE BOOL "Build Doxygen documentation")
set(BUILD_TOOLS     ON  CACHE BOOL "Build HydroCouple Tools library")
set(USE_NETCDF      ON  CACHE BOOL "Build with NetCDF support")
set(USE_HDF5        ON  CACHE BOOL "Build with HDF5 support")
set(USE_GEOPACKAGE  ON  CACHE BOOL "Build with GeoPackage (SQLite) output")
set(USE_GDAL        ON  CACHE BOOL "Build with GDAL support (raster IO)")
# MPI would become a find_dependency() call in the installed package, Kokkos
# depends on the machine, and LibTorch is build-tree only, so none ships here.
set(USE_MPI         OFF CACHE BOOL "Build with MPI support")
set(USE_KOKKOS      OFF CACHE BOOL "Build the Kokkos device backend")
set(USE_OPENMP      OFF CACHE BOOL "Build with OpenMP support")
set(HYDROCOUPLESDK_WITH_TORCH OFF CACHE BOOL "Build the optional LibTorch layer")
# A release artifact uses the pinned MeshKit tag, never a local checkout.
set(MESHKIT_REQUIRE_PINNED ON CACHE BOOL "Fetch the pinned MeshKit tag")

# lib/, not lib64/ (manylinux is RHEL-based), so the layout is the same on
# every platform and hydrocouplesdk.get_cmake_dir() needs no probing.
set(CMAKE_INSTALL_LIBDIR lib CACHE PATH "Object code libraries (lib)")
set(CMAKE_INSTALL_BINDIR bin CACHE PATH "User executables and DLLs (bin)")
set(CMAKE_INSTALL_INCLUDEDIR include CACHE PATH "C header files (include)")
set(CMAKE_INSTALL_DATADIR share CACHE PATH "Read-only data (share)")

# nlohmann/json.hpp is included by public SDK headers. A found nlohmann_json
# package would become a find_dependency() of the installed SDK; without it
# the SDK installs the single header beside its own, so the wheel is
# self-contained.
set(CMAKE_DISABLE_FIND_PACKAGE_nlohmann_json ON)

# ── Python ────────────────────────────────────────────────────────────────
# The module uses only Python's stable interface, so that one wheel serves
# every version from 3.10 on (wheel.py-api in pyproject.toml).
find_package(Python 3.10 REQUIRED COMPONENTS Interpreter Development.SABIModule)
execute_process(
    COMMAND "${Python_EXECUTABLE}" -c
            "import hydrocouple; print(hydrocouple.get_include(), end='')"
    OUTPUT_VARIABLE _hydrocouple_package_include
    COMMAND_ERROR_IS_FATAL ANY)
file(TO_CMAKE_PATH "${_hydrocouple_package_include}" _hydrocouple_package_include)
# The SDK is built against the same interface headers, and ships them.
set(HYDROCOUPLE_INCLUDE_DIR "${_hydrocouple_package_include}" CACHE PATH
    "Directory containing the HydroCouple interface headers" FORCE)

# ── The SDK ───────────────────────────────────────────────────────────────
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/.." "${CMAKE_CURRENT_BINARY_DIR}/sdk")

# A wheel is a zip and cannot hold symlinks, so the libraries carry no
# versioned names (VERSION/SOVERSION would add two copies of each). Each
# library finds its siblings beside itself.
foreach(_sdk_target HydroCoupleSDK HydroCoupleTools)
    if(TARGET ${_sdk_target})
        set_property(TARGET ${_sdk_target} PROPERTY VERSION)
        set_property(TARGET ${_sdk_target} PROPERTY SOVERSION)
        if(APPLE)
            set_property(TARGET ${_sdk_target} PROPERTY INSTALL_RPATH "@loader_path")
        elseif(UNIX)
            set_property(TARGET ${_sdk_target} PROPERTY INSTALL_RPATH "$ORIGIN")
        endif()
    endif()
endforeach()

# ── The Python modules ────────────────────────────────────────────────────
function(add_python_module name)
    set(_pyx "${CMAKE_CURRENT_SOURCE_DIR}/hydrocouplesdk/${name}.pyx")
    add_custom_command(
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${name}.cpp"
        COMMAND "${Python_EXECUTABLE}" -m cython -3 --cplus
                --output-file "${CMAKE_CURRENT_BINARY_DIR}/${name}.cpp" "${_pyx}"
        DEPENDS "${_pyx}"
        COMMENT "Cythonizing ${name}.pyx"
        VERBATIM)
    set(_target hydrocouplesdk${name})
    Python_add_library(${_target} MODULE USE_SABI 3.10 WITH_SOABI
        "${CMAKE_CURRENT_BINARY_DIR}/${name}.cpp")
    target_compile_features(${_target} PRIVATE cxx_std_20)
    target_compile_definitions(${_target} PRIVATE CYTHON_LIMITED_API=1)
    target_include_directories(${_target} PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src" "${_hydrocouple_package_include}")
    target_link_libraries(${_target} PRIVATE HydroCoupleSDK)
    set_target_properties(${_target} PROPERTIES OUTPUT_NAME ${name})
    if(APPLE)
        set_property(TARGET ${_target} PROPERTY INSTALL_RPATH "@loader_path/lib")
    elseif(UNIX)
        set_property(TARGET ${_target} PROPERTY INSTALL_RPATH "$ORIGIN/lib")
    endif()
    install(TARGETS ${_target} LIBRARY DESTINATION .)
endfunction()
add_python_module(_core)
add_python_module(_files)
add_python_module(_component)

# MeshKit is linked privately and statically into HydroCoupleTools. Its own
# install rules also add its static archives, headers and CMake package,
# which no wheel consumer needs; keep only its licenses (Apache-2.0 requires
# LICENSE and NOTICE beside a binary that carries its code). These rules run
# after the SDK's (CMP0082).
install(CODE [[
    set(_prefix "$ENV{DESTDIR}${CMAKE_INSTALL_PREFIX}")
    file(REMOVE_RECURSE "${_prefix}/include/meshkit" "${_prefix}/lib/cmake/MeshKit")
    file(GLOB _meshkit_archives "${_prefix}/lib/*meshkit*")
    if(_meshkit_archives)
        file(REMOVE ${_meshkit_archives})
    endif()
]])

# License files for the wheel's .dist-info/licenses: the SDK's own and, when
# the tools library is built, MeshKit's.
if(DEFINED SKBUILD_METADATA_DIR)
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/../License"
            DESTINATION "${SKBUILD_METADATA_DIR}/licenses" RENAME LICENSE)
    include(FetchContent)
    FetchContent_GetProperties(MeshKit SOURCE_DIR _meshkit_source)
    if(_meshkit_source AND EXISTS "${_meshkit_source}/LICENSE")
        install(FILES "${_meshkit_source}/LICENSE" "${_meshkit_source}/NOTICE"
                DESTINATION "${SKBUILD_METADATA_DIR}/licenses/MeshKit")
    endif()
    # The libraries vcpkg built are inside the SDK's own, and most of their
    # licenses ask that the notice goes with the binary.
    if(VCPKG_INSTALLED_DIR)
        file(GLOB _notices "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/share/*/copyright")
        foreach(_notice IN LISTS _notices)
            get_filename_component(_port "${_notice}" DIRECTORY)
            get_filename_component(_port "${_port}" NAME)
            if(NOT _port MATCHES "^vcpkg-")
                install(FILES "${_notice}"
                        DESTINATION "${SKBUILD_METADATA_DIR}/licenses/${_port}" RENAME LICENSE)
            endif()
        endforeach()
    endif()
endif()
