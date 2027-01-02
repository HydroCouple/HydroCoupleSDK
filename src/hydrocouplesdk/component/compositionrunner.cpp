// SPDX-License-Identifier: MIT
// Copyright (c) 2014-2026 Caleb Buahin

#include "stdafx.h"
#include "../io/pathtext.h"
#include "hydrocouplesdk/component/compositionrunner.h"

#include "hydrocouplesdk/component/pulldrivenworkflow.h"
#include "hydrocouplesdk/component/timesteppedworkflow.h"
#include "hydrocouplesdk/data/sdkadaptedoutputfactory.h"
#include "hydrocouplesdk/io/csvwriter.h"
#include "hydrocouplesdk/io/iothread.h"
#include "hydrocouplesdk/io/meshdefinition.h"
#include "hydrocouplesdk/io/snapshot.h"
#ifdef HYDROCOUPLESDK_HAVE_GEOPACKAGE
#include "hydrocouplesdk/io/geopackagewriter.h"
#endif
#ifdef HYDROCOUPLESDK_HAVE_HDF5
#include "hydrocouplesdk/io/hdf5ugridwriter.h"
#endif
#ifdef HYDROCOUPLESDK_HAVE_NETCDF
#include "hydrocouplesdk/io/netcdfugridwriter.h"
#endif

#include "hydrocouplespatial.h"
#include "hydrocoupletemporal.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <exception>
#include <map>
#include <set>
#include <utility>

