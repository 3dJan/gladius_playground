#include "LibraryIndex.h"

#include "../FileSystemUtils.h"
#include "../SearchText.h"
#include "../io/3mf/Lib3mfLoader.h"
#include "../io/3mf/LibraryMetadata.h"

#include <algorithm>
#include <cctype>
#include <exception>
#include <sstream>

namespace gladius::design
{
    namespace
    {
        std::string toLowerCopy(std::string s)
        {
            std::transform(s.begin(),
                           s.end(),
                           s.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        }

        std::vector<std::string> splitTags(std::string const & tags)
        {
            std::vector<std::string> out;
            std::istringstream stream(tags);
            std::string token;
            while (std::getline(stream, token, ','))
            {
                auto const first = token.find_first_not_of(" \t");
                auto const last = token.find_last_not_of(" \t");
                if (first != std::string::npos)
                {
                    out.push_back(token.substr(first, last - first + 1));
                }
            }
            return out;
        }

        std::string shortDescription(std::string const & description, std::size_t maxChars = 160)
        {
            if (description.size() <= maxChars)
            {
                return description;
            }
            return description.substr(0, maxChars) + "...";
        }
    } // namespace

    LibraryIndex::LibraryIndex(std::vector<std::filesystem::path> roots)
        : m_roots(std::move(roots))
    {
    }

    std::vector<std::filesystem::path> LibraryIndex::resolvedRoots() const
    {
        if (!m_roots.empty())
        {
            return m_roots;
        }
        return {getShippedLibraryDir(), getUserLibraryDir()};
    }

    bool LibraryIndex::readEntry(std::filesystem::path const & file,
                                 std::string const & category,
                                 bool shipped,
                                 LibraryEntry & out)
    {
        try
        {
            auto wrapper = io::loadLib3mfScoped();
            auto model = wrapper->CreateModel();
            auto reader = model->QueryReader("3mf");
            reader->ReadFromFile(file.string());

            out = LibraryEntry{};
            out.category = category;
            out.name = file.stem().string();
            out.path = file;
            out.shipped = shipped;
            std::error_code ec;
            out.size = std::filesystem::file_size(file, ec);
            out.modified = std::filesystem::last_write_time(file, ec);

            if (auto meta = io::readLibraryMetadata(model))
            {
                out.description = meta->libraryDescription;
                out.tags = splitTags(meta->libraryTags);
            }
            if (auto funcIter = model->GetFunctions())
            {
                while (funcIter->MoveNext())
                {
                    auto func = funcIter->GetCurrentFunction();
                    if (func)
                    {
                        out.functionNames.push_back(func->GetDisplayName());
                    }
                }
            }
            return true;
        }
        catch (...)
        {
            return false;
        }
    }

    void LibraryIndex::refresh(bool force)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_refreshed && !force)
        {
            return;
        }
        auto const shippedRoot = getShippedLibraryDir();

        std::map<std::filesystem::path, CachedFile> newCache;
        std::map<std::pair<std::string, std::string>, LibraryEntry> newEntries;

