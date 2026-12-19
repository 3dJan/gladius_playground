#include "SafeSnapshotWriter.h"

#include "BackupManager.h"
#include "Document.h"
#include "io/3mf/Writer3mf.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <fmt/format.h>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <vector>

namespace gladius::agent
{
    namespace
    {
        [[nodiscard]] std::string currentUtcTimestamp()
        {
            auto const now = std::chrono::system_clock::now();
            auto const timeT = std::chrono::system_clock::to_time_t(now);
            std::tm utcTm{};
#if defined(_WIN32)
            gmtime_s(&utcTm, &timeT);
#else
            gmtime_r(&timeT, &utcTm);
#endif
            std::ostringstream out;
            out << std::put_time(&utcTm, "%Y-%m-%dT%H:%M:%SZ");
            return out.str();
        }

        [[nodiscard]] std::string sanitizeStem(std::string const & stem)
        {
            if (stem.empty())
            {
                return "untitled";
            }
            return stem;
        }
    } // namespace

    std::filesystem::path
    resolveSnapshotDirectory(std::optional<std::filesystem::path> const & documentFilename,
                             std::filesystem::path const & backupFallbackDir)
    {
        if (documentFilename.has_value() && !documentFilename->empty()
            && documentFilename->has_parent_path())
        {
            return documentFilename->parent_path() / "snapshots";
        }
        if (!backupFallbackDir.empty())
        {
            return backupFallbackDir;
        }
        BackupManager backupManager;
        return backupManager.getBackupDirectory() / "agent-snapshots";
    }

    bool writeSnapshotAtomically(std::filesystem::path const & targetPath,
                                 io::SaveSnapshot const & snapshot,
                                 events::SharedLogger const & logger)
    {
        if (!snapshot.model || !snapshot.assembly)
        {
            if (logger)
            {
                logger->addEvent({"Cannot write an incomplete 3MF snapshot.",
                                  events::Severity::Error});
            }
            return false;
        }

        std::error_code dirError;
        if (targetPath.has_parent_path())
        {
            std::filesystem::create_directories(targetPath.parent_path(), dirError);
            if (dirError)
            {
                if (logger)
                {
                    logger->addEvent(
                      {fmt::format("Could not create snapshot directory '{}': {}",
                                   targetPath.parent_path().string(),
                                   dirError.message()),
                       events::Severity::Error});
                }
                return false;
            }
        }

        auto tempPath = targetPath;
        tempPath += ".tmp";

        bool written = false;
        try
        {
            io::Writer3mf writer(logger);
            written = writer.save(tempPath, snapshot, false);
        }
        catch (std::exception const & error)
        {
            if (logger)
            {
                logger->addEvent({fmt::format("Snapshot serialization failed for '{}': {}",
                                              targetPath.string(),
                                              error.what()),
                                  events::Severity::Error});
            }
        }

        if (!written)
        {
            std::error_code removeError;
            std::filesystem::remove(tempPath, removeError);
            return false;
        }

        std::error_code renameError;
        std::filesystem::rename(tempPath, targetPath, renameError);
        if (renameError)
        {
            std::error_code removeError;
            std::filesystem::remove(tempPath, removeError);
            if (logger)
            {
                logger->addEvent({fmt::format("Could not finalize snapshot '{}': {}",
                                              targetPath.string(),
                                              renameError.message()),
                                  events::Severity::Error});
            }
            return false;
        }

        return true;
    }

    std::size_t pruneSnapshots(std::filesystem::path const & directory,
                               std::string const & stemPrefix,
                               std::size_t maxKeep)
    {
        if (maxKeep == 0)
        {
            return 0;
        }

        std::error_code ec;
        if (!std::filesystem::exists(directory, ec) || ec)
        {
            return 0;
        }

        std::string const expectedPrefix = stemPrefix + ".snap-";
        std::vector<std::filesystem::path> matches;
        for (auto const & entry : std::filesystem::directory_iterator(directory, ec))
        {
            if (ec || !entry.is_regular_file())
            {
                continue;
            }
            auto const name = entry.path().filename().string();
            if (name.rfind(expectedPrefix, 0) == 0 && entry.path().extension() == ".3mf")
            {
                matches.push_back(entry.path());
            }
        }

        if (matches.size() <= maxKeep)
        {
            return 0;
        }

        // Zero-padded sequence numbers sort chronologically by filename.
        std::sort(matches.begin(), matches.end());
        std::size_t const toRemoveCount = matches.size() - maxKeep;
        std::size_t removed = 0;
        for (std::size_t i = 0; i < toRemoveCount; ++i)
        {
            std::error_code removeError;
            if (std::filesystem::remove(matches[i], removeError) && !removeError)
            {
                ++removed;
            }
            auto sidecar = matches[i];
            sidecar.replace_extension(".json");
            std::filesystem::remove(sidecar, removeError);
        }
        return removed;
    }

