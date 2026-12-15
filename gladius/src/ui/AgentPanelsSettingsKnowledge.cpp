#include "AgentPanels.h"

#include "../agent/KnowledgeStore.h"

#include <IconsFontAwesome5.h>
#include <imgui.h>
#include <tinyfiledialogs/tinyfiledialogs.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace gladius::ui
{
    namespace
    {
        constexpr std::size_t kKnowledgeFilterCapacity = 128;

        /// @brief Bytes of the store file on disk, 0 when it does not exist yet
        [[nodiscard]] std::uintmax_t storeFileSize(std::filesystem::path const & path)
        {
            if (path.empty())
            {
                return 0;
            }
            std::error_code ec;
            return std::filesystem::file_size(path, ec);
        }

        /// @brief Case-insensitive substring test used by the list filter
        [[nodiscard]] bool containsCaseInsensitive(std::string haystack, std::string needle)
        {
            if (needle.empty())
            {
                return true;
            }
            std::transform(haystack.begin(), haystack.end(), haystack.begin(), [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
            std::transform(needle.begin(), needle.end(), needle.begin(), [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
            return haystack.find(needle) != std::string::npos;
        }

        [[nodiscard]] bool matchesFilter(agent::KnowledgeEntry const & entry, std::string const & filter)
        {
            if (filter.empty())
            {
                return true;
            }
            std::string const joined = entry.id + " " + entry.title + " " + entry.category + " "
                                     + entry.summary;
            return containsCaseInsensitive(joined, filter);
        }
    } // namespace

    void AgentPanels::renderKnowledgeBase()
    {
        auto const path = m_knowledge.storagePath();
        auto const entries = m_knowledge.listAll();
        auto const suspects = m_knowledge.findSuspectPairs();

        ImGui::TextDisabled("%d entries, %llu KB on disk",
                            static_cast<int>(entries.size()),
                            static_cast<unsigned long long>(storeFileSize(path) / 1024));
        if (!path.empty())
        {
            ImGui::TextDisabled("File: %s", path.string().c_str());
        }
        if (!suspects.empty())
        {
            ImGui::TextWrapped("%d pairs of entries talk about the same topic in different words. "
                               "Read both and delete the one that is wrong or outdated - the store "
                               "never merges them on its own.",
                               static_cast<int>(suspects.size()));
        }

        std::vector<std::string> suspectIds;
        for (auto const & pair : suspects)
        {
            suspectIds.push_back(pair.first);
            suspectIds.push_back(pair.second);
        }
        auto const isSuspect = [&](std::string const & id) {
            return std::find(suspectIds.begin(), suspectIds.end(), id) != suspectIds.end();
        };

        if (ImGui::Button(ICON_FA_DOWNLOAD " Export"))
        {
            char const * patterns[] = {"*.json"};
            auto const baseDir = path.empty() ? std::filesystem::current_path() : path.parent_path();
            auto const chosen = tinyfd_saveFileDialog("Export knowledge base",
                                                     baseDir.string().c_str(),
                                                     1,
                                                     patterns,
                                                     "JSON");
            if (chosen != nullptr && chosen[0] != '\0')
            {
                std::ofstream out(chosen, std::ios::trunc);
                std::ostringstream body;
                for (auto const & e : entries)
                {
                    body << e.id << " [" << e.category << "] " << e.title << '\n'
                         << e.summary << "\n\n";
                }
                out << body.str();
            }
        }
        ImGui::SameLine();
        if (ImGui::Button(ICON_FA_TRASH " Clear all"))
        {
            if (!m_knowledgeClearArmed)
            {
                m_knowledgeClearArmed = true;
                m_knowledgeBackupFailed = false;
            }
            else
            {
                auto const backup = m_knowledge.writeBackup();
                if (backup.empty())
                {
                    m_knowledgeBackupFailed = true;
                }
                else
                {
                    m_knowledge.clear();
                    m_knowledgeExpanded.clear();
                }
                m_knowledgeClearArmed = false;
            }
        }
        if (m_knowledgeClearArmed)
        {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4{1.0f, 0.6f, 0.2f, 1.0f}, "Click again to delete everything");
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Deletes every stored learning. A dated backup is written next to the "
                              "store first, and the clear is refused when that backup cannot be "
                              "created.");
        }
        if (m_knowledgeBackupFailed)
        {
            ImGui::TextColored(ImVec4{1.0f, 0.3f, 0.3f, 1.0f},
                               "Clear refused: no backup could be written.");
        }

        ImGui::SetNextItemWidth(-1.f);
        ImGui::InputText("##knowledgeFilter",
                         m_knowledgeFilter.data(),
                         kKnowledgeFilterCapacity);

        for (auto const & entry : entries)
        {
            if (!matchesFilter(entry, m_knowledgeFilter.data()))
            {
                continue;
            }
            ImGui::PushID(entry.id.c_str());
            ImGui::Separator();
            ImGui::TextUnformatted(entry.title.c_str());
            if (isSuspect(entry.id))
            {
                ImGui::SameLine();
                ImGui::TextColored(ImVec4{1.0f, 0.6f, 0.2f, 1.0f}, "possible duplicate");
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Delete"))
            {
                (void) m_knowledge.remove(entry.id);
                if (m_knowledgeExpanded == entry.id)
                {
                    m_knowledgeExpanded.clear();
                }
            }
            ImGui::TextDisabled("%s | %s | used %d | %s",
                                entry.id.c_str(),
                                entry.category.c_str(),
                                entry.useCount,
                                entry.updatedAt.c_str());
            if (!entry.tags.empty())
            {
                std::string tags;
                for (auto const & tag : entry.tags)
                {
                    tags += (tags.empty() ? "" : ", ") + tag;
                }
                ImGui::TextDisabled("tags: %s", tags.c_str());
            }
            bool expanded = m_knowledgeExpanded == entry.id;
            if (ImGui::SmallButton(expanded ? "Hide" : "Show summary"))
            {
                m_knowledgeExpanded = expanded ? std::string{} : entry.id;
            }
            if (expanded)
            {
                ImGui::Indent();
                ImGui::PushTextWrapPos(0.f);
                ImGui::TextWrapped("%s", entry.summary.c_str());
                ImGui::PopTextWrapPos();
                ImGui::Unindent();
            }
            ImGui::PopID();
        }
    }
} // namespace gladius::ui
