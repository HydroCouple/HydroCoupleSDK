// SPDX-License-Identifier: MIT
// Copyright (c) 2014-2026 Caleb Buahin

/*!
 * \file hdf5ugridwriter.cpp
 * \brief HDF5UGRIDWriter implementation over the HDF5 C API.
 *
 * File layout (CF-1.11 / UGRID-1.0), where MESH stands for the mesh name
 * and FIELD for a registered field's item id:
 *
 * \verbatim
   /                     Conventions, title, source attributes
   /MESH                 int scalar dummy — cf_role=mesh_topology,
                         topology_dimension, node_coordinates,
                         face_node_connectivity, edge_node_connectivity
   /MESH_nNodes          dimension scales without data: MESH_nFaces and
   /MESH_nFaces          MESH_maxFaceNodes when the mesh has faces,
   /MESH_maxFaceNodes    MESH_nEdges and Two when it has edges
   /MESH_nEdges
   /Two
   /MESH_node_x|y|z      [MESH_nNodes] double
   /MESH_face_nodes      [MESH_nFaces, MESH_maxFaceNodes] int64,
                         _FillValue=-1, start_index=0
   /MESH_edge_nodes      [MESH_nEdges, Two] int64, start_index=0
   /time                 [time] double, unlimited, chunked+deflate; the
                         dimension scale of the time dimension
   /FIELD                [time, MESH_nNodes|MESH_nEdges|MESH_nFaces]
                         double, chunked+deflate, mesh=MESH, location=...
   \endverbatim
 *
 * Every dimension is an HDF5 dimension scale (the high-level H5DS API)
 * named as NetCDFUGRIDWriter names its dimensions, and every dataset has
 * its scales attached, so the NetCDF library, xarray and ugrid-checks see
 * those names rather than inventing phony_dim_N by size (which gave the
 * edge connectivity's two columns and a two-face mesh's faces one
 * dimension). The scales without a coordinate dataset follow netCDF-4's
 * convention for a dimension that is not a variable: their NAME begins
 * "This is a netCDF dimension but not a netCDF variable.".
 *
 * Return codes: 10 invalid mesh, 11 file creation, 12 topology dataset,
 * 13 coordinate dataset, 14 connectivity dataset, 15 time dataset, 16 a
 * field on a location the mesh lacks, 17 field dataset, 18 a dimension
 * scale; 20 time append, 21 missing field, 22 wrong element count, 23
 * unsupported kind, 24 field append. finalize() always returns 0.
 */

#include "stdafx.h"
#include "pathtext.h"
#include "hydrocouplesdk/io/hdf5ugridwriter.h"
#include "hydrocouplesdk/io/cftimeaxis.h"
#include "hydrocouplesdk/io/iolibrarylock.h"

#include <hdf5.h>
#include <hdf5_hl.h>

#include <cstdio>
#include <cstring>
#include <map>
#include <tuple>