    RollingSnapshotRecorder::RollingSnapshotRecorder(events::SharedLogger logger,
                                                     std::size_t maxKeep,
                                                     std::filesystem::path backupFallbackDir)
        : m_logger(std::move(logger))
        , m_maxKeep(maxKeep)
        , m_backupFallbackDir(std::move(backupFallbackDir))
        , m_worker([this]() { workerLoop(); })
    {
    }

    RollingSnapshotRecorder::~RollingSnapshotRecorder()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stopping = true;
        }
        m_cv.notify_all();
        if (m_worker.joinable())
        {
            m_worker.join();
        }
    }

    std::filesystem::path RollingSnapshotRecorder::captureAndWrite(Document const & doc,
                                                                   std::string const & label,
                                                                   nlohmann::json manifestExtra)
    {
        io::SaveSnapshot snapshot;
        try
        {
            snapshot = doc.createSaveSnapshot();
        }
        catch (std::exception const & error)
        {
            if (m_logger)
            {
                m_logger->addEvent(
                  {fmt::format("Could not capture continuous-mode snapshot '{}': {}",
                               label,
                               error.what()),
                   events::Severity::Warning});
            }
            return {};
        }

        auto const docFilename = doc.getCurrentAssemblyFilename();
        auto const directory = resolveSnapshotDirectory(docFilename, m_backupFallbackDir);
        auto const stemPrefix =
          sanitizeStem(docFilename.has_value() ? docFilename->stem().string() : std::string{});

        std::uint64_t sequence = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            sequence = ++m_sequence;
        }

        std::string const baseName = fmt::format("{}.snap-{:06d}", stemPrefix, sequence);
        std::filesystem::path const modelPath = directory / (baseName + ".3mf");
        std::filesystem::path const manifestPath = directory / (baseName + ".json");

        nlohmann::json manifest =
          manifestExtra.is_object() ? std::move(manifestExtra) : nlohmann::json::object();
        manifest["sequence"] = sequence;
        manifest["label"] = label;
        manifest["timestampUtc"] = currentUtcTimestamp();
        manifest["model"] = modelPath.filename().string();
        manifest["saveVersion"] = snapshot.version;

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_queue.push_back(WriteJob{directory,
                                       modelPath,
                                       manifestPath,
                                       stemPrefix,
                                       label,
                                       std::move(snapshot),
                                       std::move(manifest)});
        }
        m_cv.notify_one();
        return modelPath;
    }

    void RollingSnapshotRecorder::flush()
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_cv.wait(lock, [this]() { return m_queue.empty() && !m_busy; });
    }

    std::size_t RollingSnapshotRecorder::writtenCount() const noexcept
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_writtenCount;
    }

    void RollingSnapshotRecorder::workerLoop()
    {
        while (true)
        {
            WriteJob job;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_cv.wait(lock, [this]() { return m_stopping || !m_queue.empty(); });
                if (m_queue.empty())
                {
                    if (m_stopping)
                    {
                        return;
                    }
                    continue;
                }
                job = std::move(m_queue.front());
                m_queue.pop_front();
                m_busy = true;
            }

            bool const ok = writeSnapshotAtomically(job.modelPath, job.snapshot, m_logger);
            if (ok)
            {
                auto tempManifest = job.manifestPath;
                tempManifest += ".tmp";
                std::ofstream out(tempManifest);
                if (out)
                {
                    out << job.manifest.dump(2);
                    out.close();
                    std::error_code renameError;
                    std::filesystem::rename(tempManifest, job.manifestPath, renameError);
                    if (renameError)
                    {
                        std::filesystem::remove(tempManifest, renameError);
                    }
                }
                (void) pruneSnapshots(job.directory, job.stemPrefix, m_maxKeep);
            }

            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (ok)
                {
                    ++m_writtenCount;
                }
                m_busy = false;
            }
            m_cv.notify_all();
        }
    }

} // namespace gladius::agent
