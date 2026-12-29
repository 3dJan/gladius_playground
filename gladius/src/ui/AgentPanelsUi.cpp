// UI half of the Design Agent: the single consolidated panel, its persistent footer, and the
// collapsible diagnostics. State, run control, and persistence stay in AgentPanels.cpp.

#include "AgentPanelDocking.h"
#include "AgentPanels.h"
#include "SignalColors.h"

#include "AgentPanelMetrics.h"
#include "AgentPanelWidgets.h"
#include "AgentWorkflow.h"
#include "AgentWorkflowAnimation.h"
#include "AgentWorkflowView.h"
#include "ClipboardImageHelper.h"
#include "WorkflowArtifacts.h"

#include "../Document.h"

#include <IconsFontAwesome5.h>
#include <imgui.h>
#include <tinyfiledialogs/tinyfiledialogs.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <string>
#include <vector>

namespace gladius::ui
{
    namespace
    {
        /// @brief One-line token cost split of a trace profile, shared by the panel and the copy
        std::string formatTokenCost(agent::trace::AgentTraceProfile const & profile)
        {
            return "new=" + std::to_string(profile.totalInputTokens)
                   + " cached=" + std::to_string(profile.totalCacheReadTokens)
                   + " cacheWrite=" + std::to_string(profile.totalCacheWriteTokens)
                   + " output=" + std::to_string(profile.totalOutputTokens)
                   + " total=" + std::to_string(profile.totalPromptTokens + profile.totalOutputTokens);
        }
    } // namespace

    WorkflowSignals AgentPanels::workflowSignals() const
    {
        auto const & graph = uiGraph();
        auto const & todos = uiTodos();
        WorkflowSignals signals;
        signals.running = m_running.load();
        signals.agentFailed = !m_lastError.empty();
        signals.planningBlocked = hasBlockedPlanning(todos);
        signals.awaitingUserReply = m_awaitingUserReply && !m_running.load();
        std::size_t passed = 0;
        countDeterministicResults(graph, passed, signals.deterministicWarnings);
        return signals;
    }

    std::string AgentPanels::phaseSummary(std::size_t index) const
    {
        auto const & graph = uiGraph();
        auto const & todos = uiTodos();
        if (index == indexOf(WorkflowPhase::Understand))
        {
            std::size_t const hard = static_cast<std::size_t>(
              std::count_if(graph.requirements().begin(),
                            graph.requirements().end(),
                            [](design::Requirement const & r) { return r.mandatory; }));
            std::size_t const soft = graph.requirements().size() - hard;
            if (graph.requirements().empty())
            {
                return "Nothing captured yet";
            }
            return std::to_string(hard) + (hard == 1 ? " constraint, " : " constraints, ")
                 + std::to_string(soft) + (soft == 1 ? " preference" : " preferences");
        }
        if (index == indexOf(WorkflowPhase::Decompose))
        {
            if (graph.nodes().empty())
            {
                return "Not decomposed yet";
            }
            return std::to_string(graph.nodes().size()) + " elements";
        }
        if (index == indexOf(WorkflowPhase::Explore))
        {
            std::size_t ready = 0;
            std::size_t rejected = 0;
            for (auto const & [id, variant] : graph.variants())
            {
                (void) id;
                (variant.status == design::DesignStatus::Rejected ? rejected : ready)++;
            }
            std::size_t libraryItems = 0;
            for (auto const & [nodeId, refs] : uiLibrarySelection())
            {
                (void) nodeId;
                libraryItems += refs.size();
            }
            if (graph.variants().empty() && libraryItems == 0)
            {
                return "No alternatives generated yet";
            }
            std::string text = std::to_string(ready) + " alternatives ready";
            if (rejected > 0)
            {
                text += ", " + std::to_string(rejected) + " rejected";
            }
            if (libraryItems > 0)
            {
                text += ", " + std::to_string(libraryItems) + " library items imported";
            }
            return text;
        }
        if (index == indexOf(WorkflowPhase::Develop))
        {
            std::size_t const done = static_cast<std::size_t>(
              std::count_if(todos.items().begin(),
                            todos.items().end(),
                            [](design::TodoItem const & t) {
                                return t.status == design::TodoStatus::Done;
                            }));
            if (todos.items().empty())
            {
                return "No planning tasks yet";
            }
            std::string text = std::to_string(done) + " of "
                               + std::to_string(todos.items().size()) + " tasks complete";
            if (graph.iteration() > 0)
            {
                text = "Iteration " + std::to_string(graph.iteration()) + " - " + text;
            }
            return text;
        }

        std::size_t passed = 0;
        std::size_t warnings = 0;
        countDeterministicResults(graph, passed, warnings);
        if (isDesignComplete(graph))
        {
            if (passed + warnings == 0)
            {
                return "Design finished - 0 checks measured (unverified)";
            }
            if (warnings > 0)
            {
                return "Design finished - " + std::to_string(passed) + " ok, "
                     + std::to_string(warnings) + " warnings";
            }
            return "Design finished - " + std::to_string(passed) + " checks measured";
        }
        if (passed + warnings == 0)
        {
            return "Nothing measured yet";
        }
        return std::to_string(passed) + " measured ok, " + std::to_string(warnings) + " warnings";
    }

