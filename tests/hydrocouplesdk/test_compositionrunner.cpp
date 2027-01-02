// SPDX-License-Identifier: MIT
// Copyright (c) 2014-2026 Caleb Buahin
//
// test_compositionrunner.cpp -- CompositionRunner: a document applied, run
// and recorded, and every way that can go wrong.

#include <gtest/gtest.h>

#include "hydrocouplesdk/component/abstractmodelcomponent.h"
#include "hydrocouplesdk/component/compositionrunner.h"
#include "hydrocouplesdk/core/dimension.h"
#include "hydrocouplesdk/core/valuedefinition.h"
#include "hydrocouplesdk/data/argument1d.h"
#include "hydrocouplesdk/data/exchangeitems1d.h"
#include "hydrocouplesdk/io/meshdefinition.h"
#include "hydrocouplesdk/io/outputrecorder.h"
#include "hydrocouplesdk/io/resultreader.h"
#include "hydrocouplesdk/io/runmanifest.h"
#include "hydrocouplesdk/spatial/layeredmeshexchangeitems.h"
#include "hydrocouplesdk/spatial/meshadapters.h"
#include "hydrocouplesdk/temporal/timedata.h"
#include "hydrocoupletemporal.h"

#ifdef HYDROCOUPLESDK_HAVE_GEOPACKAGE
#include <sqlite3.h>
#endif
#ifdef HYDROCOUPLESDK_HAVE_NETCDF
#include <netcdf.h>
#endif

#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace HydroCouple;
using namespace HydroCouple::SDK;
using IO::RunStatus;
using CStatus = IModelComponent::ComponentStatus;

