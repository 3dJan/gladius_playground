#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gladius::design
{
    /// @brief One reusable item of the Gladius 3MF library
    struct LibraryEntry
    {
        std::string category;
        std::string name;
        std::string description;
        std::vector<std::string> tags;
        std::vector<std::string> functionNames;
        std::filesystem::path path;
        bool shipped = false;
        std::filesystem::file_time_type modified{};
        std::uintmax_t size = 0;
    };

    /// @brief Ranked search hit
    struct LibraryMatch
    {
        LibraryEntry entry;
        int score = 0;
        /// @brief Description clipped to a context-friendly length
        std::string shortDescription;
    };

    /// @brief One page of ranked library hits
    struct LibrarySearchResult
    {
        std::size_t total = 0;
        std::size_t page = 0;
        std::size_t pageSize = 10;
        bool hasMore = false;
        std::vector<LibraryMatch> items;
    };

    /// @brief Category with its entry count, for orientation without listing items
    struct LibraryCategory
    {
        std::string name;
        std::size_t count = 0;
    };

    /**
     * @brief Cached, rankable index over the user and shipped 3MF libraries
     * @details Metadata is read once per file stamp (mtime + size) instead of on every tool call,
     *          so searching is cheap and a listing can be paged instead of flooding the context.
     *          User entries shadow shipped entries with the same category/name.
     */
    class LibraryIndex
    {
      public:
        LibraryIndex() = default;
        explicit LibraryIndex(std::vector<std::filesystem::path> roots);

        /// @brief Rescan the roots; unchanged files are served from the cache
        void refresh(bool force = false);

        /// @brief Ranked, paged search; an empty query without a category returns no items
        [[nodiscard]] LibrarySearchResult search(std::string const & query,
                                                std::string const & category = {},
                                                std::size_t page = 0,
                                                std::size_t pageSize = 10);

        /// @brief One entry by exact category and name
        [[nodiscard]] std::optional<LibraryEntry> find(std::string const & category,
                                                      std::string const & name);

        /// @brief Known categories and their entry counts
        [[nodiscard]] std::vector<LibraryCategory> categories();

        /// @brief Every indexed entry, sorted by category then name
        /// @details Used by the librarian prompt, which reasons over the whole catalogue
        ///          instead of guessing search keywords.
        [[nodiscard]] std::vector<LibraryEntry> entries();

      private:
        struct FileStamp
        {
            std::filesystem::file_time_type modified{};
            std::uintmax_t size = 0;
        };

        struct CachedFile
        {
            FileStamp stamp;
            LibraryEntry entry;
        };

        [[nodiscard]] std::vector<std::filesystem::path> resolvedRoots() const;
        [[nodiscard]] static bool readEntry(std::filesystem::path const & file,
                                            std::string const & category,
                                            bool shipped,
                                            LibraryEntry & out);

        std::vector<std::filesystem::path> m_roots;
        std::map<std::filesystem::path, CachedFile> m_cache;
        std::map<std::pair<std::string, std::string>, LibraryEntry> m_entries;
        mutable std::mutex m_mutex;
        bool m_refreshed = false;
    };
} // namespace gladius::design
