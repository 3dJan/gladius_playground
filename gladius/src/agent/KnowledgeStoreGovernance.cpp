#include "KnowledgeStore.h"

#include "../SearchText.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <set>
#include <utility>

namespace gladius::agent
{
    namespace
    {
        /// @brief Category spellings the agent has invented over time, folded onto one each
        constexpr std::array<std::pair<char const *, char const *>, 3> kCategoryAliases{{
          {"gladius-snippet-language", "snippet-language"},
          {"snippet-authoring", "snippet-language"},
          {"geometry-convention", "geometry-pattern"}}};

        std::string toLowerCopy(std::string s)
        {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
            return s;
        }
    } // namespace

    std::size_t KnowledgeStore::normaliseCategoriesLocked()
    {
        std::size_t rewritten = 0;
        for (auto & e : m_entries)
        {
            auto const it = std::find_if(kCategoryAliases.begin(),
                                         kCategoryAliases.end(),
                                         [&](auto const & alias) {
                                             return toLowerCopy(e.category) == alias.first;
                                         });
            if (it != kCategoryAliases.end())
            {
                e.category = it->second;
                ++rewritten;
            }
        }
        return rewritten;
    }

    std::size_t KnowledgeStore::normaliseCategories()
    {
        std::size_t rewritten = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            rewritten = normaliseCategoriesLocked();
        }
        if (rewritten != 0)
        {
            (void) save();
        }
        return rewritten;
    }

    std::vector<std::pair<std::string, std::string>> KnowledgeStore::findSuspectPairs() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        struct Tokenised
        {
            std::string id;
            std::set<std::string> tokens;
        };
        std::vector<Tokenised> items;
        items.reserve(m_entries.size());
        for (auto const & e : m_entries)
        {
            auto tokens = gladius::search::queryTokens(e.title + " " + e.summary);
            items.push_back(Tokenised{e.id, std::set<std::string>(tokens.begin(), tokens.end())});
        }

        std::vector<std::pair<std::string, std::string>> pairs;
        for (std::size_t i = 0; i < items.size(); ++i)
        {
            for (std::size_t j = i + 1; j < items.size(); ++j)
            {
                std::size_t shared = 0;
                for (auto const & t : items[i].tokens)
                {
                    if (items[j].tokens.count(t) != 0)
                    {
                        ++shared;
                    }
                }
                auto const smaller = std::min(items[i].tokens.size(), items[j].tokens.size());
                // Containment on the smaller entry's vocabulary: two write-ups of one lesson share
                // most of it, unrelated entries rarely pass a third of it.
                if (smaller >= 8 && shared * 3 >= smaller)
                {
                    pairs.emplace_back(items[i].id, items[j].id);
                }
            }
        }
        return pairs;
    }

    std::string KnowledgeStore::compactTimestamp(std::string const & isoTimestamp)
    {
        std::string compact;
        for (char c : isoTimestamp)
        {
            if (std::isdigit(static_cast<unsigned char>(c)) != 0)
            {
                compact.push_back(c);
            }
        }
        return compact;
    }

    std::filesystem::path KnowledgeStore::writeBackup() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_storagePath.empty())
        {
            return {};
        }
        try
        {
            auto backupPath = m_storagePath;
            backupPath.replace_filename("agent_knowledge-" + compactTimestamp(currentIsoTimestamp())
                                        + ".json");
            if (!writeJsonTo(backupPath))
            {
                return {};
            }
            return backupPath;
        }
        catch (...)
        {
            return {};
        }
    }
} // namespace gladius::agent
