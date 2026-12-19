#pragma once

#include "EventLogger.h"
#include "io/3mf/SaveSnapshot.h"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <thread>

namespace gladius
{
    class Document;
}

namespace gladius::agent
{
    /// Default maximum number of rolling continuous-mode snapshot files to retain.
    constexpr std::size_t kDefaultSnapshotRetention = 50;

    /**
     * @brief Resolves the directory where rolling snapshots should be stored.
     *
     * Uses `<documentDir>/snapshots` when the document has a filename, and falls back to
     * `backupFallbackDir` (or `BackupManager::getBackupDirectory() / "agent-snapshots"`) when
     * the document is unsaved.
     */
    [[nodiscard]] std::filesystem::path
    resolveSnapshotDirectory(std::optional<std::filesystem::path> const & documentFilename,
                             std::filesystem::path const & backupFallbackDir = {});

    /**
     * @brief Writes an immutable SaveSnapshot to `targetPath` atomically via temp file + rename.
     *
     * Never touches the live Document's filename or dirty flag.
     * @return true when the snapshot package was written and renamed into place.
     */
    [[nodiscard]] bool writeSnapshotAtomically(std::filesystem::path const & targetPath,
                                               io::SaveSnapshot const & snapshot,
                                               events::SharedLogger const & logger);

    /**
     * @brief Prunes rolling snapshot files in `directory`, retaining the newest `maxKeep`.
     *
     * Removes both `<stemPrefix>.snap-*.3mf` and any matching `.json` sidecar files.
     * @return Number of snapshot `.3mf` files removed.
     */
    std::size_t pruneSnapshots(std::filesystem::path const & directory,
                               std::string const & stemPrefix,
                               std::size_t maxKeep);

    /**
     * @brief Captures immutable SaveSnapshots synchronously and writes them asynchronously in FIFO order.
     *
     * Enforces atomic temp-file writes, optional JSON sidecar manifests, and rolling retention.
     */
    class RollingSnapshotRecorder
    {
      public:
        explicit RollingSnapshotRecorder(events::SharedLogger logger = {},
                                         std::size_t maxKeep = kDefaultSnapshotRetention,
                                         std::filesystem::path backupFallbackDir = {});
        ~RollingSnapshotRecorder();

        RollingSnapshotRecorder(RollingSnapshotRecorder const &) = delete;
        RollingSnapshotRecorder & operator=(RollingSnapshotRecorder const &) = delete;
        RollingSnapshotRecorder(RollingSnapshotRecorder &&) = delete;
        RollingSnapshotRecorder & operator=(RollingSnapshotRecorder &&) = delete;

        /**
         * @brief Captures a snapshot from `doc` and enqueues it for atomic background write.
         * @return Target `.3mf` snapshot path when enqueued, or empty path on capture failure.
         */
        std::filesystem::path captureAndWrite(Document const & doc,
                                              std::string const & label,
                                              nlohmann::json manifestExtra = nlohmann::json::object());

        /// @brief Blocks until all queued snapshot writes have completed.
        void flush();

        /// @brief Returns the number of snapshot writes that succeeded so far.
        [[nodiscard]] std::size_t writtenCount() const noexcept;

      private:
        struct WriteJob
        {
            std::filesystem::path directory;
            std::filesystem::path modelPath;
            std::filesystem::path manifestPath;
            std::string stemPrefix;
            std::string label;
            io::SaveSnapshot snapshot;
            nlohmann::json manifest;
        };

        void workerLoop();

        events::SharedLogger m_logger;
        std::size_t m_maxKeep{kDefaultSnapshotRetention};
        std::filesystem::path m_backupFallbackDir;
        std::uint64_t m_sequence{0};
        std::size_t m_writtenCount{0};

        mutable std::mutex m_mutex;
        std::condition_variable m_cv;
        std::deque<WriteJob> m_queue;
        bool m_stopping{false};
        bool m_busy{false};
        std::thread m_worker;
    };

} // namespace gladius::agent