namespace HydroCouple::SDK {

using ComponentStatus = HydroCouple::IModelComponent::ComponentStatus;
using WorkflowStatus  = HydroCouple::IWorkflowComponent::WorkflowStatus;

namespace {

//! Snapshots waiting for a writer before the run waits for it.
constexpr size_t kQueuedSnapshots = 32;

//! \p path as it is when absolute, else below \p directory.
std::filesystem::path resolved(const std::filesystem::path &path,
                               const std::filesystem::path &directory)
{
    return std::filesystem::absolute(directory / path).lexically_normal();
}

//! Whether the writers can record \p item: a fixed-width kind.
bool isRecordable(const HydroCouple::IComponentDataItem &item)
{
    const DataKind kind = item.dataKind();
    return kind != DataKind::String && kind != DataKind::Opaque &&
           kind != DataKind::Unknown;
}

//! The caption of the item's unit, or nothing.
std::string unitsOf(const HydroCouple::IComponentDataItem &item)
{
    const auto *quantity =
        dynamic_cast<const HydroCouple::IQuantity *>(item.valueDefinition());
    return quantity && quantity->unit() ? quantity->unit()->caption()
                                        : std::string();
}

//! How a writer describes an item: as the item does, or as the block's "fields" say.
struct FieldText
{
    std::string units;
    std::string standardName;
    std::string description;
};

FieldText textOf(const IO::WriterSpec &spec,
                 const HydroCouple::IComponentDataItem &item)
{
    FieldText text{unitsOf(item), {}, {}};
    if (const auto *definition = item.valueDefinition())
        text.standardName = definition->standardName();
    if (const auto fields = spec.config.find("fields");
        fields != spec.config.end() && fields->is_array())
    {
        for (const auto &field : *fields)
        {
            if (field.value("item", std::string()) != item.id())
                continue;
            text.units       = field.value("units", text.units);
            text.description = field.value("description", std::string());
        }
    }
    return text;
}

//! The component's mesh: that of its first output or argument on one.
const HydroCouple::Spatial::IPolyhedralSurface *
surfaceOf(const HydroCouple::IModelComponent &component)
{
    const auto on = [](const HydroCouple::IComponentDataItem *item) {
        const auto *spatial = dynamic_cast<
            const HydroCouple::Spatial::IPolyhedralSurfaceComponentDataItem *>(item);
        return spatial ? spatial->polyhedralSurface() : nullptr;
    };
    for (const auto *output : component.outputs())
        if (const auto *surface = on(output))
            return surface;
    for (const auto *argument : component.arguments())
        if (const auto *surface = on(argument))
            return surface;
    return nullptr;
}

//! The mesh of \p surface as the writers take it.
IO::MeshDefinition meshOf(const HydroCouple::Spatial::IPolyhedralSurface &surface)
{
    IO::MeshDefinition mesh;
    const HydroCouple::Spatial::IMeshView *view = surface.meshView();
    if (!view)
        return mesh;

    const auto copy = [](auto span) {
        return std::vector(span.begin(), span.end());
    };
    mesh.nodeX           = copy(view->nodeX());
    mesh.nodeY           = copy(view->nodeY());
    mesh.nodeZ           = copy(view->nodeZ());
    mesh.faceNodeOffsets = copy(view->faceNodeOffsets());
    mesh.faceNodes       = copy(view->faceNodes());

    // Edge e joins ends[2e] and ends[2e + 1].
    const auto ends = view->edgeNodes();
    for (size_t e = 0; e + 1 < ends.size(); e += 2)
        mesh.edgeNodes.push_back({ends[e], ends[e + 1]});
    return mesh;
}

//! The writers' location for the standard's; false for a volume.
bool locationOf(HydroCouple::Spatial::MeshLocation location,
                IO::MeshLocation &out)
{
    switch (location)
    {
        case HydroCouple::Spatial::MeshLocation::Node: out = IO::MeshLocation::Node; return true;
        case HydroCouple::Spatial::MeshLocation::Edge: out = IO::MeshLocation::Edge; return true;
        case HydroCouple::Spatial::MeshLocation::Face: out = IO::MeshLocation::Face; return true;
        default: return false;
    }
}

#ifdef HYDROCOUPLESDK_HAVE_NETCDF
/*!
 * \brief The sigma coordinate of \p vertical as the NetCDF writer takes it:
 *        0 at the surface to -1 at the bed, the same in every wet column.
 *
 * A column without water says nothing about the layers; when none has any,
 * they are taken as uniform.
 *
 * \return False, with \p message, for a coordinate one sigma distribution
 *         cannot describe.
 */
bool sigmaOf(const HydroCouple::Spatial::IVerticalCoordinate &vertical,
             int64_t faces, std::vector<double> &sigma,
             std::vector<double> &depth, std::vector<double> &surface,
             std::string &message)
{
    if (vertical.kind() != HydroCouple::Spatial::VerticalCoordinateKind::Sigma)
    {
        message = "its layers are not sigma layers, which is what "
                  "netcdf_ugrid records";
        return false;
    }

    const int64_t columns    = vertical.columnCount();
    const int64_t layers     = vertical.layerCount();
    const int64_t interfaces = layers + 1;
    const std::span<const double> z = vertical.interfaceElevations();
    if (columns != faces || layers < 1 ||
        static_cast<int64_t>(z.size()) != columns * interfaces)
    {
        message = "its layers do not fit its mesh";
        return false;
    }

    sigma.assign(static_cast<size_t>(interfaces), 0.0);
    depth.resize(static_cast<size_t>(columns));
    surface.resize(static_cast<size_t>(columns));
    bool found = false;
    for (int64_t c = 0; c < columns; ++c)
    {
        const double *column = z.data() + c * interfaces;
        const double top = column[0], bed = column[layers];
        surface[static_cast<size_t>(c)] = top;
        depth[static_cast<size_t>(c)]   = -bed;
        if (!(top > bed))
            continue;
        for (int64_t k = 0; k < interfaces; ++k)
        {
            const double s = (column[k] - top) / (top - bed);
            if (!found)
                sigma[static_cast<size_t>(k)] = s;
            else if (std::abs(sigma[static_cast<size_t>(k)] - s) > 1e-6)
            {
                message = "its layers are stretched differently from column "
                          "to column, so one sigma distribution cannot "
                          "describe them";
                return false;
            }
        }
        found = true;
    }
    if (!found)
        for (int64_t k = 0; k < interfaces; ++k)
            sigma[static_cast<size_t>(k)] =
                -static_cast<double>(k) / static_cast<double>(layers);
    return true;
}
#endif

/*!
 * \brief The component a UGRID writer records: the one its block names, else
 *        the only one with a mesh.
 */
HydroCouple::IModelComponent *
meshComponentFor(const IO::WriterSpec &spec,
                 const std::vector<HydroCouple::IModelComponent *> &components,
                 std::string &message)
{
    const std::string wanted = spec.config.value("component", std::string());
    std::vector<HydroCouple::IModelComponent *> found;
    for (auto *component : components)
        if ((wanted.empty() || component->id() == wanted) && surfaceOf(*component))
            found.push_back(component);

    if (found.size() == 1)
        return found.front();
    if (found.size() > 1)
        message = "several components have a mesh; name the one to record "
                  "with \"component\"";
    else if (wanted.empty())
        message = "no component has a mesh to record on";
    else
        message = "component '" + wanted + "' has no mesh to record on";
    return nullptr;
}

/*!
 * \brief The outputs of \p component that are scalars on \p surface: one
 *        value per node, edge or face.
 */
std::vector<std::pair<const HydroCouple::IOutput *, IO::MeshLocation>>
meshFields(const HydroCouple::IModelComponent &component,
           const HydroCouple::Spatial::IPolyhedralSurface *surface)
{
    std::vector<std::pair<const HydroCouple::IOutput *, IO::MeshLocation>> fields;
    for (const auto *output : component.outputs())
    {
        const auto *spatial = dynamic_cast<
            const HydroCouple::Spatial::IPolyhedralSurfaceComponentDataItem *>(output);
        IO::MeshLocation location = IO::MeshLocation::Face;
        if (spatial && spatial->polyhedralSurface() == surface &&
            isRecordable(*output) && output->shape().size() == 1 &&
            locationOf(spatial->location(), location))
            fields.emplace_back(output, location);
    }
    return fields;
}

#ifdef HYDROCOUPLESDK_HAVE_NETCDF
std::shared_ptr<IO::IOutputWriter>
netcdfWriter(const IO::WriterSpec &spec, const std::filesystem::path &path,
             const HydroCouple::IModelComponent &component, std::string &message)
{
    const auto *surface = surfaceOf(component);
    const IO::MeshDefinition mesh = meshOf(*surface);
    auto writer = std::make_shared<IO::NetCDFUGRIDWriter>(path, mesh);
    // Named, so the catalog attributes the fields to this component when
    // another has outputs of the same ids.
    writer->setComponentId(component.id());

    bool any = false;
    for (const auto &[output, location] : meshFields(component, surface))
    {
        const FieldText text = textOf(spec, *output);
        writer->addField(output->id(), location, text.units, text.standardName);
        any = true;
    }

    // A layered field is faces by layers, over one vertical coordinate.
    bool layered = false;
    for (const auto *output : component.outputs())
    {
        const auto *spatial = dynamic_cast<
            const HydroCouple::Spatial::IPolyhedralSurfaceComponentDataItem *>(output);
        const auto *layering =
            dynamic_cast<const HydroCouple::Spatial::ILayering *>(output);
        if (!spatial || spatial->polyhedralSurface() != surface || !layering ||
            !layering->verticalCoordinate() || !isRecordable(*output) ||
            output->shape().size() != 2 ||
            (spatial->location() != HydroCouple::Spatial::MeshLocation::Face &&
             spatial->location() != HydroCouple::Spatial::MeshLocation::Volume))
            continue;
        if (!layered)
        {
            std::vector<double> sigma, depth, level;
            if (!sigmaOf(*layering->verticalCoordinate(), mesh.faceCount(),
                         sigma, depth, level, message))
            {
                message = "component '" + component.id() + "': " + message;
                return nullptr;
            }
            writer->setVerticalCoordinate(std::move(sigma), std::move(depth),
                                          std::move(level));
            layered = true;
        }
        const FieldText text = textOf(spec, *output);
        writer->addLayeredField(output->id(), text.units, text.standardName);
        any = true;
    }
    if (any)
        return writer;
    message = "no output of '" + component.id() + "' is a scalar on its mesh";
    return nullptr;
}
#endif

#ifdef HYDROCOUPLESDK_HAVE_HDF5
std::shared_ptr<IO::IOutputWriter>
hdf5Writer(const IO::WriterSpec &spec, const std::filesystem::path &path,
           const HydroCouple::IModelComponent &component, std::string &message)
{
    const auto *surface = surfaceOf(component);
    const auto fields   = meshFields(component, surface);
    if (fields.empty())
    {
        message = "no output of '" + component.id() +
                  "' has one value per node, edge or face of its mesh";
        return nullptr;
    }
    auto writer = std::make_shared<IO::HDF5UGRIDWriter>(path, meshOf(*surface));
    for (const auto &[output, location] : fields)
    {
        const FieldText text = textOf(spec, *output);
        writer->addField(output->id(), location, text.units, text.standardName);
    }
    return writer;
}
#endif

//! The ids of the outputs that two or more components publish. Components
//! recorded at times of their own are never together in a snapshot, which is
//! where the writers look for such ids.
std::set<std::string>
sharedIds(const std::vector<HydroCouple::IModelComponent *> &components)
{
    std::set<std::string> seen, shared;
    for (const auto *component : components)
        for (const auto *output : component->outputs())
            if (isRecordable(*output) && !seen.insert(output->id()).second)
                shared.insert(output->id());
    return shared;
}

#ifdef HYDROCOUPLESDK_HAVE_GEOPACKAGE
std::shared_ptr<IO::IOutputWriter>
geopackageWriter(const IO::WriterSpec &spec, const std::filesystem::path &path,
                 const std::vector<HydroCouple::IModelComponent *> &components)
{
    auto writer = std::make_shared<IO::GeoPackageWriter>(
        path, spec.config.value("simulation", std::string("simulation")));
    const auto shared = sharedIds(components);
    for (const auto &id : shared)
        writer->separateComponents(id);
    for (const auto *component : components)
        for (const auto *output : component->outputs())
            if (isRecordable(*output))
            {
                const FieldText text = textOf(spec, *output);
                writer->addField(shared.count(output->id()) != 0
                                     ? component->id() + "/" + output->id()
                                     : output->id(),
                                 text.units, text.description);
            }
    return writer;
}
#endif

/*!
 * \brief Builds the writer of one \c writers[] block.
 *
 * \param[out] bound   Set to the id of the component a UGRID writer records;
 *                     left empty for a writer that takes every component.
 * \param[out] message Why there is no writer.
 */
std::shared_ptr<IO::IOutputWriter>
makeWriter(const IO::WriterSpec &spec, const std::filesystem::path &directory,
           const std::vector<HydroCouple::IModelComponent *> &components,
           std::string &bound, std::string &message)
{
    const std::filesystem::path path = resolved(IO::pathOfUtf8(spec.path), directory);
    std::filesystem::create_directories(path.parent_path());

    if (spec.type == "csv")
    {
        auto writer = std::make_shared<IO::CSVWriter>(path);
        for (const auto &id : sharedIds(components))
            writer->separateComponents(id);
        return writer;
    }

#ifdef HYDROCOUPLESDK_HAVE_GEOPACKAGE
    if (spec.type == "geopackage")
        return geopackageWriter(spec, path, components);
#endif

    if (spec.type != "netcdf_ugrid" && spec.type != "hdf5_ugrid")
    {
        message = spec.type == "geopackage"
                      ? "this SDK was built without GeoPackage"
                      : "no such writer type";
        return nullptr;
    }

    const auto *component = meshComponentFor(spec, components, message);
    if (!component)
        return nullptr;
    bound = component->id();
#ifdef HYDROCOUPLESDK_HAVE_NETCDF
    if (spec.type == "netcdf_ugrid")
        return netcdfWriter(spec, path, *component, message);
#endif
#ifdef HYDROCOUPLESDK_HAVE_HDF5
    if (spec.type == "hdf5_ugrid")
        return hdf5Writer(spec, path, *component, message);
#endif
    message = spec.type == "netcdf_ugrid" ? "this SDK was built without NetCDF"
                                          : "this SDK was built without HDF5";
    return nullptr;
}

//! The Julian day \p component has reached; NaN when it has no clock.
double timeOf(const HydroCouple::IModelComponent &component)
{
    const auto *timed =
        dynamic_cast<const HydroCouple::Temporal::ITimeModelComponent *>(&component);
    return timed && timed->currentDateTime()
               ? timed->currentDateTime()->julianDay()
               : std::numeric_limits<double>::quiet_NaN();
}

} // namespace

/*!
 * \brief The composition, its writers and the record of the run.
 *
 * Members are destroyed in reverse order: the writers' threads first, then
 * the workflow, then the initializer with its adapted outputs.
 */
struct CompositionRunner::Impl
{
    ComponentResolver         resolver;
    std::filesystem::path     outputDirectory;
    std::filesystem::path     defaultManifest;
    ProgressCallback          callback;
    std::chrono::milliseconds interval{};

