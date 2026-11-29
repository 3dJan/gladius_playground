#include "AgentStatsWindow.h"
#include "SignalColors.h"

#include <IconsFontAwesome5.h>
#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace gladius::ui
{
    namespace
    {
        std::string formatDurationMs(std::int64_t ms)
        {
            if (ms < 1000)
            {
                return std::to_string(ms) + " ms";
            }
            double const secs = static_cast<double>(ms) / 1000.0;
            char buf[48];
            if (secs < 60.0)
            {
                std::snprintf(buf, sizeof(buf), "%.2f s", secs);
            }
            else
            {
                int const mins = static_cast<int>(secs) / 60;
                double const rem = secs - static_cast<double>(mins * 60);
                std::snprintf(buf, sizeof(buf), "%dm %.1fs", mins, rem);
            }
            return buf;
        }

        std::string formatTokens(std::int64_t tokens)
        {
            char buf[48];
            if (tokens >= 1000000)
            {
                std::snprintf(buf, sizeof(buf), "%.2fM", static_cast<double>(tokens) / 1e6);
                return buf;
            }
            if (tokens >= 1000)
            {
                std::snprintf(buf, sizeof(buf), "%.1fk", static_cast<double>(tokens) / 1e3);
                return buf;
            }
            return std::to_string(tokens);
        }

        void drawTimeBreakdownBar(agent::trace::AgentTraceProfile const & profile)
        {
            struct Segment
            {
                char const * label;
                std::int64_t ms;
                ImU32 color;
            };

            std::vector<Segment> const segments = {
              {"Prefill", profile.modelPrefillMs, IM_COL32(76, 148, 224, 255)},
              {"Thinking", profile.modelThinkingMs, IM_COL32(170, 118, 218, 255)},
              {"Generate", profile.modelGenerateMs, IM_COL32(72, 184, 130, 255)},
              {"Tools", profile.toolMs, IM_COL32(230, 162, 60, 255)},
              {"Context", profile.contextBuildMs, IM_COL32(105, 195, 205, 255)},
              {"Harness", profile.harnessMs, IM_COL32(140, 150, 165, 255)},
              {"Other", profile.unaccountedMs, IM_COL32(90, 95, 105, 255)}};

            std::int64_t total = 0;
            for (auto const & s : segments)
            {
                total += std::max<std::int64_t>(0, s.ms);
            }
            if (total <= 0)
            {
                ImGui::TextDisabled("No timing data recorded yet.");
                return;
            }

            float const width = std::max(120.f, ImGui::GetContentRegionAvail().x);
            float const height = ImGui::GetFontSize() * 1.4f;
            ImVec2 const origin = ImGui::GetCursorScreenPos();
            ImDrawList * dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(origin,
                              ImVec2(origin.x + width, origin.y + height),
                              IM_COL32(40, 42, 48, 255),
                              4.0f);

            float cursorX = origin.x;
            for (auto const & seg : segments)
            {
                if (seg.ms <= 0)
                {
                    continue;
                }
                float const frac = static_cast<float>(seg.ms) / static_cast<float>(total);
                float const segW = frac * width;
                if (segW >= 1.0f)
                {
                    dl->AddRectFilled(ImVec2(cursorX, origin.y),
                                      ImVec2(cursorX + segW, origin.y + height),
                                      seg.color);
                }
                cursorX += segW;
            }
            ImGui::InvisibleButton("##timeSplitBar", ImVec2(width, height));
            if (ImGui::IsItemHovered())
            {
                ImGui::BeginTooltip();
                for (auto const & seg : segments)
                {
                    if (seg.ms <= 0)
                    {
                        continue;
                    }
                    double const pct =
                      static_cast<double>(seg.ms) * 100.0 / static_cast<double>(total);
                    ImGui::Text("%s: %s (%.1f%%)",
                                seg.label,
                                formatDurationMs(seg.ms).c_str(),
                                pct);
                }
                ImGui::EndTooltip();
            }

            // Compact inline legend
            bool first = true;
            for (auto const & seg : segments)
            {
                if (seg.ms <= 0)
                {
                    continue;
                }
                if (!first)
                {
                    ImGui::SameLine();
                }
                first = false;
                ImVec4 const col = ImGui::ColorConvertU32ToFloat4(seg.color);
                ImGui::TextColored(col, "%s %s", seg.label, formatDurationMs(seg.ms).c_str());
            }
        }

        void drawTurnTokenAndCachePlot(agent::trace::AgentTraceProfile const & profile)
        {
            if (profile.turnTimeline.empty())
            {
                ImGui::TextDisabled("No turns recorded yet.");
                return;
            }

            std::int64_t maxTokens = 1;
            for (auto const & pt : profile.turnTimeline)
            {
                std::int64_t const sum = pt.totalPromptTokens + pt.outputTokens;
                maxTokens = std::max(maxTokens, sum);
            }

            float const width = std::max(180.f, ImGui::GetContentRegionAvail().x);
            float const height = ImGui::GetFontSize() * 9.5f;
            ImVec2 const origin = ImGui::GetCursorScreenPos();
            ImDrawList * dl = ImGui::GetWindowDrawList();

            dl->AddRectFilled(origin,
                              ImVec2(origin.x + width, origin.y + height),
                              IM_COL32(28, 30, 35, 255),
                              4.0f);

            // Horizontal guide lines at 50% and 100%
            dl->AddLine(ImVec2(origin.x, origin.y + height * 0.5f),
                        ImVec2(origin.x + width, origin.y + height * 0.5f),
                        IM_COL32(60, 64, 72, 160));

            std::size_t const n = profile.turnTimeline.size();
            float const padX = 6.0f;
            float const padTop = ImGui::GetFontSize() * 1.1f;
            float const padBottom = 4.0f;
            float const plotW = std::max(10.0f, width - padX * 2.0f);
            float const plotH = std::max(10.0f, height - padTop - padBottom);
            float const slotW = plotW / static_cast<float>(n);
            float const barW = std::max(3.0f, std::min(28.0f, slotW * 0.72f));

            ImU32 const colCacheRead = IM_COL32(72, 184, 130, 255);
            ImU32 const colCacheWrite = IM_COL32(230, 162, 60, 255);
            ImU32 const colUncached = IM_COL32(76, 148, 224, 255);
            ImU32 const colOutput = IM_COL32(170, 118, 218, 255);

            int hoveredIdx = -1;
            ImVec2 const mouse = ImGui::GetMousePos();

            for (std::size_t i = 0; i < n; ++i)
            {
                auto const & pt = profile.turnTimeline[i];
                float const x0 = origin.x + padX + static_cast<float>(i) * slotW + (slotW - barW) * 0.5f;
                float const x1 = x0 + barW;
                float yBase = origin.y + padTop + plotH;

                auto drawSlice = [&](std::int64_t val, ImU32 color)
                {
                    if (val <= 0)
                    {
                        return;
                    }
                    float const h =
                      (static_cast<float>(val) / static_cast<float>(maxTokens)) * plotH;
                    float const yTop = std::max(origin.y + padTop, yBase - h);
                    dl->AddRectFilled(ImVec2(x0, yTop), ImVec2(x1, yBase), color);
                    yBase = yTop;
                };

                drawSlice(pt.cacheReadTokens, colCacheRead);
                drawSlice(pt.cacheWriteTokens, colCacheWrite);
                drawSlice(pt.inputTokens, colUncached);
                drawSlice(pt.outputTokens, colOutput);

                if (pt.escalated)
                {
                    dl->AddText(ImVec2(x0, origin.y + 1.0f), IM_COL32(255, 200, 70, 255), "E");
                }
                if (pt.cacheRewind)
                {
                    dl->AddText(ImVec2(x0 + 8.0f, origin.y + 1.0f), IM_COL32(240, 90, 90, 255), "!");
                }

                if (mouse.x >= x0 && mouse.x <= x1 && mouse.y >= origin.y && mouse.y <= origin.y + height)
                {
                    hoveredIdx = static_cast<int>(i);
                }
            }

            ImGui::InvisibleButton("##turnTokenPlot", ImVec2(width, height));
            if (hoveredIdx >= 0)
            {
                auto const & pt = profile.turnTimeline[static_cast<std::size_t>(hoveredIdx)];
                ImGui::BeginTooltip();
                ImGui::Text("Turn %zu (%s)", pt.turnIndex, pt.taskId.c_str());
                if (!pt.model.empty())
                {
                    ImGui::Text("Model: %s%s", pt.model.c_str(), pt.escalated ? " [ESCALATED]" : "");
                }
                ImGui::Text("Duration: %s (TTFT %s)",
                            formatDurationMs(pt.durationMs).c_str(),
                            formatDurationMs(pt.ttftMs).c_str());
                ImGui::Text("Cache Read: %s | Cache Write: %s | Uncached In: %s | Out: %s",
                            formatTokens(pt.cacheReadTokens).c_str(),
                            formatTokens(pt.cacheWriteTokens).c_str(),
                            formatTokens(pt.inputTokens).c_str(),
                            formatTokens(pt.outputTokens).c_str());
                ImGui::Text("Cache Hit: %.1f%%%s",
                            pt.cacheHitRate * 100.0,
                            pt.cacheRewind ? " [CACHE REWIND]" : "");
                ImGui::EndTooltip();
            }

            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(colCacheRead), "Cache Read");
            ImGui::SameLine();
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(colCacheWrite), "Cache Write");
            ImGui::SameLine();
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(colUncached), "Uncached Input");
            ImGui::SameLine();
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(colOutput), "Output");
            ImGui::SameLine();
            ImGui::TextDisabled("| E=Escalated !=Cache Rewind");
        }

        void drawTurnLatencyPlot(agent::trace::AgentTraceProfile const & profile)
        {
            if (profile.turnTimeline.empty())
            {
                return;
            }
            std::vector<float> durations;
            std::vector<float> ttfts;
            durations.reserve(profile.turnTimeline.size());
            ttfts.reserve(profile.turnTimeline.size());
            float maxMs = 1.0f;
            for (auto const & pt : profile.turnTimeline)
            {
                float const d = static_cast<float>(pt.durationMs);
                float const t = static_cast<float>(pt.ttftMs);
                durations.push_back(d);
                ttfts.push_back(t);
                maxMs = std::max(maxMs, d);
            }
            float const plotW = std::max(180.f, ImGui::GetContentRegionAvail().x);
            float const plotH = ImGui::GetFontSize() * 4.5f;
            ImGui::PlotHistogram("Turn Duration (ms)",
                                 durations.data(),
                                 static_cast<int>(durations.size()),
                                 0,
                                 nullptr,
                                 0.0f,
                                 maxMs,
                                 ImVec2(plotW * 0.48f, plotH));
            ImGui::SameLine();
            ImGui::PlotLines("TTFT (ms)",
                             ttfts.data(),
                             static_cast<int>(ttfts.size()),
                             0,
                             nullptr,
                             0.0f,
                             maxMs,
                             ImVec2(plotW * 0.48f, plotH));
        }
    } // namespace

    void AgentStatsWindow::render(bool & open,
                                  agent::trace::AgentTraceRecorder const * liveTrace,
                                  bool isRunning,
                                  agent::trace::SessionTraceHistory const & sessionHistory,
                                  std::vector<agent::ProviderProfile> const & profiles)
    {
        if (!open)
        {
            return;
        }
        (void) profiles;

        ImGui::SetNextWindowSize(ImVec2(760.0f, 560.0f), ImGuiCond_FirstUseEver);
        if (!ImGui::Begin(ICON_FA_CHART_BAR " Design Agent Statistics", &open))
        {
            ImGui::End();
            return;
        }

        // Scope selector
        int scopeInt = static_cast<int>(m_scope);
        if (ImGui::RadioButton(isRunning ? "Live Run" : "Latest Run", &scopeInt, 0))
        {
            m_scope = ScopeMode::CurrentOrLastRun;
        }
        ImGui::SameLine();
        if (ImGui::RadioButton("Session Total", &scopeInt, 1))
        {
            m_scope = ScopeMode::SessionTotal;
        }
        if (!sessionHistory.runs().empty())
        {
            ImGui::SameLine();
            if (ImGui::RadioButton("By Run", &scopeInt, 2))
            {
                m_scope = ScopeMode::SpecificRun;
            }
            if (m_scope == ScopeMode::SpecificRun)
            {
                ImGui::SameLine();
                m_selectedRunIndex = std::clamp(
                  m_selectedRunIndex, 0, static_cast<int>(sessionHistory.runs().size()) - 1);
                auto const & selRun =
                  sessionHistory.runs()[static_cast<std::size_t>(m_selectedRunIndex)];
                std::string const preview =
                  "#" + std::to_string(m_selectedRunIndex + 1) + " " + selRun.label;
                ImGui::SetNextItemWidth(220.0f);
                if (ImGui::BeginCombo("##selectRun", preview.c_str()))
                {
                    for (int i = 0; i < static_cast<int>(sessionHistory.runs().size()); ++i)
                    {
                        auto const & r = sessionHistory.runs()[static_cast<std::size_t>(i)];
                        std::string const itemLabel =
                          "#" + std::to_string(i + 1) + " " + r.label;
                        if (ImGui::Selectable(itemLabel.c_str(), i == m_selectedRunIndex))
                        {
                            m_selectedRunIndex = i;
                        }
                    }
                    ImGui::EndCombo();
                }
            }
        }

        agent::trace::AgentTraceProfile profile;
        if (m_scope == ScopeMode::SessionTotal)
        {
            profile = sessionHistory.aggregate();
            if (isRunning && liveTrace != nullptr)
            {
                auto const live = agent::trace::analyzeTrace(liveTrace->recordsSnapshot());
                profile.wallMs += live.wallMs;
                profile.turns += live.turns;
                profile.toolCalls += live.toolCalls;
                profile.totalPromptTokens += live.totalPromptTokens;
                profile.totalInputTokens += live.totalInputTokens;
                profile.totalCacheReadTokens += live.totalCacheReadTokens;
                profile.totalCacheWriteTokens += live.totalCacheWriteTokens;
                profile.totalOutputTokens += live.totalOutputTokens;
                if (profile.totalPromptTokens > 0)
                {
                    profile.promptCacheHitRate =
                      static_cast<double>(profile.totalCacheReadTokens)
                      / static_cast<double>(profile.totalPromptTokens);
                }
            }
        }
        else if (m_scope == ScopeMode::SpecificRun && !sessionHistory.runs().empty())
        {
            m_selectedRunIndex = std::clamp(
              m_selectedRunIndex, 0, static_cast<int>(sessionHistory.runs().size()) - 1);
            profile = sessionHistory.runs()[static_cast<std::size_t>(m_selectedRunIndex)].profile;
        }
        else if (liveTrace != nullptr && liveTrace->recordCount() > 0)
        {
            profile = agent::trace::analyzeTrace(liveTrace->recordsSnapshot());
        }
        else if (!sessionHistory.runs().empty())
        {
            profile = sessionHistory.runs().back().profile;
        }

        ImGui::Separator();

        if (profile.turns == 0 && profile.toolCalls == 0)
        {
            ImGui::TextDisabled("No Design Agent run statistics recorded yet. Run the agent to see live telemetry.");
            ImGui::End();
            return;
        }

        // KPI Summary Row
        ImGui::Text("Wall: %s   |   Turns: %zu   |   Tool Calls: %zu (%zu failed)",
                    formatDurationMs(profile.wallMs).c_str(),
                    profile.turns,
                    profile.toolCalls,
                    profile.failedToolCalls);
        ImGui::Text("Tokens: %s prompt (%s cache read, %s cache write, %s uncached) + %s output",
                    formatTokens(profile.totalPromptTokens).c_str(),
                    formatTokens(profile.totalCacheReadTokens).c_str(),
                    formatTokens(profile.totalCacheWriteTokens).c_str(),
                    formatTokens(profile.totalInputTokens).c_str(),
                    formatTokens(profile.totalOutputTokens).c_str());

        ImVec4 const cacheColor =
          profile.promptCacheHitRate >= 0.60
            ? colorOk()
            : (profile.promptCacheHitRate >= 0.25 ? colorWarn() : colorError());
        ImGui::TextColored(cacheColor,
                           "Cache Hit Rate: %.1f%%",
                           profile.promptCacheHitRate * 100.0);
        ImGui::SameLine();
        ImGui::Text("|  Misses: %zu  |  Rewinds: %zu  |  Model Switches: %zu  |  Escalated Turns: %zu",
                    profile.cacheMissTurns,
                    profile.cacheRewindTurns,
                    profile.modelSwitches,
                    profile.escalatedTurns);

        ImGui::Spacing();
        if (ImGui::CollapsingHeader("Time Breakdown", ImGuiTreeNodeFlags_DefaultOpen))
        {
            drawTimeBreakdownBar(profile);
        }

        if (ImGui::CollapsingHeader("Per-Turn Token & Cache Efficiency", ImGuiTreeNodeFlags_DefaultOpen))
        {
            drawTurnTokenAndCachePlot(profile);
            ImGui::Spacing();
            drawTurnLatencyPlot(profile);
        }

        if (ImGui::CollapsingHeader("Grouped by Task / Phase", ImGuiTreeNodeFlags_DefaultOpen))
        {
            if (profile.tasks.empty())
            {
                ImGui::TextDisabled("No per-task breakdown available.");
            }
            else if (ImGui::BeginTable("TasksTable",
                                       8,
                                       ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg
                                         | ImGuiTableFlags_Resizable))
            {
                ImGui::TableSetupColumn("Task / Phase");
                ImGui::TableSetupColumn("Role");
                ImGui::TableSetupColumn("Turns");
                ImGui::TableSetupColumn("Tools (Fail)");
                ImGui::TableSetupColumn("Time");
                ImGui::TableSetupColumn("Prompt Tok");
                ImGui::TableSetupColumn("Output Tok");
                ImGui::TableSetupColumn("Cache Hit %");
                ImGui::TableHeadersRow();
                for (auto const & task : profile.tasks)
                {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(task.taskId.c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(task.role.empty() ? "-" : task.role.c_str());
                    ImGui::TableNextColumn();
                    ImGui::Text("%zu", task.turns);
                    ImGui::TableNextColumn();
                    ImGui::Text("%zu (%zu)", task.toolCalls, task.failedToolCalls);
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(formatDurationMs(task.totalMs).c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(formatTokens(task.totalPromptTokens).c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(formatTokens(task.outputTokens).c_str());
                    ImGui::TableNextColumn();
                    ImGui::Text("%.1f%%", task.cacheHitRate * 100.0);
                }
                ImGui::EndTable();
            }
        }

        if (ImGui::CollapsingHeader("Model & Cache Comparison", ImGuiTreeNodeFlags_DefaultOpen))
        {
            if (profile.models.empty())
            {
                ImGui::TextDisabled("No per-model data available.");
            }
            else if (ImGui::BeginTable("ModelsTable",
                                       8,
                                       ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg
                                         | ImGuiTableFlags_Resizable))
            {
                ImGui::TableSetupColumn("Model");
                ImGui::TableSetupColumn("Turns (Esc)");
                ImGui::TableSetupColumn("Cache Hit %");
                ImGui::TableSetupColumn("Miss / Rewind");
                ImGui::TableSetupColumn("Cache Read");
                ImGui::TableSetupColumn("Uncached In");
                ImGui::TableSetupColumn("Output");
                ImGui::TableSetupColumn("Decode tok/s");
                ImGui::TableHeadersRow();
                for (auto const & m : profile.models)
                {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(m.model.c_str());
                    ImGui::TableNextColumn();
                    ImGui::Text("%zu (%zu)", m.turns, m.escalatedTurns);
                    ImGui::TableNextColumn();
                    ImGui::Text("%.1f%%", m.cacheHitRate * 100.0);
                    ImGui::TableNextColumn();
                    ImGui::Text("%zu / %zu", m.cacheMissTurns, m.cacheRewindTurns);
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(formatTokens(m.cacheReadTokens).c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(formatTokens(m.inputTokens).c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(formatTokens(m.outputTokens).c_str());
                    ImGui::TableNextColumn();
                    ImGui::Text("%.1f", m.meanDecodeTokensPerSec);
                }
                ImGui::EndTable();
            }
        }

        if (ImGui::CollapsingHeader("Top Tools by Wall Time"))
        {
            if (profile.tools.empty())
            {
                ImGui::TextDisabled("No tool calls recorded.");
            }
            else if (ImGui::BeginTable("ToolsTable",
                                       6,
                                       ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg
                                         | ImGuiTableFlags_Resizable))
            {
                ImGui::TableSetupColumn("Tool");
                ImGui::TableSetupColumn("Calls");
                ImGui::TableSetupColumn("Failures");
                ImGui::TableSetupColumn("Total");
                ImGui::TableSetupColumn("Avg");
                ImGui::TableSetupColumn("Max");
                ImGui::TableHeadersRow();
                for (auto const & t : profile.tools)
                {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(t.name.c_str());
                    ImGui::TableNextColumn();
                    ImGui::Text("%zu", t.calls);
                    ImGui::TableNextColumn();
                    ImGui::Text("%zu", t.failures);
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(formatDurationMs(t.totalMs).c_str());
                    ImGui::TableNextColumn();
                    std::int64_t const avg =
                      t.calls > 0 ? t.totalMs / static_cast<std::int64_t>(t.calls) : 0;
                    ImGui::TextUnformatted(formatDurationMs(avg).c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(formatDurationMs(t.maxMs).c_str());
                }
                ImGui::EndTable();
            }
        }

        ImGui::End();
    }
} // namespace gladius::ui
