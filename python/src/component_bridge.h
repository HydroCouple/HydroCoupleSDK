// SPDX-License-Identifier: MIT
// Copyright (c) 2014-2026 Caleb Buahin
//
// component_bridge.h -- what _component.pyx needs in C++: the SDK's own items
// with everything they only borrow, and a model component whose steps are
// taken in Python.
#pragma once

#include "hydrocouplesdk/component/abstractmodelcomponent.h"
#include "hydrocouplesdk/core/dimension.h"
#include "hydrocouplesdk/core/unit.h"
#include "hydrocouplesdk/core/valuedefinition.h"
#include "hydrocouplesdk/data/abstractadaptedoutput.h"
#include "hydrocouplesdk/data/argument1d.h"
#include "hydrocouplesdk/data/argument2d.h"
#include "hydrocouplesdk/data/exchangeitems1d.h"
#include "hydrocouplesdk/data/exchangeitems2d.h"
#include "hydrocouplesdk/data/idbasedargument.h"
#include "hydrocouplesdk/data/idbasedexchangeitems.h"
#include "hydrocouplesdk/data/sdkadaptedoutputfactory.h"
#include "hydrocouplesdk/temporal/temporalinterpolationadaptedoutput.h"
#include "hydrocouplesdk/temporal/timedata.h"
#include "hydrocouplesdk/temporal/timeseriesexchangeitems.h"

#include "hydrocoupletemporal.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <typeinfo>
#include <utility>
#include <vector>

namespace HydroCouple::SDK::Python {

using IUnitPtr = std::unique_ptr<HydroCouple::IUnit>;

//! What the values of an item mean: a quantity, and the unit it borrows.
struct Meaning
{
    explicit Meaning(Quantity *made) : unit(made->unit()), quantity(made) {}

    IUnitPtr                  unit;
    std::unique_ptr<Quantity> quantity;
};

enum class Role { Argument, Input, Output };
enum class Layout { List, Table, ByIdentifier, Series };

//! What an author asks for. The shape of a series is that of one time step.
struct Wanted
{
    Role                     role = Role::Argument;
    Layout                   layout = Layout::List;
    DataKind                 kind = DataKind::Float64;
    std::string              id;
    std::vector<int64_t>     shape;
    std::vector<std::string> identifiers;
    std::vector<std::string> dimensions; //!< One id per axis.
    std::shared_ptr<Meaning> meaning;    //!< May be null.
};

/*!
 * \brief One of the SDK's items, together with the metadata it points to.
 *
 * Shared by the component, the item's Python object and the arrays over its
 * values, so its memory is there as long as one of them is.
 */
class Item
{
public:
    explicit Item(const Wanted &wanted) : layout(wanted.layout), m_meaning(wanted.meaning)
    {
        for (const std::string &id : wanted.dimensions)
        {
            m_dimensions.push_back(std::make_unique<Dimension>(id, id));
            m_dimensions.back()->setLengthType(HydroCouple::IDimension::LengthType::Static);
        }
        if (wanted.layout == Layout::Series)
        {
            m_dimensions[0]->setRole(HydroCouple::IDimension::DimensionRole::Time);
            m_dimensions[0]->setLengthType(HydroCouple::IDimension::LengthType::Dynamic);
        }
        else if (wanted.layout == Layout::ByIdentifier)
        {
            m_dimensions[0]->setRole(HydroCouple::IDimension::DimensionRole::Entity);
        }
    }

    virtual ~Item() = default;
    Item(const Item &) = delete;
    Item &operator=(const Item &) = delete;

    const Layout layout;

    virtual AbstractComponentDataItem *item() = 0;
    //! The address of the first value, which stays until resize() or append().
    virtual void *memory() = 0;
    //! Makes room for values of another shape, or for other identifiers.
    virtual void resize(const std::vector<int64_t> &shape,
                        const std::vector<std::string> &identifiers) = 0;
    //! Adds a time step to a series.
    virtual void append(double julianDay, const void *values) = 0;
    //! Removes the time steps of a series.
    virtual void clear() = 0;