    void AgentPanels::render()
    {
        // Event handling and the autonomous retry pump must run even while the panel is hidden
        // or collapsed: an overnight run must not depend on the window being drawn to recover.
        drainEvents();
        maybeAutoRetryFailedRun();
        if (!m_visible)
        {
            return;
        }
        renderWorkflowPanel();
        if (m_showSettings)
        {
            renderProviderSettingsPanel();
        }
        if (m_showStatsWindow)
        {
            agent::trace::SessionTraceHistory historyCopy;
            {
                std::lock_guard<std::mutex> lock(m_traceHistoryMutex);
                historyCopy = m_sessionTraceHistory;
            }
            m_statsWindow.render(m_showStatsWindow,
                                 m_liveTraceRecorder.get(),
                                 m_running.load(),
                                 historyCopy,
                                 m_providerProfiles);
        }
        if (m_showSetupWizard)
        {
            renderProviderSetupWizard();
        }
        if (m_showImageSetupWizard)
        {
            renderImageProviderSetupWizard();
        }
        if (m_showRulesPanel)
        {
            m_rulesPanel.render(m_showRulesPanel,
                                m_running.load() ? nullptr : &m_graph,
                                m_manufacturingRules,
                                m_toolCtx ? m_toolCtx->manufacturingRulesUserFile
                                           : std::filesystem::path());
        }
        m_imageViewer.render([this](std::string const & key,
                                    std::vector<std::byte> const & bytes,
                                    int & outW,
                                    int & outH)
                             { return getOrCreatePreviewTexture(key, bytes, outW, outH); });
    }

    void AgentPanels::renderWorkflowPanel()
    {
        // The panel draws its own header, so ImGui's title bar is replaced rather than styled.
        // No position or size is requested: while docked (the default) the dockspace owns both, and a
        // SetNextWindowPos would undock the panel every frame.
        // Full screen on a phone means rows would otherwise run into the physical screen edge.
        bool const compact = SurfaceProfileStore::instance().isCompact();
        if (compact)
        {
            float const edgeMargin =
              ImGui::GetIO().DisplaySize.x * (1.f - agentMetrics::panelCompactContentMaxWidthRatio) *
              0.5f;
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                                ImVec2(edgeMargin, ImGui::GetStyle().WindowPadding.y));
        }

        if (!ImGui::Begin(kAgentPanelWindowName, &m_visible, ImGuiWindowFlags_NoTitleBar))
        {
            if (compact)
            {
                ImGui::PopStyleVar();
            }
            ImGui::End();
            return;
        }

        renderRemotePrivacyWarning();

