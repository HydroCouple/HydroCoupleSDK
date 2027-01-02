// SPDX-License-Identifier: MIT
// Copyright (c) 2014-2026 Caleb Buahin

/*!
 * \file netcdfugridwriter.cpp
 * \brief NetCDFUGRIDWriter implementation over the NetCDF-4 C API.
 */

#include "stdafx.h"
#include "pathtext.h"
#include "hydrocouplesdk/io/netcdfugridwriter.h"
#include "hydrocouplesdk/io/cftimeaxis.h"
#include "hydrocouplesdk/io/iolibrarylock.h"

#include <netcdf.h>

namespace HydroCouple::SDK::IO {

namespace {

constexpr long long kFillValue    = -1; //!< Connectivity padding value.
constexpr int       kDeflateLevel = 4;  //!< Field variable deflate level.

/*!
 * Evaluates a NetCDF call, capturing nc_strerror on failure.
 *
 * On a status other than NC_NOERR, sets \p errorOut to the call's source
 * text followed by the NetCDF message and returns \p failCode from the
 * enclosing function.
 */
#define HC_NC_CHECK(call, errorOut, failCode)                                \
    do                                                                       \
    {                                                                        \
        const int hcNcStatus = (call);                                       \
        if (hcNcStatus != NC_NOERR)                                          \
        {                                                                    \
            (errorOut) = std::string(#call) + ": " +                         \
                         nc_strerror(hcNcStatus);                            \
            return (failCode);                                               \
        }                                                                    \
    } while (false)

/*!
 * \brief One element of a slice as a double.
 *
 * \param[in]  slice A captured field of a fixed-width kind.
 * \param[in]  i     Element index.
 * \param[out] value The element, converted.
 * \return False for a kind the UGRID file cannot hold.
 */
bool valueAsDouble(const FieldSlice &slice, int64_t i, double &value)
{
    switch (slice.kind)
    {
    case DataKind::Float64: value = slice.values<double>()[i];   return true;
    case DataKind::Float32: value = slice.values<float>()[i];    return true;
    case DataKind::Int64:   value = static_cast<double>(slice.values<int64_t>()[i]);  return true;
    case DataKind::Int32:   value = slice.values<int32_t>()[i];  return true;
    case DataKind::UInt64:  value = static_cast<double>(slice.values<uint64_t>()[i]); return true;
    case DataKind::UInt32:  value = slice.values<uint32_t>()[i]; return true;
    case DataKind::Int16:   value = slice.values<int16_t>()[i];  return true;
    case DataKind::UInt16:  value = slice.values<uint16_t>()[i]; return true;
    case DataKind::Int8:    value = slice.values<int8_t>()[i];   return true;
    case DataKind::UInt8:   value = slice.values<uint8_t>()[i];  return true;
    case DataKind::Boolean: value = slice.values<bool>()[i] ? 1.0 : 0.0; return true;
    default:                return false;
    }
}

} // namespace

/*!
 * \brief Private state of a NetCDFUGRIDWriter: the mesh, the registered
 *        fields, the vertical coordinate and the NetCDF ids.
 */
struct NetCDFUGRIDWriter::Impl
{
    /*!
     * \brief One registered time-varying field.
     */
    struct Field
    {
        std::string  itemId;       //!< FieldSlice::itemId to match; also the variable name.
        MeshLocation location = MeshLocation::Node; //!< Mesh location of the values.
        std::string  units;        //!< CF units attribute ("" writes none).
        std::string  standardName; //!< CF standard_name attribute ("" writes none).
        std::string  unitsMetadata; //!< CF units_metadata attribute ("" writes none).
        int          varId = -1;   //!< NetCDF variable id after initialize().
        int64_t      count = 0; //!< Location count (faces for a layered field).
        bool         layered = false; //!< Registered with addLayeredField().
        int64_t      layers  = 1; //!< Values per location: the layer count when layered.
    };

    std::filesystem::path path;   //!< Destination file.
    MeshDefinition        mesh;   //!< Mesh written at initialize().
    std::vector<Field>    fields; //!< Registered fields, in registration order.
    std::string           error;  //!< Last failure message.

    std::string componentId;     //!< Catalog attribution of the fields ("" leaves it to the recorder).
    std::string horizontalUnits; //!< CF units of node x and y ("" writes none).
    std::string verticalUnits;   //!< CF units of node z ("" writes none).

    int    ncid       = -1;    //!< NetCDF file id while open.
    int    timeDim    = -1;    //!< Unlimited time dimension id.
    int    timeVar    = -1;    //!< Time coordinate variable id.
    size_t timeLevels = 0;     //!< Time levels written (counted before the write succeeds).
    bool   open       = false; //!< Whether nc_create succeeded and nc_close has not run.

    //! CF vertical coordinate, when the file is a layered one.
    std::vector<double> interfaceSigma;
    std::vector<double> depth;   //!< Bed depth per face, positive down.
    std::vector<double> surface; //!< Surface elevation, faces values per time level.

    int surfaceVar    = -1; //!< MESH_eta (time, face) in a layered file.
    int interfaceZVar = -1; //!< MESH_interface_z (time, face, interface) in a layered file.
    //! The recorder's interface slice recorded into MESH_interface_z: its
    //! reserved id (verticalFieldId()), empty until a snapshot carries one.
    std::string verticalItemId;

