#include "AgentPanels.h"
#include "../design/ManufacturingValidator.h"

#include "AgentRequestTuning.h"
#include "ClipboardImageHelper.h"
#include "WebCredentialDialog.h"
#include "AgentDemoState.h"
#include "OrbitalCamera.h"
#include "SignalColors.h"
#include "../ConfigManager.h"
#include "../Document.h"
#include "../compute/ViewportFraming.h"
#include "../ExpressionParser.h"
#include "../ExpressionToGraphConverter.h"
#include "../ProgramSnippetApplier.h"
#include "../agent/VisionJudge.h"
#include "../agent/providers/AnthropicProvider.h"
#include "../agent/providers/FallbackProvider.h"
#include "../agent/providers/OpenAiProvider.h"
#include "../agent/trace/AgentTrace.h"
#include "../agent/trace/AgentTraceProfile.h"
#include "../design/Renderability.h"
#if defined(GLADIUS_ENABLE_OPENCL)
#include "../compute/ComputeCore.h"
#endif

#ifndef __EMSCRIPTEN__
#include <sago/platform_folders.h>
#endif

#include <IconsFontAwesome5.h>
#include <imgui.h>
#include <lodepng.h>
#include <tinyfiledialogs/tinyfiledialogs.h>
#if defined(GLADIUS_UI_BACKEND_OPENGL)
#include <glad/glad.h>
#endif
#if defined(GLADIUS_UI_BACKEND_WEBGPU)
#include "../compute/ApplicationComputeRuntime.h"
#include "../webgpu/WebGPUComputeContext.h"
#endif

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>


namespace gladius::ui
{
    design::DesignGraph const & AgentPanels::uiGraph() const noexcept
    {
        return m_running.load() ? m_uiGraph : m_graph;
    }

    design::TodoStore const & AgentPanels::uiTodos() const noexcept
    {
        return m_running.load() ? m_uiTodos : m_todos;
    }

    std::map<std::string, std::vector<design::LibraryRef>> const &
    AgentPanels::uiLibrarySelection() const noexcept
    {
        if (m_running.load())
        {
            return m_uiLibrarySelection;
        }
        return m_toolCtx != nullptr ? m_toolCtx->librarySelection : m_uiLibrarySelection;
    }

    bool AgentPanels::uiLibrarySelectionReported() const noexcept
    {
        if (m_running.load())
        {
            return m_uiLibrarySelectionReported;
        }
        return m_toolCtx != nullptr && m_toolCtx->librarySelectionReported;
    }

    void AgentPanels::publishUiSnapshot()
    {
        PublishedDesignState snapshot{m_graph, m_todos};
        if (m_toolCtx != nullptr)
        {
            snapshot.librarySelection = m_toolCtx->librarySelection;
            snapshot.librarySelectionReported = m_toolCtx->librarySelectionReported;
        }
        std::lock_guard<std::mutex> lock(m_publishedStateMutex);
        m_publishedState = std::move(snapshot);
    }

    void AgentPanels::consumePublishedUiSnapshot()
    {
        std::optional<PublishedDesignState> snapshot;
        {
            std::lock_guard<std::mutex> lock(m_publishedStateMutex);
            if (m_publishedState.has_value())
            {
                snapshot = std::move(m_publishedState);
                m_publishedState.reset();
            }
        }
        if (snapshot.has_value())
        {
            m_uiGraph = std::move(snapshot->graph);
            m_uiTodos = std::move(snapshot->todos);
            m_uiLibrarySelection = std::move(snapshot->librarySelection);
            m_uiLibrarySelectionReported = snapshot->librarySelectionReported;
        }
    }

    void AgentPanels::stageGoalEdit(std::string goal)
    {
        if (m_running.load())
        {
            m_uiGraph.setGoal(goal);
            std::lock_guard<std::mutex> lock(m_pendingGoalMutex);
            m_pendingGoal = std::move(goal);
            return;
        }
        m_graph.setGoal(std::move(goal));
    }

    void AgentPanels::applyPendingGoalEdit()
    {
        std::optional<std::string> goal;
        {
            std::lock_guard<std::mutex> lock(m_pendingGoalMutex);
            if (m_pendingGoal.has_value())
            {
                goal = std::move(m_pendingGoal);
                m_pendingGoal.reset();
            }
        }
        if (goal.has_value())
        {
            m_graph.setGoal(std::move(*goal));
        }
    }