        // The chip is drawn after the header, so the header has to reserve its width up front;
        // otherwise its drag handle would sit underneath the chip and swallow the clicks.
        float const chipWidth = modeChipWidth() + AgentPanelHeader::padding();
        AgentPanelHeader::Commands const headerCommands = m_header.render(uiGraph().goal(),
                                                                          chipWidth);
        // The autonomy chip lives in the header, opposite the title: the status line above the
        // composer can be scrolled away or hidden while a run is active, and the mode has to stay
        // visible there.
        drawHeaderModeChip(headerCommands);
        if (headerCommands.goalCommitRequested)
        {
            stageGoalEdit(headerCommands.goalDraft);
        }
        if (headerCommands.settingsRequested)
        {
            m_showSettings = !m_showSettings;
        }
        if (headerCommands.statsRequested)
        {
            m_showStatsWindow = !m_showStatsWindow;
        }
        if (headerCommands.rulesRequested)
        {
            m_showRulesPanel = !m_showRulesPanel;
        }
        if (headerCommands.clearSessionRequested)
        {
            clearSession();
        }
        if (headerCommands.hideRequested)
        {
            m_visible = false;
        }

        auto const & graphForUi = uiGraph();
        WorkflowSignals const signals = workflowSignals();
        auto const states = derivePhaseStates(graphForUi, signals);
        std::size_t const activeIndex = indexOf(activePhaseOf(graphForUi));

        float const nowSeconds = static_cast<float>(ImGui::GetTime());
        if (m_lastActivePhaseIndex != activeIndex)
        {
            // Reaching a new phase expands it: the user always sees what the agent is doing now.
            m_phaseExpanded[activeIndex] = true;
            if (m_lastActivePhaseIndex < kWorkflowPhaseCount)
            {
                m_phaseExpanded[m_lastActivePhaseIndex] = false;
            }
            m_lastActivePhaseIndex = activeIndex;
        }
        m_workflowAnimation.update(activeIndex, states, nowSeconds);

        std::array<std::string, kWorkflowPhaseCount> summaries;
        for (std::size_t i = 0; i < kWorkflowPhaseCount; ++i)
        {
            summaries[i] = phaseSummary(i);
        }

        m_artifacts.activeToolName = m_activeToolName;
        bool const running = m_running.load();
        // While a run holds the authoritative graph and todo store, the UI reads its own published
        // snapshot and routes requirement edits through the staging queue.
        m_artifacts.setDesignState(
          running ? m_uiGraph : m_graph, running ? m_uiTodos : m_todos, running);
        m_artifacts.bindRequirementEdits(running ? &m_requirementEdits : nullptr);
        m_artifacts.setLibrarySelection(&uiLibrarySelection(), uiLibrarySelectionReported());
        m_artifacts.bindManufacturingRules(
          &m_manufacturingRules,
          [this](std::string const & ruleSetId)
          {
              if (m_running.load())
              {
                  return;
              }
              if (auto const * ruleSet = m_manufacturingRules.find(ruleSetId))
              {
                  m_graph.setRuleSetOverride(*ruleSet);
              }
          });
        std::array<AgentWorkflowView::ArtifactRenderer, kWorkflowPhaseCount> const renderers = {
          [this]() { m_artifacts.renderUnderstand(m_workflowAnimation); },
          [this]() { m_artifacts.renderDecompose(m_workflowAnimation); },
          [this]() { m_artifacts.renderExplore(m_workflowAnimation); },
          [this]() { m_artifacts.renderDevelop(m_workflowAnimation); },
          [this]() { m_artifacts.renderValidate(m_workflowAnimation); }};

        float const footerHeight = measureFooter().totalHeight;
        ImGui::BeginChild("WorkflowScroll", ImVec2(0.f, -footerHeight), true);
        m_workflowView.render(states, activeIndex, summaries, m_phaseExpanded, renderers,
                              m_workflowAnimation, running);
        ImGui::Spacing();
        ImGui::Separator();
        renderConversationSection();
        renderDiagnosticsSection();
        ImGui::EndChild();

