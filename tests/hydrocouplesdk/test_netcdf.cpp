// SPDX-License-Identifier: MIT
// Copyright (c) 2014-2026 Caleb Buahin
//
// Tests for NetCDFUGRIDWriter: CF/UGRID structure, unlimited time appends,
// fill-value-padded connectivity, and error paths — verified by reopening
// the file with the NetCDF C API.

#include <gtest/gtest.h>

#include "hydrocouplesdk/io/netcdfugridwriter.h"
#include "hydrocouplesdk/io/iothread.h"
#include "hydrocouplesdk/io/resultreader.h"
#include "hydrocouplesdk/io/ugridreader.h"

#include <netcdf.h>

// Only to print HDF5's error stack when a NetCDF-4 file fails to open; the
// tests themselves never touch the HDF5 API. The test target links HDF5
// under the same condition.
#ifdef HYDROCOUPLESDK_HAVE_HDF5
#include <hdf5.h>
#endif

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>

using namespace HydroCouple;
using namespace HydroCouple::SDK::IO;

#ifndef TEST_ARTIFACTS_DIR
#define TEST_ARTIFACTS_DIR "."
#endif

namespace {

/*!
 * \brief Where a test writes \p name, under a path only that test uses.
 *
 * Namespaced by the running case, because ctest registers every gtest case
 * as a test of its own and `-jN` runs them as concurrent processes over this
 * one directory. Several cases here ask for the same file name and each
 * writes it before reading it back, so in parallel they truncated and
 * removed each other's files mid-read — which is why the parallel failing
 * set moved from run to run and the suite could only be judged at `-j 1`.
 *
 * Still a real path under tests/artifacts, so what a test checked can be
 * opened afterwards, and now it also says which case produced it.
 */
std::filesystem::path artifactPath(const std::string &name)
{
    const std::filesystem::path dir{TEST_ARTIFACTS_DIR};
    std::filesystem::create_directories(dir);

    // Null outside a running test (a suite-wide fixture, say); the shared
    // name is then the best available and no worse than before.
    if (const auto *info =
            ::testing::UnitTest::GetInstance()->current_test_info())
    {
        return dir / (std::string(info->test_suite_name()) + "." + info->name()
                      + "." + name);
    }

    return dir / name;
}

MeshDefinition twoTriangleMesh()
{
    MeshDefinition mesh;
    mesh.meshName        = "mesh2d";
    mesh.nodeX           = {0.0, 1.0, 1.0, 0.0};
    mesh.nodeY           = {0.0, 0.0, 1.0, 1.0};
    mesh.faceNodeOffsets = {0, 3, 6};
    mesh.faceNodes       = {0, 1, 3, 1, 2, 3};
    mesh.edgeNodes       = {{0, 1}, {1, 2}, {2, 3}, {3, 0}, {1, 3}};
    return mesh;
}

FieldSlice doubleField(const std::string &id, std::vector<double> values)
{
    FieldSlice field;
    field.itemId = id;
    field.kind   = DataKind::Float64;
    field.shape  = {static_cast<int64_t>(values.size())};
    field.data.resize(values.size() * sizeof(double));
    std::memcpy(field.data.data(), values.data(), field.data.size());
    return field;
}

/*!
 * \brief Opens a file this suite just wrote, reporting *why* on failure.
 *
 * A bare ASSERT_EQ on nc_open prints only the numeric code, which for a
 * NetCDF-4 file is usually NC_EHDFERR (-101) -- "error at HDF5 layer" and
 * nothing more. The file exists and the writer reported success, so the
 * interesting question is what the netCDF and HDF5 layers have to say. This
 * prints nc_strerror plus the HDF5 error stack that netCDF suppresses by
 * default, so a CI log is enough to diagnose the failure.
 */
int openForRead(const std::filesystem::path &path, int &ncid)
{
    const int status = nc_open(path.string().c_str(), NC_NOWRITE, &ncid);
    if (status != NC_NOERR)
    {
        std::error_code ec;
        const auto size = std::filesystem::file_size(path, ec);
        ADD_FAILURE() << "nc_open(" << path.string() << ") -> " << status
                      << " (" << nc_strerror(status) << ")\n"
                      << "  file " << (ec ? "size unavailable"
                                          : "exists, " + std::to_string(size)
                                                + " bytes")
                      << "\n  netcdf " << nc_inq_libvers();
#ifdef HYDROCOUPLESDK_HAVE_HDF5
        std::fprintf(stderr, "  HDF5 error stack (if any):\n");
        H5Eprint2(H5E_DEFAULT, stderr);
#endif

        // The same file read from inside libHydroCoupleSDK rather than from
        // here. This suite once failed exactly that way round -- nc_open
        // returning NC_EHDFERR on a file the SDK's reader opened happily --
        // because the executable linked its own copy of the static netcdf
        // and hdf5 archives beside the copies already in the shared library,
        // and two copies of HDF5 do not share its globals. The test target
        // now takes those headers without their libraries, so there is one
        // instance and it is the one that wrote the file.
        //
        // The comparison stays because it is what told us that, and it is
        // the same question any future failure here raises:
        //
        //   SDK read OK  -> the file is fine and the bytes are on disk;
        //                   the failure belongs to *this* executable's
        //                   library instance, not to the writer. Check
        //                   whether a second netcdf/hdf5 has crept back
        //                   into the link ("ignoring duplicate libraries").
        //   SDK read bad -> the writer really did produce something
        //                   unreadable, and the flush/close path is the
        //                   place to look.
        std::string readerMessage;
        auto reader = HydroCouple::SDK::IO::createResultReader("netcdf_ugrid",
                                                               readerMessage);
        if (!reader)
        {
            std::fprintf(stderr, "  SDK reader unavailable: %s\n",
                         readerMessage.c_str());
        }
        else if (reader->open(path, readerMessage))
        {
            std::fprintf(stderr,
                         "  SDK reader opened the SAME file successfully.\n"
                         "  => the file is valid; a second netcdf/hdf5\n"
                         "     instance in this executable is the problem.\n"
                         "     Check the test target's link for a duplicate\n"
                         "     static netcdf/hdf5.\n");
        }
        else
        {
            std::fprintf(stderr,
                         "  SDK reader ALSO failed: %s\n"
                         "  => the written file is genuinely unreadable.\n",
                         readerMessage.c_str());
        }
    }
    return status;
}

std::string readTextAttribute(int ncid, int varid, const char *attribute)
{
    size_t length = 0;
    if (nc_inq_attlen(ncid, varid, attribute, &length) != NC_NOERR)
        return {};
    std::string value(length, '\0');
    nc_get_att_text(ncid, varid, attribute, value.data());
    return value;
}

std::filesystem::path writeThreeLevels(const std::string &fileName)
{
    const auto path = artifactPath(fileName);
    std::filesystem::remove(path);

    NetCDFUGRIDWriter writer(path, twoTriangleMesh());
    writer.addField("depth", MeshLocation::Node, "m", "sea_floor_depth");
    writer.addField("flow", MeshLocation::Face, "m3 s-1");
    EXPECT_EQ(writer.initialize(), 0) << writer.errorMessage();

    for (int step = 0; step < 3; ++step)
    {
        Snapshot snapshot(2451545.0 + step);
        snapshot.addField(doubleField(
            "depth", {step + 0.1, step + 0.2, step + 0.3, step + 0.4}));
        snapshot.addField(doubleField("flow", {step * 10.0, step * 20.0}));
        EXPECT_EQ(writer.write(snapshot), 0) << writer.errorMessage();
    }
    EXPECT_EQ(writer.finalize(), 0) << writer.errorMessage();
    return path;
}

} // namespace