    /*!
     * \brief Whether the file carries a sigma coordinate.
     *
     * \return True when at least two interfaces and a depth were given.
     */
    [[nodiscard]] bool layered() const
    {
        return interfaceSigma.size() >= 2 && !depth.empty();
    }

    double firstTime = 0.0; //!< Time axis bounds for catalog().
    double lastTime  = 0.0; //!< Time of the last snapshot written.

    std::vector<double> staging; //!< Reused conversion buffer.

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

    /*! Location-count dimension ids, created on demand. */
    int nodeDim = -1, edgeDim = -1, faceDim = -1;
    /*!
     * \var NetCDFUGRIDWriter::Impl::edgeDim
     * \brief Edge-count dimension id; -1 when the mesh has no edges.
     * \var NetCDFUGRIDWriter::Impl::faceDim
     * \brief Face-count dimension id; -1 when the mesh has no faces.
     */

    /*!
     * \brief Dimension id of a location's entity count.
     *
     * \param[in] location Node, edge or face.
     * \return The dimension id; -1 when the mesh lacks that location.
     */
    int locationDim(MeshLocation location) const noexcept
    {
        switch (location)
        {
        case MeshLocation::Node: return nodeDim;
        case MeshLocation::Edge: return edgeDim;
        case MeshLocation::Face: return faceDim;
        }
        return nodeDim;
    }
};

// ── Construction ──────────────────────────────────────────────────────────

NetCDFUGRIDWriter::NetCDFUGRIDWriter(std::filesystem::path path,
                                     MeshDefinition mesh)
    : m_impl(std::make_unique<Impl>())
{
    m_impl->path = std::move(path);
    m_impl->mesh = std::move(mesh);
}

NetCDFUGRIDWriter::~NetCDFUGRIDWriter()
{
    (void)finalize();
}

void NetCDFUGRIDWriter::addField(const std::string &itemId,
                                 MeshLocation location,
                                 const std::string &units,
                                 const std::string &standardName,
                                 const std::string &unitsMetadata)
{
    Impl::Field field;
    field.itemId        = itemId;
    field.location      = location;
    field.units         = units;
    field.standardName  = standardName;
    field.unitsMetadata = unitsMetadata;
    m_impl->fields.push_back(std::move(field));
}

void NetCDFUGRIDWriter::addLayeredField(const std::string &itemId,
                                        const std::string &units,
                                        const std::string &standardName,
                                        const std::string &unitsMetadata)
{
    Impl::Field field;
    field.itemId        = itemId;
    field.location      = MeshLocation::Face;
    field.units         = units;
    field.standardName  = standardName;
    field.unitsMetadata = unitsMetadata;
    field.layered      = true;
    m_impl->fields.push_back(std::move(field));
}

std::string NetCDFUGRIDWriter::name() const
{
    return "netcdf-ugrid";
}

const std::filesystem::path &NetCDFUGRIDWriter::path() const noexcept
{
    return m_impl->path;
}

std::string NetCDFUGRIDWriter::errorMessage() const
{
    return m_impl->error;
}

void NetCDFUGRIDWriter::setComponentId(std::string componentId)
{
    m_impl->componentId = std::move(componentId);
}

void NetCDFUGRIDWriter::setCoordinateUnits(std::string horizontal,
                                           std::string vertical)
{
    m_impl->horizontalUnits = std::move(horizontal);
    m_impl->verticalUnits   = std::move(vertical);
}

void NetCDFUGRIDWriter::setVerticalCoordinate(
    std::vector<double> interfaceSigma, std::vector<double> depth,
    std::vector<double> surface)
{
    m_impl->interfaceSigma = std::move(interfaceSigma);
    m_impl->depth = std::move(depth);
    m_impl->surface = std::move(surface);
}

// ── initialize ────────────────────────────────────────────────────────────

int NetCDFUGRIDWriter::initialize()
{
    const std::lock_guard<std::recursive_mutex> lock(ioLibraryMutex());
    Impl &impl = *m_impl;
    const MeshDefinition &mesh = impl.mesh;

    if (!mesh.validate(impl.error))
        return 50;

    std::error_code ec;
    if (impl.path.has_parent_path())
        std::filesystem::create_directories(impl.path.parent_path(), ec);

    HC_NC_CHECK(nc_create(impl.path.string().c_str(),
                          NC_NETCDF4 | NC_CLOBBER, &impl.ncid),
                impl.error, 51);
    impl.open = true;

    const auto putGlobalText = [&](const char *attribute,
                                   const std::string &value) {
        return nc_put_att_text(impl.ncid, NC_GLOBAL, attribute, value.size(),
                               value.c_str());
    };
    HC_NC_CHECK(putGlobalText("Conventions", "CF-1.11 UGRID-1.0"),
                impl.error, 52);
    HC_NC_CHECK(putGlobalText("title", "HydroCoupleSDK output"),
                impl.error, 52);
    HC_NC_CHECK(putGlobalText("source", "HydroCoupleSDK NetCDFUGRIDWriter"),
                impl.error, 52);

    // Dimensions.
    HC_NC_CHECK(nc_def_dim(impl.ncid, "time", NC_UNLIMITED, &impl.timeDim),
                impl.error, 53);
    HC_NC_CHECK(nc_def_dim(impl.ncid, (mesh.meshName + "_nNodes").c_str(),
                           static_cast<size_t>(mesh.nodeCount()),
                           &impl.nodeDim),
                impl.error, 53);
    int maxFaceNodesDim = -1;
    if (mesh.faceCount() > 0)
    {
        HC_NC_CHECK(nc_def_dim(impl.ncid, (mesh.meshName + "_nFaces").c_str(),
                               static_cast<size_t>(mesh.faceCount()),
                               &impl.faceDim),
                    impl.error, 53);
        HC_NC_CHECK(nc_def_dim(impl.ncid,
                               (mesh.meshName + "_maxFaceNodes").c_str(),
                               static_cast<size_t>(mesh.maxNodesPerFace()),
                               &maxFaceNodesDim),
                    impl.error, 53);
    }
    int twoDim = -1;
    if (mesh.edgeCount() > 0)
    {
        HC_NC_CHECK(nc_def_dim(impl.ncid, (mesh.meshName + "_nEdges").c_str(),
                               static_cast<size_t>(mesh.edgeCount()),
                               &impl.edgeDim),
                    impl.error, 53);
        HC_NC_CHECK(nc_def_dim(impl.ncid, "Two", 2, &twoDim), impl.error, 53);
    }
    const bool curved = !mesh.edgeLineOffsets.empty();
    const std::string lineName = mesh.meshName + "_edge_line";
    int lineDim = -1;
    if (curved)
        HC_NC_CHECK(nc_def_dim(impl.ncid, (lineName + "_nNodes").c_str(),
                               mesh.edgeLineX.size(), &lineDim),
                    impl.error, 53);

    const auto putVarText = [&](int varId, const char *attribute,
                                const std::string &value) {
        return nc_put_att_text(impl.ncid, varId, attribute, value.size(),
                               value.c_str());
    };

    // Mesh-topology dummy variable.
    int topologyVar = -1;
    HC_NC_CHECK(nc_def_var(impl.ncid, mesh.meshName.c_str(), NC_INT, 0,
                           nullptr, &topologyVar),
                impl.error, 54);
    HC_NC_CHECK(putVarText(topologyVar, "cf_role", "mesh_topology"),
                impl.error, 54);
    HC_NC_CHECK(putVarText(topologyVar, "long_name",
                           "Topology of the unstructured mesh"),
                impl.error, 54);
    {
        const int topologyDimension = mesh.faceCount() > 0 ? 2 : 1;
        HC_NC_CHECK(nc_put_att_int(impl.ncid, topologyVar,
                                   "topology_dimension", NC_INT, 1,
                                   &topologyDimension),
                    impl.error, 54);
    }
    {
        // Every node coordinate variable this file writes is named here.
        // Listing only x and y left the elevation written but undiscoverable:
        // a conventions-driven reader looks for coordinates through this
        // attribute and would never find _node_z.
        std::string nodeCoordinates =
            mesh.meshName + "_node_x " + mesh.meshName + "_node_y";

        if (!mesh.nodeZ.empty())
        {
            nodeCoordinates += " " + mesh.meshName + "_node_z";
        }

        HC_NC_CHECK(putVarText(topologyVar, "node_coordinates",
                               nodeCoordinates),
                    impl.error, 54);
    }
    if (mesh.faceCount() > 0)
        HC_NC_CHECK(putVarText(topologyVar, "face_node_connectivity",
                               mesh.meshName + "_face_nodes"),
                    impl.error, 54);
    if (mesh.edgeCount() > 0)
        HC_NC_CHECK(putVarText(topologyVar, "edge_node_connectivity",
                               mesh.meshName + "_edge_nodes"),
                    impl.error, 54);
    if (!mesh.edgeIds.empty())
        HC_NC_CHECK(putVarText(topologyVar, "edge_id",
                               mesh.meshName + "_edge_id"),
                    impl.error, 54);
    if (curved)
        HC_NC_CHECK(putVarText(topologyVar, "edge_geometry", lineName),
                    impl.error, 54);

    // Node coordinates.
    int nodeXVar = -1, nodeYVar = -1, nodeZVar = -1;
    HC_NC_CHECK(nc_def_var(impl.ncid, (mesh.meshName + "_node_x").c_str(),
                           NC_DOUBLE, 1, &impl.nodeDim, &nodeXVar),
                impl.error, 55);
    HC_NC_CHECK(putVarText(nodeXVar, "standard_name",
                           "projection_x_coordinate"),
                impl.error, 55);
    HC_NC_CHECK(nc_def_var(impl.ncid, (mesh.meshName + "_node_y").c_str(),
                           NC_DOUBLE, 1, &impl.nodeDim, &nodeYVar),
                impl.error, 55);
    HC_NC_CHECK(putVarText(nodeYVar, "standard_name",
                           "projection_y_coordinate"),
                impl.error, 55);
    if (!impl.horizontalUnits.empty())
    {
        HC_NC_CHECK(putVarText(nodeXVar, "units", impl.horizontalUnits),
                    impl.error, 55);
        HC_NC_CHECK(putVarText(nodeYVar, "units", impl.horizontalUnits),
                    impl.error, 55);
    }
    if (!mesh.nodeZ.empty())
    {
        HC_NC_CHECK(nc_def_var(impl.ncid, (mesh.meshName + "_node_z").c_str(),
                               NC_DOUBLE, 1, &impl.nodeDim, &nodeZVar),
                    impl.error, 55);
        HC_NC_CHECK(putVarText(nodeZVar, "standard_name", "altitude"),
                    impl.error, 55);
        HC_NC_CHECK(putVarText(nodeZVar, "positive", "up"), impl.error, 55);
        if (!impl.verticalUnits.empty())
            HC_NC_CHECK(putVarText(nodeZVar, "units", impl.verticalUnits),
                        impl.error, 55);
    }

    // Connectivity.
    int faceNodesVar = -1;
    if (mesh.faceCount() > 0)
    {
        const int dims[2] = {impl.faceDim, maxFaceNodesDim};
        HC_NC_CHECK(nc_def_var(impl.ncid,
                               (mesh.meshName + "_face_nodes").c_str(),
                               NC_INT64, 2, dims, &faceNodesVar),
                    impl.error, 56);
        HC_NC_CHECK(putVarText(faceNodesVar, "cf_role",
                               "face_node_connectivity"),
                    impl.error, 56);
        HC_NC_CHECK(putVarText(faceNodesVar, "long_name",
                               "Maps each face to its corner nodes"),
                    impl.error, 56);
        {
            // UGRID: start_index has the connectivity variable's type.
            const long long startIndex = 0;
            HC_NC_CHECK(nc_put_att_longlong(impl.ncid, faceNodesVar,
                                            "start_index", NC_INT64, 1,
                                            &startIndex),
                        impl.error, 56);
            HC_NC_CHECK(nc_put_att_longlong(impl.ncid, faceNodesVar,
                                            "_FillValue", NC_INT64, 1,
                                            &kFillValue),
                        impl.error, 56);
        }
    }
    int edgeNodesVar = -1;
    if (mesh.edgeCount() > 0)
    {
        const int dims[2] = {impl.edgeDim, twoDim};
        HC_NC_CHECK(nc_def_var(impl.ncid,
                               (mesh.meshName + "_edge_nodes").c_str(),
                               NC_INT64, 2, dims, &edgeNodesVar),
                    impl.error, 56);
        HC_NC_CHECK(putVarText(edgeNodesVar, "cf_role",
                               "edge_node_connectivity"),
                    impl.error, 56);
        HC_NC_CHECK(putVarText(edgeNodesVar, "long_name",
                               "Maps each edge to its two nodes"),
                    impl.error, 56);
    }
    int edgeIdVar = -1;
    if (!mesh.edgeIds.empty())
    {
        HC_NC_CHECK(nc_def_var(impl.ncid,
                               (mesh.meshName + "_edge_id").c_str(),
                               NC_STRING, 1, &impl.edgeDim, &edgeIdVar),
                    impl.error, 56);
        HC_NC_CHECK(putVarText(edgeIdVar, "long_name", "Name of each edge"),
                    impl.error, 56);
    }

    // UGRID draws an edge straight between its nodes. The course of one that
    // bends is a CF geometry (CF 7.5): a container that names how many
    // vertices each line has and where they are.
    int lineCountVar = -1, lineVars[3] = {-1, -1, -1};
    if (curved)
    {
        const bool raised = !mesh.edgeLineZ.empty();
        int containerVar = -1;
        HC_NC_CHECK(nc_def_var(impl.ncid, lineName.c_str(), NC_INT, 0,
                               nullptr, &containerVar),
                    impl.error, 56);
        HC_NC_CHECK(putVarText(containerVar, "geometry_type", "line"),
                    impl.error, 56);
        HC_NC_CHECK(putVarText(containerVar, "node_count",
                               lineName + "_node_count"),
                    impl.error, 56);
        HC_NC_CHECK(putVarText(containerVar, "node_coordinates",
                               lineName + "_x " + lineName + "_y" +
                                   (raised ? " " + lineName + "_z" : "")),
                    impl.error, 56);
        HC_NC_CHECK(nc_def_var(impl.ncid, (lineName + "_node_count").c_str(),
                               NC_INT, 1, &impl.edgeDim, &lineCountVar),
                    impl.error, 56);
        HC_NC_CHECK(putVarText(lineCountVar, "long_name",
                               "Vertices of each edge's course"),
                    impl.error, 56);
        for (int axis = 0; axis < (raised ? 3 : 2); ++axis)
        {
            HC_NC_CHECK(nc_def_var(impl.ncid,
                                   (lineName + "_" + "xyz"[axis]).c_str(),
                                   NC_DOUBLE, 1, &lineDim, &lineVars[axis]),
                        impl.error, 56);
            HC_NC_CHECK(putVarText(lineVars[axis], "axis",
                                   std::string(1, "XYZ"[axis])),
                        impl.error, 56);
            HC_NC_CHECK(putVarText(lineVars[axis], "standard_name",
                                   axis == 0   ? "projection_x_coordinate"
                                   : axis == 1 ? "projection_y_coordinate"
                                               : "altitude"),
                        impl.error, 56);
            const std::string &units =
                axis < 2 ? impl.horizontalUnits : impl.verticalUnits;
            if (!units.empty())
                HC_NC_CHECK(putVarText(lineVars[axis], "units", units),
                            impl.error, 56);
        }
        if (raised)
            HC_NC_CHECK(putVarText(lineVars[2], "positive", "up"),
                        impl.error, 56);
    }

    // ── CF vertical coordinate ────────────────────────────────────────
    //
    // The topology stays two-dimensional, as UGRID intends; the water column
    // is a sigma coordinate over it. formula_terms is what makes the file
    // self-describing: it names the three variables an elevation is built
    // from, so a reader needs no agreement with this writer about names.
    int sigmaVar = -1, interfaceVar = -1, depthVar = -1;
    int layerDim = -1; // also the last dimension of the layered fields
    const std::string sigmaName = mesh.meshName + "_layer_sigma";

    if (impl.layered())
    {
        const size_t layers = impl.interfaceSigma.size() - 1;

        int interfaceDim = -1;
        HC_NC_CHECK(nc_def_dim(impl.ncid,
                               (mesh.meshName + "_nLayers").c_str(), layers,
                               &layerDim),
                    impl.error, 53);
        HC_NC_CHECK(nc_def_dim(impl.ncid,
                               (mesh.meshName + "_nInterfaces").c_str(),
                               layers + 1, &interfaceDim),
                    impl.error, 53);

        const std::string interfaceName = mesh.meshName + "_interface_sigma";
        const std::string depthName = mesh.meshName + "_depth";
        const std::string surfaceName = mesh.meshName + "_eta";

        HC_NC_CHECK(nc_def_var(impl.ncid, sigmaName.c_str(), NC_DOUBLE, 1,
                               &layerDim, &sigmaVar),
                    impl.error, 56);
        HC_NC_CHECK(nc_def_var(impl.ncid, interfaceName.c_str(), NC_DOUBLE, 1,
                               &interfaceDim, &interfaceVar),
                    impl.error, 56);
        HC_NC_CHECK(nc_def_var(impl.ncid, depthName.c_str(), NC_DOUBLE, 1,
                               &impl.faceDim, &depthVar),
                    impl.error, 56);

        const int surfaceDims[2] = {impl.timeDim, impl.faceDim};
        HC_NC_CHECK(nc_def_var(impl.ncid, surfaceName.c_str(), NC_DOUBLE, 2,
                               surfaceDims, &impl.surfaceVar),
                    impl.error, 56);

        // The interface elevations themselves, one level per snapshot that
        // carries the recorder's interface slice (write()). A reopened run
        // reads its vertical coordinate from this variable exactly as it
        // reads the CSV recorder's, so the sigma formula above is for CF
        // readers and this is for the SDK's own.
        {
            const std::string interfaceZName = mesh.meshName + "_interface_z";
            const int interfaceZDims[3] = {impl.timeDim, impl.faceDim,
                                           interfaceDim};
            HC_NC_CHECK(nc_def_var(impl.ncid, interfaceZName.c_str(), NC_DOUBLE,
                                   3, interfaceZDims, &impl.interfaceZVar),
                        impl.error, 56);
            const size_t chunks[3] = {
                1,
                static_cast<size_t>(
                    std::min<int64_t>(mesh.faceCount(), 4096)),
                layers + 1};
            HC_NC_CHECK(nc_def_var_chunking(impl.ncid, impl.interfaceZVar,
                                            NC_CHUNKED, chunks),
                        impl.error, 56);
            HC_NC_CHECK(nc_def_var_deflate(impl.ncid, impl.interfaceZVar,
                                           /*shuffle=*/1, /*deflate=*/1,
                                           kDeflateLevel),
                        impl.error, 56);
            HC_NC_CHECK(putVarText(impl.interfaceZVar, "long_name",
                                   "elevation of the layer interfaces, top "
                                   "first"),
                        impl.error, 56);
            HC_NC_CHECK(putVarText(impl.interfaceZVar, "standard_name",
                                   "altitude"),
                        impl.error, 56);
            HC_NC_CHECK(putVarText(impl.interfaceZVar, "positive", "up"),
                        impl.error, 56);
            HC_NC_CHECK(putVarText(impl.interfaceZVar, "units", "m"),
                        impl.error, 56);
            HC_NC_CHECK(putVarText(impl.interfaceZVar, "mesh", mesh.meshName),
                        impl.error, 56);
            HC_NC_CHECK(putVarText(impl.interfaceZVar, "location", "face"),
                        impl.error, 56);
        }

        HC_NC_CHECK(putVarText(sigmaVar, "standard_name",
                               "ocean_sigma_coordinate"),
                    impl.error, 56);
        HC_NC_CHECK(putVarText(sigmaVar, "formula_terms",
                               "sigma: " + sigmaName + " eta: " + surfaceName
                                   + " depth: " + depthName),
                    impl.error, 56);
        HC_NC_CHECK(putVarText(sigmaVar, "positive", "up"), impl.error, 56);
        // CF Table D.1: eta above and depth below the geoid give an altitude.
        HC_NC_CHECK(putVarText(sigmaVar, "computed_standard_name", "altitude"),
                    impl.error, 56);
        // No CF bounds: those are (layers, 2). The one-dimensional interfaces
        // are found by their values (readVerticalCoordinate()).
        HC_NC_CHECK(putVarText(interfaceVar, "long_name",
                               "sigma at layer interfaces"),
                    impl.error, 56);
        HC_NC_CHECK(putVarText(depthVar, "standard_name",
                               "sea_floor_depth_below_geoid"),
                    impl.error, 56);
        HC_NC_CHECK(putVarText(depthVar, "positive", "down"), impl.error, 56);
        HC_NC_CHECK(putVarText(depthVar, "units", "m"), impl.error, 56);
        HC_NC_CHECK(putVarText(impl.surfaceVar, "units", "m"), impl.error, 56);
        HC_NC_CHECK(putVarText(impl.surfaceVar, "standard_name",
                               "sea_surface_height_above_geoid"),
                    impl.error, 56);
        HC_NC_CHECK(putVarText(impl.surfaceVar, "positive", "up"), impl.error, 56);
        HC_NC_CHECK(putVarText(impl.surfaceVar, "mesh", mesh.meshName),
                    impl.error, 56);
        HC_NC_CHECK(putVarText(impl.surfaceVar, "location", "face"),
                    impl.error, 56);
    }

    // Time coordinate.
    HC_NC_CHECK(nc_def_var(impl.ncid, "time", NC_DOUBLE, 1, &impl.timeDim,
                           &impl.timeVar),
                impl.error, 57);
    HC_NC_CHECK(putVarText(impl.timeVar, "standard_name", "time"),
                impl.error, 57);
    // Modified Julian Days (cftimeaxis.h): CF admits no Julian-day epoch.
    HC_NC_CHECK(putVarText(impl.timeVar, "units",
                           std::string(CFTimeAxis::units)),
                impl.error, 57);
    HC_NC_CHECK(putVarText(impl.timeVar, "calendar",
                           std::string(CFTimeAxis::calendar)),
                impl.error, 57);

    // Registered fields.
    for (Impl::Field &field : impl.fields)
    {
        field.count = impl.locationCount(field.location);
        if (field.count <= 0)
        {
            impl.error = "field '" + field.itemId + "' registered on a " +
                         std::string(Impl::locationName(field.location)) +
                         " location, but the mesh has none";
            return 58;
        }
        if (field.layered && !impl.layered())
        {
            impl.error = "layered field '" + field.itemId +
                         "' needs a vertical coordinate: call "
                         "setVerticalCoordinate() before initialize()";
            return 58;
        }
        field.layers = field.layered
                           ? static_cast<int64_t>(impl.interfaceSigma.size()) - 1
                           : 1;
        const int dims[3] = {impl.timeDim, impl.locationDim(field.location),
                             layerDim};
        HC_NC_CHECK(nc_def_var(impl.ncid, field.itemId.c_str(), NC_DOUBLE,
                               field.layered ? 3 : 2, dims, &field.varId),
                    impl.error, 58);
        if (field.layered)
        {
            // One time level of up to 4096 faces, all their layers, per
            // chunk: a level is written whole, and a column read whole.
            const size_t chunks[3] = {
                1, static_cast<size_t>(std::min<int64_t>(field.count, 4096)),
                static_cast<size_t>(field.layers)};
            HC_NC_CHECK(nc_def_var_chunking(impl.ncid, field.varId,
                                            NC_CHUNKED, chunks),
                        impl.error, 58);
        }
        HC_NC_CHECK(nc_def_var_deflate(impl.ncid, field.varId, /*shuffle=*/1,
                                       /*deflate=*/1, kDeflateLevel),
                    impl.error, 58);
        HC_NC_CHECK(putVarText(field.varId, "mesh", mesh.meshName),
                    impl.error, 58);
        HC_NC_CHECK(putVarText(field.varId, "location",
                               Impl::locationName(field.location)),
                    impl.error, 58);
        if (curved && field.location == MeshLocation::Edge)
            HC_NC_CHECK(putVarText(field.varId, "geometry", lineName),
                        impl.error, 58);
        if (!field.units.empty())
            HC_NC_CHECK(putVarText(field.varId, "units", field.units),
                        impl.error, 58);
        if (!field.standardName.empty())
            HC_NC_CHECK(putVarText(field.varId, "standard_name",
                                   field.standardName),
                        impl.error, 58);
        if (!field.unitsMetadata.empty())
            HC_NC_CHECK(putVarText(field.varId, "units_metadata",
                                   field.unitsMetadata),
                        impl.error, 58);
        // The auxiliary coordinate that places the values in the column.
        if (field.layered)
            HC_NC_CHECK(putVarText(field.varId, "coordinates", sigmaName),
                        impl.error, 58);
    }

    HC_NC_CHECK(nc_enddef(impl.ncid), impl.error, 59);

    // Static payloads.
    HC_NC_CHECK(nc_put_var_double(impl.ncid, nodeXVar, mesh.nodeX.data()),
                impl.error, 59);
    HC_NC_CHECK(nc_put_var_double(impl.ncid, nodeYVar, mesh.nodeY.data()),
                impl.error, 59);
    if (nodeZVar >= 0)
        HC_NC_CHECK(nc_put_var_double(impl.ncid, nodeZVar, mesh.nodeZ.data()),
                    impl.error, 59);

    if (impl.layered())
    {
        // Layer centers are the midpoints of the interfaces, which is how
        // readVerticalCoordinate() rebuilds the interfaces from the centers
        // when a file holds only those.
        std::vector<double> centers;
        centers.reserve(impl.interfaceSigma.size() - 1);

        for (size_t layer = 0; layer + 1 < impl.interfaceSigma.size(); ++layer)
        {
            centers.push_back(0.5 * (impl.interfaceSigma[layer]
                                     + impl.interfaceSigma[layer + 1]));
        }

        HC_NC_CHECK(nc_put_var_double(impl.ncid, sigmaVar, centers.data()),
                    impl.error, 59);
        HC_NC_CHECK(nc_put_var_double(impl.ncid, interfaceVar,
                                      impl.interfaceSigma.data()),
                    impl.error, 59);
        HC_NC_CHECK(nc_put_var_double(impl.ncid, depthVar, impl.depth.data()),
                    impl.error, 59);

        // The surface is on the time axis. Whatever whole number of levels
        // was handed over is written: one for a steady mesh, several for a
        // run whose water surface moves — which is what makes sigma layers
        // real elevations at each step rather than only at the first.
        const size_t faces = static_cast<size_t>(mesh.faceCount());

        if (faces > 0 && !impl.surface.empty()
            && impl.surface.size() % faces == 0)
        {
            const size_t levels = impl.surface.size() / faces;
            const size_t start[2] = {0, 0};
            const size_t count[2] = {levels, faces};

            HC_NC_CHECK(nc_put_vara_double(impl.ncid, impl.surfaceVar, start, count,
                                           impl.surface.data()),
                        impl.error, 59);
        }
    }
    if (faceNodesVar >= 0)
    {
        const int64_t faces = mesh.faceCount();
        const int64_t width = mesh.maxNodesPerFace();
        std::vector<long long> padded(static_cast<size_t>(faces * width),
                                      kFillValue);
        for (int64_t f = 0; f < faces; ++f)
        {
            const int64_t begin = mesh.faceNodeOffsets[static_cast<size_t>(f)];
            const int64_t end = mesh.faceNodeOffsets[static_cast<size_t>(f) + 1];
            for (int64_t k = begin; k < end; ++k)
                padded[static_cast<size_t>(f * width + (k - begin))] =
                    mesh.faceNodes[static_cast<size_t>(k)];
        }
        HC_NC_CHECK(nc_put_var_longlong(impl.ncid, faceNodesVar,
                                        padded.data()),
                    impl.error, 59);
    }
    if (edgeNodesVar >= 0)
    {
        std::vector<long long> edges;
        edges.reserve(static_cast<size_t>(mesh.edgeCount()) * 2);
        for (const auto &edge : mesh.edgeNodes)
        {
            edges.push_back(edge[0]);
            edges.push_back(edge[1]);
        }
        HC_NC_CHECK(nc_put_var_longlong(impl.ncid, edgeNodesVar,
                                        edges.data()),
                    impl.error, 59);
    }
    if (edgeIdVar >= 0)
    {
        std::vector<const char *> names;
        names.reserve(mesh.edgeIds.size());
        for (const std::string &name : mesh.edgeIds)
            names.push_back(name.c_str());
        HC_NC_CHECK(nc_put_var_string(impl.ncid, edgeIdVar, names.data()),
                    impl.error, 59);
    }
    if (curved)
    {
        std::vector<long long> counts;
        counts.reserve(mesh.edgeNodes.size());
        for (size_t e = 0; e + 1 < mesh.edgeLineOffsets.size(); ++e)
            counts.push_back(mesh.edgeLineOffsets[e + 1] -
                             mesh.edgeLineOffsets[e]);
        HC_NC_CHECK(nc_put_var_longlong(impl.ncid, lineCountVar,
                                        counts.data()),
                    impl.error, 59);
        const std::vector<double> *const vertices[3] = {
            &mesh.edgeLineX, &mesh.edgeLineY, &mesh.edgeLineZ};
        for (int axis = 0; axis < 3; ++axis)
            if (lineVars[axis] >= 0)
                HC_NC_CHECK(nc_put_var_double(impl.ncid, lineVars[axis],
                                              vertices[axis]->data()),
                            impl.error, 59);
    }

    impl.error.clear();
    return 0;
}

// ── write ─────────────────────────────────────────────────────────────────

int NetCDFUGRIDWriter::write(const Snapshot &snapshot)
{
    const std::lock_guard<std::recursive_mutex> lock(ioLibraryMutex());
    Impl &impl = *m_impl;
    const size_t level = impl.timeLevels++;

    if (level == 0)
        impl.firstTime = snapshot.time();
    impl.lastTime = snapshot.time();

    {
        const size_t start[1] = {level};
        const size_t count[1] = {1};
        const double time    = CFTimeAxis::fromJulianDay(snapshot.time());
        HC_NC_CHECK(nc_put_vara_double(impl.ncid, impl.timeVar, start, count,
                                       &time),
                    impl.error, 60);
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
            impl.error = "snapshot at t=" + std::to_string(snapshot.time()) +
                         " is missing registered field '" + field.itemId + "'";
            return 61;
        }
        const int64_t values = field.count * field.layers;
        if (slice->elementCount() != values)
        {
            impl.error = "field '" + field.itemId + "' has " +
                         std::to_string(slice->elementCount()) +
                         " elements; the mesh " +
                         Impl::locationName(field.location) + " count is " +
                         std::to_string(field.count) +
                         (field.layered ? " times " +
                                              std::to_string(field.layers) +
                                              " layers"
                                        : std::string());
            return 62;
        }

        impl.staging.resize(static_cast<size_t>(values));
        for (int64_t i = 0; i < values; ++i)
        {
            if (!valueAsDouble(*slice, i, impl.staging[static_cast<size_t>(i)]))
            {
                impl.error = "field '" + field.itemId +
                             "' has an unsupported DataKind";
                return 63;
            }
        }

        // A layered slice is face-major with the layer fastest, the order
        // of the (time, face, layer) variable.
        const size_t start[3] = {level, 0, 0};
        const size_t count[3] = {1, static_cast<size_t>(field.count),
                                 static_cast<size_t>(field.layers)};
        HC_NC_CHECK(nc_put_vara_double(impl.ncid, field.varId, start, count,
                                       impl.staging.data()),
                    impl.error, 64);
    }

