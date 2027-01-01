// SPDX-License-Identifier: MIT
// Copyright (c) 2014-2026 Caleb Buahin

/*!
 * \file   compositionrunner.h
 * \author Caleb Buahin
 * \version 2.0.0-beta.3
 * \brief  CompositionRunner — applies a composition document, runs it to the
 *         end and records it.
 *
 * ModelInitializer applies a document's components and connections and hands
 * the \c workflow, \c writers and \c run blocks back to the host. This class
 * is such a host: it builds the workflow and the writers those blocks ask
 * for, steps the workflow, sends every component's outputs to the writers and
 * writes the run manifest. The time loop stays in C++ whatever language the
 * program around it is written in.
 *
 * It loads no component library. The caller supplies the instances through a
 * resolver, as for ModelInitializer, and so decides what code runs.
 *
 * \threadsafety open(), step(), run() and finish() must be called from one
 * thread at a time. requestStop() may be called from any thread.
 */

#ifndef HYDROCOUPLESDK_COMPONENT_COMPOSITIONRUNNER_H
#define HYDROCOUPLESDK_COMPONENT_COMPOSITIONRUNNER_H

#include "hydrocouplesdk/component/abstractworkflowcomponent.h"
#include "hydrocouplesdk/io/modelinitializer.h"
#include "hydrocouplesdk/io/runmanifest.h"
#include "hydrocouple.h"

#include <chrono>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace HydroCouple::SDK {

/*!
 * \brief How far a run has come, as given to a progress callback.
 */
struct RunProgress
{
    int step = 0; //!< Workflow steps completed.

    //! Julian day the component furthest behind has reached; NaN when no component reports a time.
    double time = std::numeric_limits<double>::quiet_NaN();

    //! Share (0 to 1) of its simulation period that component has covered; NaN when unknown.
    double fraction = std::numeric_limits<double>::quiet_NaN();
};

/*!
 * \brief Runs a composition document from start to finish.
 *
 * \code
 *   CompositionRunner runner(resolver);
 *   std::string message;
 *   if (!runner.open("composition.json", message))
 *       return fail(message);
 *   if (runner.run() == IO::RunStatus::Failed)
 *       return fail(runner.errors());
 * \endcode
 *
 * What each block of the document does here:
 *
 * - \c workflow: "pull_driven" builds a PullDrivenWorkflow on the named
 *   trigger input; "time_stepped" and "none" build a TimeSteppedWorkflow with
 *   \c iterations_per_group sweeps. \c max_steps ends the run after that many
 *   steps; a run it ends early is recorded as stopped.
 * - \c writers: "csv" and "geopackage" record every output of a fixed-width
 *   kind. "netcdf_ugrid" and "hdf5_ugrid" record the outputs of one component
 *   on its own mesh; a \c component key names it when several have a mesh.
 *   \c fields replaces an item's units and, in a GeoPackage, its
 *   description. The NetCDF, HDF5 and GeoPackage writers need the SDK built
 *   with them.
 * - \c run.manifest: where the run manifest is written.
 *
 * A component that is Finished once the document is applied (an "open" block,
 * or a provider an \@from binding ran) supplies its values and takes no part
 * in the steps.
 *
 * Each component is recorded at its own time when all of them report one
 * (Temporal::ITimeModelComponent), and at the step number otherwise. A
 * component whose clock has not moved since its last record adds nothing.
 *
 * Ownership: the instances belong to the caller and must outlive the runner,
 * whose destructor undoes the connections it made.
 */
class HYDROCOUPLESDK_EXPORT CompositionRunner
{
public:
    //! Maps a component id of the document to the caller's instance; see IO::ModelInitializer::ComponentResolver.
    using ComponentResolver = IO::ModelInitializer::ComponentResolver;

    //! Called during run(); returning false asks the run to stop.
    using ProgressCallback = std::function<bool(const RunProgress &)>;

    /*!
     * \brief Construct with the component resolver.
     *
     * An instance still in the Created state is given the document's id and,
     * as reference directory, the document's directory, before it is
     * initialized.
     *
     * \param[in] resolver Returns the caller's instance for an id, or
     *                     nullptr; asked once per id.
     */
    explicit CompositionRunner(ComponentResolver resolver);