TEST(NetCDFUGRIDWriterTest, WritesConventionsAndTopology)
{
    const auto path = writeThreeLevels("io_ugrid.nc");

    int ncid = -1;
    ASSERT_EQ(openForRead(path, ncid), NC_NOERR)
        << "nc_open failed on a file this suite just wrote";

    EXPECT_EQ(readTextAttribute(ncid, NC_GLOBAL, "Conventions"),
              "CF-1.11 UGRID-1.0");

    int topologyVar = -1;
    ASSERT_EQ(nc_inq_varid(ncid, "mesh2d", &topologyVar), NC_NOERR);
    EXPECT_EQ(readTextAttribute(ncid, topologyVar, "cf_role"),
              "mesh_topology");
    EXPECT_EQ(readTextAttribute(ncid, topologyVar, "face_node_connectivity"),
              "mesh2d_face_nodes");
    nc_close(ncid);
}

TEST(NetCDFUGRIDWriterTest, AppendsUnlimitedTimeAndFieldValues)
{
    const auto path = writeThreeLevels("io_ugrid.nc");

    int ncid = -1;
    ASSERT_EQ(openForRead(path, ncid), NC_NOERR)
        << "nc_open failed on a file this suite just wrote";

    int timeDim = -1;
    size_t timeLength = 0;
    ASSERT_EQ(nc_inq_dimid(ncid, "time", &timeDim), NC_NOERR);
    ASSERT_EQ(nc_inq_dimlen(ncid, timeDim, &timeLength), NC_NOERR);
    EXPECT_EQ(timeLength, 3u);

    int depthVar = -1;
    ASSERT_EQ(nc_inq_varid(ncid, "depth", &depthVar), NC_NOERR);
    EXPECT_EQ(readTextAttribute(ncid, depthVar, "mesh"), "mesh2d");
    EXPECT_EQ(readTextAttribute(ncid, depthVar, "location"), "node");
    double depth[12] = {};
    ASSERT_EQ(nc_get_var_double(ncid, depthVar, depth), NC_NOERR);
    EXPECT_DOUBLE_EQ(depth[8], 2.1);  // t=2, node 0
    EXPECT_DOUBLE_EQ(depth[11], 2.4); // t=2, node 3

    int timeVar = -1;
    ASSERT_EQ(nc_inq_varid(ncid, "time", &timeVar), NC_NOERR);
    double times[3] = {};
    ASSERT_EQ(nc_get_var_double(ncid, timeVar, times), NC_NOERR);
    // Julian day 2451547.0 is stored as the modified Julian day.
    EXPECT_EQ(times[2], 2451547.0 - 2400000.5);
    nc_close(ncid);
}