    std::map<std::string, HydroCouple::IModelComponent *> instances; //!< Answers of the resolver.
    std::filesystem::path documentDirectory;
    std::string           identityProblem; //!< Why an instance could not take its id.

    IO::ModelInitializer                       initializer;
    std::unique_ptr<AbstractWorkflowComponent> workflow;
    std::vector<HydroCouple::IModelComponent *> components; //!< The components being stepped.
    bool hasClocks = false; //!< Every stepped component reports a time.

    std::unique_ptr<IO::RunRecorder> recorder;
    std::map<std::string, std::unique_ptr<IO::IOThread>> writers; //!< By the component they take; "" takes all.
    std::map<const HydroCouple::IModelComponent *, double> recordedAt;
    std::filesystem::path manifest; //!< Where the manifest goes.
    std::filesystem::path written;  //!< Where it went.

    int                      steps    = 0;
    bool                     used     = false; //!< open() was called.
    bool                     opened   = false; //!< open() succeeded.
    bool                     finished = false;
    bool                     failed   = false;
    std::atomic<bool>        stop{false};
    std::vector<std::string> errors;

    explicit Impl(ComponentResolver instanceOf)
        : resolver(std::move(instanceOf)),
          initializer([this](const std::string &id) { return resolve(id); })
    {
        initializer.setAdapterFactoryResolver(
            []() -> std::vector<HydroCouple::IAdaptedOutputFactory *> {
                return {SdkAdaptedOutputFactory::instance()};
            });
    }

