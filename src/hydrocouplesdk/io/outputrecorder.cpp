// SPDX-License-Identifier: MIT
// Copyright (c) 2014-2026 Caleb Buahin

#include "stdafx.h"
#include "pathtext.h"
#include "hydrocouplesdk/io/outputrecorder.h"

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
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <utility>

namespace HydroCouple::SDK::IO {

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

FieldText textOf(const WriterSpec &spec,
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
MeshDefinition meshOf(const HydroCouple::Spatial::IPolyhedralSurface &surface)
{
    MeshDefinition mesh;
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
                MeshLocation &out)
{
    switch (location)
    {
        case HydroCouple::Spatial::MeshLocation::Node: out = MeshLocation::Node; return true;
        case HydroCouple::Spatial::MeshLocation::Edge: out = MeshLocation::Edge; return true;
        case HydroCouple::Spatial::MeshLocation::Face: out = MeshLocation::Face; return true;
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
meshComponentFor(const WriterSpec &spec,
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
std::vector<std::pair<const HydroCouple::IOutput *, MeshLocation>>
meshFields(const HydroCouple::IModelComponent &component,
           const HydroCouple::Spatial::IPolyhedralSurface *surface)
{
    std::vector<std::pair<const HydroCouple::IOutput *, MeshLocation>> fields;
    for (const auto *output : component.outputs())
    {
        const auto *spatial = dynamic_cast<
            const HydroCouple::Spatial::IPolyhedralSurfaceComponentDataItem *>(output);
        MeshLocation location = MeshLocation::Face;
        if (spatial && spatial->polyhedralSurface() == surface &&
            isRecordable(*output) && output->shape().size() == 1 &&
            locationOf(spatial->location(), location))
            fields.emplace_back(output, location);
    }
    return fields;
}

#ifdef HYDROCOUPLESDK_HAVE_NETCDF
std::shared_ptr<IOutputWriter>
netcdfWriter(const WriterSpec &spec, const std::filesystem::path &path,
             const HydroCouple::IModelComponent &component, std::string &message)
{
    const auto *surface = surfaceOf(component);
    const MeshDefinition mesh = meshOf(*surface);
    auto writer = std::make_shared<NetCDFUGRIDWriter>(path, mesh);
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
std::shared_ptr<IOutputWriter>
hdf5Writer(const WriterSpec &spec, const std::filesystem::path &path,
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
    auto writer = std::make_shared<HDF5UGRIDWriter>(path, meshOf(*surface));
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
std::shared_ptr<IOutputWriter>
geopackageWriter(const WriterSpec &spec, const std::filesystem::path &path,
                 const std::vector<HydroCouple::IModelComponent *> &components)
{
    auto writer = std::make_shared<GeoPackageWriter>(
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
std::shared_ptr<IOutputWriter>
makeWriter(const WriterSpec &spec, const std::filesystem::path &directory,
           const std::vector<HydroCouple::IModelComponent *> &components,
           std::string &bound, std::string &message)
{
    const std::filesystem::path path = resolved(pathOfUtf8(spec.path), directory);
    std::filesystem::create_directories(path.parent_path());

    if (spec.type == "csv")
    {
        auto writer = std::make_shared<CSVWriter>(path);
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

} // namespace

/*!
 * \brief The writers' threads, and what they have been given.
 *
 * The threads are destroyed first, which ends them; the writers' catalogs
 * stay with the recorder.
 */
struct OutputRecorder::Impl
{
    std::vector<HydroCouple::IModelComponent *> components;
    std::filesystem::path directory;
    std::filesystem::path manifest; //!< Where the manifest went.
    RunRecorder           run;
    bool                  hasClocks = false; //!< Every component reports a time.
    int                   records   = 0;     //!< Calls of record().
    std::map<const HydroCouple::IModelComponent *, double> recordedAt;
    std::map<std::string, std::unique_ptr<IOThread>> writers; //!< By the component they take; "" takes all.

    Impl(std::vector<HydroCouple::IModelComponent *> recorded,
         std::filesystem::path base, std::string id)
        : components(std::move(recorded)), directory(std::move(base)),
          run(std::move(id)),
          hasClocks(std::all_of(components.begin(), components.end(),
                                [](const auto *component) {
                                    return dynamic_cast<const HydroCouple::Temporal::
                                                            ITimeModelComponent *>(component);
                                }))
    {
    }
};

OutputRecorder::OutputRecorder(std::vector<HydroCouple::IModelComponent *> components,
                               std::filesystem::path directory, std::string runId)
    : m_impl(std::make_unique<Impl>(std::move(components), std::move(directory),
                                    std::move(runId)))
{
}

OutputRecorder::~OutputRecorder() = default;

RunRecorder &OutputRecorder::run() noexcept
{
    return m_impl->run;
}

bool OutputRecorder::open(const std::vector<WriterSpec> &writers, std::string &message)
{
    // The files and the manifest tell components apart by their ids alone.
    std::set<std::string> ids;
    for (const auto *component : m_impl->components)
        if (!ids.insert(component->id()).second)
        {
            message = "two components have the id '" + component->id() + "'";
            return false;
        }
    for (const auto &block : writers)
    {
        std::string bound;
        auto writer = makeWriter(block, m_impl->directory, m_impl->components, bound, message);
        if (!writer)
        {
            message = "the writer of '" + block.path + "' (" + block.type + "): " + message;
            return false;
        }
        if (auto *csv = dynamic_cast<CSVWriter *>(writer.get()))
            csv->setTimeUnits(m_impl->hasClocks ? "julian_day" : "step_index");
        auto &thread = m_impl->writers[bound];
        if (!thread)
            thread = std::make_unique<IOThread>(kQueuedSnapshots);
        thread->addWriter(writer);
        m_impl->run.addWriter(writer);
    }
    for (auto &[bound, thread] : m_impl->writers)
        if (!thread->start())
        {
            message = "a writer could not start: " + thread->errorMessage();
            return false;
        }
    message.clear();
    return true;
}

bool OutputRecorder::record(std::string &message)
{
    message.clear();
    ++m_impl->records;
    if (m_impl->writers.empty())
        return true;

    // Components at the same time share a snapshot: a CSV file tells two
    // with outputs of one id apart only when it sees them together.
    std::map<double, std::vector<HydroCouple::IModelComponent *>> due;
    for (auto *component : m_impl->components)
    {
        double time = m_impl->records;
        if (m_impl->hasClocks)
        {
            time = timeOf(*component);
            if (!std::isfinite(time))
            {
                message = "component '" + component->id() +
                          "' reports no valid time to record it at";
                return false;
            }
            const auto last = m_impl->recordedAt.find(component);
            if (last != m_impl->recordedAt.end() && last->second == time)
                continue;
            m_impl->recordedAt[component] = time;
        }
        due[time].push_back(component);
    }

    for (auto &[bound, thread] : m_impl->writers)
        for (const auto &[time, group] : due)
        {
            Snapshot snapshot(time);
            for (auto *component : group)
            {
                if (!bound.empty() && bound != component->id())
                    continue;
                for (const auto *output : component->outputs())
                    if (isRecordable(*output) &&
                        (!snapshot.capture(*output, message) ||
                         !snapshot.captureGeometry(*output, message)))
                    {
                        message = "recording '" + output->id() + "' of '" +
                                  component->id() + "': " + message;
                        return false;
                    }
            }
            if (!snapshot.fields().empty() && !thread->enqueue(std::move(snapshot)))
            {
                message = "writing failed: " + thread->errorMessage();
                return false;
            }
        }
    return true;
}

std::vector<std::string> OutputRecorder::close()
{
    std::vector<std::string> problems;
    for (auto &[bound, thread] : m_impl->writers)
    {
        thread->finish();
        if (thread->errorCode() != 0)
            problems.push_back("writing failed: " + thread->errorMessage());
    }
    return problems;
}

bool OutputRecorder::writeManifest(const std::filesystem::path &path, RunStatus status,
                                   std::string &message)
{
    const std::filesystem::path file = resolved(path, m_impl->directory);
    if (!m_impl->run.finishToFile(file, message, status))
    {
        message = "the run manifest could not be written: " + message;
        return false;
    }
    m_impl->manifest = file;
    return true;
}

const std::filesystem::path &OutputRecorder::manifestPath() const noexcept
{
    return m_impl->manifest;
}

double OutputRecorder::timeOf(const HydroCouple::IModelComponent &component)
{
    const auto *timed =
        dynamic_cast<const HydroCouple::Temporal::ITimeModelComponent *>(&component);
    return timed && timed->currentDateTime()
               ? timed->currentDateTime()->julianDay()
               : std::numeric_limits<double>::quiet_NaN();
}

} // namespace HydroCouple::SDK::IO
