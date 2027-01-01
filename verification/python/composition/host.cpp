// SPDX-License-Identifier: MIT
// Copyright (c) 2014-2026 Caleb Buahin
//
// host <composition.json> <output directory> <component library>...
//
// Runs a composition of component libraries with CompositionRunner, as
// hydrocouplesdk.run() does, and prints the steps and the seconds they took.
// What check.py compares a run from Python with.

#include "hydrocouplesdk/component/compositionrunner.h"
#include "hydrocouplesdk/io/modelinitializer.h"
#include "hydrocouplecomponentabi.h"

#include <dlfcn.h>

#include <chrono>
#include <cstdio>
#include <fstream>
#include <map>
#include <memory>
#include <string>

using namespace HydroCouple;

int main(int argc, char **argv)
{
    std::map<std::string, IModelComponentInfo *> infos;
    for (int i = 3; i < argc; ++i)
    {
        void *library = dlopen(argv[i], RTLD_NOW | RTLD_LOCAL);
        if (!library)
            return std::fprintf(stderr, "%s\n", dlerror()), 1;
        const auto info = reinterpret_cast<IComponentInfo *(*)()>(
            dlsym(library, HYDROCOUPLE_COMPONENT_INFO_SYMBOL));
        auto *model = dynamic_cast<IModelComponentInfo *>(info());
        infos[model->id()] = model;
    }

    // The document names the library of each component.
    nlohmann::json document;
    std::ifstream(argv[1]) >> document;
    std::map<std::string, std::unique_ptr<IModelComponent>> components;
    for (const auto &block : document["components"])
        components[block["id"]] =
            infos.at(block["info"]["component_info_id"])->createComponentInstance();

    SDK::CompositionRunner runner([&](const std::string &id) -> IModelComponent * {
        return components.at(id).get();
    });
    runner.setOutputDirectory(argv[2]);
    runner.setDefaultManifest("run.json");
    std::string message;
    if (!runner.open(argv[1], message))
        return std::fprintf(stderr, "%s\n", message.c_str()), 1;
    const auto start = std::chrono::steady_clock::now();
    const auto status = runner.run();
    const std::chrono::duration<double> seconds = std::chrono::steady_clock::now() - start;
    for (const std::string &error : runner.errors())
        std::fprintf(stderr, "%s\n", error.c_str());
    std::printf("%d %.9f\n", runner.stepCount(), seconds.count());
    return status == SDK::IO::RunStatus::Completed ? 0 : 1;
}