    void fail(const std::string &message)
    {
        failed = true;
        errors.push_back(message);
    }

    //! Takes over what the components and the workflow reported of \p severity or worse.
    void collectErrors(ErrorEntry::Severity severity)
    {
        const auto add = [&](const std::string &who, const std::vector<ErrorEntry> &entries) {
            for (const auto &entry : entries)
            {
                if (entry.severity < severity)
                    continue;
                const std::string text = who + entry.message;
                if (std::find(errors.begin(), errors.end(), text) == errors.end())
                    errors.push_back(text);
                failed = true;
            }
        };
        for (const auto &[id, component] : instances)
            if (component)
                add("component '" + id + "': ", component->errors());
        if (workflow)
            add({}, workflow->errors());
    }

    //! The errors as one message.
    [[nodiscard]] std::string joined() const
    {
        std::string text;
        for (const auto &error : errors)
            text += (text.empty() ? "" : "; ") + error;
        return text;
    }

    HydroCouple::IModelComponent *resolve(const std::string &id)
    {
        if (const auto known = instances.find(id); known != instances.end())
            return known->second;
        HydroCouple::IModelComponent *component = resolver ? resolver(id) : nullptr;
        instances.emplace(id, component);
        if (component)
            (void)initializer.adopt(*component, id, identityProblem);
        return component;
    }