// CF-1.11 forbids a negative reference year in the standard calendar, so the
// axis holds modified Julian days; the reader hands back the Julian days the
// snapshots carried, bit for bit.
TEST(NetCDFUGRIDWriterTest, TimeAxisIsModifiedJulianDaysAndReadsBackAsJulianDays)
{
    const auto path = writeThreeLevels("io_ugrid.nc");

    int ncid = -1;
    ASSERT_EQ(openForRead(path, ncid), NC_NOERR);
    int timeVar = -1;
    ASSERT_EQ(nc_inq_varid(ncid, "time", &timeVar), NC_NOERR);
    EXPECT_EQ(readTextAttribute(ncid, timeVar, "units"),
              "days since 1858-11-17 00:00:00");
    EXPECT_EQ(readTextAttribute(ncid, timeVar, "calendar"), "standard");
    EXPECT_EQ(readTextAttribute(ncid, timeVar, "standard_name"), "time");
    nc_close(ncid);

    std::string message;
    auto reader = createResultReader("netcdf_ugrid", message);
    ASSERT_TRUE(reader) << message;
    ASSERT_TRUE(reader->open(path, message)) << message;
    ResultEntry entry;
    entry.itemId = "depth";
    std::vector<double> times;
    ASSERT_TRUE(reader->readTimes(entry, times, message)) << message;
    ASSERT_EQ(times.size(), 3u);
    for (int step = 0; step < 3; ++step)
        EXPECT_EQ(times[static_cast<size_t>(step)], 2451545.0 + step);
}