    // The recorder's interface slice, when the snapshot carries one
    // (Snapshot::captureGeometry()): every layer interface's elevation in
    // every column at this level. It is written whole as MESH_interface_z,
    // which a reopened run reads as its vertical coordinate, and its top
    // interface as this level of MESH_eta, which a CF reader rebuilds
    // elevations from. So a run whose water surface moves is recorded as it
    // moves, and setVerticalCoordinate() needs no surface beyond the start.
    if (impl.interfaceZVar >= 0)
    {
        const FieldSlice *slice = nullptr;
        for (const FieldSlice &candidate : snapshot.fields())
        {
            if (isVerticalFieldId(candidate.itemId) &&
                (impl.verticalItemId.empty() ||
                 candidate.itemId == impl.verticalItemId))
            {
                slice = &candidate;
                break;
            }
        }

        if (slice)
        {
            const int64_t faces = impl.mesh.faceCount();
            const int64_t interfaces =
                static_cast<int64_t>(impl.interfaceSigma.size());

            if (slice->shape.size() != 2 || slice->shape[0] != faces ||
                slice->shape[1] != interfaces)
            {
                impl.error = "interface slice '" + slice->itemId + "' has " +
                             std::to_string(slice->elementCount()) +
                             " elements; the mesh has " +
                             std::to_string(faces) +
                             " faces and the vertical coordinate " +
                             std::to_string(interfaces) + " interfaces";
                return 66;
            }

            const int64_t values = faces * interfaces;
            impl.staging.resize(static_cast<size_t>(values));
            for (int64_t i = 0; i < values; ++i)
            {
                if (!valueAsDouble(*slice, i,
                                   impl.staging[static_cast<size_t>(i)]))
                {
                    impl.error = "interface slice '" + slice->itemId +
                                 "' has an unsupported DataKind";
                    return 63;
                }
            }

            const size_t start[3] = {level, 0, 0};
            const size_t count[3] = {1, static_cast<size_t>(faces),
                                     static_cast<size_t>(interfaces)};
            HC_NC_CHECK(nc_put_vara_double(impl.ncid, impl.interfaceZVar,
                                           start, count, impl.staging.data()),
                        impl.error, 64);

            // Column-major in the slice, top interface first: the surface
            // of face f is element f * interfaces.
            std::vector<double> eta(static_cast<size_t>(faces));
            for (int64_t f = 0; f < faces; ++f)
                eta[static_cast<size_t>(f)] =
                    impl.staging[static_cast<size_t>(f * interfaces)];
            HC_NC_CHECK(nc_put_vara_double(impl.ncid, impl.surfaceVar, start,
                                           count, eta.data()),
                        impl.error, 64);

            impl.verticalItemId = slice->itemId;
        }
    }
    return 0;
}

// ── finalize ──────────────────────────────────────────────────────────────

int NetCDFUGRIDWriter::finalize()
{
    const std::lock_guard<std::recursive_mutex> lock(ioLibraryMutex());
    Impl &impl = *m_impl;
    if (!impl.open)
        return 0;
    impl.open = false;

    // EXPERIMENT (remove if it proves inert): nc_close already writes
    // buffered data and releases resources by contract, so this should be
    // redundant. It is here only to rule out an incomplete flush as the
    // cause of the macOS nc_open failures in one CI run, alongside the
    // probe in tests/hydrocouplesdk/test_netcdf.cpp. Deliberately not
    // fatal: nc_sync is invalid in define mode, and a diagnostic aid must
    // not become a new failure path.
    (void)nc_sync(impl.ncid);

    HC_NC_CHECK(nc_close(impl.ncid), impl.error, 65);
    impl.ncid = -1;
    return 0;
}

std::vector<ResultEntry> NetCDFUGRIDWriter::catalog() const
{
    std::vector<ResultEntry> entries;
    entries.reserve(m_impl->fields.size());

    for (const Impl::Field &field : m_impl->fields)
    {
        ResultEntry entry;
        entry.itemId      = field.itemId;
        entry.componentId = m_impl->componentId;
        entry.artifact    = utf8Of(m_impl->path.filename());
        entry.format      = "netcdf_ugrid";
        entry.variable    = field.itemId;
        entry.kind        = DataKind::Float64;
        entry.shape       = {static_cast<int64_t>(m_impl->timeLevels),
                             field.count};
        entry.dimensions  = {"time", meshLocationName(field.location)};
        if (field.layered)
        {
            entry.shape.push_back(field.layers);
            // Logical names, like every catalog's: the file's own
            // dimension is MESH_nLayers.
            entry.dimensions.push_back("layer");
        }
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

    // The interface elevations, under the recorder's reserved id, so that
    // RunRecorder::finishToFile() folds them into the layered items exactly
    // as it folds the CSV recorder's slice.
    if (!m_impl->verticalItemId.empty())
    {
        ResultEntry entry;
        entry.itemId      = m_impl->verticalItemId;
        entry.artifact    = utf8Of(m_impl->path.filename());
        entry.format      = "netcdf_ugrid";
        entry.variable    = m_impl->mesh.meshName + "_interface_z";
        entry.kind        = DataKind::Float64;
        entry.shape       = {static_cast<int64_t>(m_impl->timeLevels),
                             m_impl->mesh.faceCount(),
                             static_cast<int64_t>(m_impl->interfaceSigma.size())};
        entry.dimensions  = {"time", meshLocationName(MeshLocation::Face),
                             "interface"};
        entry.units       = "m";
        entry.description = "elevation of the layer interfaces, top first";
        entry.mesh        = m_impl->mesh.meshName;
        entry.location    = MeshLocation::Face;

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