        std::error_code ec;
        for (auto const & root : resolvedRoots())
        {
            if (!std::filesystem::exists(root, ec) || !std::filesystem::is_directory(root, ec))
            {
                continue;
            }
            bool const shipped = root == shippedRoot;
            for (auto const & categoryDir : std::filesystem::directory_iterator(root, ec))
            {
                if (!categoryDir.is_directory(ec))
                {
                    continue;
                }
                std::string const category = categoryDir.path().filename().string();
                if (category.empty() || category[0] == '.')
                {
                    continue;
                }
                for (auto const & file : std::filesystem::directory_iterator(categoryDir.path(), ec))
                {
                    if (!file.is_regular_file(ec) || file.path().extension() != ".3mf")
                    {
                        continue;
                    }
                    FileStamp stamp;
                    stamp.modified = std::filesystem::last_write_time(file.path(), ec);
                    stamp.size = std::filesystem::file_size(file.path(), ec);

                    auto const cached = m_cache.find(file.path());
                    LibraryEntry entry;
                    if (!force && cached != m_cache.end() && cached->second.stamp.modified == stamp.modified
                        && cached->second.stamp.size == stamp.size)
                    {
                        entry = cached->second.entry;
                    }
                    else if (!readEntry(file.path(), category, shipped, entry))
                    {
                        continue;
                    }
                    entry.shipped = shipped;
                    newCache[file.path()] = CachedFile{stamp, entry};

                    auto const key = std::make_pair(entry.category, entry.name);
                    auto const existing = newEntries.find(key);
                    if (existing == newEntries.end() || (existing->second.shipped && !entry.shipped))
                    {
                        newEntries[key] = entry;
                    }
                }
            }
        }
        m_cache = std::move(newCache);
        m_entries = std::move(newEntries);
        m_refreshed = true;
    }

    LibrarySearchResult LibraryIndex::search(std::string const & query,
                                             std::string const & category,
                                             std::size_t page,
                                             std::size_t pageSize)
    {
        refresh();
        std::lock_guard<std::mutex> lock(m_mutex);

        LibrarySearchResult result;
        result.page = page;
        result.pageSize = std::clamp<std::size_t>(pageSize == 0 ? 10 : pageSize, 1, 25);

        auto const tokens = gladius::search::queryTokens(query);
        std::string const queryLower = toLowerCopy(query);
        bool const hasQuery = !query.empty();
        // A query made only of filler words must not degrade into a full listing.
        if (hasQuery && tokens.empty())
        {
            return result;
        }
        if (!hasQuery && category.empty())
        {
            return result;
        }

        std::vector<LibraryMatch> matches;
        for (auto const & item : m_entries)
        {
            LibraryEntry const & entry = item.second;
            if (!category.empty() && entry.category != category)
            {
                continue;
            }
            std::string const nameLower = toLowerCopy(entry.name);
            std::string const categoryLower = toLowerCopy(entry.category);
            std::string const descriptionLower = toLowerCopy(entry.description);
            std::string tagsJoined;
            for (auto const & tag : entry.tags)
            {
                tagsJoined += " " + toLowerCopy(tag);
            }
            std::string functionsJoined;
            for (auto const & fn : entry.functionNames)
            {
                functionsJoined += " " + toLowerCopy(fn);
            }

            int score = 0;
            if (hasQuery)
            {
                if (nameLower == queryLower)
                {
                    score += 100;
                }
                else if (nameLower.rfind(queryLower, 0) == 0)
                {
                    score += 40;
                }
                for (auto const & token : tokens)
                {
                    if (nameLower.find(token) != std::string::npos)
                    {
                        score += 12;
                    }
                    if (functionsJoined.find(token) != std::string::npos)
                    {
                        score += 8;
                    }
                    if (tagsJoined.find(token) != std::string::npos)
                    {
                        score += 6;
                    }
                    if (categoryLower.find(token) != std::string::npos)
                    {
                        score += 4;
                    }
                    if (descriptionLower.find(token) != std::string::npos)
                    {
                        score += 2;
                    }
                }
                if (score == 0)
                {
                    continue;
                }
            }
            matches.push_back(LibraryMatch{entry, score, shortDescription(entry.description)});
        }

        std::stable_sort(matches.begin(),
                         matches.end(),
                         [](LibraryMatch const & a, LibraryMatch const & b)
                         {
                             if (a.score != b.score)
                             {
                                 return a.score > b.score;
                             }
                             if (a.entry.name != b.entry.name)
                             {
                                 return a.entry.name < b.entry.name;
                             }
                             return a.entry.category < b.entry.category;
                         });

        result.total = matches.size();
        std::size_t const start = page * result.pageSize;
        if (start < matches.size())
        {
            std::size_t const end = std::min(matches.size(), start + result.pageSize);
            result.items.assign(matches.begin() + static_cast<std::ptrdiff_t>(start),
                                matches.begin() + static_cast<std::ptrdiff_t>(end));
        }
        result.hasMore = start + result.pageSize < matches.size();
        return result;
    }

    std::optional<LibraryEntry> LibraryIndex::find(std::string const & category,
                                                   std::string const & name)
    {
        refresh();
        std::lock_guard<std::mutex> lock(m_mutex);
        auto const it = m_entries.find(std::make_pair(category, name));
        if (it == m_entries.end())
        {
            return std::nullopt;
        }
        return it->second;
    }

    std::vector<LibraryCategory> LibraryIndex::categories()
    {
        refresh();
        std::lock_guard<std::mutex> lock(m_mutex);
        std::map<std::string, std::size_t> counts;
        for (auto const & item : m_entries)
        {
            ++counts[item.second.category];
        }
        std::vector<LibraryCategory> out;
        out.reserve(counts.size());
        for (auto const & [name, count] : counts)
        {
            out.push_back(LibraryCategory{name, count});
        }
        return out;
    }

    std::vector<LibraryEntry> LibraryIndex::entries()
    {
        refresh();
        std::lock_guard<std::mutex> lock(m_mutex);
        std::vector<LibraryEntry> out;
        out.reserve(m_entries.size());
        for (auto const & item : m_entries)
        {
            out.push_back(item.second);
        }
        return out;
    }
} // namespace gladius::design