// A file written before the modified-Julian-day axis carries Julian days
// under "days since -4713-01-01"; the reader returns them as stored.
TEST(NetCDFUGRIDWriterTest, ReaderKeepsJulianDaysOfTheEarlierTimeAxis)
{
    const auto path = writeThreeLevels("io_ugrid.nc");

    int ncid = -1;
    ASSERT_EQ(nc_open(path.string().c_str(), NC_WRITE, &ncid), NC_NOERR);
    int timeVar = -1;
    ASSERT_EQ(nc_inq_varid(ncid, "time", &timeVar), NC_NOERR);
    ASSERT_EQ(nc_redef(ncid), NC_NOERR);
    const std::string oldUnits = "days since -4713-01-01";
    ASSERT_EQ(nc_put_att_text(ncid, timeVar, "units", oldUnits.size(),
                              oldUnits.c_str()),
              NC_NOERR);
    ASSERT_EQ(nc_put_att_text(ncid, timeVar, "calendar", 6, "julian"),
              NC_NOERR);
    ASSERT_EQ(nc_enddef(ncid), NC_NOERR);
    const double julianDays[3] = {2451545.0, 2451546.0, 2451547.0};
    ASSERT_EQ(nc_put_var_double(ncid, timeVar, julianDays), NC_NOERR);
    ASSERT_EQ(nc_close(ncid), NC_NOERR);

    std::string message;
    auto reader = createResultReader("netcdf_ugrid", message);
    ASSERT_TRUE(reader) << message;
    ASSERT_TRUE(reader->open(path, message)) << message;
    ResultEntry entry;
    entry.itemId = "depth";
    std::vector<double> times;
    ASSERT_TRUE(reader->readTimes(entry, times, message)) << message;
    ASSERT_EQ(times.size(), 3u);
    EXPECT_EQ(times[2], 2451547.0);
}

// Node coordinates carry the units given to setCoordinateUnits() (CF
// auxiliary coordinates; UGRID advisory A204), and none otherwise.
TEST(NetCDFUGRIDWriterTest, NodeCoordinatesCarryTheGivenUnits)
{
    MeshDefinition mesh = twoTriangleMesh();
    mesh.nodeZ = {1.0, 2.0, 3.0, 4.0};

    const auto withUnits = artifactPath("with_units.nc");
    {
        NetCDFUGRIDWriter writer(withUnits, mesh);
        writer.setCoordinateUnits("m", "m");
        ASSERT_EQ(writer.initialize(), 0) << writer.errorMessage();
        ASSERT_EQ(writer.finalize(), 0) << writer.errorMessage();
    }
    const auto without = artifactPath("without_units.nc");
    {
        NetCDFUGRIDWriter writer(without, mesh);
        ASSERT_EQ(writer.initialize(), 0) << writer.errorMessage();
        ASSERT_EQ(writer.finalize(), 0) << writer.errorMessage();
    }

    int ncid = -1;
    ASSERT_EQ(openForRead(withUnits, ncid), NC_NOERR);
    for (const char *name : {"mesh2d_node_x", "mesh2d_node_y", "mesh2d_node_z"})
    {
        int var = -1;
        ASSERT_EQ(nc_inq_varid(ncid, name, &var), NC_NOERR) << name;
        EXPECT_EQ(readTextAttribute(ncid, var, "units"), "m") << name;
    }
    int topologyVar = -1;
    ASSERT_EQ(nc_inq_varid(ncid, "mesh2d", &topologyVar), NC_NOERR);
    EXPECT_FALSE(readTextAttribute(ncid, topologyVar, "long_name").empty());
    nc_close(ncid);

    ASSERT_EQ(openForRead(without, ncid), NC_NOERR);
    int xVar = -1;
    ASSERT_EQ(nc_inq_varid(ncid, "mesh2d_node_x", &xVar), NC_NOERR);
    EXPECT_NE(nc_inq_att(ncid, xVar, "units", nullptr, nullptr), NC_NOERR);
    nc_close(ncid);
}

// CF-1.11 units_metadata says whether a temperature is a value on the scale
// or a difference; the writer cannot tell from the units, so the host passes
// it, and a field registered without one carries none.
TEST(NetCDFUGRIDWriterTest, UnitsMetadataIsWrittenWhenGiven)
{
    const auto path = artifactPath("io_ugrid_units_metadata.nc");
    std::filesystem::remove(path);

    NetCDFUGRIDWriter writer(path, twoTriangleMesh());
    writer.addField("temperature", MeshLocation::Face, "degC", "sea_water_temperature",
                    "temperature: on_scale");
    writer.addField("flow", MeshLocation::Face, "m3 s-1");
    ASSERT_EQ(writer.initialize(), 0) << writer.errorMessage();
    Snapshot snapshot(2451545.0);
    snapshot.addField(doubleField("temperature", {12.0, 14.0}));
    snapshot.addField(doubleField("flow", {1.0, 2.0}));
    ASSERT_EQ(writer.write(snapshot), 0) << writer.errorMessage();
    ASSERT_EQ(writer.finalize(), 0) << writer.errorMessage();

    int ncid = -1;
    ASSERT_EQ(openForRead(path, ncid), NC_NOERR);
    int temperature = -1, flow = -1;
    ASSERT_EQ(nc_inq_varid(ncid, "temperature", &temperature), NC_NOERR);
    ASSERT_EQ(nc_inq_varid(ncid, "flow", &flow), NC_NOERR);
    EXPECT_EQ(readTextAttribute(ncid, temperature, "units_metadata"), "temperature: on_scale");
    size_t length = 0;
    EXPECT_NE(nc_inq_attlen(ncid, flow, "units_metadata", &length), NC_NOERR);
    nc_close(ncid);
}