    bool start(const std::filesystem::path &document, std::string &message)
    {
        const IO::CompositionSpec &spec = initializer.spec();
        for (const auto &block : spec.components)
        {
            auto *component = initializer.component(block.id);
            if (component && component->status() != ComponentStatus::Finished)
                components.push_back(component);
        }
        hasClocks = std::all_of(components.begin(), components.end(), [](const auto *component) {
            return dynamic_cast<const HydroCouple::Temporal::ITimeModelComponent *>(component);
        });

        if (!makeWorkflow(spec.workflow, message))
            return false;

        workflow->initialize();
        if (workflow->status() == WorkflowStatus::Initialized)
            for (const auto &problem : workflow->validate())
                errors.push_back(problem);
        if (workflow->status() == WorkflowStatus::Validated)
            workflow->prepare();
        if (workflow->status() != WorkflowStatus::Prepared)
        {
            collectErrors(ErrorEntry::Severity::Error);
            failed  = true;
            message = errors.empty() ? "the composition could not be prepared" : joined();
            return false;
        }
        return makeWriters(spec, document, message);
    }

    bool makeWorkflow(const IO::WorkflowSpec &spec, std::string &message)
    {
        if (spec.strategy == IO::WorkflowStrategy::PullDriven)
        {
            auto pull = std::make_unique<PullDrivenWorkflow>(spec.id);
            auto *component = initializer.component(spec.triggerComponent);
            HydroCouple::IInput *trigger = nullptr;
            if (component)
                for (auto *input : component->inputs())
                    if (input->id() == spec.triggerInput)
                        trigger = input;
            if (!trigger)
            {
                message = "component '" + spec.triggerComponent +
                          "' has no input '" + spec.triggerInput +
                          "' to trigger the workflow";
                return false;
            }
            pull->setTrigger(trigger);
            workflow = std::move(pull);
        }
        else
        {
            auto stepped = std::make_unique<TimeSteppedWorkflow>(spec.id);
            stepped->setIterationsPerGroup(spec.iterationsPerGroup);
            workflow = std::move(stepped);
        }
        for (auto *component : components)
            if (!workflow->addModelComponent(component, nullptr, &message))
                return false;
        return true;
    }

