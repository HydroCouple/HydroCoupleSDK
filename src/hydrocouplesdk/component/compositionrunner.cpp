// SPDX-License-Identifier: MIT
// Copyright (c) 2014-2026 Caleb Buahin

#include "stdafx.h"
#include "../io/pathtext.h"
#include "hydrocouplesdk/component/compositionrunner.h"

#include "hydrocouplesdk/component/pulldrivenworkflow.h"
#include "hydrocouplesdk/component/timesteppedworkflow.h"
#include "hydrocouplesdk/data/sdkadaptedoutputfactory.h"
#include "hydrocouplesdk/io/outputrecorder.h"

#include "hydrocoupletemporal.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <exception>
#include <limits>
#include <map>
#include <utility>

namespace HydroCouple::SDK {

using ComponentStatus = HydroCouple::IModelComponent::ComponentStatus;
using WorkflowStatus  = HydroCouple::IWorkflowComponent::WorkflowStatus;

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
    std::unique_ptr<IO::OutputRecorder>        recorder;
    std::filesystem::path                      manifest; //!< Where the manifest went.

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
        recorder = std::make_unique<IO::OutputRecorder>(
            components, outputDirectory.empty() ? documentDirectory : outputDirectory,
            spec.metadata.id);
        recorder->run().setCaption(spec.metadata.caption);
        recorder->run().setComposition(document, spec.toJson(), true);
        for (const auto &block : spec.components)
            if (auto *component = initializer.component(block.id))
                recorder->run().addComponent(component);
        return recorder->open(spec.writers, message);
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
            std::string message;
            if (!recorder->record(message))
                fail(message);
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
    m_impl->recorder.reset();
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
        for (const auto &message : run.recorder->close())
            if (std::find(run.errors.begin(), run.errors.end(), message) == run.errors.end())
                run.fail(message);
        run.stop = !done;

        const std::string named = run.initializer.spec().runManifest;
        const std::filesystem::path path =
            named.empty() ? run.defaultManifest : IO::pathOfUtf8(named);
        std::string message;
        if (!path.empty() && !run.recorder->writeManifest(path, status(), message))
            run.fail(message);
        run.manifest = run.recorder->manifestPath();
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
        const double time = IO::OutputRecorder::timeOf(*component);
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
    return m_impl->manifest;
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
