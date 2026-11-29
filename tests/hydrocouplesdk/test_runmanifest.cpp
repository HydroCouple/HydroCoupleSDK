// SPDX-License-Identifier: MIT
// Copyright (c) 2014-2026 Caleb Buahin
//
// Tests for the run manifest: ResultEntry round trips, writer catalogs
// describing what was actually written, and RunRecorder assembling a
// manifest whose catalog is the index a reader can serve from.

#include <gtest/gtest.h>

#include "hydrocouplesdk/io/runmanifest.h"
#include "hydrocouplesdk/io/csvwriter.h"
#include "hydrocouplesdk/io/iothread.h"
#include "hydrocouplesdk/io/resultreader.h"
#include "hydrocouplesdk/io/snapshot.h"
#include "hydrocouplesdk/component/abstractmodelcomponent.h"
#include "hydrocouplesdk/data/exchangeitems1d.h"
#include "hydrocouplesdk/core/dimension.h"
#include "hydrocouplesdk/core/valuedefinition.h"
#include "hydrocouplesdk/spatial/meshadapters.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <set>

using namespace HydroCouple;
using namespace HydroCouple::SDK;
using namespace HydroCouple::SDK::IO;

namespace {

std::filesystem::path artifactDir()
{
    const std::filesystem::path dir =
        std::filesystem::path(TEST_ARTIFACTS_DIR) / "manifest";
    std::filesystem::create_directories(dir);
    return dir;
}

} // namespace

// ── ResultEntry ───────────────────────────────────────────────────────────

TEST(ResultEntryTest, RoundTripsThroughJson)
{
    ResultEntry entry;
    entry.componentId = "channel";
    entry.itemId      = "flow";
    entry.artifact    = "results.h5";
    entry.format      = "hdf5_ugrid";
    entry.variable    = "flow";
    entry.kind        = DataKind::Float64;
    entry.shape       = {24, 3};
    entry.dimensions  = {"time", "face"};
    entry.units       = "m3/s";
    entry.description = "Routed flow";
    entry.mesh        = "reaches";
    entry.location    = MeshLocation::Face;
    entry.time        = ResultTimeAxis{24, 1.0, 24.0, "julian_day"};

    ResultEntry parsed;
    std::string message;
    ASSERT_TRUE(ResultEntry::fromJson(entry.toJson(), parsed, message))
        << message;

    EXPECT_EQ(parsed.componentId, "channel");
    EXPECT_EQ(parsed.itemId, "flow");
    EXPECT_EQ(parsed.kind, DataKind::Float64);
    EXPECT_EQ(parsed.shape, (std::vector<int64_t>{24, 3}));
    EXPECT_EQ(parsed.dimensions, (std::vector<std::string>{"time", "face"}));
    EXPECT_EQ(parsed.units, "m3/s");
    EXPECT_EQ(parsed.mesh, "reaches");
    ASSERT_TRUE(parsed.location.has_value());
    EXPECT_EQ(*parsed.location, MeshLocation::Face);
    ASSERT_TRUE(parsed.time.has_value());
    EXPECT_EQ(parsed.time->count, 24);
    EXPECT_DOUBLE_EQ(parsed.time->end, 24.0);
    EXPECT_EQ(parsed.elementCount(), 72);
    EXPECT_EQ(parsed.variableName(), "flow");
    EXPECT_EQ(parsed.toJson(), entry.toJson());
}