TEST(NetCDFUGRIDWriterTest, ConnectivityIsPackedWithStartIndexZero)
{
    const auto path = writeThreeLevels("io_ugrid.nc");

    int ncid = -1;
    ASSERT_EQ(openForRead(path, ncid), NC_NOERR)
        << "nc_open failed on a file this suite just wrote";
    int faceNodesVar = -1;
    ASSERT_EQ(nc_inq_varid(ncid, "mesh2d_face_nodes", &faceNodesVar),
              NC_NOERR);
    long long connectivity[6] = {};
    ASSERT_EQ(nc_get_var_longlong(ncid, faceNodesVar, connectivity),
              NC_NOERR);
    EXPECT_EQ(connectivity[0], 0);
    EXPECT_EQ(connectivity[5], 3);
    EXPECT_EQ(readTextAttribute(ncid, faceNodesVar, "cf_role"),
              "face_node_connectivity");
    // UGRID: start_index has the connectivity variable's type (advisory A303).
    nc_type startType = NC_NAT;
    ASSERT_EQ(nc_inq_atttype(ncid, faceNodesVar, "start_index", &startType),
              NC_NOERR);
    EXPECT_EQ(startType, NC_INT64);
    nc_close(ncid);
}

TEST(NetCDFUGRIDWriterTest, MissingRegisteredFieldFailsWithMessage)
{
    NetCDFUGRIDWriter writer(artifactPath("io_ugrid_missing.nc"),
                             twoTriangleMesh());
    writer.addField("depth", MeshLocation::Node);
    ASSERT_EQ(writer.initialize(), 0) << writer.errorMessage();
    Snapshot snapshot(0.0);
    EXPECT_NE(writer.write(snapshot), 0);
    EXPECT_NE(writer.errorMessage().find("depth"), std::string::npos);
    (void)writer.finalize();
}

TEST(NetCDFUGRIDWriterTest, InvalidMeshFailsInitialize)
{
    MeshDefinition mesh = twoTriangleMesh();
    mesh.faceNodes[0] = -3;
    NetCDFUGRIDWriter writer(artifactPath("io_ugrid_bad.nc"), mesh);
    EXPECT_NE(writer.initialize(), 0);
    EXPECT_FALSE(writer.errorMessage().empty());
}

TEST(NetCDFUGRIDWriterTest, RunsBehindIOThread)
{
    const auto path = artifactPath("io_ugrid_threaded.nc");
    std::filesystem::remove(path);
    auto writer =
        std::make_shared<NetCDFUGRIDWriter>(path, twoTriangleMesh());
    writer->addField("depth", MeshLocation::Node);

    IOThread io(4);
    io.addWriter(writer);
    ASSERT_TRUE(io.start());
    for (int step = 0; step < 5; ++step)
    {
        Snapshot snapshot(300.0 + step);
        snapshot.addField(doubleField("depth", {1.0, 2.0, 3.0, 4.0}));
        ASSERT_TRUE(io.enqueue(std::move(snapshot)));
    }
    io.finish();
    ASSERT_EQ(io.errorCode(), 0) << io.errorMessage();

    int ncid = -1;
    ASSERT_EQ(openForRead(path, ncid), NC_NOERR)
        << "nc_open failed on a file this suite just wrote";
    int timeDim = -1;
    size_t timeLength = 0;
    nc_inq_dimid(ncid, "time", &timeDim);
    nc_inq_dimlen(ncid, timeDim, &timeLength);
    EXPECT_EQ(timeLength, 5u);
    nc_close(ncid);
}