    //! Opens the writers; the components give their meshes once prepared.
    bool makeWriters(const IO::CompositionSpec &spec,
                     const std::filesystem::path &document, std::string &message)
    {
        const std::filesystem::path directory =
            outputDirectory.empty() ? documentDirectory : outputDirectory;
        manifest = spec.runManifest.empty() ? defaultManifest
                                            : IO::pathOfUtf8(spec.runManifest);
        if (!manifest.empty())
            manifest = resolved(manifest, directory);

        recorder = std::make_unique<IO::RunRecorder>(spec.metadata.id);
        recorder->setCaption(spec.metadata.caption);
        recorder->setComposition(document, spec.toJson(), true);
        for (const auto &block : spec.components)
            if (auto *component = initializer.component(block.id))
                recorder->addComponent(component);

        for (const auto &block : spec.writers)
        {
            std::string bound;
            auto writer = makeWriter(block, directory, components, bound, message);
            if (!writer)
            {
                message = "the writer of '" + block.path + "' (" + block.type +
                          "): " + message;
                return false;
            }
            if (auto *csv = dynamic_cast<IO::CSVWriter *>(writer.get()))
                csv->setTimeUnits(hasClocks ? "julian_day" : "step_index");
            auto &thread = writers[bound];
            if (!thread)
                thread = std::make_unique<IO::IOThread>(kQueuedSnapshots);
            thread->addWriter(writer);
            recorder->addWriter(writer);
        }
        for (auto &[bound, thread] : writers)
            if (!thread->start())
            {
                message = "a writer could not start: " + thread->errorMessage();
                return false;
            }
        return true;
    }