TEST(ResultEntryTest, DiagnosesMalformedEntries)
{
    ResultEntry entry;
    std::string message;

    EXPECT_FALSE(ResultEntry::fromJson(
        nlohmann::json::parse(R"({"artifact": "a", "format": "csv",
                                  "kind": "Float64"})"), entry, message));
    EXPECT_NE(message.find("item"), std::string::npos);

    EXPECT_FALSE(ResultEntry::fromJson(
        nlohmann::json::parse(R"({"item": "x", "artifact": "a",
                                  "format": "csv", "kind": "Complex128",
                                  "shape": [1]})"), entry, message));
    EXPECT_NE(message.find("Complex128"), std::string::npos);

    EXPECT_FALSE(ResultEntry::fromJson(
        nlohmann::json::parse(R"({"item": "x", "artifact": "a",
                                  "format": "csv", "kind": "Float64",
                                  "shape": [2, 3],
                                  "dimensions": ["time"]})"), entry, message));
    EXPECT_NE(message.find("parallel to shape"), std::string::npos);
}

// ── Writer catalog ────────────────────────────────────────────────────────

TEST(WriterCatalogTest, CsvWriterDescribesWhatItWrote)
{
    Dimension dim{"i", "Index"};
    std::unique_ptr<Quantity> quantity{Quantity::unitLess("Q")};
    Output1DDouble flow("flow", &dim, 3, quantity.get(), nullptr);
    Output1DInt    count("count", &dim, 2, quantity.get(), nullptr);

    const auto path = artifactDir() / "catalog.csv";
    CSVWriter  writer(path);
    ASSERT_EQ(writer.initialize(), 0);

    // The catalog is empty until something has been written.
    EXPECT_TRUE(writer.catalog().empty());

    for (int step = 0; step < 4; ++step)
    {
        flow[0] = step; flow[1] = step + 0.5; flow[2] = step + 1.0;
        count[0] = step; count[1] = step * 2;

        Snapshot snapshot(100.0 + step);
        std::string message;
        ASSERT_TRUE(snapshot.capture(flow, message)) << message;
        ASSERT_TRUE(snapshot.capture(count, message)) << message;
        ASSERT_EQ(writer.write(snapshot), 0);
    }
    ASSERT_EQ(writer.finalize(), 0);

    const std::vector<ResultEntry> catalog = writer.catalog();
    ASSERT_EQ(catalog.size(), 2u);

    const ResultEntry &flowEntry = catalog[0];
    EXPECT_EQ(flowEntry.itemId, "flow");
    EXPECT_EQ(flowEntry.format, "csv");
    EXPECT_EQ(flowEntry.artifact, "catalog.csv");
    EXPECT_EQ(flowEntry.kind, DataKind::Float64);
    EXPECT_EQ(flowEntry.shape, (std::vector<int64_t>{4, 3}));
    EXPECT_EQ(flowEntry.dimensions,
              (std::vector<std::string>{"time", "element"}));
    ASSERT_TRUE(flowEntry.time.has_value());
    EXPECT_EQ(flowEntry.time->count, 4);
    EXPECT_DOUBLE_EQ(flowEntry.time->start, 100.0);
    EXPECT_DOUBLE_EQ(flowEntry.time->end, 103.0);

    EXPECT_EQ(catalog[1].itemId, "count");
    EXPECT_EQ(catalog[1].kind, DataKind::Int32);
    EXPECT_EQ(catalog[1].shape, (std::vector<int64_t>{4, 2}));
}

// ── RunManifest ───────────────────────────────────────────────────────────

TEST(RunManifestTest, WritesReadsAndResolvesArtifacts)
{
    RunManifest manifest;
    manifest.id         = "run-1";
    manifest.caption    = "Test run";
    manifest.status     = RunStatus::Completed;
    manifest.sdkVersion = "2.1.0";
    manifest.compositionPath = "composition.json";

    ComponentOutcome outcome;
    outcome.id          = "channel";
    outcome.finalStatus = "Finished";
    manifest.components.push_back(outcome);

    ResultEntry entry;
    entry.componentId = "channel";
    entry.itemId      = "flow";
    entry.artifact    = "results.csv";
    entry.format      = "csv";
    entry.kind        = DataKind::Float64;
    entry.shape       = {4, 3};
    manifest.results.push_back(entry);

    const auto path = artifactDir() / "run.json";
    std::string message;
    ASSERT_TRUE(manifest.write(path, message)) << message;

    RunManifest reopened;
    ASSERT_TRUE(RunManifest::read(path, reopened, message)) << message;

    EXPECT_EQ(reopened.id, "run-1");
    EXPECT_EQ(reopened.status, RunStatus::Completed);
    EXPECT_EQ(reopened.sdkVersion, "2.1.0");
    ASSERT_EQ(reopened.components.size(), 1u);
    EXPECT_EQ(reopened.components[0].finalStatus, "Finished");

    // Artifact paths resolve against the manifest's own directory.
    ASSERT_EQ(reopened.results.size(), 1u);
    EXPECT_EQ(reopened.artifactPath(reopened.results[0]),
              artifactDir() / "results.csv");

    // Lookup helpers.
    ASSERT_NE(reopened.entry("channel", "flow"), nullptr);
    EXPECT_EQ(reopened.entry("channel", "missing"), nullptr);
    EXPECT_EQ(reopened.entriesFor("channel").size(), 1u);
    EXPECT_TRUE(reopened.entriesFor("ghost").empty());
}

TEST(RunManifestTest, RejectsUnsupportedVersionAndMalformedDocuments)
{
    RunManifest manifest;
    std::string message;

    EXPECT_FALSE(RunManifest::fromJson(
        nlohmann::json::parse(R"({"schema_version": "9.0", "run": {},
                                  "results": []})"), manifest, message));
    EXPECT_NE(message.find("9.0"), std::string::npos);

    EXPECT_FALSE(RunManifest::fromJson(nlohmann::json::parse(R"({})"),
                                       manifest, message));
    EXPECT_NE(message.find("run"), std::string::npos);

    EXPECT_FALSE(RunManifest::fromJson(
        nlohmann::json::parse(R"({"run": {"id": "r"}})"), manifest, message));
    EXPECT_NE(message.find("results"), std::string::npos);

    EXPECT_FALSE(RunManifest::read(artifactDir() / "does-not-exist.json",
                                   manifest, message));
    EXPECT_NE(message.find("Cannot open"), std::string::npos);
}

// ── RunRecorder ───────────────────────────────────────────────────────────

TEST(RunRecorderTest, AssemblesManifestFromWritersAndComponents)
{
    Dimension dim{"i", "Index"};
    std::unique_ptr<Quantity> quantity{Quantity::unitLess("Q")};
    Output1DDouble flow("flow", &dim, 2, quantity.get(), nullptr);

    const auto directory = artifactDir();
    auto writer = std::make_shared<CSVWriter>(directory / "recorded.csv");

    RunRecorder recorder("run-42");
    recorder.setCaption("Recorded run");
    recorder.setComposition(directory / "composition.json");
    recorder.addWriter(writer);

    // Drive the writer through the IO thread, exactly as a run does.
    IOThread io(8);
    io.addWriter(writer);
    ASSERT_TRUE(io.start());
    for (int step = 0; step < 3; ++step)
    {
        flow[0] = step; flow[1] = step + 0.25;
        Snapshot snapshot(200.0 + step);
        std::string message;
        ASSERT_TRUE(snapshot.capture(flow, message)) << message;
        ASSERT_TRUE(io.enqueue(std::move(snapshot)));
    }
    io.finish(); // finalize() runs here — catalogs are valid afterwards.
    ASSERT_EQ(io.errorCode(), 0);

    const RunManifest manifest = recorder.finish(RunStatus::Completed);

    EXPECT_EQ(manifest.id, "run-42");
    EXPECT_EQ(manifest.caption, "Recorded run");
    EXPECT_EQ(manifest.status, RunStatus::Completed);
    EXPECT_FALSE(manifest.started.empty());
    EXPECT_FALSE(manifest.finished.empty());
    EXPECT_FALSE(manifest.sdkVersion.empty());
    EXPECT_NE(manifest.compositionPath.find("composition.json"),
              std::string::npos);

    ASSERT_EQ(manifest.results.size(), 1u);
    EXPECT_EQ(manifest.results[0].itemId, "flow");
    EXPECT_EQ(manifest.results[0].shape, (std::vector<int64_t>{3, 2}));
    EXPECT_EQ(manifest.results[0].format, "csv");
}

TEST(RunRecorderTest, GeneratesRunIdAndWritesToFile)
{
    RunRecorder recorder;
    const auto  path = artifactDir() / "generated.json";
    std::string message;
    ASSERT_TRUE(recorder.finishToFile(path, message, RunStatus::Stopped))
        << message;

    RunManifest manifest;
    ASSERT_TRUE(RunManifest::read(path, manifest, message)) << message;
    EXPECT_FALSE(manifest.id.empty()); // UUID generated
    EXPECT_EQ(manifest.status, RunStatus::Stopped);
    EXPECT_TRUE(manifest.results.empty());
}

TEST(RunStatusTest, NamesRoundTrip)
{
    for (RunStatus status :
         {RunStatus::Completed, RunStatus::Failed, RunStatus::Stopped})
    {
        RunStatus parsed{};
        ASSERT_TRUE(runStatusFromName(runStatusName(status), parsed));
        EXPECT_EQ(parsed, status);
    }
    RunStatus unused{};
    EXPECT_FALSE(runStatusFromName("aborted", unused));
}

// ── Geometry files ────────────────────────────────────────────────────────

namespace {

//! A face output that carries its mesh, as a mesh model's outputs do; the
//! recorder writes such a mesh to a geometry file beside the manifest.
class FaceOutput final
    : public Output1DDouble,
      public virtual HydroCouple::Spatial::IPolyhedralSurfaceComponentDataItem
{
public:
    FaceOutput(Dimension *faces, ValueDefinition *quantity,
               HydroCouple::IModelComponent *component, MeshDefinition mesh)
        : Output1DDouble("depth", faces, static_cast<int>(mesh.faceCount()),
                         quantity, component),
          m_faces(faces),
          m_surface(SDK::Spatial::polyhedralSurfaceFromMesh(mesh), std::move(mesh))
    {}

    [[nodiscard]] HydroCouple::Spatial::MeshLocation location() const override
    {
        return HydroCouple::Spatial::MeshLocation::Face;
    }
    [[nodiscard]] HydroCouple::Spatial::SpatialDataType meshDataType()
        const override
    {
        return HydroCouple::Spatial::SpatialDataType::Scalar;
    }
    [[nodiscard]] HydroCouple::Spatial::IPolyhedralSurface *
    polyhedralSurface() const override
    {
        return const_cast<SDK::Spatial::PolyhedralSurfaceAdapter *>(&m_surface);
    }
    [[nodiscard]] HydroCouple::IDimension *entityDimension() const override
    {
        return m_faces;
    }
    [[nodiscard]] HydroCouple::Spatial::VectorBasis vectorBasis() const override
    {
        return HydroCouple::Spatial::VectorBasis::Unknown;
    }

private:
    Dimension                             *m_faces;
    SDK::Spatial::PolyhedralSurfaceAdapter m_surface;
};

//! A component with one FaceOutput over a two-triangle mesh.
class MeshComponent final : public AbstractModelComponent
{
public:
    explicit MeshComponent(std::string_view id) : AbstractModelComponent(id) {}

    std::vector<std::string> validate() override { return {}; }
    void prepare() override {}
    void update(const std::vector<HydroCouple::IOutput *> & = {}) override {}
    void finish() override {}

    FaceOutput *depth = nullptr;

protected:
    void createArguments() override {}
    bool initializeArguments(std::string &message) override
    {
        message.clear();
        return true;
    }
    void createInputs() override {}
    void createOutputs() override
    {
        MeshDefinition mesh;
        mesh.meshName        = "mesh2d";
        mesh.nodeX           = {0.0, 1.0, 1.0, 0.0};
        mesh.nodeY           = {0.0, 0.0, 1.0, 1.0};
        mesh.nodeZ           = {0.0, 0.0, 0.0, 0.0};
        mesh.faceNodeOffsets = {0, 3, 6};
        mesh.faceNodes       = {0, 1, 3, 1, 2, 3};
        m_quantity.reset(Quantity::unitLess("Depth"));
        depth = new FaceOutput(&m_faces, m_quantity.get(), this, std::move(mesh));
        addOutput(depth);
    }
    void initializeFailureCleanUp() override {}

private:
    Dimension                 m_faces{"faces", "Faces"};
    std::unique_ptr<Quantity> m_quantity;
};

//! Records one CSV run of a MeshComponent to \p manifest.
void recordMeshRun(const std::filesystem::path &manifest)
{
    MeshComponent component("mesh-model");
    component.initialize();
    ASSERT_NE(component.depth, nullptr);

    auto writer = std::make_shared<CSVWriter>(manifest.parent_path() /
                                              (manifest.stem().string() + ".csv"));
    RunRecorder recorder;
    recorder.addWriter(writer);
    recorder.addComponent(&component);

    IOThread io(4);
    io.addWriter(writer);
    ASSERT_TRUE(io.start());
    Snapshot snapshot(100.0);
    std::string message;
    ASSERT_TRUE(snapshot.capture(*component.depth, message)) << message;
    ASSERT_TRUE(io.enqueue(std::move(snapshot)));
    io.finish();
    ASSERT_EQ(io.errorCode(), 0) << io.errorMessage();

    ASSERT_TRUE(recorder.finishToFile(manifest, message)) << message;
}

//! The names of the geometry files in \p directory.
std::set<std::string> geometryFiles(const std::filesystem::path &directory)
{
    std::set<std::string> names;
    for (const auto &file : std::filesystem::directory_iterator(directory))
    {
        const std::string name = file.path().filename().string();
        if (name.rfind("geometry_", 0) == 0)
            names.insert(name);
    }
    return names;
}

//! The geometry file \p manifest names for its one result.
std::string recordedGeometry(const std::filesystem::path &manifest)
{
    RunManifest read;
    std::string message;
    EXPECT_TRUE(RunManifest::read(manifest, read, message)) << message;
    if (read.results.size() != 1 || !read.results[0].geometry.is_object())
        return {};
    return read.results[0].geometry.value("artifact", std::string());
}

} // namespace

// A run recorded again to the same manifest replaces its geometry file
// rather than adding one per run, and a second manifest in the directory
// keeps its own.
TEST(RunRecorderTest, RerunningAManifestReplacesItsGeometryFile)
{
    const auto directory = artifactDir() / "geometry-rerun";
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);

    for (int run = 0; run < 3; ++run)
        recordMeshRun(directory / "run.json");
    EXPECT_EQ(geometryFiles(directory),
              (std::set<std::string>{"geometry_run_0.json"}));
    EXPECT_EQ(recordedGeometry(directory / "run.json"), "geometry_run_0.json");

    recordMeshRun(directory / "other.json");
    EXPECT_EQ(geometryFiles(directory),
              (std::set<std::string>{"geometry_other_0.json",
                                     "geometry_run_0.json"}));
    EXPECT_EQ(recordedGeometry(directory / "run.json"), "geometry_run_0.json");
    EXPECT_EQ(recordedGeometry(directory / "other.json"),
              "geometry_other_0.json");
}

// ── Two components with one item id ───────────────────────────────────────

namespace {

//! A component with one "flow" output of \p length values.
class FlowComponent final : public AbstractModelComponent
{
public:
    FlowComponent(std::string_view id, int length)
        : AbstractModelComponent(id), m_length(length)
    {}

    std::vector<std::string> validate() override { return {}; }
    void prepare() override {}
    void update(const std::vector<HydroCouple::IOutput *> & = {}) override {}
    void finish() override {}

    Output1DDouble *flow = nullptr;

protected:
    void createArguments() override {}
    bool initializeArguments(std::string &message) override
    {
        message.clear();
        return true;
    }
    void createInputs() override {}
    void createOutputs() override
    {
        m_quantity.reset(Quantity::unitLess("Flow"));
        flow = new Output1DDouble("flow", &m_index, m_length, m_quantity.get(), this);
        addOutput(flow);
    }
    void initializeFailureCleanUp() override {}

private:
    int                       m_length;
    Dimension                 m_index{"i", "Index"};
    std::unique_ptr<Quantity> m_quantity;
};

//! Every value the CSV reader returns for \p entry of \p path.
std::vector<double> readBack(const std::filesystem::path &path, const ResultEntry &entry)
{
    std::string message;
    std::unique_ptr<IResultReader> reader = createResultReader(entry.format, message);
    EXPECT_NE(reader, nullptr) << message;
    if (!reader || !reader->open(path, message))
        return {};
    std::vector<double> values(static_cast<size_t>(entry.elementCount()));
    std::vector<int64_t> start(entry.shape.size(), 0);
    BufferDescriptor into;
    into.data  = values.data();
    into.kind  = DataKind::Float64;
    into.rank  = static_cast<int32_t>(entry.shape.size());
    into.shape = entry.shape.data();
    into.space = MemorySpace::Host;
    EXPECT_TRUE(reader->read(entry, start, entry.shape, into, message)) << message;
    return values;
}

} // namespace

// Two components that publish the same item id into one CSV keep their own
// rows and catalog entries: the id is written as <component>/<item>, and each
// entry names its component, so a reader serves each series back.
TEST(RunRecorderTest, TwoComponentsWithOneItemIdKeepTheirOwnSeries)
{
    FlowComponent a("a", 2), b("b", 3);
    a.initialize();
    b.initialize();
    ASSERT_NE(a.flow, nullptr);
    ASSERT_NE(b.flow, nullptr);

    const auto path = artifactDir() / "two_components.csv";
    auto writer = std::make_shared<CSVWriter>(path);
    RunRecorder recorder;
    recorder.addWriter(writer);
    recorder.addComponent(&a);
    recorder.addComponent(&b);

    ASSERT_EQ(writer->initialize(), 0);
    for (int step = 0; step < 3; ++step)
    {
        for (int i = 0; i < 2; ++i) (*a.flow)[i] = 10.0 * step + i;
        for (int i = 0; i < 3; ++i) (*b.flow)[i] = 100.0 * step + i;
        Snapshot snapshot(300.0 + step);
        std::string message;
        ASSERT_TRUE(snapshot.capture(*a.flow, message)) << message;
        ASSERT_TRUE(snapshot.capture(*b.flow, message)) << message;
        ASSERT_EQ(writer->write(snapshot), 0) << writer->errorMessage();
    }
    ASSERT_EQ(writer->finalize(), 0);

    const RunManifest manifest = recorder.finish(RunStatus::Completed);
    ASSERT_EQ(manifest.results.size(), 2u);
    const ResultEntry &first = manifest.results[0], &second = manifest.results[1];
    EXPECT_EQ(first.itemId, "flow");
    EXPECT_EQ(first.componentId, "a");
    EXPECT_EQ(first.variableName(), "a/flow");
    EXPECT_EQ(first.shape, (std::vector<int64_t>{3, 2}));
    EXPECT_EQ(second.itemId, "flow");
    EXPECT_EQ(second.componentId, "b");
    EXPECT_EQ(second.variableName(), "b/flow");
    EXPECT_EQ(second.shape, (std::vector<int64_t>{3, 3}));

    EXPECT_EQ(readBack(path, first), (std::vector<double>{0, 1, 10, 11, 20, 21}));
    EXPECT_EQ(readBack(path, second), (std::vector<double>{0, 1, 2, 100, 101, 102, 200, 201, 202}));
}

// One producer per id: the names stay bare and the entries leave their
// attribution to the recorder, exactly as before.
TEST(WriterCatalogTest, ASingleProducerKeepsBareItemNames)
{
    FlowComponent a("a", 2);
    a.initialize();
    ASSERT_NE(a.flow, nullptr);
    Dimension dim{"i", "Index"};
    std::unique_ptr<Quantity> quantity{Quantity::unitLess("Q")};
    Output1DDouble loose("level", &dim, 1, quantity.get(), nullptr);

    const auto path = artifactDir() / "single_producer.csv";
    CSVWriter writer(path);
    ASSERT_EQ(writer.initialize(), 0);
    Snapshot snapshot(1.0);
    std::string message;
    ASSERT_TRUE(snapshot.capture(*a.flow, message)) << message;
    ASSERT_TRUE(snapshot.capture(loose, message)) << message;
    EXPECT_EQ(snapshot.fields()[0].componentId, "a");
    EXPECT_EQ(snapshot.fields()[1].componentId, "");
    ASSERT_EQ(writer.write(snapshot), 0) << writer.errorMessage();
    ASSERT_EQ(writer.finalize(), 0);

    const std::vector<ResultEntry> catalog = writer.catalog();
    ASSERT_EQ(catalog.size(), 2u);
    EXPECT_EQ(catalog[0].variableName(), "flow");
    EXPECT_TRUE(catalog[0].componentId.empty());
    EXPECT_EQ(catalog[1].variableName(), "level");

    std::ifstream file(path);
    std::string header, row;
    std::getline(file, header);
    std::getline(file, row);
    EXPECT_EQ(row.substr(0, row.find(',', row.find(',') + 1)), "1,flow");
}

// Components are told apart only for an id the first snapshot carries from
// both; one that a second component sends later is refused rather than
// merged into the first component's series.
TEST(WriterCatalogTest, AnIdThatASecondComponentSendsLaterIsRefused)
{
    FlowComponent a("a", 2), b("b", 2);
    a.initialize();
    b.initialize();

    CSVWriter writer(artifactDir() / "late_collision.csv");
    ASSERT_EQ(writer.initialize(), 0);
    std::string message;
    Snapshot first(1.0);
    ASSERT_TRUE(first.capture(*a.flow, message)) << message;
    ASSERT_EQ(writer.write(first), 0);
    Snapshot second(2.0);
    ASSERT_TRUE(second.capture(*a.flow, message)) << message;
    ASSERT_TRUE(second.capture(*b.flow, message)) << message;
    EXPECT_EQ(writer.write(second), 4);
    EXPECT_NE(writer.errorMessage().find("field 'flow' comes from component 'b' as well as 'a'"),
              std::string::npos)
        << writer.errorMessage();
}