// ── Layered fields ────────────────────────────────────────────────────────

namespace {

/*!
 * \brief Values of the layered test field: 100 per level, 10 per face and
 *        1 per layer, so every value says where it belongs.
 */
double layeredValue(int level, int face, int layer)
{
    return 100.0 * level + 10.0 * face + layer;
}

/*!
 * \brief Writes three levels of a two-layer face field ("temperature") and
 *        a 2-D face field ("flow") over the two-triangle mesh.
 */
std::filesystem::path writeLayeredLevels(const std::string &fileName,
                                         std::vector<ResultEntry> &catalog)
{
    const auto path = artifactPath(fileName);
    std::filesystem::remove(path);

    NetCDFUGRIDWriter writer(path, twoTriangleMesh());
    writer.setCoordinateUnits("m", "m");
    writer.setComponentId("reservoir");
    writer.setVerticalCoordinate({0.0, -0.25, -1.0}, {10.0, 12.0}, {0.5, 0.25});
    writer.addLayeredField("temperature", "degC", "sea_water_temperature");
    writer.addField("flow", MeshLocation::Face, "m3 s-1");
    EXPECT_EQ(writer.initialize(), 0) << writer.errorMessage();

    for (int level = 0; level < 3; ++level)
    {
        Snapshot snapshot(2451545.0 + level);
        std::vector<double> values;
        for (int face = 0; face < 2; ++face)
            for (int layer = 0; layer < 2; ++layer)
                values.push_back(layeredValue(level, face, layer));
        FieldSlice layered = doubleField("temperature", values);
        layered.shape = {2, 2}; // { face, layer }
        snapshot.addField(std::move(layered));
        snapshot.addField(doubleField("flow", {level * 1.0, level * 2.0}));
        EXPECT_EQ(writer.write(snapshot), 0) << writer.errorMessage();
    }
    EXPECT_EQ(writer.finalize(), 0) << writer.errorMessage();
    catalog = writer.catalog();
    return path;
}

} // namespace

// A layered field is (time, face, layer) over the sigma coordinate, and the
// result reader serves it back value for value, by any hyperslab.
TEST(NetCDFUGRIDWriterTest, LayeredFieldRoundTripsThroughTheResultReader)
{
    std::vector<ResultEntry> catalog;
    const auto path = writeLayeredLevels("io_ugrid_layered.nc", catalog);

    ASSERT_EQ(catalog.size(), 2u);
    const ResultEntry &entry = catalog[0];
    EXPECT_EQ(entry.itemId, "temperature");
    EXPECT_EQ(entry.componentId, "reservoir");
    EXPECT_EQ(catalog[1].componentId, "reservoir");
    EXPECT_EQ(entry.shape, (std::vector<int64_t>{3, 2, 2}));
    EXPECT_EQ(entry.dimensions,
              (std::vector<std::string>{"time", "face", "mesh2d_nLayers"}));
    EXPECT_EQ(entry.location, MeshLocation::Face);
    EXPECT_EQ(entry.mesh, "mesh2d");
    EXPECT_EQ(entry.units, "degC");
    EXPECT_EQ(catalog[1].shape, (std::vector<int64_t>{3, 2}));

    int ncid = -1;
    ASSERT_EQ(openForRead(path, ncid), NC_NOERR);
    int variable = -1;
    ASSERT_EQ(nc_inq_varid(ncid, "temperature", &variable), NC_NOERR);
    int rank = 0;
    int dims[NC_MAX_VAR_DIMS] = {};
    ASSERT_EQ(nc_inq_var(ncid, variable, nullptr, nullptr, &rank, dims,
                         nullptr),
              NC_NOERR);
    ASSERT_EQ(rank, 3);
    const char *names[3] = {"time", "mesh2d_nFaces", "mesh2d_nLayers"};
    for (int d = 0; d < 3; ++d)
    {
        char name[NC_MAX_NAME + 1] = {};
        EXPECT_EQ(nc_inq_dimname(ncid, dims[d], name), NC_NOERR);
        EXPECT_STREQ(name, names[d]);
    }
    EXPECT_EQ(readTextAttribute(ncid, variable, "coordinates"),
              "mesh2d_layer_sigma");
    EXPECT_EQ(readTextAttribute(ncid, variable, "mesh"), "mesh2d");
    EXPECT_EQ(readTextAttribute(ncid, variable, "location"), "face");
    nc_close(ncid);

    std::string message;
    auto reader = createResultReader("netcdf_ugrid", message);
    ASSERT_TRUE(reader) << message;
    ASSERT_TRUE(reader->open(path, message)) << message;

    // Every value.
    std::vector<double> all(12, -1.0);
    const int64_t allShape[3] = {3, 2, 2};
    BufferDescriptor into;
    into.data  = all.data();
    into.kind  = DataKind::Float64;
    into.rank  = 3;
    into.shape = allShape;
    const int64_t start[3] = {0, 0, 0};
    ASSERT_TRUE(reader->read(entry, start, allShape, into, message)) << message;
    for (int level = 0; level < 3; ++level)
        for (int face = 0; face < 2; ++face)
            for (int layer = 0; layer < 2; ++layer)
                EXPECT_EQ(all[static_cast<size_t>((level * 2 + face) * 2 + layer)],
                          layeredValue(level, face, layer))
                    << "level " << level << " face " << face << " layer "
                    << layer;

    // Face 1's column at the last two levels.
    std::vector<double> column(4, -1.0);
    const int64_t columnStart[3] = {1, 1, 0};
    const int64_t columnCount[3] = {2, 1, 2};
    into.data  = column.data();
    into.shape = columnCount;
    ASSERT_TRUE(reader->read(entry, columnStart, columnCount, into, message))
        << message;
    EXPECT_EQ(column, (std::vector<double>{layeredValue(1, 1, 0),
                                           layeredValue(1, 1, 1),
                                           layeredValue(2, 1, 0),
                                           layeredValue(2, 1, 1)}));

    std::vector<double> times;
    ASSERT_TRUE(reader->readTimes(entry, times, message)) << message;
    EXPECT_EQ(times, (std::vector<double>{2451545.0, 2451546.0, 2451547.0}));
}