namespace {

std::filesystem::path artifactDir(const std::string &name)
{
    const auto dir = std::filesystem::path(TEST_ARTIFACTS_DIR) / "runner" / name;
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

std::string textOf(const std::filesystem::path &path)
{
    std::ifstream file(path);
    std::stringstream text;
    text << file.rdbuf();
    return text.str();
}

/*!
 * out = in + gain, for a number of steps. Every instance starts with the id
 * its "library" gives it, as a component library's do.
 */
class Stage : public AbstractModelComponent
{
public:
    explicit Stage(int steps = 3, int failAt = 0)
        : AbstractModelComponent("stage.library"), m_steps(steps), m_failAt(failAt)
    {}

    std::vector<std::string> validate() override
    {
        setStatus(CStatus::Validating);
        setStatus(problem.empty() ? CStatus::Valid : CStatus::Invalid);
        return problem.empty() ? std::vector<std::string>{}
                               : std::vector<std::string>{problem};
    }

    void prepare() override
    {
        setStatus(CStatus::Preparing);
        setStatus(CStatus::Updated);
    }

    void update(const std::vector<IOutput *> & = {}) override
    {
        setStatus(CStatus::Updating);
        if (throws)
            throw std::runtime_error("the stage broke");
        if (++updates == m_failAt)
        {
            setStatus(CStatus::Failed, "the stage ran dry");
            return;
        }
        applyInputValues();
        (*out)[0] = (*in)[0] + (*gain)[0];
        setStatus(updates >= m_steps ? CStatus::Done : CStatus::Updated);
    }

    void finish() override
    {
        setStatus(CStatus::Finishing);
        ++finishes;
        setStatus(CStatus::Finished);
    }

    Argument1DDouble *gain = nullptr;
    Input1DDouble    *in   = nullptr;
    Output1DDouble   *out  = nullptr;
    std::string       problem;        //!< What validate() finds.
    bool              throws = false; //!< update() throws.
    int               updates = 0, finishes = 0;

protected:
    void createArguments() override
    {
        m_quantity.reset(Quantity::unitLess("Stage"));
        gain = new Argument1DDouble("gain", &m_dim, 1, m_quantity.get(), this);
        addArgument(gain);
    }
    bool initializeArguments(std::string &message) override
    {
        message.clear();
        return true;
    }
    void createInputs() override
    {
        in = new Input1DDouble("in", &m_dim, 1, m_quantity.get(), this);
        addInput(in);
    }
    void createOutputs() override
    {
        out = new Output1DDouble("out", &m_dim, 1, m_quantity.get(), this);
        addOutput(out);
    }
    void initializeFailureCleanUp() override {}

private:
    Dimension                 m_dim{"i", "Index"};
    std::unique_ptr<Quantity> m_quantity;
    int                       m_steps, m_failAt;
};

//! A Stage with a clock that advances \p step days from day 100 on.
class TimedStage : public Stage, public virtual HydroCouple::Temporal::ITimeModelComponent
{
public:
    TimedStage(int steps, double step)
        : Stage(steps), m_step(step), m_period("period", 100.0, steps * step),
          m_now("now", 100.0)
    {}

    void update(const std::vector<IOutput *> &required = {}) override
    {
        Stage::update(required);
        m_now.setJulianDay(100.0 + updates * m_step);
    }

    [[nodiscard]] HydroCouple::Temporal::IDateTime *currentDateTime() const override
    {
        return const_cast<SDK::Temporal::TimeData *>(&m_now);
    }
    [[nodiscard]] HydroCouple::Temporal::ITimeSpan *simulationPeriod() const override
    {
        return const_cast<SDK::Temporal::TimeSpan *>(&m_period);
    }
    [[nodiscard]] double nextDateTimeJulianDay() const override
    {
        return m_now.julianDay() + m_step;
    }

private:
    double                  m_step;
    SDK::Temporal::TimeSpan m_period;
    SDK::Temporal::TimeData m_now;
};

//! The instances a test hands to the runner by id.
struct Instances
{
    std::map<std::string, IModelComponent *> byId;

    CompositionRunner::ComponentResolver resolver()
    {
        return [this](const std::string &id) -> IModelComponent * {
            const auto found = byId.find(id);
            return found == byId.end() ? nullptr : found->second;
        };
    }
};

nlohmann::json chain(const nlohmann::json &more = nlohmann::json::object())
{
    nlohmann::json document = {
        {"components",
         {{{"id", "up"}, {"arguments", {{"gain", {{"values", {2.0}}}}}}},
          {{"id", "down"}, {"arguments", {{"gain", {{"values", {0.5}}}}}}}}},
        {"connections",
         {{{"from", {{"component", "up"}, {"output", "out"}}},
           {"to", {{"component", "down"}, {"input", "in"}}}}}}};
    document.update(more);
    return document;
}

} // namespace

TEST(CompositionRunnerTest, RunsADocumentToItsEndAndRecordsIt)
{
    const auto dir = artifactDir("chain");
    std::ofstream(dir / "composition.json")
        << chain({{"writers", {{{"type", "csv"}, {"path", "out/results.csv"}}}},
                  {"run", {{"manifest", "out/run.json"}}}});

    Stage up, down;
    Instances instances{{{"up", &up}, {"down", &down}}};
    {
        CompositionRunner runner(instances.resolver());
        std::string message;
        ASSERT_TRUE(runner.open(dir / "composition.json", message)) << message;

        // Two instances of one library, told apart by the document's ids and
        // given the document's directory.
        EXPECT_EQ(up.id(), "up");
        EXPECT_EQ(down.id(), "down");
        EXPECT_EQ(std::filesystem::path(up.referenceDirectory()), dir);

        EXPECT_EQ(runner.run(), RunStatus::Completed);
        EXPECT_TRUE(runner.errors().empty());
        EXPECT_EQ(runner.stepCount(), 3);
        EXPECT_EQ(runner.manifestPath(), dir / "out" / "run.json");
        EXPECT_DOUBLE_EQ((*down.out)[0], 2.5);
        EXPECT_EQ(up.finishes, 1);
        EXPECT_EQ(down.in->provider(), up.out);
    }
    // The connection is gone with the runner, so the two may die in any order.
    EXPECT_EQ(down.in->provider(), nullptr);
    EXPECT_TRUE(up.out->consumers().empty());

    IO::RunManifest manifest;
    std::string message;
    ASSERT_TRUE(IO::RunManifest::read(dir / "out" / "run.json", manifest, message)) << message;
    EXPECT_EQ(manifest.status, RunStatus::Completed);
    ASSERT_EQ(manifest.components.size(), 2u);
    EXPECT_EQ(manifest.components[1].finalStatus, "Finished");
    ASSERT_EQ(manifest.results.size(), 2u);
    for (const auto &entry : manifest.results)
    {
        // No clock in this composition, so the axis counts steps.
        EXPECT_EQ(entry.shape, (std::vector<int64_t>{3, 1})) << entry.itemId;
        ASSERT_TRUE(entry.time.has_value());
        EXPECT_EQ(entry.time->units, "step_index");
        EXPECT_DOUBLE_EQ(entry.time->start, 1.0);
        EXPECT_DOUBLE_EQ(entry.time->end, 3.0);
    }
}

// The record is JSON, so names go into it as UTF-8 and come back as the same
// files, whatever code page the system uses for narrow strings.
TEST(CompositionRunnerTest, RecordsFilesWhoseNamesAreNotAscii)
{
    const auto dir = artifactDir("names");
    const auto document = dir / u8"composition \u00e9.json";
    nlohmann::json writers;
    writers.push_back({{"type", "csv"}, {"path", "\xc3\xa9tat.csv"}});
    std::set<std::filesystem::path> expected{dir / u8"\u00e9tat.csv"};
#ifdef HYDROCOUPLESDK_HAVE_GEOPACKAGE
    writers.push_back({{"type", "geopackage"}, {"path", "\xc3\xa9tat.gpkg"}});
    expected.insert(dir / u8"\u00e9tat.gpkg");
#endif
    std::ofstream(document)
        << chain({{"writers", writers}, {"run", {{"manifest", "relev\xc3\xa9.json"}}}});

    Stage up, down;
    Instances instances{{{"up", &up}, {"down", &down}}};
    CompositionRunner runner(instances.resolver());
    std::string message;
    ASSERT_TRUE(runner.open(document, message)) << message;
    EXPECT_EQ(runner.run(), RunStatus::Completed);
    EXPECT_TRUE(runner.errors().empty());
    EXPECT_EQ(runner.manifestPath(), dir / u8"relev\u00e9.json");

    IO::RunManifest manifest;
    ASSERT_TRUE(IO::RunManifest::read(runner.manifestPath(), manifest, message)) << message;
    EXPECT_TRUE(manifest.compositionPath.ends_with("composition \xc3\xa9.json"))
        << manifest.compositionPath;
    std::set<std::filesystem::path> files;
    for (const auto &entry : manifest.results)
    {
        const auto path = manifest.artifactPath(entry);
        files.insert(path);
        EXPECT_TRUE(std::filesystem::is_regular_file(path)) << entry.artifact;
        auto reader = IO::createResultReader(entry.format, message);
        ASSERT_TRUE(reader && reader->open(path, message)) << message;
    }
    EXPECT_EQ(files, expected);
}

TEST(CompositionRunnerTest, WritesWhereItIsTold)
{
    const auto dir = artifactDir("output_directory");
    Stage up, down;
    Instances instances{{{"up", &up}, {"down", &down}}};
    CompositionRunner runner(instances.resolver());
    runner.setOutputDirectory(dir / "elsewhere");
    runner.setDefaultManifest("run.json");
    std::string message;
    ASSERT_TRUE(runner.open(chain({{"writers", {{{"type", "csv"}, {"path", "results.csv"}}}}}),
                            dir, message)) << message;
    EXPECT_EQ(runner.run(), RunStatus::Completed);
    EXPECT_TRUE(std::filesystem::exists(dir / "elsewhere" / "results.csv"));
    EXPECT_EQ(runner.manifestPath(), dir / "elsewhere" / "run.json");
}

TEST(CompositionRunnerTest, TakesOneStepAtATime)
{
    Stage up, down;
    Instances instances{{{"up", &up}, {"down", &down}}};
    CompositionRunner runner(instances.resolver());
    std::string message;
    ASSERT_TRUE(runner.open(chain(), {}, message)) << message;
    EXPECT_FALSE(runner.open(chain(), {}, message));
    EXPECT_TRUE(runner.step());
    EXPECT_DOUBLE_EQ((*down.out)[0], 2.5);
    EXPECT_TRUE(runner.step());
    EXPECT_FALSE(runner.step());
    EXPECT_FALSE(runner.step());
    EXPECT_EQ(runner.stepCount(), 3);
    EXPECT_EQ(runner.finish(), RunStatus::Completed);
    EXPECT_EQ(runner.finish(), RunStatus::Completed);
    EXPECT_EQ(up.finishes, 1);
}

TEST(CompositionRunnerTest, PullsFromTheNamedTrigger)
{
    Stage up, down;
    Instances instances{{{"up", &up}, {"down", &down}}};
    const auto document = chain({{"workflow",
                                  {{"strategy", "pull_driven"},
                                   {"trigger", {{"component", "down"}, {"input", "in"}}}}}});
    {
        CompositionRunner runner(instances.resolver());
        std::string message;
        ASSERT_TRUE(runner.open(document, {}, message)) << message;
        ASSERT_TRUE(runner.step());
        EXPECT_EQ(up.updates, 1);
        EXPECT_EQ(down.updates, 0);
        EXPECT_DOUBLE_EQ((*down.in)[0], 2.0);
    }
    Stage other, last;
    instances.byId = {{"up", &other}, {"down", &last}};
    auto wrong = document;
    wrong["workflow"]["trigger"]["input"] = "inflow";
    CompositionRunner runner(instances.resolver());
    std::string message;
    EXPECT_FALSE(runner.open(wrong, {}, message));
    EXPECT_EQ(message, "component 'down' has no input 'inflow' to trigger the workflow");
}

TEST(CompositionRunnerTest, ARunThatEndsEarlyIsStopped)
{
    const auto statusOf = [](const std::filesystem::path &path) {
        IO::RunManifest manifest;
        std::string message;
        EXPECT_TRUE(IO::RunManifest::read(path, manifest, message)) << message;
        return manifest.status;
    };
    const auto dir = artifactDir("stopped");
    std::string message;

    { // by the document's own cap
        Stage up, down;
        Instances instances{{{"up", &up}, {"down", &down}}};
        CompositionRunner runner(instances.resolver());
        runner.setOutputDirectory(dir);
        runner.setDefaultManifest("cap.json");
        ASSERT_TRUE(runner.open(chain({{"workflow", {{"strategy", "time_stepped"}, {"max_steps", 2}}}}),
                                {}, message)) << message;
        EXPECT_EQ(runner.run(), RunStatus::Stopped);
        EXPECT_EQ(runner.stepCount(), 2);
        EXPECT_EQ(up.finishes, 1);
        EXPECT_EQ(statusOf(dir / "cap.json"), RunStatus::Stopped);
    }
    { // by the callback
        Stage up(50), down(50);
        Instances instances{{{"up", &up}, {"down", &down}}};
        CompositionRunner runner(instances.resolver());
        std::vector<int> seen;
        runner.setProgressCallback([&](const RunProgress &progress) {
            seen.push_back(progress.step);
            return progress.step < 4;
        });
        ASSERT_TRUE(runner.open(chain(), {}, message)) << message;
        EXPECT_EQ(runner.run(), RunStatus::Stopped);
        EXPECT_EQ(seen, (std::vector<int>{1, 2, 3, 4}));
        EXPECT_TRUE(runner.errors().empty());
    }
    { // by an exception of the callback, which leaves run() after the cleanup
        Stage up(50), down(50);
        Instances instances{{{"up", &up}, {"down", &down}}};
        CompositionRunner runner(instances.resolver());
        runner.setOutputDirectory(dir);
        runner.setDefaultManifest("thrown.json");
        runner.setProgressCallback([](const RunProgress &) -> bool {
            throw std::runtime_error("enough");
        });
        ASSERT_TRUE(runner.open(chain(), {}, message)) << message;
        EXPECT_THROW((void)runner.run(), std::runtime_error);
        EXPECT_EQ(up.finishes, 1);
        EXPECT_EQ(statusOf(dir / "thrown.json"), RunStatus::Stopped);
    }
    { // asked after the last step: it was complete
        Stage up, down;
        Instances instances{{{"up", &up}, {"down", &down}}};
        CompositionRunner runner(instances.resolver());
        ASSERT_TRUE(runner.open(chain(), {}, message)) << message;
        while (runner.step()) {}
        runner.requestStop();
        EXPECT_EQ(runner.finish(), RunStatus::Completed);
    }
}

// The interval thins the calls out; the last step is reported all the same.
TEST(CompositionRunnerTest, ReportsTheLastStepWhateverTheInterval)
{
    Stage up(40), down(40);
    Instances instances{{{"up", &up}, {"down", &down}}};
    CompositionRunner runner(instances.resolver());
    std::vector<int> seen;
    runner.setProgressCallback(
        [&](const RunProgress &progress) {
            seen.push_back(progress.step);
            return true;
        },
        std::chrono::hours(1));
    std::string message;
    ASSERT_TRUE(runner.open(chain(), {}, message)) << message;
    EXPECT_EQ(runner.run(), RunStatus::Completed);
    EXPECT_EQ(seen, std::vector<int>{40});
}

TEST(CompositionRunnerTest, AFailureKeepsTheComponentsOwnWords)
{
    const auto dir = artifactDir("failed");
    std::string message;
    {
        Stage up(5), down(5, 3);
        Instances instances{{{"up", &up}, {"down", &down}}};
        CompositionRunner runner(instances.resolver());
        runner.setOutputDirectory(dir);
        ASSERT_TRUE(runner.open(chain({{"writers", {{{"type", "csv"}, {"path", "results.csv"}}}},
                                       {"run", {{"manifest", "run.json"}}}}),
                                {}, message)) << message;
        EXPECT_EQ(runner.run(), RunStatus::Failed);
        EXPECT_EQ(runner.errors(),
                  (std::vector<std::string>{"component 'down': the stage ran dry",
                                            "component 'down' failed during update"}));
        EXPECT_EQ(runner.stepCount(), 2);

        // What was recorded before stays readable, and the manifest says how it ended.
        IO::RunManifest manifest;
        ASSERT_TRUE(IO::RunManifest::read(dir / "run.json", manifest, message)) << message;
        EXPECT_EQ(manifest.status, RunStatus::Failed);
        ASSERT_EQ(manifest.results.size(), 2u);
        EXPECT_EQ(manifest.results[0].shape[0], 2);
    }
    {
        Stage up, down;
        down.throws = true;
        Instances instances{{{"up", &up}, {"down", &down}}};
        CompositionRunner runner(instances.resolver());
        ASSERT_TRUE(runner.open(chain(), {}, message)) << message;
        EXPECT_EQ(runner.run(), RunStatus::Failed);
        EXPECT_EQ(runner.errors(), std::vector<std::string>{"the stage broke"});
    }
    {
        Stage up, down;
        down.problem = "the bed is above the water";
        Instances instances{{{"up", &up}, {"down", &down}}};
        CompositionRunner runner(instances.resolver());
        EXPECT_FALSE(runner.open(chain(), {}, message));
        EXPECT_EQ(message, "component 'down': the bed is above the water");
        EXPECT_EQ(runner.run(), RunStatus::Failed);
        EXPECT_EQ(up.updates, 0);
    }
}

TEST(CompositionRunnerTest, RefusesWhatItCannotRun)
{
    const auto refusal = [](const nlohmann::json &document) {
        Stage up, down;
        Instances instances{{{"up", &up}, {"down", &down}}};
        CompositionRunner runner(instances.resolver());
        runner.setOutputDirectory(artifactDir("refused"));
        std::string message;
        EXPECT_FALSE(runner.open(document, {}, message));
        return message;
    };
    auto unknown = chain();
    unknown["components"].push_back({{"id", "other"}});
    EXPECT_EQ(refusal(unknown), "Unknown component id \"other\" — the resolver returned no instance for it");

    EXPECT_EQ(refusal(chain({{"writers", {{{"type", "xlsx"}, {"path", "a.xlsx"}}}}})),
              "the writer of 'a.xlsx' (xlsx): no such writer type");
    EXPECT_EQ(refusal(chain({{"writers", {{{"type", "hdf5_ugrid"}, {"path", "a.h5"}}}}})),
              "the writer of 'a.h5' (hdf5_ugrid): no component has a mesh to record on");

    Instances none;
    CompositionRunner runner(none.resolver());
    std::string message;
    EXPECT_FALSE(runner.open(artifactDir("refused") / "missing.json", message));
    EXPECT_NE(message.find("missing.json"), std::string::npos) << message;
}

// Components on clocks of their own are recorded at their own times, and one
// whose clock stands still adds no second record of the same moment.
TEST(CompositionRunnerTest, RecordsEachComponentAtItsOwnTime)
{
    const auto dir = artifactDir("clocks");
    TimedStage fast(4, 0.25), slow(2, 1.0);
    Instances instances{{{"up", &fast}, {"down", &slow}}};
    CompositionRunner runner(instances.resolver());
    runner.setOutputDirectory(dir);
    std::vector<double> fractions;
    runner.setProgressCallback([&](const RunProgress &progress) {
        fractions.push_back(progress.fraction);
        return true;
    });
    std::string message;
    auto document = chain({{"writers", {{{"type", "csv"}, {"path", "results.csv"}}}},
                           {"run", {{"manifest", "run.json"}}}});
    ASSERT_TRUE(runner.open(document, {}, message)) << message;
    EXPECT_EQ(runner.run(), RunStatus::Completed);

    // After step 1: up at 0.25 of 1 day is behind down at 1 of 2 days.
    ASSERT_EQ(fractions.size(), 4u);
    EXPECT_DOUBLE_EQ(fractions[0], 0.25);
    EXPECT_DOUBLE_EQ(fractions[3], 1.0);

    std::map<std::string, int> times;
    std::istringstream rows(textOf(dir / "results.csv"));
    std::string row;
    std::getline(rows, row);
    while (std::getline(rows, row))
        ++times[row.substr(0, row.find(','))];
    EXPECT_EQ(times, (std::map<std::string, int>{
                         {"100.25", 1}, {"100.5", 1}, {"100.75", 1}, {"101", 2}, {"102", 1}}));

    IO::RunManifest manifest;
    ASSERT_TRUE(IO::RunManifest::read(dir / "run.json", manifest, message)) << message;
    ASSERT_EQ(manifest.results.size(), 2u);
    ASSERT_TRUE(manifest.results[0].time.has_value());
    EXPECT_EQ(manifest.results[0].time->units, "julian_day");
}

// A provider an argument is bound to runs while the document is applied. It
// supplies its value and is not stepped again.
TEST(CompositionRunnerTest, ABoundProviderIsNotSteppedAgain)
{
    Stage up, down;
    Instances instances{{{"up", &up}, {"down", &down}}};
    CompositionRunner runner(instances.resolver());
    auto document = chain();
    document["components"][1]["arguments"]["gain"] = {
        {"@from", {{"component", "up"}, {"output", "out"}}}};
    document.erase("connections");
    std::string message;
    ASSERT_TRUE(runner.open(document, {}, message)) << message;
    EXPECT_EQ(up.updates, 3);
    EXPECT_EQ(up.status(), CStatus::Finished);
    EXPECT_EQ(runner.run(), RunStatus::Completed);
    EXPECT_EQ(up.updates, 3);
    EXPECT_EQ(up.finishes, 1);
    EXPECT_DOUBLE_EQ((*down.out)[0], 2.0);
}

// A component read back from a recorded run supplies its values beside a live
// one and is not stepped.
TEST(CompositionRunnerTest, ARecordedComponentIsNotStepped)
{
    const auto dir = artifactDir("reopened");
    std::string message;
    {
        TimedStage up(3, 1.0), down(3, 1.0);
        Instances instances{{{"up", &up}, {"down", &down}}};
        CompositionRunner runner(instances.resolver());
        ASSERT_TRUE(runner.open(chain({{"writers", {{{"type", "csv"}, {"path", "results.csv"}}}},
                                       {"run", {{"manifest", "run.json"}}}}),
                                dir, message)) << message;
        ASSERT_EQ(runner.run(), RunStatus::Completed);
    }
    TimedStage down(3, 1.0);
    Instances instances{{{"down", &down}}};
    CompositionRunner runner(instances.resolver());
    auto document = chain();
    document.erase("connections"); // the recorded output has a time axis, the input none
    document["components"][0] = {
        {"id", "up"}, {"execution", {{"mode", "open"}, {"results", "run.json"}}}};
    ASSERT_TRUE(runner.open(document, dir, message)) << message;
    EXPECT_EQ(runner.run(), RunStatus::Completed);
    EXPECT_EQ(down.updates, 3);
    EXPECT_EQ(runner.workflow()->modelComponents(), std::vector<IModelComponent *>{&down});
    const auto outputs = runner.initializer().component("up")->outputs();
    ASSERT_EQ(outputs.size(), 1u);
    EXPECT_EQ(outputs[0]->shape(), (std::vector<int64_t>{3, 1}));
}

// ── Mesh writers ──────────────────────────────────────────────────────────

namespace {

//! Two sigma layers over two columns whose surface rises with the steps.
class RisingSigma final : public HydroCouple::Spatial::IVerticalCoordinate
{
public:
    void setStage(double stage)
    {
        m_profile = {stage, (stage - 4.0) / 2.0, -4.0, stage, (stage - 8.0) / 2.0, -8.0};
        ++m_epoch;
    }
    [[nodiscard]] HydroCouple::Spatial::VerticalCoordinateKind kind() const override
    {
        return HydroCouple::Spatial::VerticalCoordinateKind::Sigma;
    }
    [[nodiscard]] int64_t layerCount() const override { return 2; }
    [[nodiscard]] int64_t columnCount() const override { return 2; }
    [[nodiscard]] bool isTimeVarying() const override { return true; }
    [[nodiscard]] uint64_t geometryEpoch() const override { return m_epoch; }
    [[nodiscard]] double interfaceElevation(int64_t column, int64_t k) const override
    {
        return m_profile[static_cast<size_t>(column * 3 + k)];
    }
    [[nodiscard]] std::span<const double> interfaceElevations() const override
    {
        return m_profile;
    }

private:
    std::vector<double> m_profile = {0.0, -2.0, -4.0, 0.0, -4.0, -8.0};
    uint64_t            m_epoch   = 0;
};

//! A Stage's values on the faces of a two-triangle mesh.
class FaceOutput final
    : public Output1DDouble,
      public virtual HydroCouple::Spatial::IPolyhedralSurfaceComponentDataItem
{
public:
    FaceOutput(std::string_view id, Dimension *faces, ValueDefinition *quantity,
               IModelComponent *component, HydroCouple::Spatial::IPolyhedralSurface *surface)
        : Output1DDouble(id, faces, 2, quantity, component), m_faces(faces), m_surface(surface)
    {}
    [[nodiscard]] HydroCouple::Spatial::MeshLocation location() const override
    {
        return HydroCouple::Spatial::MeshLocation::Face;
    }
    [[nodiscard]] HydroCouple::Spatial::SpatialDataType meshDataType() const override
    {
        return HydroCouple::Spatial::SpatialDataType::Scalar;
    }
    [[nodiscard]] HydroCouple::Spatial::IPolyhedralSurface *polyhedralSurface() const override
    {
        return m_surface;
    }
    [[nodiscard]] IDimension *entityDimension() const override { return m_faces; }
    [[nodiscard]] HydroCouple::Spatial::VectorBasis vectorBasis() const override
    {
        return HydroCouple::Spatial::VectorBasis::Unknown;
    }

private:
    Dimension                                *m_faces;
    HydroCouple::Spatial::IPolyhedralSurface *m_surface;
};

IO::MeshDefinition twoTriangles()
{
    IO::MeshDefinition mesh;
    mesh.nodeX           = {0.0, 1.0, 1.0, 0.0};
    mesh.nodeY           = {0.0, 0.0, 1.0, 1.0};
    mesh.nodeZ           = {-4.0, -4.0, -8.0, -8.0};
    mesh.faceNodeOffsets = {0, 3, 6};
    mesh.faceNodes       = {0, 1, 3, 1, 2, 3};
    return mesh;
}

//! A Stage that also has a depth per face and, when asked, a temperature per layer.
class MeshStage final : public Stage
{
public:
    explicit MeshStage(bool layered = false)
        : m_layered(layered),
          m_surface(SDK::Spatial::polyhedralSurfaceFromMesh(twoTriangles()), twoTriangles())
    {}