    //! Copies all values to \p destination, which has room for them.
    void read(void *destination)
    {
        const std::vector<int64_t> shape = item()->shape();
        copy(destination, std::vector<int64_t>(shape.size(), 0), shape);
    }

    //! Copies the values of one time step of a series.
    void readStep(void *destination, int64_t step)
    {
        copy(destination, {step, 0}, {1, item()->shape()[1]});
    }

    //! Takes all values from \p source and tells who listens.
    void write(const void *source)
    {
        const std::vector<int64_t> shape = item()->shape();
        const std::vector<int64_t> first(shape.size(), 0);
        std::string message;
        if (!item()->setValuesFrom(
                detail::hostDescriptor(const_cast<void *>(source), item()->dataKind(), shape),
                first, shape, &message))
            throw std::runtime_error(message);
    }

    std::vector<Dimension *> dimensions() const
    {
        std::vector<Dimension *> all;
        for (const auto &dimension : m_dimensions)
            all.push_back(dimension.get());
        return all;
    }

    Quantity *quantity() const { return m_meaning ? m_meaning->quantity.get() : nullptr; }

private:
    void copy(void *destination, const std::vector<int64_t> &first,
              const std::vector<int64_t> &count)
    {
        std::string message;
        if (!item()->getValuesInto(detail::hostDescriptor(destination, item()->dataKind(), count),
                                   first, count, &message))
            throw std::runtime_error(message);
    }

    std::vector<std::unique_ptr<Dimension>> m_dimensions;
    std::shared_ptr<Meaning>                m_meaning;
};

template <typename Typed, typename T>
class ItemOf final : public Item
{
public:
    //! \p make makes the item, given this object for what it borrows.
    template <typename Make>
    ItemOf(const Wanted &wanted, Make make) : Item(wanted), m_item(make(*this))
    {
    }

    AbstractComponentDataItem *item() override { return m_item.get(); }

    void *memory() override { return m_item->rawData().data(); }

    void resize(const std::vector<int64_t> &shape,
                const std::vector<std::string> &identifiers) override
    {
        if constexpr (requires { m_item->setIdentifiers(identifiers); })
            m_item->setIdentifiers(identifiers);
        else if constexpr (requires { m_item->resizeDataArrayILength(1); })
        {
            m_item->resizeDataArrayILength(static_cast<int>(shape[0]));
            m_item->resizeDataArrayJLength(static_cast<int>(shape[1]));
        }
        else if constexpr (requires { m_item->resizeDataArray(1); })
            m_item->resizeDataArray(static_cast<int>(shape[0]));
    }

    void append(double julianDay, const void *values) override
    {
        if constexpr (requires { m_item->clearTimeSteps(); })
        {
            const T *first = static_cast<const T *>(values);
            m_item->addTimeStep(std::make_shared<Temporal::TimeData>("Time", julianDay),
                                std::vector<T>(first, first + m_item->elementSize()));
        }
    }