    void AgentPanels::drainEvents()
    {
        pollModelFetch();
        pollCredentialDialog();
        consumePublishedUiSnapshot();
        if (!m_running.load() && m_steeringClosed)
        {
            m_steeringClosed = false;
            applyLeftoverSteers();
        }
#ifdef __EMSCRIPTEN__
        if (m_webRunTask && m_webRunTask->is_ready())
        {
            m_webRunTask.reset();
        }
        if (m_webConfirmHandle && m_confirmationResolved)
        {
            auto h = std::exchange(m_webConfirmHandle, {});
            h.resume();
        }
        // A answered design question parks the run coroutine on this thread too.
        if (auto h = m_userDecisions.takeResumable())
        {
            h.resume();
        }
        {
            ClipboardImageResult webClip;
            if (ClipboardImageHelper::consumePendingWebImage(webClip) && webClip.success)
            {
                (void) attachImageBytes(webClip.filename,
                                        std::move(webClip.pngBytes),
                                        webClip.mimeType);
            }
        }
#endif
        pollImageAttachments();
        if (m_documentModifiedPending.exchange(false) && m_onDocumentModified)
        {
            m_onDocumentModified();
        }

        for (auto const & ev : m_eventQueue.drain())
        {
            if (auto const * td = std::get_if<agent::TextDeltaEvent>(&ev))
            {
                m_streamingBuffer += td->text;
            }
            else if (auto const * re = std::get_if<agent::ReasoningEvent>(&ev))
            {
                constexpr std::size_t kMaxReasoningEntries = 200;
                if (m_reasoningLog.size() >= kMaxReasoningEntries)
                {
                    m_reasoningLog.erase(m_reasoningLog.begin());
                }
                m_reasoningLog.push_back(re->text);
            }
            else if (auto const * ts = std::get_if<agent::ToolCallStartedEvent>(&ev))
            {
                m_activeToolName = ts->name;
                m_activityLog.push_back({"Running " + ts->name, ts->arguments.dump(), true});
            }
            else if (auto const * tc = std::get_if<agent::ToolCallCompletedEvent>(&ev))
            {
                m_activeToolName.clear();
                std::string label = (tc->success ? "Completed " : "Failed ") + tc->name;
                if (!tc->success && tc->result.is_object())
                {
                    std::string const errMsg = tc->result.value("error", "");
                    if (!errMsg.empty())
                    {
                        label += ": " + errMsg;
                    }
                    m_lastToolError = label;
                    m_lastToolErrorHint = tc->result.value("hint", "");
                }
                else if (tc->success)
                {
                    m_lastToolError.clear();
                    m_lastToolErrorHint.clear();
                }
                m_activityLog.push_back({std::move(label), tc->result.dump(), tc->success});
            }
            else if (auto const * ig = std::get_if<agent::ImageGeneratedEvent>(&ev))
            {
                std::string const key = "act_" + std::to_string(m_nextAttachmentId++);
                std::string const label =
                  ig->caption.empty() ? "Generated image" : ("Image from " + ig->caption);
                m_activityLog.push_back(
                  ActivityEntry{label, ig->caption, true, ig->image, key});
            }
            else if (auto const * ud = std::get_if<agent::UserDecisionRequiredEvent>(&ev))
            {
                std::lock_guard<std::mutex> lock(m_confirmMutex);
                m_pendingConfirmPrompt = ud->prompt;
                m_awaitingConfirmation = true;
                m_confirmationResolved = false;
            }
            else if (auto const * ac = std::get_if<agent::AgentCompletedEvent>(&ev))
            {
                m_activeToolName.clear();
                m_streamingBuffer.clear();
                m_retryNotice.clear();
                // The streak ended successfully: a later failure gets the full retry budget.
                m_autonomousRetries = 0;
                m_autoRetryPending = false;
                // The run answered on its own, so there is nothing left to retry.
                m_lastRunPrompt.clear();
                m_lastRunAppended = false;
                m_lastAgentMessage = ac->summary;
                m_awaitingUserReply = ac->awaitingUserReply;
                saveSessionState();
            }
            else if (auto const * lim = std::get_if<agent::AgentLimitReachedEvent>(&ev))
            {
                // The run parks on the worker; the banner offers the continue choices. This is not
                // an error, so m_lastError stays untouched and keeps showing real failures only.
                m_activeToolName.clear();
                m_streamingBuffer.clear();
                m_pendingLimitKind = lim->kind;
                m_pendingLimitError = lim->error;
                m_pendingLimitUsed = lim->used;
            }
            else if (auto const * pr = std::get_if<agent::ProviderRetryEvent>(&ev))
            {
                // The retry is what the run is doing right now, so it belongs on the status line.
                // The failed attempt's streamed text has to go: the retried stream re-emits it.
                m_streamingBuffer.clear();
                m_activeToolName.clear();
                m_retryNotice = "Retry " + std::to_string(pr->attempt) + "/"
                              + std::to_string(pr->maxAttempts) + ": "
                              + (pr->providerLabel.empty() ? "provider" : pr->providerLabel)
                              + (pr->error.message.empty() ? "" : (" (" + pr->error.message + ")"));
            }
            else if (auto const * af = std::get_if<agent::AgentFailedEvent>(&ev))
            {
                m_activeToolName.clear();
                m_lastError = af->error;
                m_lastProviderError = af->errorInfo;
                m_streamingBuffer.clear();
                m_retryNotice.clear();
                // Autonomous mode retries a failed run on its own, bounded by the retry budget.
                // A run the user stopped is not a failure to recover from.
                m_autoRetryPending =
                  m_policy.autonomy() == agent::AutonomyLevel::WorkAutonomously
                  && af->errorInfo.kind != agent::ProviderErrorKind::Cancelled;
                saveSessionState();
            }
        }
    }

