// Execution Limits section of the Agent Provider Settings panel. Each row is a "Limit X" checkbox:
// checked means a constraint is active and reveals its slider; unchecked removes the limit
// (0 in config = unlimited). Values are written to the config immediately, so a crash or exit
// never loses the choice. The rows live here instead of AgentPanels.cpp to keep that file about
// run control.

#include "AgentPanels.h"
#include "../ConfigManager.h"

#include <imgui.h>

#include <algorithm>
#include <chrono>
#include <cstddef>

namespace gladius::ui
{
    namespace
    {
        constexpr int kFallbackWallTimeMinutes = 15;
        constexpr int kFallbackMaxModelTurns = 64;
        constexpr int kFallbackMaxToolCalls = 256;
        constexpr int kFallbackMaxViewportReviews = 16;

        std::chrono::milliseconds wallTimeFromMinutes(int minutes)
        {
            return std::chrono::milliseconds(std::max(0, minutes) * 60000);
        }

        int minutesFromWallTime(std::chrono::milliseconds const duration)
        {
            return static_cast<int>(duration.count() / 60000);
        }
    } // namespace

    void AgentPanels::renderExecutionLimits()
    {
        auto persist = [this](char const * key, int value) {
            if (m_configManager != nullptr)
            {
                m_configManager->setValue<int>("Agent", key, value);
                m_configManager->save();
            }
        };

        bool limitTurns = m_limits.maxModelTurns > 0;
        if (ImGui::Checkbox("Limit model turns", &limitTurns))
        {
            m_limits.maxModelTurns = limitTurns ? kFallbackMaxModelTurns : 0;
            persist("maxModelTurns", m_limits.maxModelTurns);
        }
        if (limitTurns)
        {
            int maxTurns = m_limits.maxModelTurns;
            if (ImGui::SliderInt("Max model turns", &maxTurns, 1, 1024))
            {
                m_limits.maxModelTurns = maxTurns;
                persist("maxModelTurns", maxTurns);
            }
        }

        bool limitToolCalls = m_limits.maxToolCalls > 0;
        if (ImGui::Checkbox("Limit tool calls", &limitToolCalls))
        {
            m_limits.maxToolCalls =
              limitToolCalls ? static_cast<std::size_t>(kFallbackMaxToolCalls) : 0;
            persist("maxToolCalls", static_cast<int>(m_limits.maxToolCalls));
        }
        if (limitToolCalls)
        {
            int maxToolCalls = static_cast<int>(m_limits.maxToolCalls);
            if (ImGui::SliderInt("Max tool calls", &maxToolCalls, 1, 4096))
            {
                m_limits.maxToolCalls = static_cast<std::size_t>(maxToolCalls);
                persist("maxToolCalls", maxToolCalls);
            }
        }

        bool limitViewportReviews = m_limits.maxViewportReviews > 0;
        if (ImGui::Checkbox("Limit viewport reviews", &limitViewportReviews))
        {
            m_limits.maxViewportReviews =
              limitViewportReviews ? static_cast<std::size_t>(kFallbackMaxViewportReviews) : 0;
            persist("maxViewportReviews", static_cast<int>(m_limits.maxViewportReviews));
        }
        if (limitViewportReviews)
        {
            int maxViewportReviews = static_cast<int>(m_limits.maxViewportReviews);
            if (ImGui::SliderInt("Max viewport reviews", &maxViewportReviews, 1, 64))
            {
                m_limits.maxViewportReviews = static_cast<std::size_t>(maxViewportReviews);
                persist("maxViewportReviews", maxViewportReviews);
            }
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("Viewport images the agent may request per segment. Each image "
                                  "costs a fixed share of every later turn.");
            }
        }

        bool limitVisualReviews = m_maxVisualReviews > 0;
        if (ImGui::Checkbox("Limit visual reviews", &limitVisualReviews))
        {
            m_maxVisualReviews = limitVisualReviews ? static_cast<std::size_t>(kFallbackMaxViewportReviews)
                                                    : 0;
            persist("maxVisualReviews", static_cast<int>(m_maxVisualReviews));
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Independent vision-judge calls per continuous run. Each costs four "
                              "viewport captures plus one vision completion; unlimited suits local "
                              "models with no call cost.");
        }
        if (limitVisualReviews)
        {
            int maxVisualReviews = static_cast<int>(m_maxVisualReviews);
            if (ImGui::SliderInt("Max visual reviews", &maxVisualReviews, 1, 16))
            {
                m_maxVisualReviews = static_cast<std::size_t>(maxVisualReviews);
                persist("maxVisualReviews", maxVisualReviews);
            }
        }

        bool limitWallTime = m_limits.maxWallTime.count() > 0;
        if (ImGui::Checkbox("Limit wall time", &limitWallTime))
        {
            m_limits.maxWallTime =
              limitWallTime ? wallTimeFromMinutes(kFallbackWallTimeMinutes)
                            : std::chrono::milliseconds(0);
            persist("maxWallTimeMinutes", minutesFromWallTime(m_limits.maxWallTime));
        }
        if (limitWallTime)
        {
            int wallTimeMinutes = minutesFromWallTime(m_limits.maxWallTime);
            if (ImGui::SliderInt("Wall time limit", &wallTimeMinutes, 1, 720, "%d min"))
            {
                m_limits.maxWallTime = wallTimeFromMinutes(wallTimeMinutes);
                persist("maxWallTimeMinutes", wallTimeMinutes);
            }
        }

        if (ImGui::Button("Clear all limits"))
        {
            m_limits.maxModelTurns = 0;
            m_limits.maxToolCalls = 0;
            m_limits.maxViewportReviews = 0;
            m_limits.maxWallTime = std::chrono::milliseconds(0);
            persist("maxModelTurns", 0);
            persist("maxToolCalls", 0);
            persist("maxViewportReviews", 0);
            persist("maxWallTimeMinutes", 0);
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Long design sessions with local models usually need no limits at "
                              "all; a hit limit parks the run and offers a continue choice.");
        }
    }
} // namespace gladius::ui