    void clear() override
    {
        if constexpr (requires { m_item->clearTimeSteps(); })
            m_item->clearTimeSteps();
    }

private:
    std::unique_ptr<Typed> m_item; //!< Goes before what it borrows, which the base holds.
};

template <typename T>
std::shared_ptr<Item> makeItem(const Wanted &wanted, HydroCouple::IModelComponent *component)
{
    const auto make = [&]<typename Typed>(auto construct) -> std::shared_ptr<Item> {
        return std::make_shared<ItemOf<Typed, T>>(wanted, [&](const Item &borrowed) {
            return construct(borrowed.dimensions(), borrowed.quantity());
        });
    };
    const std::string &id = wanted.id;
    const int rows = wanted.shape.empty() ? 0 : static_cast<int>(wanted.shape[0]);
    const int columns = wanted.shape.size() < 2 ? 0 : static_cast<int>(wanted.shape[1]);

    const auto list = [&]<typename Typed>() {
        return make.template operator()<Typed>([&](auto axes, Quantity *quantity) {
            return std::make_unique<Typed>(id, axes[0], rows, quantity, component);
        });
    };
    const auto table = [&]<typename Typed>() {
        return make.template operator()<Typed>([&](auto axes, Quantity *quantity) {
            return std::make_unique<Typed>(id, axes[0], axes[1], rows, columns, quantity,
                                           component);
        });
    };
    const auto byIdentifier = [&]<typename Typed>() {
        return make.template operator()<Typed>([&](auto axes, Quantity *quantity) {
            if constexpr (std::is_same_v<Typed, IdBasedArgument<T>>)
                return std::make_unique<Typed>(id, wanted.identifiers, axes[0], quantity,
                                               component);
            else
                return std::make_unique<Typed>(id, wanted.identifiers, quantity, component);
        });
    };
    const auto series = [&]<typename Typed>() {
        return make.template operator()<Typed>([&](auto axes, Quantity *quantity) {
            return std::make_unique<Typed>(id, axes, quantity, component, rows);
        });
    };

    const bool input = wanted.role == Role::Input;
    switch (wanted.layout)
    {
    case Layout::List:
        return wanted.role == Role::Argument ? list.template operator()<Argument1D<T>>()
               : input                       ? list.template operator()<Input1D<T>>()
                                             : list.template operator()<Output1D<T>>();
    case Layout::Table:
        return wanted.role == Role::Argument ? table.template operator()<Argument2D<T>>()
               : input                       ? table.template operator()<Input2D<T>>()
                                             : table.template operator()<Output2D<T>>();
    case Layout::ByIdentifier:
        return wanted.role == Role::Argument
                   ? byIdentifier.template operator()<IdBasedArgument<T>>()
               : input ? byIdentifier.template operator()<IdBasedInput<T>>()
                       : byIdentifier.template operator()<IdBasedOutput<T>>();
    case Layout::Series:
        return input ? series.template operator()<Temporal::TimeSeriesInput<T>>()
                     : series.template operator()<Temporal::TimeSeriesOutput<T>>();
    }
    return nullptr;
}

inline std::shared_ptr<Item> makeItem(const Wanted &wanted,
                                      HydroCouple::IModelComponent *component)
{
    switch (wanted.kind)
    {
    case DataKind::Int32:  return makeItem<int>(wanted, component);
    case DataKind::String: return makeItem<std::string>(wanted, component);
    default:               return makeItem<double>(wanted, component);
    }
}

//! The methods an author writes.
enum class Hook { Initialize, Validate, Prepare, Update, Finish };

//! What one of them answered.
struct Reply
{
    std::string              problem;     //!< What it raised, as text.
    std::vector<std::string> messages;    //!< Hook::Validate: what is wrong.
    bool                     last = false; //!< Hook::Update: that was the last step.
    double                   time = 0.0;  //!< Hook::Update with a clock: the day reached.
    std::string              text;        //!< What the status says.
    float                    percent = -1.0f; //!< Progress; negative when it is not known.
};

//! Calls a method of the Python object \p self; false when it raised.
using HookFunction = bool (*)(void *self, Hook hook, Reply &reply);

/*!
 * \brief A model component whose work is done by a Python object.
 *
 * It owns its items and makes every status change. The Python object owns it
 * and is only borrowed here, so neither keeps the other from going.
 */
class Component : public AbstractModelComponent
{
public:
    Component(const std::string &id, void *self, HookFunction call)
        : AbstractModelComponent(id), m_self(self), m_call(call)
    {
    }

    //! Makes an item. Inputs and outputs join the component once
    //! Hook::Initialize has returned.
    std::shared_ptr<Item> add(const Wanted &wanted)
    {
        std::shared_ptr<Item> made = makeItem(wanted, this);
        m_items.push_back(made);
        if (wanted.role == Role::Argument)
            addArgument(dynamic_cast<AbstractArgument *>(made->item()));
        return made;
    }