    //! Sends what each component now holds to the writers, at its own time.
    void record()
    {
        if (writers.empty())
            return;

        // Components at the same time share a snapshot: a CSV file tells two
        // with outputs of one id apart only when it sees them together.
        std::map<double, std::vector<HydroCouple::IModelComponent *>> due;
        for (auto *component : components)
        {
            double time = steps;
            if (hasClocks)
            {
                time = timeOf(*component);
                if (!std::isfinite(time))
                {
                    fail("component '" + component->id() +
                         "' reports no valid time to record it at");
                    return;
                }
                const auto last = recordedAt.find(component);
                if (last != recordedAt.end() && last->second == time)
                    continue;
                recordedAt[component] = time;
            }
            due[time].push_back(component);
        }

        std::string message;
        for (auto &[bound, thread] : writers)
            for (const auto &[time, group] : due)
            {
                IO::Snapshot snapshot(time);
                for (auto *component : group)
                {
                    if (!bound.empty() && bound != component->id())
                        continue;
                    for (const auto *output : component->outputs())
                        if (isRecordable(*output) &&
                            (!snapshot.capture(*output, message) ||
                             !snapshot.captureGeometry(*output, message)))
                        {
                            fail("recording '" + output->id() + "' of '" +
                                 component->id() + "': " + message);
                            return;
                        }
                }
                if (!snapshot.fields().empty() && !thread->enqueue(std::move(snapshot)))
                {
                    fail("writing failed: " + thread->errorMessage());
                    return;
                }
            }
    }

    //! Whether every component came to its end, which a run stopped early does not.
    [[nodiscard]] bool isDone() const
    {
        return std::all_of(components.begin(), components.end(), [](const auto *component) {
            return component->status() == ComponentStatus::Done ||
                   component->status() == ComponentStatus::Finished;
        });
    }