    agent::DecisionPolicy AgentPanels::decisionPolicy() const
    {
        // Questions are only useful when a human is watching the panel: a run that works on its own
        // must take the recommendation instead of parking forever.
        return m_policy.autonomy() == agent::AutonomyLevel::WorkAutonomously
                 ? agent::DecisionPolicy::UseRecommendation
                 : agent::DecisionPolicy::AskUser;
    }

    bool AgentPanels::primaryModelSupportsVision() const
    {
        if (m_primarySelection.model.empty())
        {
            return true;
        }
        auto const it = std::find_if(m_providerProfiles.begin(),
                                     m_providerProfiles.end(),
                                     [&](agent::ProviderProfile const & profile) {
                                         return profile.id == m_primarySelection.profileId;
                                     });
        return it == m_providerProfiles.end()
               || agent::modelSupportsVision(*it, m_primarySelection.model);
    }

    agent::DesignContextSnapshot AgentPanels::buildContextSnapshot()
    {
        // Requirement and goal edits from the UI wait here: this lambda runs on the run thread, at
        // the point where the loop is about to build its request, so the graph stays single-writer
        // and the edits land in this turn's live context as user requirement changes.
        applyPendingGoalEdit();
        m_requirementEdits.applyTo(m_graph);
        agent::DesignContextSnapshot snap;
        snap.autonomy = m_policy.autonomy();
        if (m_toolCtx != nullptr)
        {
            snap.goalSummary = m_toolCtx->userRequest;
        }
        // Continuing a conversation is the only signal that earlier turns are relevant. The
        // presence of template functions is not: every document has them.
        snap.isIncremental = m_conversation.size() > 1;
        snap.isFollowUpRequest = m_followUpRequest && m_graph.phase() != design::DesignPhase::Complete;
        if (m_document && m_document->getAssembly())
        {
            // Only what the build item can reach is the current model. Leftover functions from an
            // earlier design are noise and are summarized as a count instead of being listed.
            std::set<Lib3MF_uint32> reachable;
            if (auto const * depGraph = m_document->getResourceDependencyGraph())
            {
                reachable = depGraph->getAllRequiredResourceIdsForBuildItems();
            }
            constexpr std::size_t kMaxListedFunctions = 12;
            std::string funcList;
            std::size_t listed = 0;
            std::size_t hidden = 0;
            for (auto const & [fid, model] : m_document->getAssembly()->getFunctions())
            {
                if (!model)
                {
                    continue;
                }
                bool const isReachable = reachable.empty() || reachable.count(fid) != 0;
                if (isReachable && listed < kMaxListedFunctions)
                {
                    funcList += "- " + model->getDisplayName().value_or(std::to_string(fid))
                                + " (id=" + std::to_string(fid) + ")\n";
                    ++listed;
                }
                else
                {
                    ++hidden;
                }
            }
            if (hidden > 0)
            {
                funcList += "- " + std::to_string(hidden)
                            + " further functions are not part of the current model (use "
                              "get_model_summary if you need them)\n";
            }
            if (!funcList.empty())
            {
                funcList += "- Preserve the existing model unless the user asks to replace it.\n";
            }
            snap.existingModelSummary = std::move(funcList);
        }
        for (auto const & req : m_graph.requirements())
        {
            snap.requirementsSummary += "- " + req.id + " [" + req.category
                                        + (req.mandatory ? ", mandatory" : ", optional")
                                        + (req.derivedByAi ? ", AI-derived" : ", user-stated") + "] \""
                                        + req.description + "\"\n";
        }
        for (auto const & ch : m_graph.consumePendingRequirementChanges())
        {
            snap.requirementChangesSummary += "- " + ch + "\n";
        }
        snap.designPhase = design::toString(m_graph.phase());
        if (m_document != nullptr)
        {
            // Cheaper for the model than discovering it at finish_design or in a blank viewport
            // screenshot: the reason is stated before the next snippet is written.
            auto const facts = design::collectRenderabilityFacts(m_document);
            if (!facts.isRenderable())
            {
                snap.renderabilitySummary = facts.blockersAsText();
            }
            // Probing costs a full grid sample, so the per-turn path reports the reason the last
            // probe left behind rather than re-probing every turn.
            snap.renderWarningSummary = facts.warningsAsText();
            if (snap.renderWarningSummary.empty())
            {
                if (auto const failure = m_document->getBoundsFailure(); failure.has_value())
                {
                    snap.renderWarningSummary = failure->toText();
                }
            }
        }
        snap.designGraphSummary = m_graph.summarize();
        auto const ruleSet = design::ManufacturingValidator::resolveRuleSet(m_graph, &m_manufacturingRules);
        snap.manufacturingConstraints = "Active DfAM rule set: " + ruleSet.id + " (" + ruleSet.displayName
                                       + ", family=" + ruleSet.family + ")\n";
        if (ruleSet.isUnconstrained())
        {
            // Listing disabled rules would only invite the agent to "fix" constraints that do not
            // exist; state plainly that nothing is being measured instead.
            snap.manufacturingConstraints =
              "Active DfAM rule set: " + ruleSet.id
              + " (No constraints): this design carries no manufacturing limits. Printability metrics "
                "are not measured and no DfAM rule can block finish_design. Geometry, bounds, interface "
                "and visual gates still apply.\n"
                "Switch back to a process rule set with set_manufacturing_process when the design has to\n"
                "be manufactured.\n";
        }
        else
        {
            for (auto const & rule : ruleSet.rules)
            {
                snap.manufacturingConstraints += "- " + rule.id + ": "
                                                 + (rule.enabled ? design::ruleSeverityName(rule.severity)
                                                                 : std::string{"disabled"})
                                                 + "\n";
            }
            snap.manufacturingConstraints +=
              "- limits: minWallThickness=" + std::to_string(ruleSet.limits.minWallThicknessMm)
              + "mm, maxUnsupportedOverhangRatio=" + std::to_string(ruleSet.limits.maxUnsupportedOverhangRatio)
              + ", maxBridgeLength=" + std::to_string(ruleSet.limits.maxBridgeLengthMm) + "mm";
            if (ruleSet.isPowderBed())
            {
                snap.manufacturingConstraints += ", maxTrappedPowderVolume="
                                                 + std::to_string(ruleSet.limits.maxTrappedPowderVolumeMm3)
                                                 + "mm3, minEvacuationOpeningArea="
                                                 + std::to_string(ruleSet.limits.minEvacuationOpeningAreaMm2)
                                                 + "mm2";
            }
            snap.manufacturingConstraints +=
              "\nAdjust via set_manufacturing_rules (per graph) or the Manufacturing Rules panel.\n";
        }
        snap.todoSummary = m_todos.summarize();
        snap.designPlanSummary = m_graph.plan().summarizeCard();
        publishUiSnapshot();
        return snap;
    }

    bool AgentPanels::hasUsableModel() const
    {
        // The legacy single-provider config still counts: a run falls back to it when the profile
        // list has nothing usable.
        if (m_modelBuf[0] != '\0')
        {
            return true;
        }
        for (auto const & prof : m_providerProfiles)
        {
            for (auto const & model : prof.models)
            {
                if (isModelUsable(prof, model))
                {
                    return true;
                }
            }
        }
        return false;
    }


} // namespace gladius::ui