    std::vector<std::string> validate() override
    {
        setStatus(ComponentStatus::Validating);
        Reply reply;
        if (!m_call(m_self, Hook::Validate, reply))
        {
            setStatus(ComponentStatus::Failed, reply.problem);
            return {reply.problem};
        }
        setStatus(reply.messages.empty() ? ComponentStatus::Valid : ComponentStatus::Invalid);
        return reply.messages;
    }

    void prepare() override
    {
        setStatus(ComponentStatus::Preparing);
        m_steps = 0;
        Reply reply;
        if (begin(reply) && m_call(m_self, Hook::Prepare, reply))
            setStatus(ComponentStatus::Updated, "prepared");
        else
            setStatus(ComponentStatus::Failed, reply.problem);
    }

    void update(const std::vector<HydroCouple::IOutput *> & = {}) override
    {
        setStatus(ComponentStatus::Updating);
        applyInputValues();
        Reply reply;
        if (!m_call(m_self, Hook::Update, reply) || !advance(reply))
        {
            setStatus(ComponentStatus::Failed, reply.problem);
            return;
        }
        const auto status = reply.last ? ComponentStatus::Done : ComponentStatus::Updated;
        if (reply.percent < 0.0f)
            setStatus(status, reply.text);
        else
            setStatus(status, reply.text, reply.percent);
    }

    void finish() override
    {
        setStatus(ComponentStatus::Finishing);
        Reply reply;
        if (m_call(m_self, Hook::Finish, reply))
            setStatus(ComponentStatus::Finished);
        else
            setStatus(ComponentStatus::Failed, reply.problem);
    }

protected:
    //! Before Hook::Prepare.
    virtual bool begin(Reply &) { return true; }

    //! After Hook::Update: completes \p reply, or says what is wrong with it.
    virtual bool advance(Reply &reply)
    {
        reply.text = "step " + std::to_string(++m_steps) + " taken";
        return true;
    }

    //! The author's arguments are there from the constructor on.
    void createArguments() override {}

    bool initializeArguments(std::string &message) override
    {
        forgetExchangeItems();
        Reply reply;
        if (m_call(m_self, Hook::Initialize, reply))
            return true;
        message = reply.problem;
        return false;
    }

    void createInputs() override
    {
        for (const auto &made : m_items)
            if (auto *input = dynamic_cast<AbstractInput *>(made->item()))
                addInput(input);
    }

    void createOutputs() override
    {
        for (const auto &made : m_items)
            if (auto *output = dynamic_cast<AbstractOutput *>(made->item()))
                addOutput(output);
    }

    void initializeFailureCleanUp() override {}

private:
    //! Takes the inputs and outputs of an earlier initialization away, with
    //! their connections: whoever holds one of them still has its values.
    void forgetExchangeItems()
    {
        for (HydroCouple::IInput *input : inputs())
            if (HydroCouple::IOutput *provider = input->provider())
                (void)provider->removeConsumer(input);
        for (HydroCouple::IOutput *output : outputs())
            for (HydroCouple::IInput *consumer : output->consumers())
                (void)output->removeConsumer(consumer);
        clearInputs();
        clearOutputs();
        std::erase_if(m_items, [](const std::shared_ptr<Item> &made) {
            return dynamic_cast<AbstractArgument *>(made->item()) == nullptr;
        });
    }