namespace HydroCouple::SDK::IO {

// ── Impl ──────────────────────────────────────────────────────────────────

namespace {

constexpr int64_t  kFillValue      = -1;
constexpr hsize_t  kTimeChunk      = 256;
constexpr unsigned kDeflateLevel   = 4;

/*!
 * Writes a string attribute on an HDF5 object.
 *
 * \param[in] object   File, group or dataset handle.
 * \param[in] attrName Attribute name.
 * \param[in] value    Value, stored as a fixed-length null-terminated
 *                     string of at least one byte.
 * \return False when the attribute could not be created or written.
 */
bool writeStringAttribute(hid_t object, const char *attrName,
                          const std::string &value)
{
    const hid_t type = H5Tcopy(H5T_C_S1);
    H5Tset_size(type, std::max<size_t>(1, value.size()));
    H5Tset_strpad(type, H5T_STR_NULLTERM);
    const hid_t space = H5Screate(H5S_SCALAR);
    const hid_t attr =
        H5Acreate2(object, attrName, type, space, H5P_DEFAULT, H5P_DEFAULT);
    bool ok = attr >= 0 &&
              H5Awrite(attr, type, value.empty() ? "" : value.c_str()) >= 0;
    if (attr >= 0) H5Aclose(attr);
    H5Sclose(space);
    H5Tclose(type);
    return ok;
}

/*!
 * Writes an int32 scalar attribute on an HDF5 object.
 *
 * \param[in] object   File, group or dataset handle.
 * \param[in] attrName Attribute name.
 * \param[in] value    Value to store.
 * \return False when the attribute could not be created or written.
 */
bool writeIntAttribute(hid_t object, const char *attrName, int32_t value)
{
    const hid_t space = H5Screate(H5S_SCALAR);
    const hid_t attr  = H5Acreate2(object, attrName, H5T_NATIVE_INT32, space,
                                   H5P_DEFAULT, H5P_DEFAULT);
    bool ok = attr >= 0 && H5Awrite(attr, H5T_NATIVE_INT32, &value) >= 0;
    if (attr >= 0) H5Aclose(attr);
    H5Sclose(space);
    return ok;
}

/*!
 * Writes an int64 scalar attribute on an HDF5 object.
 *
 * \param[in] object   File, group or dataset handle.
 * \param[in] attrName Attribute name.
 * \param[in] value    Value to store.
 * \return False when the attribute could not be created or written.
 */
bool writeInt64Attribute(hid_t object, const char *attrName, int64_t value)
{
    const hid_t space = H5Screate(H5S_SCALAR);
    const hid_t attr  = H5Acreate2(object, attrName, H5T_NATIVE_INT64, space,
                                   H5P_DEFAULT, H5P_DEFAULT);
    bool ok = attr >= 0 && H5Awrite(attr, H5T_NATIVE_INT64, &value) >= 0;
    if (attr >= 0) H5Aclose(attr);
    H5Sclose(space);
    return ok;
}

/*!
 * Creates and fully writes a fixed 1-D double dataset.
 *
 * \param[in] file        File handle.
 * \param[in] datasetName Dataset path.
 * \param[in] values      Values to write; the dataset length.
 * \return The open dataset (the caller closes it), or a negative handle
 *         when creation failed. A failed write is not reported.
 */
hid_t writeStaticDouble1D(hid_t file, const std::string &datasetName,
                          const std::vector<double> &values)
{
    const hsize_t dims[1] = {values.size()};
    const hid_t space = H5Screate_simple(1, dims, nullptr);
    const hid_t dataset =
        H5Dcreate2(file, datasetName.c_str(), H5T_NATIVE_DOUBLE, space,
                   H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    if (dataset >= 0)
        H5Dwrite(dataset, H5T_NATIVE_DOUBLE, H5S_ALL, H5S_ALL, H5P_DEFAULT,
                 values.data());
    H5Sclose(space);
    return dataset;
}

/*!
 * The start of the NAME of a dimension scale that is a dimension and not a
 * variable: netCDF-4's DIM_WITHOUT_VARIABLE (netcdf.h).
 */
constexpr const char *kDimensionWithoutVariable =
    "This is a netCDF dimension but not a netCDF variable.";

/*!
 * Creates a dimension that has no coordinate dataset, as netCDF-4 writes
 * one: a dataset of \p length big-endian floats, none of them stored, made a
 * dimension scale whose NAME is kDimensionWithoutVariable followed by the
 * length in ten columns. The NetCDF library reads it as a dimension only.
 *
 * \param[in] file   File handle.
 * \param[in] name   Dimension name, also the dataset path.
 * \param[in] length Dimension length.
 * \return The open scale (the caller closes it), or a negative handle when
 *         it could not be created or made a scale.
 */
hid_t createDimension(hid_t file, const std::string &name, int64_t length)
{
    const hsize_t dims[1] = {static_cast<hsize_t>(length)};
    const hid_t space = H5Screate_simple(1, dims, nullptr);
    const hid_t scale = H5Dcreate2(file, name.c_str(), H5T_IEEE_F32BE, space,
                                   H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    H5Sclose(space);
    if (scale < 0)
        return scale;

    char scaleName[96] = {};
    std::snprintf(scaleName, sizeof scaleName, "%s%10lld",
                  kDimensionWithoutVariable, static_cast<long long>(length));
    if (H5DSset_scale(scale, scaleName) < 0)
    {
        H5Dclose(scale);
        return -1;
    }
    return scale;
}

} // namespace

/*!
 * \brief Private state of an HDF5UGRIDWriter: the mesh, the registered
 *        fields and the open HDF5 handles.
 */
struct HDF5UGRIDWriter::Impl
{
    /*!
     * \brief One registered time-varying field.
     */
    struct Field
    {
        std::string  itemId;       //!< FieldSlice::itemId to match; also the dataset name.
        MeshLocation location = MeshLocation::Node; //!< Mesh location of the values.
        std::string  units;        //!< CF units attribute ("" writes none).
        std::string  standardName; //!< CF standard_name attribute ("" writes none).
        hid_t        dataset = -1; //!< Open dataset between initialize() and finalize().
        int64_t      count   = 0; //!< Values per time level.
    };

    std::filesystem::path path;   //!< Destination file.
    MeshDefinition        mesh;   //!< Mesh written at initialize().
    std::vector<Field>    fields; //!< Registered fields, in registration order.
    std::string           error;  //!< Last failure message.

    std::string horizontalUnits; //!< CF units of node x and y ("" writes none).
    std::string verticalUnits;   //!< CF units of node z ("" writes none).

    hid_t file        = -1;   //!< Open file handle, or negative.
    hid_t timeDataset = -1;   //!< Open /time dataset, or negative.
    hsize_t timeLevels = 0;   //!< Time levels written (counted before the append succeeds).

    // Dimension scales, open only while initialize() attaches them.
    hid_t nodeScale      = -1; //!< MESH_nNodes, or negative.
    hid_t faceScale      = -1; //!< MESH_nFaces; negative without faces.
    hid_t faceWidthScale = -1; //!< MESH_maxFaceNodes; negative without faces.
    hid_t edgeScale      = -1; //!< MESH_nEdges; negative without edges.
    hid_t twoScale       = -1; //!< Two (edge endpoints); negative without edges.

    double firstTime = 0.0; //!< Time axis bounds for catalog().
    double lastTime  = 0.0; //!< Time of the last snapshot written.

    std::vector<double> staging; //!< Reused conversion buffer.

    // ── helpers ──────────────────────────────────────────────────────────

    /*!
     * \brief Number of mesh entities at a location.
     *
     * \param[in] location Node, edge or face.
     * \return The node, edge or face count of the mesh.
     */
    [[nodiscard]] int64_t locationCount(MeshLocation location) const noexcept
    {
        switch (location)
        {
        case MeshLocation::Node: return mesh.nodeCount();
        case MeshLocation::Edge: return mesh.edgeCount();
        case MeshLocation::Face: return mesh.faceCount();
        }
        return 0;
    }

    /*!
     * \brief UGRID spelling of a location, for the location attribute.
     *
     * \param[in] location Node, edge or face.
     * \return "node", "edge" or "face".
     */
    static const char *locationName(MeshLocation location) noexcept
    {
        switch (location)
        {
        case MeshLocation::Node: return "node";
        case MeshLocation::Edge: return "edge";
        case MeshLocation::Face: return "face";
        }
        return "node";
    }

    /*!
     * \brief Dimension scale of a location's entity count.
     *
     * \param[in] location Node, edge or face.
     * \return The open scale; negative when the mesh lacks that location.
     */
    [[nodiscard]] hid_t locationScale(MeshLocation location) const noexcept
    {
        switch (location)
        {
        case MeshLocation::Node: return nodeScale;
        case MeshLocation::Edge: return edgeScale;
        case MeshLocation::Face: return faceScale;
        }
        return nodeScale;
    }

    /*!
     * \brief Closes the dimension scales that are open.
     */
    void closeScales() noexcept
    {
        for (hid_t *scale :
             {&nodeScale, &faceScale, &faceWidthScale, &edgeScale, &twoScale})
            if (*scale >= 0)
            {
                H5Dclose(*scale);
                *scale = -1;
            }
    }

    /*!
     * \brief Attaches dimension scales to a dataset's dimensions, in order.
     *
     * \param[in] dataset Dataset whose dimensions the scales name.
     * \param[in] scales  One open scale per dimension, dimension 0 first.
     * \param[in] what    The dataset's name, for the error message.
     * \return False, with \c error naming \p what, when an attach fails.
     */
    bool attachScales(hid_t dataset, std::initializer_list<hid_t> scales,
                      const std::string &what)
    {
        unsigned index = 0;
        for (hid_t scale : scales)
        {
            if (H5DSattach_scale(dataset, scale, index++) < 0)
            {
                error = "failed to attach dimension scales to '" + what + "'";
                return false;
            }
        }
        return true;
    }

    /*!
     * Creates an unlimited [time, count] double dataset with chunking and
     * deflate compression.
     *
     * Chunks are 256 time levels by \p count values; deflate level 4.
     *
     * \param[in] datasetName Dataset path.
     * \param[in] count       Values per time level; 0 creates a rank-1
     *                        [time] dataset.
     * \return The open dataset, or a negative handle on failure.
     */
    hid_t createTimeVaryingDataset(const std::string &datasetName,
                                   int64_t count)
    {
        const int rank = count > 0 ? 2 : 1;
        const hsize_t dims[2]    = {0, static_cast<hsize_t>(count)};
        const hsize_t maxDims[2] = {H5S_UNLIMITED, static_cast<hsize_t>(count)};
        const hsize_t chunk[2]   = {
            kTimeChunk,
            static_cast<hsize_t>(std::max<int64_t>(1, count))};

        const hid_t space = H5Screate_simple(rank, dims, maxDims);
        const hid_t plist = H5Pcreate(H5P_DATASET_CREATE);
        H5Pset_chunk(plist, rank, chunk);
        H5Pset_deflate(plist, kDeflateLevel);
        const hid_t dataset =
            H5Dcreate2(file, datasetName.c_str(), H5T_NATIVE_DOUBLE, space,
                       H5P_DEFAULT, plist, H5P_DEFAULT);
        H5Pclose(plist);
        H5Sclose(space);
        return dataset;
    }

    /*!
     * Extends a time-varying dataset to \p levels rows and writes \p row
     * into the last row (the engine's extend-and-write hyperslab append).
     *
     * \param[in] dataset Dataset created by createTimeVaryingDataset().
     * \param[in] levels  New number of time levels (at least 1).
     * \param[in] row     \p count values (one value for the rank-1 /time).
     * \param[in] count   Values per level; 0 for the rank-1 /time dataset.
     * \return False when the extent or the write failed.
     */
    bool extendAndWrite(hid_t dataset, hsize_t levels, const double *row,
                        int64_t count)
    {
        const int rank = count > 0 ? 2 : 1;
        hsize_t newSize[2] = {levels, static_cast<hsize_t>(count)};
        if (H5Dset_extent(dataset, newSize) < 0)
            return false;

        const hid_t fileSpace = H5Dget_space(dataset);
        const hsize_t start[2] = {levels - 1, 0};
        const hsize_t sel[2]   = {1, static_cast<hsize_t>(count)};
        H5Sselect_hyperslab(fileSpace, H5S_SELECT_SET, start, nullptr, sel,
                            nullptr);
        const hsize_t memDims[2] = {1, static_cast<hsize_t>(count)};
        const hid_t memSpace = H5Screate_simple(rank, memDims, nullptr);
        const bool ok = H5Dwrite(dataset, H5T_NATIVE_DOUBLE, memSpace,
                                 fileSpace, H5P_DEFAULT, row) >= 0;
        H5Sclose(memSpace);
        H5Sclose(fileSpace);
        return ok;
    }
};

// ── Construction ──────────────────────────────────────────────────────────

HDF5UGRIDWriter::HDF5UGRIDWriter(std::filesystem::path path,
                                 MeshDefinition mesh)
    : m_impl(std::make_unique<Impl>())
{
    m_impl->path = std::move(path);
    m_impl->mesh = std::move(mesh);
}

HDF5UGRIDWriter::~HDF5UGRIDWriter()
{
    (void)finalize();
}

void HDF5UGRIDWriter::addField(const std::string &itemId,
                               MeshLocation location,
                               const std::string &units,
                               const std::string &standardName)
{
    Impl::Field field;
    field.itemId       = itemId;
    field.location     = location;
    field.units        = units;
    field.standardName = standardName;
    m_impl->fields.push_back(std::move(field));
}

void HDF5UGRIDWriter::setCoordinateUnits(std::string horizontal,
                                         std::string vertical)
{
    m_impl->horizontalUnits = std::move(horizontal);
    m_impl->verticalUnits   = std::move(vertical);
}

std::string HDF5UGRIDWriter::name() const
{
    return "hdf5-ugrid";
}

const std::filesystem::path &HDF5UGRIDWriter::path() const noexcept
{
    return m_impl->path;
}

std::string HDF5UGRIDWriter::errorMessage() const
{
    return m_impl->error;
}

// ── initialize ────────────────────────────────────────────────────────────

int HDF5UGRIDWriter::initialize()
{
    const std::lock_guard<std::recursive_mutex> lock(ioLibraryMutex());
    Impl &impl = *m_impl;
    const MeshDefinition &mesh = impl.mesh;

    if (!mesh.validate(impl.error))
        return 10;

    std::error_code ec;
    if (impl.path.has_parent_path())
        std::filesystem::create_directories(impl.path.parent_path(), ec);

    impl.file = H5Fcreate(impl.path.string().c_str(), H5F_ACC_TRUNC,
                          H5P_DEFAULT, H5P_DEFAULT);
    if (impl.file < 0)
    {
        impl.error = "H5Fcreate failed for '" + impl.path.string() + "'";
        return 11;
    }

    // Root conventions.
    writeStringAttribute(impl.file, "Conventions", "CF-1.11 UGRID-1.0");
    writeStringAttribute(impl.file, "title", "HydroCoupleSDK output");
    writeStringAttribute(impl.file, "source",
                         "HydroCoupleSDK HDF5UGRIDWriter");

    // Mesh-topology dummy dataset with UGRID attributes.
    {
        const hid_t space = H5Screate(H5S_SCALAR);
        const hid_t topology =
            H5Dcreate2(impl.file, mesh.meshName.c_str(), H5T_NATIVE_INT32,
                       space, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
        H5Sclose(space);
        if (topology < 0)
        {
            impl.error = "failed to create mesh topology dataset '" +
                         mesh.meshName + "'";
            return 12;
        }
        const int32_t marker = 0;
        H5Dwrite(topology, H5T_NATIVE_INT32, H5S_ALL, H5S_ALL, H5P_DEFAULT,
                 &marker);

        writeStringAttribute(topology, "cf_role", "mesh_topology");
        writeStringAttribute(topology, "long_name",
                             "Topology of the unstructured mesh");
        writeIntAttribute(topology, "topology_dimension",
                          mesh.faceCount() > 0 ? 2 : 1);
        // Every node coordinate dataset written is named, z included, so a
        // conventions-driven reader finds the elevations.
        std::string nodeCoordinates =
            mesh.meshName + "_node_x " + mesh.meshName + "_node_y";
        if (!mesh.nodeZ.empty())
            nodeCoordinates += " " + mesh.meshName + "_node_z";
        writeStringAttribute(topology, "node_coordinates", nodeCoordinates);
        if (mesh.faceCount() > 0)
            writeStringAttribute(topology, "face_node_connectivity",
                                 mesh.meshName + "_face_nodes");
        if (mesh.edgeCount() > 0)
            writeStringAttribute(topology, "edge_node_connectivity",
                                 mesh.meshName + "_edge_nodes");
        H5Dclose(topology);
    }

    // The mesh dimensions, named as NetCDFUGRIDWriter names them; time is
    // the /time dataset itself, made a scale below.
    for (const auto &[scale, name, length] :
         std::initializer_list<std::tuple<hid_t *, std::string, int64_t>>{
             {&impl.nodeScale, mesh.meshName + "_nNodes", mesh.nodeCount()},
             {&impl.faceScale, mesh.meshName + "_nFaces", mesh.faceCount()},
             {&impl.faceWidthScale, mesh.meshName + "_maxFaceNodes",
              mesh.faceCount() > 0 ? mesh.maxNodesPerFace() : 0},
             {&impl.edgeScale, mesh.meshName + "_nEdges", mesh.edgeCount()},
             {&impl.twoScale, "Two", mesh.edgeCount() > 0 ? 2 : 0}})
    {
        if (length <= 0)
            continue;
        *scale = createDimension(impl.file, name, length);
        if (*scale < 0)
        {
            impl.error = "failed to create dimension scale '" + name + "'";
            return 18;
        }
    }

    // Node coordinates.
    for (const auto &[suffix, values] :
         std::initializer_list<std::pair<const char *,
                                         const std::vector<double> *>>{
             {"_node_x", &mesh.nodeX},
             {"_node_y", &mesh.nodeY},
             {"_node_z", &mesh.nodeZ}})
    {
        if (values->empty())
            continue;
        const hid_t dataset =
            writeStaticDouble1D(impl.file, mesh.meshName + suffix, *values);
        if (dataset < 0)
        {
            impl.error = std::string("failed to write coordinate dataset ") +
                         suffix;
            return 13;
        }
        if (!impl.attachScales(dataset, {impl.nodeScale},
                               mesh.meshName + suffix))
        {
            H5Dclose(dataset);
            return 18;
        }
        const bool vertical = std::strcmp(suffix, "_node_z") == 0;
        writeStringAttribute(dataset, "standard_name",
                             std::strcmp(suffix, "_node_x") == 0
                                 ? "projection_x_coordinate"
                                 : (std::strcmp(suffix, "_node_y") == 0
                                        ? "projection_y_coordinate"
                                        : "altitude"));
        if (vertical)
            writeStringAttribute(dataset, "positive", "up");
        const std::string &units =
            vertical ? impl.verticalUnits : impl.horizontalUnits;
        if (!units.empty())
            writeStringAttribute(dataset, "units", units);
        H5Dclose(dataset);
    }

    // Face→node connectivity, padded to maxNodesPerFace with the fill value.
    if (mesh.faceCount() > 0)
    {
        const int64_t faces = mesh.faceCount();
        const int64_t width = mesh.maxNodesPerFace();
        std::vector<int64_t> padded(static_cast<size_t>(faces * width),
                                    kFillValue);
        for (int64_t f = 0; f < faces; ++f)
        {
            const int64_t begin = mesh.faceNodeOffsets[static_cast<size_t>(f)];
            const int64_t end = mesh.faceNodeOffsets[static_cast<size_t>(f) + 1];
            for (int64_t k = begin; k < end; ++k)
                padded[static_cast<size_t>(f * width + (k - begin))] =
                    mesh.faceNodes[static_cast<size_t>(k)];
        }
        const hsize_t dims[2] = {static_cast<hsize_t>(faces),
                                 static_cast<hsize_t>(width)};
        const hid_t space = H5Screate_simple(2, dims, nullptr);
        const hid_t dataset = H5Dcreate2(
            impl.file, (mesh.meshName + "_face_nodes").c_str(),
            H5T_NATIVE_INT64, space, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
        H5Sclose(space);
        if (dataset < 0)
        {
            impl.error = "failed to create face_node_connectivity dataset";
            return 14;
        }
        H5Dwrite(dataset, H5T_NATIVE_INT64, H5S_ALL, H5S_ALL, H5P_DEFAULT,
                 padded.data());
        if (!impl.attachScales(dataset, {impl.faceScale, impl.faceWidthScale},
                               mesh.meshName + "_face_nodes"))
        {
            H5Dclose(dataset);
            return 18;
        }
        writeStringAttribute(dataset, "cf_role", "face_node_connectivity");
        writeStringAttribute(dataset, "long_name",
                             "Maps each face to its corner nodes");
        // UGRID: start_index has the connectivity variable's type.
        writeInt64Attribute(dataset, "start_index", 0);
        {
            const hid_t space2 = H5Screate(H5S_SCALAR);
            const hid_t attr =
                H5Acreate2(dataset, "_FillValue", H5T_NATIVE_INT64, space2,
                           H5P_DEFAULT, H5P_DEFAULT);
            if (attr >= 0)
            {
                H5Awrite(attr, H5T_NATIVE_INT64, &kFillValue);
                H5Aclose(attr);
            }
            H5Sclose(space2);
        }
        H5Dclose(dataset);
    }

    // Edge endpoints.
    if (mesh.edgeCount() > 0)
    {
        const hsize_t dims[2] = {static_cast<hsize_t>(mesh.edgeCount()), 2};
        const hid_t space = H5Screate_simple(2, dims, nullptr);
        const hid_t dataset = H5Dcreate2(
            impl.file, (mesh.meshName + "_edge_nodes").c_str(),
            H5T_NATIVE_INT64, space, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
        H5Sclose(space);
        if (dataset >= 0)
        {
            H5Dwrite(dataset, H5T_NATIVE_INT64, H5S_ALL, H5S_ALL, H5P_DEFAULT,
                     mesh.edgeNodes.data());
            if (!impl.attachScales(dataset, {impl.edgeScale, impl.twoScale},
                                   mesh.meshName + "_edge_nodes"))
            {
                H5Dclose(dataset);
                return 18;
            }
            writeStringAttribute(dataset, "cf_role", "edge_node_connectivity");
            writeStringAttribute(dataset, "long_name",
                                 "Maps each edge to its two nodes");
            writeInt64Attribute(dataset, "start_index", 0);
            H5Dclose(dataset);
        }
    }

    // Unlimited time coordinate.
    impl.timeDataset = impl.createTimeVaryingDataset("time", 0);
    if (impl.timeDataset < 0)
    {
        impl.error = "failed to create time dataset";
        return 15;
    }
    // A coordinate variable: the scale of its own, unlimited dimension.
    if (H5DSset_scale(impl.timeDataset, "time") < 0)
    {
        impl.error = "failed to make /time a dimension scale";
        return 18;
    }
    writeStringAttribute(impl.timeDataset, "standard_name", "time");
    writeStringAttribute(impl.timeDataset, "long_name", "time");
    // Modified Julian Days (cftimeaxis.h): CF admits no Julian-day epoch.
    writeStringAttribute(impl.timeDataset, "units",
                         std::string(CFTimeAxis::units));
    writeStringAttribute(impl.timeDataset, "calendar",
                         std::string(CFTimeAxis::calendar));

    // Registered time-varying fields.
    for (Impl::Field &field : impl.fields)
    {
        field.count = impl.locationCount(field.location);
        if (field.count <= 0)
        {
            impl.error = "field '" + field.itemId + "' registered on a " +
                         std::string(Impl::locationName(field.location)) +
                         " location, but the mesh has none";
            return 16;
        }
        field.dataset =
            impl.createTimeVaryingDataset(field.itemId, field.count);
        if (field.dataset < 0)
        {
            impl.error = "failed to create field dataset '" + field.itemId +
                         "'";
            return 17;
        }
        if (!impl.attachScales(field.dataset,
                               {impl.timeDataset,
                                impl.locationScale(field.location)},
                               field.itemId))
            return 18;
        writeStringAttribute(field.dataset, "mesh", impl.mesh.meshName);
        writeStringAttribute(field.dataset, "location",
                             Impl::locationName(field.location));
        writeStringAttribute(field.dataset, "coordinates", "time");
        if (!field.units.empty())
            writeStringAttribute(field.dataset, "units", field.units);
        if (!field.standardName.empty())
            writeStringAttribute(field.dataset, "standard_name",
                                 field.standardName);
    }

    impl.closeScales();
    impl.error.clear();
    return 0;
}

// ── write ─────────────────────────────────────────────────────────────────

int HDF5UGRIDWriter::write(const Snapshot &snapshot)
{
    const std::lock_guard<std::recursive_mutex> lock(ioLibraryMutex());
    Impl &impl = *m_impl;
    ++impl.timeLevels;

    const double time = snapshot.time();
    if (impl.timeLevels == 1)
        impl.firstTime = time;
    impl.lastTime = time;
    const double stored = CFTimeAxis::fromJulianDay(time);
    if (!impl.extendAndWrite(impl.timeDataset, impl.timeLevels, &stored, 0))
    {
        impl.error = "failed to append to /time";
        return 20;
    }

    for (Impl::Field &field : impl.fields)
    {
        const FieldSlice *slice = nullptr;
        for (const FieldSlice &candidate : snapshot.fields())
            if (candidate.itemId == field.itemId)
            {
                slice = &candidate;
                break;
            }
        if (!slice)
        {
            impl.error = "snapshot at t=" + std::to_string(time) +
                         " is missing registered field '" + field.itemId + "'";
            return 21;
        }
        if (slice->elementCount() != field.count)
        {
            impl.error = "field '" + field.itemId + "' has " +
                         std::to_string(slice->elementCount()) +
                         " elements; the mesh " +
                         Impl::locationName(field.location) + " count is " +
                         std::to_string(field.count);
            return 22;
        }

        // Convert any fixed-width numeric kind to double via the reused
        // staging buffer (no allocation after the first snapshot).
        impl.staging.resize(static_cast<size_t>(field.count));
        for (int64_t i = 0; i < field.count; ++i)
        {
            double value = 0.0;
            switch (slice->kind)
            {
            case DataKind::Float64: value = slice->values<double>()[i];   break;
            case DataKind::Float32: value = slice->values<float>()[i];    break;
            case DataKind::Int64:   value = static_cast<double>(slice->values<int64_t>()[i]);  break;
            case DataKind::Int32:   value = slice->values<int32_t>()[i];  break;
            case DataKind::UInt64:  value = static_cast<double>(slice->values<uint64_t>()[i]); break;
            case DataKind::UInt32:  value = slice->values<uint32_t>()[i]; break;
            case DataKind::Int16:   value = slice->values<int16_t>()[i];  break;
            case DataKind::UInt16:  value = slice->values<uint16_t>()[i]; break;
            case DataKind::Int8:    value = slice->values<int8_t>()[i];   break;
            case DataKind::UInt8:   value = slice->values<uint8_t>()[i];  break;
            case DataKind::Boolean: value = slice->values<bool>()[i] ? 1.0 : 0.0; break;
            default:
                impl.error = "field '" + field.itemId +
                             "' has an unsupported DataKind";
                return 23;
            }
            impl.staging[static_cast<size_t>(i)] = value;
        }

        if (!impl.extendAndWrite(field.dataset, impl.timeLevels,
                                 impl.staging.data(), field.count))
        {
            impl.error = "failed to append to field '" + field.itemId + "'";
            return 24;
        }
    }
    return 0;
}

// ── finalize ──────────────────────────────────────────────────────────────

int HDF5UGRIDWriter::finalize()
{
    const std::lock_guard<std::recursive_mutex> lock(ioLibraryMutex());
    Impl &impl = *m_impl;
    for (Impl::Field &field : impl.fields)
        if (field.dataset >= 0)
        {
            H5Dclose(field.dataset);
            field.dataset = -1;
        }
    impl.closeScales(); // left open only by a failed initialize()
    if (impl.timeDataset >= 0)
    {
        H5Dclose(impl.timeDataset);
        impl.timeDataset = -1;
    }
    if (impl.file >= 0)
    {
        H5Fflush(impl.file, H5F_SCOPE_GLOBAL);
        H5Fclose(impl.file);
        impl.file = -1;
    }
    return 0;
}

std::vector<ResultEntry> HDF5UGRIDWriter::catalog() const
{
    std::vector<ResultEntry> entries;
    entries.reserve(m_impl->fields.size());

    for (const Impl::Field &field : m_impl->fields)
    {
        ResultEntry entry;
        entry.itemId      = field.itemId;
        entry.artifact    = utf8Of(m_impl->path.filename());
        entry.format      = "hdf5_ugrid";
        entry.variable    = field.itemId;
        entry.kind        = DataKind::Float64; // UGRID fields store doubles
        entry.shape       = {static_cast<int64_t>(m_impl->timeLevels),
                             field.count};
        entry.dimensions  = {"time", meshLocationName(field.location)};
        entry.units       = field.units;
        entry.description = field.standardName;
        entry.mesh        = m_impl->mesh.meshName;
        entry.location    = field.location;

        ResultTimeAxis axis;
        axis.count = static_cast<int64_t>(m_impl->timeLevels);
        axis.start = m_impl->firstTime;
        axis.end   = m_impl->lastTime;
        entry.time = axis;

        entries.push_back(std::move(entry));
    }
    return entries;
}

} // namespace HydroCouple::SDK::IO
