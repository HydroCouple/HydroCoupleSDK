// SPDX-License-Identifier: MIT
// Copyright (c) 2014-2026 Caleb Buahin
//
// Chapter 12: a composition document run from start to end and recorded with
// CompositionRunner. Both components are instances of one class, as two
// instances from one component library are.

#include "../ch12_model_initializer/components.h"

#include "hydrocouplesdk/component/compositionrunner.h"

#include <filesystem>
#include <iostream>
#include <map>
#include <memory>

using namespace HydroCouple::SDK;

int main()
{
    //! [runner]
    // The host's side: an instance for each id the document has, made when
    // it is first asked for. They outlive the runner.
    std::map<std::string, std::unique_ptr<example::Producer>> instances;
    CompositionRunner runner([&](const std::string &id) -> HydroCouple::IModelComponent * {
        auto &instance = instances[id];
        if (!instance)
            instance = std::make_unique<example::Producer>("library.instance");
        return instance.get();
    });
    runner.setOutputDirectory("out"); // instead of the document's directory
    runner.setProgressCallback([](const RunProgress &progress) {
        std::cout << "step " << progress.step << '\n';
        return true; // false stops the run
    });

    std::string message;
    if (!runner.open(std::filesystem::path(DOCS_EXAMPLE_SOURCE_DIR) / "composition.json", message))
    {
        std::cerr << message << '\n';
        return 1;
    }
    const IO::RunStatus status = runner.run();
    for (const std::string &error : runner.errors())
        std::cerr << error << '\n';
    //! [runner]

    std::cout << IO::runStatusName(status) << " after " << runner.stepCount() << " steps\n";
    std::cout << "manifest: " << runner.manifestPath().filename().string() << '\n';
    std::cout << "ids: " << instances["main_stem"]->id() << ", " << instances["tributary"]->id() << '\n';

    const bool good = status == IO::RunStatus::Completed && runner.stepCount() == 3 &&
                      instances["tributary"]->id() == "tributary" &&
                      (*instances["tributary"]->series)[0] == 6.0 &&
                      std::filesystem::exists("out/results.csv") &&
                      std::filesystem::exists("out/run.json");
    std::cout << (good ? "all checks passed\n" : "a check failed\n");
    return good ? 0 : 1;
}
