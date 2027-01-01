// SPDX-License-Identifier: MIT
// Copyright (c) 2014-2026 Caleb Buahin
//
// out = gain * in + offset, one day a step, for a given number of steps. Can
// be told to fail at a step or to throw at it.

#include "hydrocouplesdk/component/abstractmodelcomponent.h"
#include "hydrocouplesdk/component/abstractmodelcomponentinfo.h"
#include "hydrocouplesdk/componentabi.h"
#include "hydrocouplesdk/core/dimension.h"
#include "hydrocouplesdk/core/valuedefinition.h"
#include "hydrocouplesdk/data/argument1d.h"
#include "hydrocouplesdk/data/exchangeitems1d.h"
#include "hydrocouplesdk/temporal/timedata.h"
#include "hydrocoupletemporal.h"

#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using namespace HydroCouple;
using namespace HydroCouple::SDK;

namespace {

constexpr int    kSize  = 4;
constexpr double kStart = 2461000.5;

class Stage : public AbstractModelComponent,
              public virtual HydroCouple::Temporal::ITimeModelComponent
{
public:
    Stage() : AbstractModelComponent("library.instance") {}

    std::vector<std::string> validate() override
    {
        setStatus(ComponentStatus::Validating);
        setStatus(ComponentStatus::Valid);
        return {};
    }

    void prepare() override
    {
        setStatus(ComponentStatus::Preparing);
        m_steps  = static_cast<int>((*m_stepCount)[0]);
        m_failAt = static_cast<int>((*m_failStep)[0]);
        m_period.setDuration(m_steps);
        setStatus(ComponentStatus::Updated);
    }

    void update(const std::vector<IOutput *> & = {}) override
    {
        setStatus(ComponentStatus::Updating);
        ++m_step;
        if (m_step == m_failAt)
        {
            setStatus(ComponentStatus::Failed, "the stage ran dry");
            return;
        }
        if (m_step == -m_failAt)
            throw std::runtime_error("the stage broke");
        applyInputValues();
        for (int i = 0; i < kSize; ++i)
            (*m_out)[i] = (*m_gain)[0] * (*m_in)[i] + (*m_offset)[0];
        m_now.setJulianDay(kStart + m_step);
        setStatus(m_step >= m_steps ? ComponentStatus::Done : ComponentStatus::Updated);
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
        return m_now.julianDay() + 1.0;
    }

protected:
    void createArguments() override
    {
        m_gain      = number("gain", 1.0);
        m_offset    = number("offset", 0.0);
        m_stepCount = number("steps", 3.0);
        m_failStep  = number("fail_at", 0.0); // negative: throws at that step
    }
    bool initializeArguments(std::string &message) override
    {
        message = (*m_stepCount)[0] >= 1 ? "" : "steps must be at least 1";
        return message.empty();
    }
    void createInputs() override
    {
        m_in = new Input1DDouble("in", &m_elements, kSize, &m_quantity, this);
        addInput(m_in);
    }
    void createOutputs() override
    {
        m_out = new Output1DDouble("out", &m_elements, kSize, &m_quantity, this);
        addOutput(m_out);
    }
    void initializeFailureCleanUp() override {}

private:
    Argument1DDouble *number(const char *id, double value)
    {
        auto *argument = new Argument1DDouble(id, &m_one, 1, &m_quantity, this);
        (*argument)[0] = value;
        argument->setIsOptional(true);
        addArgument(argument);
        return argument;
    }

    Dimension                 m_one{"one", "A single value"};
    Dimension                 m_elements{"element", "Elements"};
    std::unique_ptr<Quantity> m_ownQuantity{Quantity::unitLess("Stage")};
    Quantity                 &m_quantity = *m_ownQuantity;
    Argument1DDouble         *m_gain = nullptr, *m_offset = nullptr;
    Argument1DDouble         *m_stepCount = nullptr, *m_failStep = nullptr;
    Input1DDouble            *m_in  = nullptr;
    Output1DDouble           *m_out = nullptr;
    int                       m_step = 0, m_steps = 0, m_failAt = 0;
    SDK::Temporal::TimeSpan   m_period{"period", kStart, 0.0};
    SDK::Temporal::TimeData   m_now{"now", kStart};
};

class Info : public AbstractModelComponentInfo
{
public:
    Info() : AbstractModelComponentInfo("test.stage") {}

    std::unique_ptr<IModelComponent> createComponentInstance() override
    {
        return std::make_unique<Stage>();
    }
};

} // namespace

HYDROCOUPLE_DECLARE_COMPONENT(Info)