        renderFooter();
        ImGui::End();
        if (compact)
        {
            ImGui::PopStyleVar();
        }
    }

    std::vector<std::string> AgentPanels::activeEndpointList() const
    {
        std::vector<std::string> endpoints;
        auto const addEndpoint = [&](std::string const & endpoint) {
            if (!endpoint.empty()
                && std::find(endpoints.begin(), endpoints.end(), endpoint) == endpoints.end())
            {
                endpoints.push_back(endpoint);
            }
        };
        addEndpoint(m_endpointBuf);
        auto const addSelectionEndpoint = [&](agent::ModelSelection const & selection) {
            auto pit = std::find_if(m_providerProfiles.begin(),
                                    m_providerProfiles.end(),
                                    [&](agent::ProviderProfile const & p) {
                                        return p.id == selection.profileId;
                                    });
            if (pit != m_providerProfiles.end())
            {
                addEndpoint(pit->endpoint);
            }
        };
        addSelectionEndpoint(m_primarySelection);
        addSelectionEndpoint(m_orchestratorSelection);
        for (auto const & fb : m_fallbackSelections)
        {
            addSelectionEndpoint(fb);
        }
        return endpoints;
    }

    void AgentPanels::renderRemotePrivacyWarning()
    {
        if (m_remotePrivacyAcknowledged)
        {
            return;
        }
        std::string remoteEndpoint;
        for (auto const & endpoint : activeEndpointList())
        {
            if (!agent::isLocalEndpoint(endpoint))
            {
                remoteEndpoint = endpoint;
                break;
            }
        }
        if (remoteEndpoint.empty() || remoteEndpoint == m_remotePrivacyWarnedEndpoint)
        {
            return;
        }
        // Warn once per remote endpoint: nothing is sent anywhere until a run starts, so this is a
        // notice, not a gate. Switching to a different remote endpoint re-arms the warning.
        ImGui::PushStyleColor(ImGuiCol_Text, colorWarn());
        ImGui::TextWrapped(ICON_FA_EXCLAMATION_TRIANGLE
                           " Your provider endpoint \"%s\" is not local. Conversation text, "
                           "validation results and images may be sent there according to the "
                           "Privacy Controls in the provider settings.",
                           remoteEndpoint.c_str());
        ImGui::PopStyleColor();
        if (ImGui::SmallButton("I understand"))
        {
            m_remotePrivacyAcknowledged = true;
            m_remotePrivacyWarnedEndpoint = remoteEndpoint;
            saveSettings();
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Open privacy settings"))
        {
            m_showSettings = true;
        }
        ImGui::Separator();
    }

    void AgentPanels::renderConversationSection()
    {
        // Flat toggle row instead of a CollapsingHeader: same visual family as the section rows.
        // The row is always there, even with an empty transcript, so the section can be discovered
        // before the first turn exists.
        bool const conversationOpen = agentWidgets::toggleRow("##conversationSection",
                                                              ICON_FA_COMMENTS,
                                                              "Conversation",
                                                              m_conversationExpanded);
        auto const pending = m_userDecisions.peek();
        if (!pending.has_value())
        {
            m_userDecisionView.reset();
            m_lastDecisionQuestionId.clear();
            if (!conversationOpen)
            {
                return;
            }
        }

        if (conversationOpen)
        {
            std::vector<AgentConversationView::Turn> const turns
              = AgentConversationView::buildTurns(m_conversation, m_showDeveloperTrace);
            if (turns.empty())
            {
                m_conversationView.renderEmptyHint();
            }
            else
            {
                m_conversationView.render(
                  turns,
                  m_transcriptExpanded,
                  [this](std::string const & key,
                         std::vector<std::byte> const & bytes,
                         int & outW,
                         int & outH) { return getOrCreatePreviewTexture(key, bytes, outW, outH); },
                  [this](AgentConversationView::TurnImage const & image)
                  {
                      m_imageViewer.open(ImageViewerWindow::ImageEntry{
                        image.key, image.label, image.bytes, image.mimeType});
                  });
            }
        }

        if (!pending.has_value())
        {
            return;
        }
        bool const newQuestion = m_lastDecisionQuestionId != pending->id;
        m_lastDecisionQuestionId = pending->id;
        m_userDecisionView.render(*pending, m_userDecisions);
        if (newQuestion)
        {
            ImGui::SetScrollHereY(0.9999f);
        }
    }

    void AgentPanels::renderDiagnosticsSection()
    {
        std::size_t const failedSteps = static_cast<std::size_t>(std::count_if(
          m_activityLog.begin(), m_activityLog.end(), [](ActivityEntry const & e) {
              return !e.success;
          }));
        std::string activityLabel = "Activity log (" + std::to_string(m_activityLog.size())
                                  + " steps";
        if (failedSteps > 0)
        {
            activityLabel += ", " + std::to_string(failedSteps) + " failed";
        }
        activityLabel += ")";
        if (!m_activityLog.empty()
            && agentWidgets::toggleRow("##activityLogSection",
                                       ICON_FA_HISTORY,
                                       activityLabel.c_str(),
                                       m_activityLogExpanded))
        {
            for (std::size_t idx = 0; idx < m_activityLog.size(); ++idx)
            {
                auto const & entry = m_activityLog[idx];
                ImGui::PushID(static_cast<int>(idx));
                ImGui::TextColored(entry.success ? colorInfo() : colorError(),
                                   "%s",
                                   entry.label.c_str());
                ImGui::SameLine();
                if (ImGui::SmallButton("Copy"))
                {
                    std::string const text = entry.label + "\n" + entry.detail;
                    ImGui::SetClipboardText(text.c_str());
                }
                if (entry.image.has_value() && !entry.image->data.empty())
                {
                    int imgW = 0;
                    int imgH = 0;
                    std::uintptr_t const texId = getOrCreatePreviewTexture(
                      entry.imageKey, entry.image->data, imgW, imgH);
                    if (texId != 0u && imgW > 0 && imgH > 0)
                    {
                        float const maxThumb = ImGui::GetFontSize() * 5.0f;
                        float const scale = std::min(maxThumb / static_cast<float>(imgW),
                                                     maxThumb / static_cast<float>(imgH));
                        ImVec2 const thumbSize(std::max(24.f, static_cast<float>(imgW) * scale),
                                               std::max(24.f, static_cast<float>(imgH) * scale));
                        if (ImGui::ImageButton("##activityThumb",
                                               static_cast<ImTextureID>(texId),
                                               thumbSize))
                        {
                            m_imageViewer.open(ImageViewerWindow::ImageEntry{
                              entry.imageKey,
                              entry.detail.empty() ? entry.label : entry.detail,
                              entry.image->data,
                              entry.image->mimeType});
                        }
                        if (ImGui::IsItemHovered())
                        {
                            ImGui::SetTooltip("Click to open image viewer");
                        }
                    }
                }
                if ((!entry.success || m_showDeveloperTrace) && !entry.detail.empty())
                {
                    std::string detail = entry.detail;
                    ImGui::PushID("detail");
                    ImGui::InputTextMultiline("##detail",
                                              detail.data(),
                                              detail.size() + 1,
                                              ImVec2(-1.f, ImGui::GetTextLineHeight() * 4.f),
                                              ImGuiInputTextFlags_ReadOnly);
                    ImGui::PopID();
                }
                ImGui::PopID();
            }
        }

        if (agentWidgets::toggleRow("##diagnosticsSection",
                                    ICON_FA_WRENCH,
                                    "Developer diagnostics",
                                    m_diagnosticsExpanded))
        {
            ImGui::Checkbox("Developer trace", &m_showDeveloperTrace);
            ImGui::SameLine();
            if (ImGui::SmallButton("Copy trace"))
            {
                ImGui::SetClipboardText(buildDeveloperTrace().c_str());
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Clear log"))
            {
                m_activityLog.clear();
                m_reasoningLog.clear();
            }

            ImGui::Text("Model: %s",
                        m_primarySelection.profileId.empty()
                          ? "not selected"
                          : (m_primarySelection.profileId + " / " + m_primarySelection.model).c_str());
            ImGui::Text("Fallbacks: %zu | Phase: %s",
                        m_fallbackSelections.size(),
                        design::toString(uiGraph().phase()));
            if (m_liveTraceRecorder != nullptr)
            {
                auto const recordCount = m_liveTraceRecorder->recordCount();
                if (recordCount > 0)
                {
                    if (recordCount != m_liveTraceProfileRecordCount)
                    {
                        m_liveTraceProfile = agent::trace::analyzeTrace(
                          m_liveTraceRecorder->recordsSnapshot());
                        m_liveTraceProfileRecordCount = recordCount;
                    }
                    ImGui::Text("Token cost: %s", formatTokenCost(m_liveTraceProfile).c_str());
                }
            }
            if (m_modelFetchRunning.load())
            {
                ImGui::TextDisabled("Querying provider models...");
            }
            if (!m_credentialWarning.empty())
            {
                ImGui::TextColored(colorWarn(), "%s", m_credentialWarning.c_str());
            }
            if (!m_lastError.empty())
            {
                ImGui::TextColored(colorError(), "Last error: %s", m_lastError.c_str());
            }
            if (!m_streamingBuffer.empty())
            {
                ImGui::TextDisabled("Streaming: %s", m_streamingBuffer.c_str());
            }

            if (m_showDeveloperTrace)
            {
                for (auto const & msg : m_conversation.messages())
                {
                    for (auto const & part : msg.parts)
                    {
                        if (auto const * tc = std::get_if<agent::ToolCall>(&part))
                        {
                            ImGui::TextWrapped("[ToolCall] %s %s",
                                               tc->name.c_str(),
                                               tc->arguments.dump().c_str());
                        }
                        else if (auto const * tr = std::get_if<agent::ToolResult>(&part))
                        {
                            ImGui::TextWrapped("[ToolResult] %s", tr->value.dump().c_str());
                        }
                    }
                }
                for (std::size_t idx = 0; idx < m_reasoningLog.size(); ++idx)
                {
                    ImGui::PushID(static_cast<int>(idx));
                    ImGui::TextWrapped("[Reasoning %zu] %s", idx + 1, m_reasoningLog[idx].c_str());
                    ImGui::PopID();
                }
            }
        }
    }

    std::string AgentPanels::buildDeveloperTrace() const
    {
        std::string trace;
        for (auto const & entry : m_activityLog)
        {
            trace += entry.label + "\n";
            if (!entry.detail.empty())
            {
                trace += entry.detail + "\n";
            }
        }
        for (auto const & msg : m_conversation.messages())
        {
            char const * role = msg.role == agent::MessageRole::Assistant
                                  ? "Agent"
                                  : (msg.role == agent::MessageRole::Tool ? "Tool" : "User");
            for (auto const & part : msg.parts)
            {
                if (auto const * t = std::get_if<agent::TextContent>(&part))
                {
                    trace += std::string("[") + role + "] " + t->text + "\n";
                }
                else if (auto const * tc = std::get_if<agent::ToolCall>(&part))
                {
                    trace += "[ToolCall] " + tc->name + ": " + tc->arguments.dump() + "\n";
                }
                else if (auto const * tr = std::get_if<agent::ToolResult>(&part))
                {
                    trace += "[ToolResult] " + tr->callId + ": " + tr->value.dump() + "\n";
                }
            }
        }
        for (std::size_t idx = 0; idx < m_reasoningLog.size(); ++idx)
        {
            trace += "[Reasoning " + std::to_string(idx + 1) + "] " + m_reasoningLog[idx] + "\n";
        }
        if (m_liveTraceRecorder != nullptr && m_liveTraceRecorder->recordCount() > 0)
        {
            auto const records = m_liveTraceRecorder->recordsSnapshot();
            auto const profile = agent::trace::analyzeTrace(records);
            trace += "[TokenCost] " + formatTokenCost(profile) + "\n";
            for (auto const & record : records)
            {
                std::string const type = record.value("type", std::string{});
                if (type == "turn")
                {
                    std::string const turn = std::to_string(record.value("turnIndex", 0));
                    if (record.contains("request"))
                    {
                        trace += "[Turn " + turn + " request] "
                               + record["request"].dump(2) + "\n";
                    }
                    if (record.contains("response"))
                    {
                        trace += "[Turn " + turn + " response] "
                               + record["response"].dump(2) + "\n";
                    }
                }
                else if (type == "note"
                         && record.value("kind", std::string{}) == "llm_call")
                {
                    std::string const caller =
                      record.value("caller", std::string{"unknown"});
                    if (record.contains("request"))
                    {
                        trace += "[LLM " + caller + " request] "
                               + record["request"].dump(2) + "\n";
                    }
                    if (record.contains("response"))
                    {
                        trace += "[LLM " + caller + " response] "
                               + record["response"].dump(2) + "\n";
                    }
                }
            }
        }
        if (!m_lastError.empty())
        {
            trace += "[Error] " + m_lastError + "\n";
        }
        return trace;
    }
} // namespace gladius::ui