TEST(NetCDFUGRIDWriterTest, LayeredFieldNeedsAVerticalCoordinate)
{
    NetCDFUGRIDWriter writer(artifactPath("io_ugrid_layered_flat.nc"),
                             twoTriangleMesh());
    writer.addLayeredField("temperature");
    EXPECT_EQ(writer.initialize(), 58);
    EXPECT_NE(writer.errorMessage().find("setVerticalCoordinate"),
              std::string::npos)
        << writer.errorMessage();
    (void)writer.finalize();
}

TEST(NetCDFUGRIDWriterTest, LayeredFieldNeedsFacesTimesLayersValues)
{
    NetCDFUGRIDWriter writer(artifactPath("io_ugrid_layered_short.nc"),
                             twoTriangleMesh());
    writer.setVerticalCoordinate({0.0, -0.25, -1.0}, {10.0, 12.0}, {0.5, 0.25});
    writer.addLayeredField("temperature");
    ASSERT_EQ(writer.initialize(), 0) << writer.errorMessage();

    Snapshot snapshot(2451545.0);
    snapshot.addField(doubleField("temperature", {1.0, 2.0})); // one per face
    EXPECT_EQ(writer.write(snapshot), 62);
    EXPECT_NE(writer.errorMessage().find("times 2 layers"), std::string::npos)
        << writer.errorMessage();
    (void)writer.finalize();
}

// ── The moving surface ────────────────────────────────────────────────────