    void update(const std::vector<IOutput *> &required = {}) override
    {
        Stage::update(required);
        for (int f = 0; f < 2; ++f)
        {
            (*m_depth)[f] = updates + 10.0 * f;
            if (m_temperature)
                for (int k = 0; k < 2; ++k)
                    (*m_temperature)(f, k) = updates + 10.0 * f + 100.0 * k;
        }
        m_sigma.setStage(0.5 * updates);
    }

protected:
    void createOutputs() override
    {
        Stage::createOutputs();
        m_depthQuantity.reset(Quantity::unitLess("Depth"));
        m_depthQuantity->setStandardName("sea_floor_depth_below_sea_surface");
        m_depth = new FaceOutput("depth", &m_faces, m_depthQuantity.get(), this, &m_surface);
        addOutput(m_depth);
        if (!m_layered)
            return;
        m_temperature = new SDK::Spatial::LayeredMeshOutput<double>(
            "temperature", &m_surface, &m_sigma, HydroCouple::Spatial::MeshLocation::Face,
            HydroCouple::Spatial::SpatialDataType::Scalar, 2, 2, m_depthQuantity.get(), this);
        addOutput(m_temperature);
    }

private:
    bool                                     m_layered;
    Dimension                                m_faces{"faces", "Faces"};
    std::unique_ptr<Quantity>                m_depthQuantity;
    SDK::Spatial::PolyhedralSurfaceAdapter   m_surface;
    RisingSigma                              m_sigma;
    FaceOutput                              *m_depth       = nullptr;
    SDK::Spatial::LayeredMeshOutput<double> *m_temperature = nullptr;
};

//! Every value of \p entry, through the SDK's own reader.
std::vector<double> valuesOf(const IO::RunManifest &manifest, const IO::ResultEntry &entry)
{
    std::string message;
    auto reader = IO::createResultReader(entry.format, message);
    EXPECT_TRUE(reader) << message;
    if (!reader || !reader->open(manifest.artifactPath(entry), message))
    {
        ADD_FAILURE() << message;
        return {};
    }
    std::vector<double>        values(static_cast<size_t>(entry.elementCount()));
    const std::vector<int64_t> start(entry.shape.size(), 0);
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

TEST(CompositionRunnerTest, RecordsAMeshComponentOnItsOwnMesh)
{
    const auto dir = artifactDir("mesh");
    std::vector<std::string> formats;
#ifdef HYDROCOUPLESDK_HAVE_NETCDF
    formats.push_back("netcdf_ugrid");
#endif
#ifdef HYDROCOUPLESDK_HAVE_HDF5
    formats.push_back("hdf5_ugrid");
#endif
    for (const auto &format : formats)
    {
        SCOPED_TRACE(format);
        Stage     up;
        MeshStage down;
        Instances instances{{{"up", &up}, {"down", &down}}};
        CompositionRunner runner(instances.resolver());
        runner.setOutputDirectory(dir);
        runner.setDefaultManifest(format + ".json");
        std::string message;
        const nlohmann::json writer = {
            {"type", format}, {"path", format + ".nc"},
            {"fields", {{{"item", "depth"}, {"units", "ft"}}}}};
        ASSERT_TRUE(runner.open(chain({{"writers", {writer}}}), {}, message)) << message;
        ASSERT_EQ(runner.run(), RunStatus::Completed);

        IO::RunManifest manifest;
        ASSERT_TRUE(IO::RunManifest::read(runner.manifestPath(), manifest, message)) << message;
        ASSERT_EQ(manifest.results.size(), 1u);
        const auto &depth = manifest.results[0];
        EXPECT_EQ(depth.componentId, "down");
        EXPECT_EQ(depth.itemId, "depth");
        EXPECT_EQ(valuesOf(manifest, depth), (std::vector<double>{1, 11, 2, 12, 3, 13}));
    }

#ifdef HYDROCOUPLESDK_HAVE_NETCDF
    int file = 0, variable = 0;
    ASSERT_EQ(nc_open((dir / "netcdf_ugrid.nc").string().c_str(), NC_NOWRITE, &file), NC_NOERR);
    ASSERT_EQ(nc_inq_varid(file, "depth", &variable), NC_NOERR);
    char units[8] = {}, standardName[64] = {};
    EXPECT_EQ(nc_get_att_text(file, variable, "units", units), NC_NOERR);
    EXPECT_EQ(nc_get_att_text(file, variable, "standard_name", standardName), NC_NOERR);
    nc_close(file);
    EXPECT_STREQ(units, "ft");
    EXPECT_STREQ(standardName, "sea_floor_depth_below_sea_surface");
#endif
}

// The runner's recorder, driven by a loop of one's own.
TEST(OutputRecorderTest, RecordsALoopOfOnesOwn)
{
    const auto dir = artifactDir("recorder");
    TimedStage fast(4, 0.25), slow(2, 1.0);
    std::string message;
    ASSERT_TRUE(fast.setInstanceId("fast", message) && slow.setInstanceId("slow", message));
    for (auto *stage : {&fast, &slow})
    {
        stage->initialize();
        (*stage->gain)[0] = 1.0;
        ASSERT_TRUE(stage->validate().empty());
        stage->prepare();
    }
    IO::OutputRecorder recorder({&fast, &slow}, dir, "mine");
    recorder.run().addComponent(&slow);
    recorder.run().addComponent(&fast);
    ASSERT_TRUE(recorder.open({{"csv", "results.csv", {}}}, message)) << message;
    for (int step = 0; step < 4; ++step)
    {
        fast.update();
        if (step % 2 == 1)
            slow.update();
        ASSERT_TRUE(recorder.record(message)) << message;
        ASSERT_TRUE(recorder.record(message)) << message; // nothing new to record
    }
    EXPECT_TRUE(recorder.close().empty());
    EXPECT_TRUE(recorder.manifestPath().empty());
    ASSERT_TRUE(recorder.writeManifest("run.json", RunStatus::Stopped, message)) << message;
    EXPECT_EQ(recorder.manifestPath(), dir / "run.json");

    IO::RunManifest manifest;
    ASSERT_TRUE(IO::RunManifest::read(dir / "run.json", manifest, message)) << message;
    EXPECT_EQ(manifest.id, "mine");
    EXPECT_EQ(manifest.status, RunStatus::Stopped);
    ASSERT_EQ(manifest.components.size(), 2u);
    EXPECT_EQ(manifest.components[0].id, "slow");
    const auto *fastOut = manifest.entry("fast", "out"), *slowOut = manifest.entry("slow", "out");
    ASSERT_TRUE(fastOut && slowOut);
    EXPECT_EQ(valuesOf(manifest, *fastOut), (std::vector<double>{1, 1, 1, 1}));
    // The slow stage is recorded where it starts, and then as it advances.
    EXPECT_EQ(slowOut->shape.front(), 3);
}

TEST(OutputRecorderTest, RefusesTwoComponentsOfOneId)
{
    Stage first, second; // both "stage.library", as a library names them
    IO::OutputRecorder recorder({&first, &second}, artifactDir("recorder-ids"));
    std::string message;
    EXPECT_FALSE(recorder.open({}, message));
    EXPECT_EQ(message, "two components have the id 'stage.library'");
}

#ifdef HYDROCOUPLESDK_HAVE_GEOPACKAGE
TEST(CompositionRunnerTest, DescribesTheVariablesOfAGeoPackage)
{
    const auto dir = artifactDir("geopackage");
    Stage up, down;
    Instances instances{{{"up", &up}, {"down", &down}}};
    CompositionRunner runner(instances.resolver());
    runner.setOutputDirectory(dir);
    std::string message;
    const nlohmann::json writer = {
        {"type", "geopackage"}, {"path", "results.gpkg"}, {"simulation", "flood"},
        {"fields", {{{"item", "out"}, {"units", "m3/s"}, {"description", "Flow out of the stage"}}}}};
    ASSERT_TRUE(runner.open(chain({{"writers", {writer}}}), {}, message)) << message;
    ASSERT_EQ(runner.run(), RunStatus::Completed);

    sqlite3 *db = nullptr;
    ASSERT_EQ(sqlite3_open((dir / "results.gpkg").string().c_str(), &db), SQLITE_OK);
    std::vector<std::string> cells;
    const auto read = [&](const char *query) {
        cells.clear();
        EXPECT_EQ(sqlite3_exec(
                      db, query,
                      [](void *into, int columns, char **row, char **) {
                          for (int i = 0; i < columns; ++i)
                              static_cast<std::vector<std::string> *>(into)->push_back(row[i]);
                          return 0;
                      },
                      &cells, nullptr),
                  SQLITE_OK);
        return cells;
    };
    // Both stages publish "out": each keeps values of its own.
    EXPECT_EQ(read("SELECT item_id, units, description FROM variables ORDER BY item_id"),
              (std::vector<std::string>{"down/out", "m3/s", "Flow out of the stage",
                                        "up/out", "m3/s", "Flow out of the stage"}));
    EXPECT_EQ(read("SELECT name FROM simulations"), std::vector<std::string>{"flood"});
    EXPECT_EQ(read("SELECT count(*) FROM result_timeseries"), std::vector<std::string>{"6"});
    sqlite3_close(db);
}

TEST(CompositionRunnerTest, AGeoPackageGivesBackEachComponentsValuesAndTimes)
{
    const auto dir = artifactDir("geopackage-clocks");
    TimedStage fast(4, 0.25), slow(2, 1.0);
    Instances instances{{{"up", &fast}, {"down", &slow}}};
    CompositionRunner runner(instances.resolver());
    runner.setOutputDirectory(dir);
    std::string message;
    auto document = chain({{"writers", {{{"type", "geopackage"}, {"path", "results.gpkg"}}}},
                           {"run", {{"manifest", "run.json"}}}});
    ASSERT_TRUE(runner.open(document, {}, message)) << message;
    ASSERT_EQ(runner.run(), RunStatus::Completed);

    IO::RunManifest manifest;
    ASSERT_TRUE(IO::RunManifest::read(dir / "run.json", manifest, message)) << message;
    ASSERT_EQ(manifest.results.size(), 2u);
    const auto timesOf = [&](const IO::ResultEntry &entry) {
        std::vector<double> times;
        auto reader = IO::createResultReader(entry.format, message);
        EXPECT_TRUE(reader->open(manifest.artifactPath(entry), message)) << message;
        EXPECT_TRUE(reader->readTimes(entry, times, message)) << message;
        return times;
    };
    const auto *up = manifest.entry("up", "out"), *down = manifest.entry("down", "out");
    ASSERT_TRUE(up && down);
    EXPECT_EQ(valuesOf(manifest, *up), (std::vector<double>{2, 2, 2, 2}));
    EXPECT_EQ(valuesOf(manifest, *down), (std::vector<double>{2.5, 2.5}));
    EXPECT_EQ(timesOf(*up), (std::vector<double>{100.25, 100.5, 100.75, 101}));
    EXPECT_EQ(timesOf(*down), (std::vector<double>{101, 102}));
}

TEST(CompositionRunnerTest, AGeoPackageKeepsTheShapeOfLayers)
{
    const auto dir = artifactDir("geopackage-layers");
    MeshStage up(true);
    Stage     down;
    Instances instances{{{"up", &up}, {"down", &down}}};
    CompositionRunner runner(instances.resolver());
    runner.setOutputDirectory(dir);
    runner.setDefaultManifest("run.json");
    std::string message;
    ASSERT_TRUE(runner.open(
        chain({{"writers", {{{"type", "geopackage"}, {"path", "results.gpkg"}}}}}), {}, message))
        << message;
    ASSERT_EQ(runner.run(), RunStatus::Completed);

    IO::RunManifest manifest;
    ASSERT_TRUE(IO::RunManifest::read(dir / "run.json", manifest, message)) << message;
    const auto *temperature = manifest.entry("up", "temperature");
    ASSERT_NE(temperature, nullptr);
    EXPECT_EQ(temperature->shape, (std::vector<int64_t>{3, 2, 2}));
    EXPECT_EQ(valuesOf(manifest, *temperature),
              (std::vector<double>{1, 101, 11, 111, 2, 102, 12, 112, 3, 103, 13, 113}));
}
#endif

#ifdef HYDROCOUPLESDK_HAVE_NETCDF
TEST(CompositionRunnerTest, RecordsLayersToNetCDF)
{
    const auto dir = artifactDir("layers");
    MeshStage  up(true), down;
    Instances  instances{{{"up", &up}, {"down", &down}}};
    nlohmann::json writer = {{"type", "netcdf_ugrid"}, {"path", "results.nc"}};
    std::string message;
    { // two meshes, and the block does not say which
        CompositionRunner runner(instances.resolver());
        runner.setOutputDirectory(dir);
        EXPECT_FALSE(runner.open(chain({{"writers", {writer}}}), {}, message));
        EXPECT_NE(message.find("several components have a mesh"), std::string::npos) << message;
    }
    MeshStage again(true), last;
    instances.byId = {{"up", &again}, {"down", &last}};
    writer["component"] = "up";
    CompositionRunner runner(instances.resolver());
    runner.setOutputDirectory(dir);
    runner.setDefaultManifest("run.json");
    ASSERT_TRUE(runner.open(chain({{"writers", {writer}}}), {}, message)) << message;
    ASSERT_EQ(runner.run(), RunStatus::Completed);

    IO::RunManifest manifest;
    ASSERT_TRUE(IO::RunManifest::read(dir / "run.json", manifest, message)) << message;
    const auto *temperature = manifest.entry("up", "temperature");
    ASSERT_NE(temperature, nullptr);
    EXPECT_EQ(temperature->shape, (std::vector<int64_t>{3, 2, 2}));
    EXPECT_EQ(valuesOf(manifest, *temperature),
              (std::vector<double>{1, 101, 11, 111, 2, 102, 12, 112, 3, 103, 13, 113}));
    EXPECT_NE(manifest.entry("up", "depth"), nullptr);
    EXPECT_EQ(manifest.entry("down", "depth"), nullptr);
}
#endif
