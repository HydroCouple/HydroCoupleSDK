// SPDX-License-Identifier: MIT
// Copyright (c) 2014-2026 Caleb Buahin
//
// composition_bridge.h -- what _core.pyx needs in C++ to call the SDK: the
// std::function callbacks as plain function pointers, and text as UTF-8.
#pragma once

#include "hydrocouplesdk/component/compositionrunner.h"
#include "hydrocouplesdk/component/pulldrivenworkflow.h"
#include "hydrocouplesdk/component/timesteppedworkflow.h"
#include "hydrocouplesdk/data/sdkadaptedoutputfactory.h"
#include "hydrocouplesdk/io/modelinitializer.h"

#include <chrono>
#include <exception>
#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace HydroCouple::SDK::Python {

//! Python's instance for a component block, or null. \p optional is set for
//! a block that can do without one, because its run is only read.
using ResolveFunction = HydroCouple::IModelComponent *(*)(
    void *self, const std::string &id, const std::string &infoId, bool optional);
//! Python is shown the progress; false stops the run.
using ProgressFunction = bool (*)(void *self, const RunProgress &progress);

inline std::filesystem::path pathOf(const std::string &utf8)
{
    return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
}

inline std::string textOf(const std::filesystem::path &path)
{
    const std::u8string text = path.u8string();
    return std::string(text.begin(), text.end());
}

inline std::vector<std::string> idsOf(const IO::ModelInitializer &initializer)
{
    std::vector<std::string> ids;
    for (const auto &block : initializer.spec().components)
        ids.push_back(block.id);
    return ids;
}

inline std::string specText(const IO::ModelInitializer &initializer)
{
    return initializer.spec().toJson().dump();
}

//! Asks Python for each instance once, and remembers the answer.
class Instances
{
    void *m_self;
    ResolveFunction m_resolve;
    std::map<std::string, HydroCouple::IModelComponent *> m_known;

public:
    Instances(void *self, ResolveFunction resolve) : m_self(self), m_resolve(resolve) {}

    HydroCouple::IModelComponent *find(const IO::ModelInitializer &initializer,
                                       const std::string &id)
    {
        if (const auto known = m_known.find(id); known != m_known.end())
            return known->second;
        const auto *block = initializer.spec().component(id);
        return m_known[id] = m_resolve(m_self, id, block ? block->info.componentInfoId : "",
                                       block && block->mode == IO::ExecutionMode::Open);
    }
};

//! A CompositionRunner whose callbacks go to a Python object.
class PythonRunner
{
    Instances m_instances;

public:
    PythonRunner(void *self, ResolveFunction resolve, ProgressFunction progress,
                 double intervalSeconds)
        : m_instances(self, resolve), runner([this](const std::string &id) {
              return m_instances.find(runner.initializer(), id);
          })
    {
        runner.setProgressCallback(
            [self, progress](const RunProgress &state) { return progress(self, state); },
            std::chrono::milliseconds(static_cast<long long>(intervalSeconds * 1000.0)));
    }

    bool openText(const std::string &json, const std::string &directory, std::string &message)
    {
        return runner.open(nlohmann::json::parse(json), pathOf(directory), message);
    }

    bool openFile(const std::string &path, std::string &message)
    {
        return runner.open(pathOf(path), message);
    }

    CompositionRunner runner;
};

//! A ModelInitializer whose resolver goes to a Python object, and which
//! undoes its connections when it goes.
class PythonInitializer
{
    Instances m_instances;
    std::string m_problem; //!< An instance that does not fit the document.
    bool m_connected = false; //!< There are connections to undo.

    bool outcome(bool ok, std::string &message) const
    {
        if (!m_problem.empty())
            message = m_problem;
        return ok && m_problem.empty();
    }

public:
    PythonInitializer(void *self, ResolveFunction resolve)
        : m_instances(self, resolve), initializer([this](const std::string &id) {
              auto *component = m_instances.find(initializer, id);
              if (component)
                  (void)initializer.adopt(*component, id, m_problem);
              return component;
          })
    {
        initializer.setAdapterFactoryResolver(
            []() -> std::vector<HydroCouple::IAdaptedOutputFactory *> {
                return {SdkAdaptedOutputFactory::instance()};
            });
    }

    ~PythonInitializer() { disconnect(); }

    //! Undoes the connections of the last document. Does so once: a component
    //! may have joined another composition since.
    void disconnect() noexcept
    {
        if (!std::exchange(m_connected, false))
            return;
        try
        {
            initializer.disconnect();
        }
        catch (const std::exception &)
        {
            // A component that refuses goes away all the same.
        }
    }

    bool openText(const std::string &json, const std::string &directory, std::string &message)
    {
        disconnect();
        m_connected = true;
        // "." for the current folder: not every library makes an empty path absolute.
        initializer.setDocumentDirectory(pathOf(directory.empty() ? "." : directory));
        return outcome(initializer.initializeFromJsonText(json, message), message);
    }

    bool openFile(const std::string &path, std::string &message)
    {
        disconnect();
        m_connected = true;
        return outcome(initializer.initializeFromFile(pathOf(path), message), message);
    }

    std::string serialize(const std::vector<std::string> &ids, std::string &message) const
    {
        const nlohmann::json document = initializer.serialize(ids, message);
        return document.is_null() ? std::string() : document.dump();
    }

    IO::ModelInitializer initializer;
};

inline TimeSteppedWorkflow *asTimeStepped(HydroCouple::IWorkflowComponent *workflow)
{
    return dynamic_cast<TimeSteppedWorkflow *>(workflow);
}

inline PullDrivenWorkflow *asPullDriven(HydroCouple::IWorkflowComponent *workflow)
{
    return dynamic_cast<PullDrivenWorkflow *>(workflow);
}

inline HydroCouple::IInput *asInput(HydroCouple::IComponentDataItem *item)
{
    return dynamic_cast<HydroCouple::IInput *>(item);
}

} // namespace HydroCouple::SDK::Python