    //! Stops the writers and undoes the connections; finish() first to complete the record.
    ~CompositionRunner();

    //! Deleted: the runner owns a live composition.
    CompositionRunner(const CompositionRunner &) = delete;
    //! Deleted: the runner owns a live composition.
    CompositionRunner &operator=(const CompositionRunner &) = delete;

    /*!
     * \brief Sets the directory relative writer and manifest paths resolve
     *        against. Call before open().
     * \param[in] directory Destination; empty (the default) means the
     *                      document's directory.
     */
    void setOutputDirectory(std::filesystem::path directory);

    /*!
     * \brief Sets the manifest to write when the document names none. Call
     *        before open().
     * \param[in] path Manifest path, resolved like the document's own.
     */
    void setDefaultManifest(std::filesystem::path path);

    /*!
     * \brief Installs a progress callback for run().
     * \param[in] callback Called on the thread of run(), after a step; an
     *                     exception it throws ends the run as stopped and
     *                     leaves run() once the run is finished.
     * \param[in] interval Shortest time between two calls. The last step is
     *                     always reported.
     */
    void setProgressCallback(ProgressCallback callback,
                             std::chrono::milliseconds interval = {});

    /*!
     * \brief Applies a document file and prepares the run.
     *
     * Initializes and connects the components (ModelInitializer), then
     * initializes, validates and prepares the workflow and opens the writers.
     * A runner opens one document once.
     *
     * \param[in]  document Path of the .json, .yaml or .yml document.
     * \param[out] message  Why it failed, with the components' own messages.
     * \return True when the composition is ready to step.
     */
    [[nodiscard]] bool open(const std::filesystem::path &document,
                            std::string &message);

    /*!
     * \brief Applies a document held in memory and prepares the run.
     * \param[in]  document  The composition document.
     * \param[in]  directory Directory its relative paths resolve against;
     *                       empty means the current directory.
     * \param[out] message   Why it failed.
     * \return True when the composition is ready to step.
     */
    [[nodiscard]] bool open(const nlohmann::json &document,
                            const std::filesystem::path &directory,
                            std::string &message);

    /*!
     * \brief Advances the workflow one step and records it.
     * \return True while there are more steps to take.
     */
    bool step();

    /*!
     * \brief Steps until the composition is done, fails, or is stopped, and
     *        then calls finish().
     * \return How the run ended.
     */
    IO::RunStatus run();

    /*!
     * \brief Finishes the components, closes the writers and writes the
     *        manifest. A second call does nothing.
     * \return How the run ended: Stopped when it was finished before the
     *         composition was done.
     */
    IO::RunStatus finish();

    //! Asks the run to stop after the step in flight. Safe from any thread.
    void requestStop();

    //! How the run ended; final once finish() has returned.
    [[nodiscard]] IO::RunStatus status() const noexcept;

    //! The number of steps taken.
    [[nodiscard]] int stepCount() const noexcept;

    //! How far the run has come.
    [[nodiscard]] RunProgress progress() const;

    //! What went wrong, in the order it was found. Empty for a run that did not fail.
    [[nodiscard]] const std::vector<std::string> &errors() const noexcept;

    //! The manifest finish() wrote; empty when none was asked for.
    [[nodiscard]] const std::filesystem::path &manifestPath() const noexcept;

    //! The initializer that applied the document, with its spec() and component().
    [[nodiscard]] const IO::ModelInitializer &initializer() const noexcept;

    //! The workflow being stepped; nullptr before open().
    [[nodiscard]] AbstractWorkflowComponent *workflow() const noexcept;

private:
    //! What both open() calls share; \p initialize applies the document.
    bool openWith(const std::filesystem::path &directory,
                  const std::filesystem::path &document,
                  const std::function<bool(std::string &)> &initialize,
                  std::string &message);

    struct Impl; //!< The composition, its writers and the record.
    std::unique_ptr<Impl> m_impl;
};

} // namespace HydroCouple::SDK

#endif // HYDROCOUPLESDK_COMPONENT_COMPOSITIONRUNNER_H
