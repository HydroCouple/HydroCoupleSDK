// SPDX-License-Identifier: MIT
// Copyright (c) 2014-2026 Caleb Buahin
//
// file_bridge.h -- what _files.pyx needs in C++ to read and write files. Every
// class here may be used from several Python threads, one at a time.
#pragma once

#include "text_bridge.h"

#include "hydrocouplesdk/io/csvwriter.h"
#include "hydrocouplesdk/io/geopackagewriter.h"
#include "hydrocouplesdk/io/hdf5ugridwriter.h"
#include "hydrocouplesdk/io/iolibrarylock.h"
#include "hydrocouplesdk/io/meshdefinition.h"
#include "hydrocouplesdk/io/netcdfugridwriter.h"
#include "hydrocouplesdk/io/outputrecorder.h"
#include "hydrocouplesdk/io/resultreader.h"
#include "hydrocouplesdk/io/runmanifest.h"
#include "hydrocouplesdk/io/snapshot.h"
#include "hydrocouplesdk/io/ugridreader.h"
#include "hydrocouplesdk/spatial/raster.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace HydroCouple::SDK::Python {

//! A run's manifest, with a reader for each of its files that was asked for.
class RunFile
{
    std::mutex                                                  m_mutex;
    std::map<std::string, std::unique_ptr<IO::IResultReader>>   m_readers;

    IO::IResultReader *reader(const IO::ResultEntry &entry, std::string &message)
    {
        auto &known = m_readers[entry.format + ":" + entry.artifact];
        if (!known)
        {
            auto opened = IO::createResultReader(entry.format, message);
            if (!opened || !opened->open(manifest.artifactPath(entry), message))
                return nullptr;
            known = std::move(opened);
        }
        return known.get();
    }

public:
    IO::RunManifest manifest;

    bool open(const std::string &path, std::string &message)
    {
        return IO::RunManifest::read(pathOf(path), manifest, message);
    }

    [[nodiscard]] std::string text() const { return manifest.toJson().dump(); }

    [[nodiscard]] std::string artifact(size_t index) const
    {
        return textOf(manifest.artifactPath(manifest.results.at(index)));
    }

    //! The document that opens this run again, recorded at \p path.
    [[nodiscard]] std::string composition(const std::string &path) const
    {
        return IO::compositionForRun(manifest, path).toJson().dump();
    }

    //! Reads a block into \p data: in the recorded kind, or \p asDouble, for
    //! the kinds that the readers do not write into.
    bool read(size_t index, const std::vector<int64_t> &start,
              const std::vector<int64_t> &count, bool asDouble, void *data,
              std::string &message)
    {
        const std::lock_guard lock(m_mutex);
        IO::ResultEntry entry = manifest.results.at(index);
        if (asDouble)
            entry.kind = DataKind::Float64;
        IO::IResultReader *source = reader(entry, message);
        const BufferDescriptor into{.data  = data,
                                    .kind  = entry.kind,
                                    .rank  = static_cast<int32_t>(count.size()),
                                    .shape = count.data()};
        return source && source->read(entry, start, count, into, message);
    }

    bool times(size_t index, std::vector<double> &times, std::string &message)
    {
        const std::lock_guard lock(m_mutex);
        const IO::ResultEntry &entry = manifest.results.at(index);
        IO::IResultReader *source = reader(entry, message);
        return source && source->readTimes(entry, times, message);
    }

    bool mesh(size_t index, IO::MeshDefinition &mesh, std::string &message)
    {
        const std::lock_guard lock(m_mutex);
        const IO::ResultEntry &entry = manifest.results.at(index);
        IO::IResultReader *source = reader(entry, message);
        return source && source->readMesh(entry, mesh, message);
    }
};

//! A writer that Python hands values to, without a writer thread.
class ValueWriter
{
    std::mutex m_mutex;
    bool       m_open = false;
    bool       m_closed = false;
    std::shared_ptr<IO::IOutputWriter> m_writer;

    bool ok(int code, std::string &message) const
    {
        if (code != 0)
            message = m_writer->errorMessage();
        return code == 0;
    }

    bool begin(std::string &message)
    {
        if (m_closed)
        {
            message = "the file is closed";
            return false;
        }
        if (!m_open && !ok(m_writer->initialize(), message))
            return false;
        return m_open = true;
    }

public:
    explicit ValueWriter(IO::IOutputWriter *writer) : m_writer(writer) {}

    [[nodiscard]] bool isOpen() const noexcept { return m_open; }

    bool write(const IO::Snapshot &snapshot, std::string &message)
    {
        const std::lock_guard lock(m_mutex);
        return begin(message) && ok(m_writer->write(snapshot), message);
    }

    //! Writes what belongs in the file even when no values came.
    bool close(std::string &message)
    {
        const std::lock_guard lock(m_mutex);
        if (m_closed)
            return true;
        const bool begun = begin(message);
        m_closed = true;
        return begun && ok(m_writer->finalize(), message);
    }
};

//! Adds a field to \p snapshot, with a copy of its values.
inline void addField(IO::Snapshot &snapshot, const std::string &item, DataKind kind,
                     const std::vector<int64_t> &shape, const void *data, size_t bytes)
{
    IO::FieldSlice field;
    field.itemId = item;
    field.kind   = kind;
    field.shape  = shape;
    field.data.resize(bytes);
    if (bytes)
        std::memcpy(field.data.data(), data, bytes);
    snapshot.addField(std::move(field));
}

//! Runs a RunRecorder's blocks, {"type", "path", ...} each, given as JSON.
inline std::vector<IO::WriterSpec> writersOf(const std::string &json)
{
    std::vector<IO::WriterSpec> writers;
    for (const auto &block : nlohmann::json::parse(json))
        writers.push_back({block.at("type").get<std::string>(),
                           block.at("path").get<std::string>(), block});
    return writers;
}

//! A raster file. GDAL may read a NetCDF or HDF5 file with the libraries that
//! the writers and readers use, so it takes their lock.
class RasterFile
{
public:
    Spatial::Raster raster;

    bool open(const std::string &path, std::string &message)
    {
        const std::lock_guard lock(IO::ioLibraryMutex());
        return raster.open(path, message);
    }

    void close()
    {
        const std::lock_guard lock(IO::ioLibraryMutex());
        raster.close();
    }

    //! Reads a window of a band, a million values at a time.
    bool read(int band, int column, int row, int columns, int rows, double *out)
    {
        const std::lock_guard lock(IO::ioLibraryMutex());
        const Spatial::RasterBand source = raster.band(band);
        const int most = std::max(1, 1'000'000 / std::max(1, columns));
        std::vector<double> block;
        for (int done = 0; done < rows; done += most)
        {
            const int next = std::min(most, rows - done);
            if (!source.readBlock(column, row + done, columns, next, block))
                return false;
            out = std::copy(block.begin(), block.end(), out);
        }
        return true;
    }
};

} // namespace HydroCouple::SDK::Python