    std::vector<std::shared_ptr<Item>> m_items;
    void                              *m_self; //!< Borrowed: it owns this object.
    HookFunction                       m_call;
    int64_t                            m_steps = 0; //!< Steps since prepare().
};

//! A Component with a clock.
class ClockedComponent final : public Component,
                               public virtual HydroCouple::Temporal::ITimeModelComponent
{
public:
    using Component::Component;

    HydroCouple::Temporal::IDateTime *currentDateTime() const override
    {
        return const_cast<Temporal::TimeData *>(&m_now);
    }

    HydroCouple::Temporal::ITimeSpan *simulationPeriod() const override
    {
        return const_cast<Temporal::TimeSpan *>(&m_period);
    }

    double nextDateTimeJulianDay() const override { return m_next; }

    void setPeriod(double start, double end)
    {
        m_period.setJulianDay(start);
        m_period.setDuration(end - start);
        if (status() == ComponentStatus::Created || status() == ComponentStatus::Initializing ||
            status() == ComponentStatus::Initialized)
        {
            m_now.setJulianDay(start);
            m_next = start;
        }
    }

    //! Says where the next step ends, when the author knows better than that
    //! it is as long as the last.
    void setNext(double julianDay) { m_next = julianDay; }

protected:
    bool begin(Reply &reply) override
    {
        if (!(m_period.duration() > 0.0))
        {
            reply.problem = "the clock needs a start and a later end: set them in on_initialize()";
            return false;
        }
        m_now.setJulianDay(m_period.startTime());
        m_next = m_now.julianDay();
        return true;
    }

    bool advance(Reply &reply) override
    {
        const double before = m_now.julianDay();
        const double step = reply.time - before;
        if (!(step > 0.0))
        {
            reply.problem = "on_update() returned day " + std::to_string(reply.time) +
                            ", which is not after day " + std::to_string(before) +
                            " where the step began";
            return false;
        }
        const double end = m_period.endTime();
        m_now.setJulianDay(reply.time);
        // Days added up drift by some microseconds per step: a hundredth of a
        // step from the end is the end.
        reply.last = reply.time + 0.01 * step >= end;
        m_next = reply.last ? reply.time : std::min(reply.time + step, end);
        reply.text = "reached " + timeText(reply.time);
        reply.percent = static_cast<float>(
            std::min(100.0, 100.0 * (reply.time - m_period.startTime()) / m_period.duration()));
        return true;
    }

private:
    static std::string timeText(double julianDay)
    {
        int year, month, day, hour, minute;
        double second;
        Temporal::TimeData::julianDayToGregorian(julianDay + 0.5 / 86400.0, year, month, day,
                                                 hour, minute, second);
        char text[32];
        std::snprintf(text, sizeof text, "%04d-%02d-%02d %02d:%02d:%02d", year, month, day, hour,
                      minute, static_cast<int>(second));
        return text;
    }

    Temporal::TimeData m_now{"now", 0.0};
    Temporal::TimeSpan m_period{"period", 0.0, 0.0};
    double             m_next = 0.0;
};

inline ClockedComponent *asClocked(Component *component)
{
    return dynamic_cast<ClockedComponent *>(component);
}

//! The values of an adapted output, and how many there are per axis.
struct Adapted
{
    std::vector<int64_t> shape{0};
    std::vector<double>  values;
};

/*!
 * \brief Lets the Python object \p self adapt values in place.
 *
 * Without values it is told that a run begins. Returns false when it raised.
 */
using AdaptFunction = bool (*)(void *self, Adapted *adapted, std::string &problem);

//! An adapted output whose values are computed by a Python object, which owns it.
class AdaptedOutput final : public AbstractAdaptedOutput
{
public:
    //! Registers with \p adaptee, as the factories do. Null for one that
    //! serves nothing yet.
    AdaptedOutput(const std::string &id, HydroCouple::IOutput *adaptee,
                  std::shared_ptr<Meaning> meaning, void *self, AdaptFunction call)
        : AbstractAdaptedOutput(id, {}, meaning ? meaning->quantity.get() : nullptr, adaptee,
                                nullptr),
          m_meaning(std::move(meaning)), m_self(self), m_call(call)
    {
        if (adaptee)
            adaptee->addAdaptedOutput(this);
    }

    void initialize() override
    {
        std::string problem;
        if (!m_call(m_self, nullptr, problem))
            throw std::runtime_error(problem);
        refresh();
    }