    bool step()
    {
        if (!opened || finished || failed)
            return false;
        const WorkflowStatus before = workflow->status();
        const int cap = initializer.spec().workflow.maxSteps;
        if ((before != WorkflowStatus::Prepared && before != WorkflowStatus::Updated) ||
            (cap > 0 && steps >= cap) || stop)
            return false;
        try
        {
            workflow->update();
            if (workflow->status() == WorkflowStatus::Failed)
            {
                collectErrors(ErrorEntry::Severity::Error);
                failed = true;
                return false;
            }
            ++steps;
            record();
        }
        catch (const std::exception &error)
        {
            fail(error.what());
        }
        return !failed && !stop && workflow->status() == WorkflowStatus::Updated &&
               (cap == 0 || steps < cap);
    }
};

CompositionRunner::CompositionRunner(ComponentResolver resolver)
    : m_impl(std::make_unique<Impl>(std::move(resolver)))
{
}

CompositionRunner::~CompositionRunner()
{
    m_impl->writers.clear();
    try
    {
        m_impl->initializer.disconnect();
    }
    catch (const std::exception &)
    {
        // A component that refuses goes away all the same.
    }
}

void CompositionRunner::setOutputDirectory(std::filesystem::path directory)
{
    m_impl->outputDirectory = std::move(directory);
}

void CompositionRunner::setDefaultManifest(std::filesystem::path path)
{
    m_impl->defaultManifest = std::move(path);
}

void CompositionRunner::setProgressCallback(ProgressCallback callback,
                                            std::chrono::milliseconds interval)
{
    m_impl->callback = std::move(callback);
    m_impl->interval = interval;
}

bool CompositionRunner::open(const std::filesystem::path &document,
                             std::string &message)
{
    return openWith(
        document.parent_path().empty() ? std::filesystem::path(".") : document.parent_path(),
        document,
        [&](std::string &why) { return m_impl->initializer.initializeFromFile(document, why); },
        message);
}

bool CompositionRunner::open(const nlohmann::json &document,
                             const std::filesystem::path &directory,
                             std::string &message)
{
    return openWith(
        directory.empty() ? std::filesystem::path(".") : directory, {},
        [&](std::string &why) {
            m_impl->initializer.setDocumentDirectory(m_impl->documentDirectory);
            return m_impl->initializer.initialize(document, why);
        },
        message);
}

bool CompositionRunner::openWith(
    const std::filesystem::path &directory, const std::filesystem::path &document,
    const std::function<bool(std::string &)> &initialize, std::string &message)
{
    Impl &run = *m_impl;
    if (run.used)
    {
        message = "this runner has opened a composition already";
        return false;
    }
    run.used = true;
    message.clear();
    try
    {
        run.documentDirectory = std::filesystem::absolute(directory).lexically_normal();
        if (!initialize(message))
        {
            run.collectErrors(ErrorEntry::Severity::Error);
            if (!run.errors.empty())
                message += ": " + run.joined();
        }
        else
            run.opened = run.identityProblem.empty() && run.start(document, message);
        if (!run.identityProblem.empty())
            message = run.identityProblem;
    }
    catch (const std::exception &error)
    {
        message    = error.what();
        run.opened = false;
    }
    if (!run.opened)
    {
        run.failed = true;
        run.errors = {message};
    }
    return run.opened;
}

bool CompositionRunner::step()
{
    return m_impl->step();
}

IO::RunStatus CompositionRunner::run()
{
    Impl &run = *m_impl;
    std::exception_ptr thrown;
    auto next = std::chrono::steady_clock::now() + run.interval;
    for (bool more = run.opened && !run.finished; more;)
    {
        more = run.step();
        if (!run.callback || run.failed)
            continue;
        const auto now = std::chrono::steady_clock::now();
        if (more && now < next)
            continue;
        next = now + run.interval;
        try
        {
            if (!run.callback(progress()) && more)
            {
                run.stop = true;
                more     = false;
            }
        }
        catch (...)
        {
            thrown = std::current_exception();
            if (more)
                run.stop = true;
            more = false;
        }
    }
    const IO::RunStatus status = finish();
    if (thrown)
        std::rethrow_exception(thrown);
    return status;
}

IO::RunStatus CompositionRunner::finish()
{
    Impl &run = *m_impl;
    if (run.opened && !run.finished)
    {
        run.finished    = true;
        const bool done = run.isDone();
        try
        {
            run.workflow->finish();
        }
        catch (const std::exception &error)
        {
            run.fail(error.what());
        }
        run.collectErrors(ErrorEntry::Severity::Fatal);

        // A writer's catalog is complete only once its thread has ended.
        for (auto &[bound, thread] : run.writers)
        {
            thread->finish();
            if (thread->errorCode() != 0)
            {
                const std::string message = "writing failed: " + thread->errorMessage();
                if (std::find(run.errors.begin(), run.errors.end(), message) == run.errors.end())
                    run.fail(message);
            }
        }
        run.stop = !done;
        if (!run.manifest.empty())
        {
            std::string message;
            if (run.recorder->finishToFile(run.manifest, message, status()))
                run.written = run.manifest;
            else
                run.fail("the run manifest could not be written: " + message);
        }
    }
    return status();
}

IO::RunStatus CompositionRunner::status() const noexcept
{
    if (m_impl->failed || !m_impl->opened)
        return IO::RunStatus::Failed;
    return m_impl->stop ? IO::RunStatus::Stopped : IO::RunStatus::Completed;
}

void CompositionRunner::requestStop()
{
    m_impl->stop = true;
}

int CompositionRunner::stepCount() const noexcept
{
    return m_impl->steps;
}

RunProgress CompositionRunner::progress() const
{
    RunProgress progress;
    progress.step = m_impl->steps;
    for (const auto *component : m_impl->components)
    {
        const double time = timeOf(*component);
        if (!std::isfinite(time) || (std::isfinite(progress.time) && time >= progress.time))
            continue;
        progress.time     = time;
        progress.fraction = std::numeric_limits<double>::quiet_NaN();
        const auto *period =
            dynamic_cast<const HydroCouple::Temporal::ITimeModelComponent *>(component)
                ->simulationPeriod();
        if (period && period->duration() > 0.0)
            progress.fraction = std::clamp(
                (time - period->julianDay()) / period->duration(), 0.0, 1.0);
    }
    return progress;
}

const std::vector<std::string> &CompositionRunner::errors() const noexcept
{
    return m_impl->errors;
}

const std::filesystem::path &CompositionRunner::manifestPath() const noexcept
{
    return m_impl->written;
}

const IO::ModelInitializer &CompositionRunner::initializer() const noexcept
{
    return m_impl->initializer;
}

AbstractWorkflowComponent *CompositionRunner::workflow() const noexcept
{
    return m_impl->workflow.get();
}

} // namespace HydroCouple::SDK