// A run whose water surface moves carries the recorder's interface slice in
// every snapshot. The writer records each level's slice as MESH_interface_z
// and its top interface as MESH_eta, so a CF reader finds the surface where
// the run put it at that step, and a reopened run reads the interfaces back
// under the slice's reserved id — with no surface given up front.
TEST(NetCDFUGRIDWriterTest, TheInterfaceSliceRecordsTheMovingSurface)
{
    const auto path = artifactPath("io_ugrid_moving_surface.nc");
    std::filesystem::remove(path);
    const std::string verticalId = "__hc_interfaces_6c616b652f74";

    std::vector<ResultEntry> catalog;
    {
        NetCDFUGRIDWriter writer(path, twoTriangleMesh());
        writer.setVerticalCoordinate({0.0, -0.5, -1.0}, {10.0, 12.0}, {});
        writer.addLayeredField("temperature", "degC");
        ASSERT_EQ(writer.initialize(), 0) << writer.errorMessage();

        for (int level = 0; level < 3; ++level)
        {
            Snapshot snapshot(2451545.0 + level);
            FieldSlice layered = doubleField("temperature", {1.0, 2.0, 3.0, 4.0});
            layered.shape = {2, 2};
            snapshot.addField(std::move(layered));

            // Per face, top first: the surface rises half a meter a level
            // over beds at -10 and -12.
            const double eta = 0.5 * level;
            FieldSlice interfaces = doubleField(
                verticalId, {eta, 0.5 * (eta - 10.0), -10.0,
                             eta, 0.5 * (eta - 12.0), -12.0});
            interfaces.shape = {2, 3};
            snapshot.addField(std::move(interfaces));
            ASSERT_EQ(writer.write(snapshot), 0) << writer.errorMessage();
        }
        ASSERT_EQ(writer.finalize(), 0) << writer.errorMessage();
        catalog = writer.catalog();
    }

    // The CF side: the surface at the third level is the third level's.
    VerticalCoordinate vertical;
    std::string message;
    ASSERT_TRUE(readVerticalCoordinate(path, "mesh2d", 2, vertical, message))
        << message;
    EXPECT_EQ(vertical.timeCount, 3u);
    EXPECT_EQ(vertical.surface, (std::vector<double>{1.0, 1.0}));
    EXPECT_EQ(vertical.depth, (std::vector<double>{10.0, 12.0}));

    // The SDK side: the catalog carries the slice under its reserved id and
    // the result reader serves a level of it back.
    ASSERT_EQ(catalog.size(), 2u);
    const ResultEntry &entry = catalog[1];
    EXPECT_EQ(entry.itemId, verticalId);
    EXPECT_EQ(entry.variable, "mesh2d_interface_z");
    EXPECT_EQ(entry.shape, (std::vector<int64_t>{3, 2, 3}));
    EXPECT_EQ(entry.dimensions,
              (std::vector<std::string>{"time", "face", "mesh2d_nInterfaces"}));
    EXPECT_EQ(entry.location, MeshLocation::Face);
    EXPECT_EQ(entry.units, "m");

    auto reader = createResultReader("netcdf_ugrid", message);
    ASSERT_TRUE(reader) << message;
    ASSERT_TRUE(reader->open(path, message)) << message;

    std::vector<double> level(6, -1.0);
    const int64_t start[3] = {1, 0, 0};
    const int64_t count[3] = {1, 2, 3};
    BufferDescriptor into;
    into.data  = level.data();
    into.kind  = DataKind::Float64;
    into.rank  = 3;
    into.shape = count;
    ASSERT_TRUE(reader->read(entry, start, count, into, message)) << message;
    EXPECT_EQ(level, (std::vector<double>{0.5, -4.75, -10.0, 0.5, -5.75, -12.0}));
}

TEST(NetCDFUGRIDWriterTest, AnInterfaceSliceOfAnotherShapeIsRefused)
{
    NetCDFUGRIDWriter writer(artifactPath("io_ugrid_interfaces_short.nc"),
                             twoTriangleMesh());
    writer.setVerticalCoordinate({0.0, -0.5, -1.0}, {10.0, 12.0}, {});
    writer.addLayeredField("temperature");
    ASSERT_EQ(writer.initialize(), 0) << writer.errorMessage();

    Snapshot snapshot(2451545.0);
    FieldSlice layered = doubleField("temperature", {1.0, 2.0, 3.0, 4.0});
    layered.shape = {2, 2};
    snapshot.addField(std::move(layered));
    FieldSlice interfaces = doubleField("__hc_interfaces_00", {0.0, -5.0, -10.0, -10.0});
    interfaces.shape = {2, 2}; // two interfaces where the coordinate has three
    snapshot.addField(std::move(interfaces));

    EXPECT_EQ(writer.write(snapshot), 66);
    EXPECT_NE(writer.errorMessage().find("3 interfaces"), std::string::npos)
        << writer.errorMessage();
    (void)writer.finalize();
}
