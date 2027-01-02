// SPDX-License-Identifier: MIT
// Copyright (c) 2014-2026 Caleb Buahin
//
// A component on a mesh of two triangles, for three hourly steps: a depth and
// a count per face, and a temperature per face and layer under a surface that
// rises. At step n: depth = n + 10 face, count = n + face, temperature =
// n + 10 face + 100 layer, surface = n / 2.

#include "hydrocouplesdk/component/abstractmodelcomponent.h"
#include "hydrocouplesdk/component/abstractmodelcomponentinfo.h"
#include "hydrocouplesdk/componentabi.h"
#include "hydrocouplesdk/core/dimension.h"
#include "hydrocouplesdk/core/valuedefinition.h"
#include "hydrocouplesdk/data/exchangeitems1d.h"
#include "hydrocouplesdk/io/meshdefinition.h"
#include "hydrocouplesdk/spatial/layeredmeshexchangeitems.h"
#include "hydrocouplesdk/spatial/meshadapters.h"
#include "hydrocouplesdk/temporal/timedata.h"
#include "hydrocouplespatial.h"
#include "hydrocoupletemporal.h"

#include <memory>
#include <span>
#include <string>
#include <vector>

using namespace HydroCouple;
using namespace HydroCouple::SDK;
namespace HS = HydroCouple::Spatial;

namespace {

constexpr int    kFaces = 2, kLayers = 2, kSteps = 3;
constexpr double kStart = 2461000.5;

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

//! Two layers of equal height over beds at -4 and -8.
class Layers final : public HS::IVerticalCoordinate
{
public:
    void setSurface(double z)
    {
        m_z = {z, (z - 4.0) / 2.0, -4.0, z, (z - 8.0) / 2.0, -8.0};
        ++m_epoch;
    }
    [[nodiscard]] HS::VerticalCoordinateKind kind() const override
    {
        return HS::VerticalCoordinateKind::Sigma;
    }
    [[nodiscard]] int64_t layerCount() const override { return kLayers; }
    [[nodiscard]] int64_t columnCount() const override { return kFaces; }
    [[nodiscard]] bool isTimeVarying() const override { return true; }
    [[nodiscard]] uint64_t geometryEpoch() const override { return m_epoch; }
    [[nodiscard]] double interfaceElevation(int64_t column, int64_t k) const override
    {
        return m_z[static_cast<size_t>(column * (kLayers + 1) + k)];
    }
    [[nodiscard]] std::span<const double> interfaceElevations() const override { return m_z; }

private:
    std::vector<double> m_z = {0.0, -2.0, -4.0, 0.0, -4.0, -8.0};
    uint64_t            m_epoch = 0;
};

class FaceOutput final : public Output1DDouble,
                         public virtual HS::IPolyhedralSurfaceComponentDataItem
{
public:
    FaceOutput(Dimension *faces, ValueDefinition *quantity, IModelComponent *component,
               HS::IPolyhedralSurface *surface)
        : Output1DDouble("depth", faces, kFaces, quantity, component), m_faces(faces),
          m_surface(surface)
    {}
    [[nodiscard]] HS::MeshLocation location() const override { return HS::MeshLocation::Face; }
    [[nodiscard]] HS::SpatialDataType meshDataType() const override
    {
        return HS::SpatialDataType::Scalar;
    }
    [[nodiscard]] HS::IPolyhedralSurface *polyhedralSurface() const override { return m_surface; }
    [[nodiscard]] IDimension *entityDimension() const override { return m_faces; }
    [[nodiscard]] HS::VectorBasis vectorBasis() const override
    {
        return HS::VectorBasis::Unknown;
    }

private:
    Dimension              *m_faces;
    HS::IPolyhedralSurface *m_surface;
};

class Field : public AbstractModelComponent,
              public virtual HydroCouple::Temporal::ITimeModelComponent
{
public:
    Field()
        : AbstractModelComponent("library.instance"),
          m_surface(SDK::Spatial::polyhedralSurfaceFromMesh(twoTriangles()), twoTriangles())
    {}

    std::vector<std::string> validate() override
    {
        setStatus(ComponentStatus::Validating);
        setStatus(ComponentStatus::Valid);
        return {};
    }
    void prepare() override
    {
        setStatus(ComponentStatus::Preparing);
        setStatus(ComponentStatus::Updated);
    }
    void update(const std::vector<IOutput *> & = {}) override
    {
        setStatus(ComponentStatus::Updating);
        ++m_step;
        for (int f = 0; f < kFaces; ++f)
        {
            (*m_depth)[f] = m_step + 10.0 * f;
            (*m_count)[f] = m_step + f;
            for (int k = 0; k < kLayers; ++k)
                (*m_temperature)(f, k) = m_step + 10.0 * f + 100.0 * k;
        }
        m_layers.setSurface(0.5 * m_step);
        m_now.setJulianDay(kStart + m_step / 24.0);
        setStatus(m_step >= kSteps ? ComponentStatus::Done : ComponentStatus::Updated);
    }
    void finish() override
    {
        setStatus(ComponentStatus::Finishing);
        setStatus(ComponentStatus::Finished);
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
        return m_now.julianDay() + 1.0 / 24.0;
    }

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
        m_depth = new FaceOutput(&m_faces, m_quantity.get(), this, &m_surface);
        addOutput(m_depth);
        m_count = new Output1DInt("count", &m_faces, kFaces, m_quantity.get(), this);
        addOutput(m_count);
        m_temperature = new SDK::Spatial::LayeredMeshOutput<double>(
            "temperature", &m_surface, &m_layers, HS::MeshLocation::Face,
            HS::SpatialDataType::Scalar, kFaces, kLayers, m_quantity.get(), this);
        addOutput(m_temperature);
    }
    void initializeFailureCleanUp() override {}

private:
    Dimension                                m_faces{"face", "Faces"};
    std::unique_ptr<Quantity>                m_quantity{Quantity::unitLess("Field")};
    SDK::Spatial::PolyhedralSurfaceAdapter   m_surface;
    Layers                                   m_layers;
    FaceOutput                              *m_depth       = nullptr;
    Output1DInt                             *m_count       = nullptr;
    SDK::Spatial::LayeredMeshOutput<double> *m_temperature = nullptr;
    int                                      m_step = 0;
    SDK::Temporal::TimeSpan                  m_period{"period", kStart, kSteps / 24.0};
    SDK::Temporal::TimeData                  m_now{"now", kStart};
};

class Info : public AbstractModelComponentInfo
{
public:
    Info() : AbstractModelComponentInfo("test.field") {}

    std::unique_ptr<IModelComponent> createComponentInstance() override
    {
        return std::make_unique<Field>();
    }
};

} // namespace

HYDROCOUPLE_DECLARE_COMPONENT(Info)