    void refresh() override
    {
        const HydroCouple::IOutput *source = adaptee();
        if (!source)
            return;
        Adapted fresh;
        fresh.shape = source->shape();
        size_t size = 1;
        for (const int64_t length : fresh.shape)
            size *= static_cast<size_t>(length);
        fresh.values.resize(size);
        std::string problem;
        if (!source->getValuesInto(
                detail::hostDescriptor(fresh.values.data(), DataKind::Float64, fresh.shape),
                std::vector<int64_t>(fresh.shape.size(), 0), fresh.shape, &problem) ||
            !m_call(m_self, &fresh, problem))
            throw std::runtime_error("adapted output '" + id() + "': " + problem);
        m_adapted = std::move(fresh);
        emitValueChanged(std::vector<int64_t>(m_adapted.shape.size(), 0), m_adapted.shape);
        refreshAdaptedOutputs();
    }

    void updateValues() override { refresh(); }

    std::vector<int64_t> shape() const override { return m_adapted.shape; }
    DataKind dataKind() const override { return DataKind::Float64; }

    bool getValuesInto(const BufferDescriptor &destination, std::span<const int64_t> start,
                       std::span<const int64_t> count, std::string *message) const override
    {
        return detail::readHyperslab<double>(m_adapted.values.data(), m_adapted.shape,
                                             destination, start, count, message);
    }

    bool setValuesFrom(const BufferDescriptor &, std::span<const int64_t>,
                       std::span<const int64_t>, std::string *message) override
    {
        if (message)
            *message = "the values of an adapted output are computed";
        return false;
    }

private:
    std::shared_ptr<Meaning> m_meaning;
    Adapted                  m_adapted;
    void                    *m_self; //!< Borrowed: it owns this object.
    AdaptFunction            m_call;
};

//! The ids of the SDK's own adapted outputs that fit \p output.
inline std::vector<std::string> adaptersFor(HydroCouple::IOutput *output)
{
    std::vector<std::string> ids;
    for (const auto *offered :
         SdkAdaptedOutputFactory::instance()->getAvailableAdaptedOutputIds(output))
        ids.push_back(offered->id());
    return ids;
}

//! One of them, or null when it does not fit.
inline HydroCouple::IAdaptedOutput *makeAdapter(const std::string &id,
                                                HydroCouple::IOutput *output)
{
    auto *factory = SdkAdaptedOutputFactory::instance();
    for (auto *offered : factory->getAvailableAdaptedOutputIds(output))
        if (offered->id() == id)
            return factory->createAdaptedOutput(offered, output).release();
    return nullptr;
}

inline Temporal::TemporalInterpolationAdaptedOutput *
asInterpolation(HydroCouple::IAdaptedOutput *adapted)
{
    return dynamic_cast<Temporal::TemporalInterpolationAdaptedOutput *>(adapted);
}

//! A quantity with a unit of its own, a copy of \p unit.
inline std::shared_ptr<Meaning> makeMeaning(const std::string &caption, const Unit &unit)
{
    return std::make_shared<Meaning>(new Quantity(caption, typeid(double), Unit::copy(&unit)));
}

inline std::vector<std::string> identifiersOf(Item &made)
{
    const auto *byIdentifier =
        dynamic_cast<HydroCouple::IIdBasedComponentDataItem *>(made.item());
    return byIdentifier ? byIdentifier->identifiers() : std::vector<std::string>{};
}

inline std::vector<double> timesOf(Item &made)
{
    const auto *series =
        dynamic_cast<HydroCouple::Temporal::ITimeSeriesComponentDataItem *>(made.item());
    if (!series)
        return {};
    const auto times = series->times();
    return {times.begin(), times.end()};
}

inline HydroCouple::IArgument *asArgument(Item &made)
{
    return dynamic_cast<HydroCouple::IArgument *>(made.item());
}

inline HydroCouple::IInput *asInput(Item &made)
{
    return dynamic_cast<HydroCouple::IInput *>(made.item());
}

inline HydroCouple::IOutput *asOutput(Item &made)
{
    return dynamic_cast<HydroCouple::IOutput *>(made.item());
}

} // namespace HydroCouple::SDK::Python
