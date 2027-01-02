// SPDX-License-Identifier: MIT
// Copyright (c) 2014-2026 Caleb Buahin

/*!
 * \file   outputrecorder.h
 * \brief  Records the outputs of stepped components in the files that
 *         composition writer blocks describe.
 */

#ifndef HYDROCOUPLESDK_IO_OUTPUTRECORDER_H
#define HYDROCOUPLESDK_IO_OUTPUTRECORDER_H

#include "hydrocouplesdk/io/compositionspec.h"
#include "hydrocouplesdk/io/runmanifest.h"
#include "hydrocouple.h"

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace HydroCouple::SDK::IO {

/*!
 * \brief Records what components hold, step by step, and the run's manifest.
 *
 * For a host with a time loop of its own. CompositionRunner records through
 * one. The writers are those of a composition document's \c writers[]
 * blocks, built from the components themselves: a \c netcdf_ugrid or
 * \c hdf5_ugrid file gets the mesh of the component it records.
 *
 * \code
 * IO::OutputRecorder recorder(components, "out");
 * for (auto *component : components)
 *     recorder.run().addComponent(component);
 * if (!recorder.open({{"csv", "results.csv", {}}}, message)) ...
 * while (...) { workflow.update(); if (!recorder.record(message)) ... }
 * recorder.close();
 * recorder.writeManifest("run.json", RunStatus::Completed, message);
 * \endcode
 *
 * Writing happens on threads of the recorder's, one for the writers that
 * take every component and one per component recorded on its mesh. record()
 * waits only when 32 steps are waiting to be written.
 *
 * \threadsafety Not thread-safe; drive from the orchestrating thread.
 */
class HYDROCOUPLESDK_EXPORT OutputRecorder
{
public:
    /*!
     * \brief Starts the record of a run.
     *
     * \param[in] components The components to record, prepared. Non-owning;
     *                       they must outlive the recorder.
     * \param[in] directory  Where the relative paths of writers and of the
     *                       manifest start from.
     * \param[in] runId      The run's identifier; a UUID when empty.
     */
    OutputRecorder(std::vector<HydroCouple::IModelComponent *> components,
                   std::filesystem::path directory, std::string runId = {});

    //! Ends the writers; close() first to learn whether they succeeded.
    ~OutputRecorder();

    //! Deleted: the recorder owns threads.
    OutputRecorder(const OutputRecorder &) = delete;
    //! Deleted: the recorder owns threads.
    OutputRecorder &operator=(const OutputRecorder &) = delete;

    /*!
     * \brief The run's own record, for its caption, its composition and the
     *        components the manifest lists.
     *
     * The components given to the constructor are not listed by themselves:
     * a host may list more, in an order of its own.
     *
     * \return The recorder whose manifest writeManifest() writes.
     */
    [[nodiscard]] RunRecorder &run() noexcept;

    /*!
     * \brief Builds the writers and starts them. Call once.
     *
     * \param[in]  writers Writer blocks: type "csv", "netcdf_ugrid",
     *                     "hdf5_ugrid" or "geopackage", with the
     *                     configuration a composition document takes.
     * \param[out] message Names the writer that could not start and why, or
     *                     an id that two components have; cleared on success.
     * \return True when every writer is ready.
     */
    [[nodiscard]] bool open(const std::vector<WriterSpec> &writers, std::string &message);

    /*!
     * \brief Hands what each component now holds to the writers.
     *
     * Each component is recorded at its own time, and not again at a time it
     * has been recorded at. When a component has no clock, all are recorded
     * at the number of calls.
     *
     * \param[out] message Names the output that could not be read, or the
     *                     writer that failed; cleared on success.
     * \return False when something could not be recorded.
     */
    [[nodiscard]] bool record(std::string &message);

    /*!
     * \brief Waits until everything is written and closes the files.
     *
     * \return What the writers reported; empty when all succeeded.
     */
    std::vector<std::string> close();

    /*!
     * \brief Writes the run's manifest. Call once, after close().
     *
     * \param[in]  path    The manifest, from the recorder's directory on.
     * \param[in]  status  How the run ended.
     * \param[out] message Why it could not be written.
     * \return True when the manifest was written.
     */
    [[nodiscard]] bool writeManifest(const std::filesystem::path &path, RunStatus status,
                                     std::string &message);

    //! \return The manifest that writeManifest() wrote; empty before.
    [[nodiscard]] const std::filesystem::path &manifestPath() const noexcept;

    /*!
     * \brief The Julian day a component has reached.
     *
     * \param[in] component Any component.
     * \return Its current time; NaN when it has no clock.
     */
    [[nodiscard]] static double timeOf(const HydroCouple::IModelComponent &component);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl; //!< The writers and the record.
};

} // namespace HydroCouple::SDK::IO

#endif // HYDROCOUPLESDK_IO_OUTPUTRECORDER_H
