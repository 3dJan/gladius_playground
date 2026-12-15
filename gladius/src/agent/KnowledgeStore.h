#pragma once

#include <filesystem>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gladius::agent
{
    /// @brief Concise, structured unit of agent experience or domain knowledge
    struct KnowledgeEntry
    {
        std::string id;
        std::string title;
        std::string category;
        std::vector<std::string> tags;
        std::string summary;
        std::string createdAt;
        std::string updatedAt;
        int useCount = 0;
    };

    /// @brief Cross-platform persistent knowledge store (desktop & Emscripten IDBFS)
    class KnowledgeStore
    {
      public:
        KnowledgeStore() = default;
        explicit KnowledgeStore(std::filesystem::path storagePath);

        void setStoragePath(std::filesystem::path storagePath);
        [[nodiscard]] std::filesystem::path storagePath() const;

        /// @brief Default cross-platform storage path (sago::getConfigHome()/gladius or /gladius on Web)
        [[nodiscard]] static std::filesystem::path defaultStoragePath();

        bool load();
        bool save() const;

        std::string store(std::string title,
                          std::string category,
                          std::vector<std::string> tags,
                          std::string summary);

        bool update(std::string const & id,
                    std::string const & title,
                    std::string const & category,
                    std::vector<std::string> const & tags,
                    std::string const & summary);

        bool remove(std::string const & id);

        [[nodiscard]] std::vector<KnowledgeEntry> search(std::string const & query,
                                                         std::string const & category = "",
                                                         std::size_t limit = 8);

        [[nodiscard]] std::vector<KnowledgeEntry> listAll() const;

        /// @brief One entry by id, for reading a full summary after a capped search hit
        [[nodiscard]] std::optional<KnowledgeEntry> get(std::string const & id) const;

        [[nodiscard]] std::size_t count() const;

        /// @brief Drop every entry and persist the empty store
        void clear();

        /// @brief Fold known category aliases onto one spelling and persist when anything changed
        /// @return number of entries whose category was rewritten
        std::size_t normaliseCategories();

        /// @brief Copy the current store next to itself with a timestamp suffix
        /// @return the backup path, empty when the platform or the write did not allow it
        [[nodiscard]] std::filesystem::path writeBackup() const;

        /// @brief Pairs of entries that talk about the same thing in different words
        /// @details Diagnostic only: the store never merges or deletes on its own, because only a
        ///          human can tell which side of a contradiction is the correct one.
        [[nodiscard]] std::vector<std::pair<std::string, std::string>> findSuspectPairs() const;

      private:
        mutable std::mutex m_mutex;
        std::filesystem::path m_storagePath;
        std::vector<KnowledgeEntry> m_entries;
        std::size_t m_nextId = 1;

        static std::string currentIsoTimestamp();
        static std::string compactTimestamp(std::string const & isoTimestamp);

        /// @brief Serialize the entries currently held; caller must hold the mutex
        [[nodiscard]] nlohmann::json toJsonLocked() const;
        bool writeJsonTo(std::filesystem::path const & path) const;
        /// @brief Fold category aliases; caller must hold the mutex. Returns entries rewritten
        std::size_t normaliseCategoriesLocked();
    };
} // namespace gladius::agent
