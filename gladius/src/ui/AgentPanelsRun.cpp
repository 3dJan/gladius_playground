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
#include "../agent/DesignSession.h"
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
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>


namespace gladius::ui
{
    namespace
    {
        /// @brief Opaque per-conversation key for provider-side sticky routing
        std::string makeProviderSessionId()
        {
            std::random_device device;
            std::mt19937_64 generator(device());
            std::uniform_int_distribution<std::uint64_t> distribution;
            char buffer[48];
            std::snprintf(buffer,
                          sizeof(buffer),
                          "gladius-%016llx%016llx",
                          static_cast<unsigned long long>(distribution(generator)),
                          static_cast<unsigned long long>(distribution(generator)));
            return buffer;
        }

        /// @brief Instantiates the provider implementation for an API type
        std::unique_ptr<agent::IAiProvider> makeProvider(agent::ApiType apiType,
                                                         agent::ProviderConfig config)
        {
            if (apiType == agent::ApiType::Anthropic)
            {
                return std::make_unique<agent::AnthropicProvider>(std::move(config));
            }
            return std::make_unique<agent::OpenAiProvider>(std::move(config));
        }

        /// @brief Non-owning provider adapter so sequential session phases share one connection
        class SharedProvider final : public agent::IAiProvider
        {
          public:
            explicit SharedProvider(agent::IAiProvider & inner)
                : m_inner(inner)
            {
            }

            [[nodiscard]] std::string name() const override
            {
                return m_inner.name();
            }

            [[nodiscard]] coro::task<agent::CompletionResponse>
            complete(agent::CompletionRequest const & request,
                     agent::TextDeltaCallback onDelta,
                     io::CancellationToken const & cancellation) override
            {
                co_return co_await m_inner.complete(request, onDelta, cancellation);
            }

          private:
            agent::IAiProvider & m_inner;
        };

        /// @brief Creates an always-on run recorder, with optional JSONL sink when `GLADIUS_AGENT_TRACE` is set
        std::unique_ptr<agent::trace::AgentTraceRecorder> makeSessionTraceRecorder()
        {
            std::filesystem::path outputPath;
#ifndef __EMSCRIPTEN__
            if (char const * const path = std::getenv("GLADIUS_AGENT_TRACE");
                path != nullptr && *path != '\0')
            {
                outputPath = std::filesystem::path{path};
            }
#endif
            auto recorder = std::make_unique<agent::trace::AgentTraceRecorder>(std::move(outputPath));
#ifndef __EMSCRIPTEN__
            // The full conversation is on by default; an explicit 0 keeps the trace compact.
            if (char const * const dump = std::getenv("GLADIUS_AGENT_TRACE_PROMPT");
                dump != nullptr && *dump != '\0' && std::strcmp(dump, "0") == 0)
            {
                recorder->setPromptDumpEnabled(false);
            }
#endif
            recorder->setRunId("interactive");
            recorder->recordRunMeta({{"source", "interactive"}});
            return recorder;
        }

        /// @brief Autonomous-mode retries per failure streak: enough to recover from a bad gate,
        ///        bounded so a persistent failure cannot loop without the user.
        constexpr std::size_t kMaxAutonomousRetries = 3;

#ifndef __EMSCRIPTEN__
        /// @brief Writes the Perfetto timeline and logs the profile of an interactive session trace
        void finishSessionTrace(agent::trace::AgentTraceRecorder & recorder)
        {
            if (recorder.outputFile().empty())
            {
                return;
            }
            auto const profile = agent::trace::analyzeTrace(recorder.recordsSnapshot());
            std::string timelineError;
            recorder.writeTimeline(recorder.timelinePath(), timelineError);
            std::clog << "[agent-trace] " << agent::trace::formatProfileSummary(profile) << '\n';
            if (!timelineError.empty())
            {
                std::clog << "[agent-trace] " << timelineError << '\n';
            }
        }
#endif
    } // namespace

    agent::RetryPolicy AgentPanels::retryPolicy() const noexcept
    {
        return agent::RetryPolicy{m_retryAttempts,
                                  std::chrono::milliseconds(m_retryDelaySeconds * 1000)};
    }

    agent::AgentLimits AgentPanels::runLimits() const
    {
        agent::AgentLimits limits = m_limits;
        if (m_policy.autonomy() == agent::AutonomyLevel::WorkAutonomously)
        {
            limits.maxModelTurns = 0;
            limits.maxToolCalls = 0;
            limits.maxViewportReviews = 0;
            limits.maxWallTime = std::chrono::milliseconds::zero();
        }
        limits.emptyAnswerRetries
          = static_cast<std::size_t>(std::max(0, m_emptyAnswerRetries));
        limits.retry = retryPolicy();
        return limits;
    }

    void AgentPanels::reportProviderRetry(agent::RetryNotice const & notice)
    {
        // The retry belongs on the status line: a run that looks frozen is what makes users stop a
        // run that would have recovered by itself. The text the failed attempt already streamed has
        // to go, because the retried stream re-emits it.
        agent::ProviderRetryEvent ev;
        ev.providerLabel = notice.providerLabel;
        ev.attempt = notice.attempt;
        ev.maxAttempts = notice.maxAttempts;
        ev.error = notice.error;
        m_eventQueue.push(std::move(ev));
    }

    void AgentPanels::startRun(std::string const & userPrompt)
    {
        if (m_running.load() || (userPrompt.empty() && m_pendingImages.empty()))
        {
            return;
        }
        // Refuse before anything is consumed when no provider can answer: the panel shows why
        // nothing started and the conversation keeps the prompt of the previous run.
        if (!hasUsableModel())
        {
            std::string const text = "No provider or model is ready to answer";
            m_lastError = text;
            m_lastProviderError = agent::classifyErrorText(text, true);
            return;
        }

        // A new request starts a new failure streak: autonomous retries are available again.
        m_autonomousRetries = 0;
        m_autoRetryPending = false;

        bool const appended = !userPrompt.empty() || !m_pendingImages.empty();
        if (appended)
        {
            // A prompt that arrives after the design was finished extends the requirements: re-open
            // the design so the new request is iterated on instead of being reported as done.
            m_followUpRequest = m_graph.reopenForFollowUpRequest(userPrompt);

            agent::Message msg;
            msg.role = agent::MessageRole::User;
            if (!userPrompt.empty())
            {
                msg.parts.emplace_back(agent::TextContent{userPrompt});
            }
            for (auto & img : m_pendingImages)
            {
                if (!img.comment.empty())
                {
                    msg.parts.emplace_back(agent::TextContent{
                      "[Attached image '" + img.filename + "' comment: " + img.comment + "]"});
                }
                if (!img.bytes.empty())
                {
                    m_graph.addReferenceImage(
                      userPrompt,
                      img.comment.empty() ? img.filename : img.comment,
                      img.bytes,
                      img.mimeType.empty() ? "image/png" : img.mimeType);
                }
                if (m_imageViewer.isOpen() && m_imageViewer.currentKey() == img.previewKey)
                {
                    m_imageViewer.close();
                }
                msg.parts.emplace_back(
                  agent::ImageContent{std::move(img.bytes), std::move(img.mimeType)});
            }
            m_pendingImages.clear();
            m_conversation.append(std::move(msg));
        }

        // Kept for the Retry action: the prompt is already in the conversation, so a run that died
        // on a provider problem is resumed rather than sent a second time.
        m_lastRunPrompt = userPrompt;
        m_lastRunAppended = appended;
        launchRun(userPrompt, false);
    }

    void AgentPanels::retryFailedRun(bool automatic)
    {
        if (m_running.load() || !isRetryAvailable())
        {
            return;
        }
        if (!automatic)
        {
            // A manual retry starts a fresh streak: the next autonomous failure may retry again.
            m_autonomousRetries = 0;
        }
        if (m_lastProviderError.kind == agent::ProviderErrorKind::ContextLengthExceeded)
        {
            agent::ContextPolicy tightened = m_contextBuilder.contextPolicy();
            tightened.maxContextTokens = tightened.maxContextTokens > 0
                                           ? std::max<std::size_t>(2048, tightened.maxContextTokens / 2)
                                           : 8192;
            tightened.maxHistoryMessages = std::max<std::size_t>(
              1, (tightened.maxHistoryMessages > 0 ? tightened.maxHistoryMessages : 16) / 2);
            tightened.pruneChunkMessages =
              std::max<std::size_t>(1, tightened.maxHistoryMessages / 2);
            tightened.maxImagesInHistory = 0;
            tightened.dropHistoryImages = true;
            if (tightened.summaryMaxChars > 0)
            {
                tightened.summaryMaxChars =
                  std::max<std::size_t>(512, tightened.summaryMaxChars / 2);
            }
            m_contextBuilder.setContextPolicy(tightened);
            m_preserveTightenedContextOnRetry = true;
        }
        // Resume rather than resend: the failed prompt is already the last user message of the
        // conversation, so a second copy would ask the model the same thing twice.
        launchRun(m_lastRunPrompt, !m_lastRunAppended);
    }

    void AgentPanels::maybeAutoRetryFailedRun()
    {
        if (!m_autoRetryPending)
        {
            return;
        }
        // The failure event is pushed before the worker thread clears m_running, so the first
        // frame that sees it can still find the run active. Keep the request pending in that case;
        // clearing it here would drop the automatic retry for good.
        if (m_running.load() || !isRetryAvailable())
        {
            return;
        }
        m_autoRetryPending = false;
        if (m_autonomousRetries >= kMaxAutonomousRetries)
        {
            return;
        }
        ++m_autonomousRetries;
        retryFailedRun(true);
    }

    bool AgentPanels::isRetryAvailable() const
    {
        return !m_running.load() && !m_lastError.empty() && !m_conversation.empty();
    }

    void AgentPanels::launchRun(std::string promptForKnowledge, bool appendUserMessage)
    {
        if (m_running.load())
        {
            return;
        }
#ifndef __EMSCRIPTEN__
        if (m_workerThread.joinable())
        {
            m_workerThread.join();
        }
#else
        m_webConfirmHandle = {};
        m_webRunTask.reset();
#endif

        // Refuse before anything else happens when no provider can answer: the prompt stays in the
        // conversation and the panel shows why nothing started.
        if (!hasUsableModel())
        {
            std::string const text = "No provider or model is ready to answer";
            m_lastError = text;
            m_lastProviderError = agent::classifyErrorText(text, true);
            return;
        }
        if (appendUserMessage)
        {
            m_conversation.appendUserText(promptForKnowledge);
        }

        m_lastError.clear();
        m_lastToolError.clear();
        m_lastToolErrorHint.clear();
        m_lastProviderError = {};
        m_retryNotice.clear();
        m_lastActivePhaseIndex = kWorkflowPhaseCount;
        m_pendingLimitKind.reset();
        m_pendingLimitError.clear();
        m_pendingLimitUsed = 0;
        m_lastAgentMessage.clear();
        m_awaitingUserReply = false;
        m_replyExpanded = false;
        m_streamingBuffer.clear();
        m_activeToolName.clear();
        m_runStartTime = std::chrono::steady_clock::now();
        m_cancellation.reset();
        m_runControl.reset();
        m_workflowAnimation.reset();
        m_userDecisions.abandon("Previous run ended");
        m_userDecisionView.reset();
        m_lastDecisionQuestionId.clear();
        // A new run owns a fresh steering budget, and pending UI requirement edits belong to the
        // session that is starting, not to one that ended.
        m_steering.reset();
        m_runWasStopped = false;
        {
            std::lock_guard<std::mutex> lock(m_leftoverSteersMutex);
            m_leftoverSteers.clear();
        }
        applyPendingGoalEdit();
        m_requirementEdits.applyTo(m_graph);
        if (m_toolCtx)
        {
            // The judge judges the user's intent, not the agent's paraphrase of it
            m_toolCtx->userRequest = promptForKnowledge;
            m_toolCtx->userQuestionsAsked = 0;
            m_toolCtx->viewportReviewsUsed = 0;
            m_toolCtx->maxViewportReviews =
              m_policy.autonomy() == agent::AutonomyLevel::WorkAutonomously
                ? 0
                : m_limits.maxViewportReviews;
        }

        m_uiGraph = m_graph;
        m_uiTodos = m_todos;
        {
            std::lock_guard<std::mutex> lock(m_publishedStateMutex);
            m_publishedState.reset();
        }
        if (!m_preserveTightenedContextOnRetry)
        {
            applyModelContextLimit();
        }
        m_preserveTightenedContextOnRetry = false;
        m_steeringClosed = true;
        m_running.store(true);

        // The ordered selection list (primary first, then fallbacks) also drives the vision
        // capability lookup below, so it is kept alongside the resolved candidates.
        std::vector<agent::ModelSelection> selections;
        if (!m_primarySelection.profileId.empty() && !m_primarySelection.model.empty())
        {
            selections.push_back(m_primarySelection);
        }
        for (auto const & fb : m_fallbackSelections)
        {
            if (std::find(selections.begin(), selections.end(), fb) == selections.end())
            {
                selections.push_back(fb);
            }
        }

        // One sticky-routing key per conversation: providers that support it (OpenRouter) keep
        // answering from the same upstream endpoint, so the prompt cache survives across turns.
        if (m_providerSessionId.empty())
        {
            m_providerSessionId = makeProviderSessionId();
        }

        // Candidates, credentials included, are resolved once here on the UI thread. The run
        // thread and the browser coroutine both get the finished list and never look a key up
        // from a settings object.
        auto const resolvedCandidates = buildRunCandidates();
        auto const orchestratorCandidates = buildOrchestratorCandidates();
        auto const profilesCopy = m_providerProfiles;
        m_liveTraceRecorder = makeSessionTraceRecorder();
        m_liveTraceProfileRecordCount = 0;
        m_liveTraceProfile = {};
        int const legacyProviderIdx = m_providerIndex;
        agent::ProviderConfig legacyCfg;
        legacyCfg.endpoint = m_endpointBuf;
        legacyCfg.model = m_modelBuf;
        legacyCfg.apiKey = legacyCredential();
        legacyCfg.stream = true;
        legacyCfg.sessionId = m_providerSessionId;
        applyRequestTuning(legacyCfg,
                           legacyProviderIdx == 1 ? agent::ApiType::Anthropic
                                                  : agent::ApiType::OpenAiCompatible,
                           m_maxOutputTokens,
                           m_thinkingTokens,
                           m_primaryReasoningEffort,
                           m_requestTimeoutSeconds,
                           m_cacheBreakpointMode);
        agent::RetryPolicy const runRetryPolicy = this->retryPolicy();

#ifdef __EMSCRIPTEN__
        m_webRunTask = runAgentWeb(std::move(selections),
                                   std::move(profilesCopy),
                                   std::move(resolvedCandidates),
                                   std::move(legacyCfg),
                                   legacyProviderIdx,
                                   promptForKnowledge,
                                   m_maxOutputTokens,
                                   m_thinkingTokens,
                                   m_requestTimeoutSeconds,
                                   m_cacheBreakpointMode);
        m_webRunTask->resume();
#else
        std::vector<agent::ImageContent> requirementsImages;
        auto const & messages = m_conversation.messages();
        if (auto const request = std::find_if(messages.rbegin(), messages.rend(),
              [&promptForKnowledge](agent::Message const & message)
              {
                  if (message.role != agent::MessageRole::User)
                  {
                      return false;
                  }
                  if (promptForKnowledge.empty())
                  {
                      return !message.parts.empty() &&
                             std::holds_alternative<agent::ImageContent>(message.parts.front());
                  }
                  auto const * text = message.parts.empty()
                                       ? nullptr
                                       : std::get_if<agent::TextContent>(&message.parts.front());
                  return text && text->text == promptForKnowledge;
              }); request != messages.rend())
        {
            for (auto const & part : request->parts)
            {
                if (auto const * image = std::get_if<agent::ImageContent>(&part))
                {
                    requirementsImages.push_back(*image);
                }
            }
        }
        m_workerThread = std::thread(
          [this,
           selections = std::move(selections),
           profilesCopy = std::move(profilesCopy),
           resolvedCandidates = std::move(resolvedCandidates),
           orchestratorCandidates = std::move(orchestratorCandidates),
           legacyCfg = std::move(legacyCfg),
           legacyProviderIdx,
           runRetryPolicy,
           requirementsImages = std::move(requirementsImages),
           promptForKnowledge = std::move(promptForKnowledge)]() {
              std::vector<agent::FallbackProvider::Candidate> candidates;
              for (auto & rc : resolvedCandidates)
              {
                  candidates.push_back(agent::FallbackProvider::Candidate{
                    rc.label, makeProvider(rc.apiType, std::move(rc.config))});
              }
              if (candidates.empty())
              {
                  auto apiType = (legacyProviderIdx == 1) ? agent::ApiType::Anthropic
                                                          : agent::ApiType::OpenAiCompatible;
                  candidates.push_back(agent::FallbackProvider::Candidate{
                    legacyCfg.model, makeProvider(apiType, std::move(legacyCfg))});
              }

              agent::FallbackProvider provider(std::move(candidates),
                                               runRetryPolicy,
                                               [this](agent::RetryNotice const & notice) {
                                                   reportProviderRetry(notice);
                                               });
              std::unique_ptr<agent::FallbackProvider> orchestratorProvider;
              if (!orchestratorCandidates.empty())
              {
                  std::vector<agent::FallbackProvider::Candidate> orchCands;
                  for (auto & rc : orchestratorCandidates)
                  {
                      orchCands.push_back(agent::FallbackProvider::Candidate{
                        rc.label, makeProvider(rc.apiType, std::move(rc.config))});
                  }
                  orchestratorProvider = std::make_unique<agent::FallbackProvider>(
                    std::move(orchCands),
                    runRetryPolicy,
                    [this](agent::RetryNotice const & notice) {
                        reportProviderRetry(notice);
                    });
              }
              agent::AgentLimits runLimits = this->runLimits();
              if (!selections.empty())
              {
                  auto const & primarySel = selections.front();
                  auto pit = std::find_if(profilesCopy.begin(),
                                          profilesCopy.end(),
                                          [&](agent::ProviderProfile const & p) {
                                              return p.id == primarySel.profileId;
                                          });
                  if (pit != profilesCopy.end())
                  {
                      runLimits.supportsVision = agent::modelSupportsVision(*pit, primarySel.model);
                  }
              }
              agent::AgentLoop loop;
              if (m_toolCtx != nullptr)
              {
                  m_toolCtx->supportsVision = runLimits.supportsVision;
                  m_toolCtx->autonomous =
                    m_policy.autonomy() == agent::AutonomyLevel::WorkAutonomously;
                  if (runLimits.supportsVision)
                  {
                      m_toolCtx->visualJudge =
                        [&provider, this](
                          std::string const & goal,
                          std::string const & userRequest,
                          std::vector<std::string> const & requirements,
                          std::vector<std::string> const & visualChecks,
                          std::vector<std::pair<std::string, std::vector<std::byte>>> const & views,
                          std::vector<std::pair<std::string, nlohmann::json>> const & viewFraming,
                          std::vector<design::ReferenceImage> const & referenceImages)
                          -> coro::task<design::VisualJudgeResult> {
                          agent::VisionJudge judge(provider);
                          judge.setTraceRecorder(m_liveTraceRecorder.get());
                          std::vector<agent::VisionReferenceImage> refs;
                          refs.reserve(referenceImages.size());
                          for (auto const & ref : referenceImages)
                          {
                              if (!ref.pngBytes.empty())
                              {
                                  refs.push_back(agent::VisionReferenceImage{
                                    ref.caption.empty() ? ref.prompt : ref.caption,
                                    ref.pngBytes,
                                    ref.mimeType});
                              }
                          }
                          auto const v = co_await judge.judge(
                            goal,
                            userRequest,
                            requirements,
                            visualChecks,
                            views,
                            viewFraming,
                            refs,
                            m_policy.privacy());
                          co_return design::VisualJudgeResult{
                            v.available, v.passes, v.confidence, v.observed, v.issues, v.error};
                      };
                  }
                  else
                  {
                      m_toolCtx->visualJudge = {};
                  }
              }
              auto * trace = m_liveTraceRecorder.get();
              agent::AgentRunResult runResult;
              // One obvious primitive does not need requirements, decomposition and a leaf
              // round-trip; anything the classifier does not recognise keeps the hierarchy.
              // The same flag also trims the single loop to the geometry-only surface.
              bool const simpleRequest =
                m_simpleRequestFastPath && agent::isSimpleDesignRequest(promptForKnowledge);
#ifndef __EMSCRIPTEN__
              if ((m_useHierarchicalSession || m_useContinuousDevelop) && !simpleRequest
                  && m_toolCtx != nullptr && m_document != nullptr)
              {
                  agent::DesignSession session(*m_toolCtx,
                                               m_graph,
                                               m_todos,
                                               m_document,
                                               m_document->getBackendRuntime());
                  session.setComponentProviderFactory(
                    [&provider]() -> std::unique_ptr<agent::IAiProvider> {
                        return std::make_unique<SharedProvider>(provider);
                    });
                  if (orchestratorProvider)
                  {
                      auto * const orchPtr = orchestratorProvider.get();
                      session.setProviderFactory(
                        [orchPtr]() -> std::unique_ptr<agent::IAiProvider> {
                            return std::make_unique<SharedProvider>(*orchPtr);
                        });
                      session.setOrchestratorProviderFactory(
                        [orchPtr]() -> std::unique_ptr<agent::IAiProvider> {
                            return std::make_unique<SharedProvider>(*orchPtr);
                        });
                  }
                  else
                  {
                      session.setProviderFactory(
                        [&provider]() -> std::unique_ptr<agent::IAiProvider> {
                            return std::make_unique<SharedProvider>(provider);
                        });
                  }
                  session.setEventQueue(&m_eventQueue);
                  session.setRunControl(&m_runControl);
                  session.setPermissionPolicy(m_policy);
                  session.setContextPolicy(m_contextBuilder.contextPolicy());
                  session.setRunHooks(agent::AgentRunHooks{
                    .confirmCallback =
                      [this](tools::ToolDefinition const &,
                             nlohmann::json const &) -> coro::task<bool> {
                          std::unique_lock<std::mutex> lock(m_confirmMutex);
                          m_confirmCv.wait(lock, [this]() {
                              return m_confirmationResolved || m_cancellation.isCancelled();
                          });
                          bool const ok = m_confirmationApproved && !m_cancellation.isCancelled();
                          m_awaitingConfirmation = false;
                          m_confirmationResolved = false;
                          co_return ok;
                      },
                    .steering = &m_steering,
                    .secondaryLimitProbe =
                      [this]() -> std::optional<std::pair<agent::AgentLimitKind, std::size_t>> {
                          if (m_toolCtx != nullptr && m_toolCtx->maxViewportReviews != 0
                              && m_toolCtx->viewportReviewsUsed >= m_toolCtx->maxViewportReviews)
                          {
                              return std::make_pair(agent::AgentLimitKind::ViewportReviews,
                                                    m_toolCtx->viewportReviewsUsed);
                          }
                          return std::nullopt;
                      },
                    .problemSolverProvider = orchestratorProvider.get(),
                    .onStallBlocked =
                      [this](std::string const & reason)
                      {
                          // A nested run that loops without changing the model must block the
                          // host's open todos instead of spinning until its budget ends.
                          for (auto const & item : m_todos.items())
                          {
                              if (item.status == design::TodoStatus::Pending
                                  || item.status == design::TodoStatus::InProgress)
                              {
                                  (void) m_todos.updateItem(
                                    item.id, design::TodoStatus::Blocked, reason);
                              }
                          }
                      }});

                  agent::DesignSessionConfig sessionConfig;
                  sessionConfig.requirementsImages = requirementsImages;
                  sessionConfig.autonomy = m_policy.autonomy();
                  sessionConfig.continuousDevelop = m_useContinuousDevelop;
                  sessionConfig.designPlanMode = m_useDesignPlan ? agent::DesignPlanMode::Full
                                                                 : agent::DesignPlanMode::Off;
                  sessionConfig.runConcept = m_useDesignPlan;
                  sessionConfig.developLimits = runLimits;
                  sessionConfig.maxVisualReviewsPerRun = m_maxVisualReviews;
                  bool const isAutonomous =
                    m_policy.autonomy() == agent::AutonomyLevel::WorkAutonomously;
                  if (m_toolCtx != nullptr)
                  {
                      m_toolCtx->autonomous = isAutonomous;
                  }
                  sessionConfig.requirementsLimits = runLimits;
                  sessionConfig.decompositionLimits = runLimits;
                  if (runLimits.maxModelTurns > 0)
                  {
                      sessionConfig.requirementsLimits.maxModelTurns =
                        std::max(6, runLimits.maxModelTurns / 4);
                      sessionConfig.decompositionLimits.maxModelTurns =
                        std::max(8, runLimits.maxModelTurns / 3);
                  }
                  sessionConfig.orchestrator.componentLimits = runLimits;
                  sessionConfig.orchestrator.autonomous = isAutonomous;
                  agent::inheritUnlimited(sessionConfig.conceptLimits, runLimits);
                  agent::inheritUnlimited(sessionConfig.librarianLimits, runLimits);
                  agent::inheritUnlimited(sessionConfig.orchestrator.integratorLimits, runLimits);
                  agent::inheritUnlimited(sessionConfig.orchestrator.refineLimits, runLimits);
                  // A leaf needs a fraction of the main conversation's budget: the main policy
                  // already reserves a share of the model context, and a third of it is ample
                  // for one component.
                  sessionConfig.orchestrator.componentMaxContextTokens =
                    m_contextBuilder.contextPolicy().maxContextTokens / 3;
                  sessionConfig.orchestrator.maxTotalModelTurns =
                    runLimits.maxModelTurns > 0
                      ? static_cast<std::size_t>(runLimits.maxModelTurns)
                      : 0;
                  sessionConfig.orchestrator.maxTotalToolCalls = runLimits.maxToolCalls;
                  sessionConfig.orchestrator.maxTotalWallTime = runLimits.maxWallTime;
                  if (isAutonomous && runLimits.maxModelTurns <= 0 && runLimits.maxToolCalls == 0
                      && runLimits.maxWallTime.count() <= 0)
                  {
                      sessionConfig.orchestrator.hardMaxIterations = 0;
                      sessionConfig.orchestrator.maxRedesignsPerNode = 0;
                  }

                  auto const sessionResult =
                    session.run(promptForKnowledge, sessionConfig, m_cancellation, trace);
                  runResult.completed = sessionResult.completed;
                  runResult.error = sessionResult.error;
                  runResult.modelTurns = sessionResult.requirementsTurns
                                         + sessionResult.decompositionTurns
                                         + sessionResult.conceptTurns
                                         + sessionResult.librarianTurns
                                         + sessionResult.developTurns
                                         + sessionResult.orchestration.totalModelTurns;
                  runResult.toolCalls = sessionResult.requirementsToolCalls
                                         + sessionResult.decompositionToolCalls
                                         + sessionResult.conceptToolCalls
                                         + sessionResult.librarianToolCalls
                                         + sessionResult.developToolCalls
                                         + sessionResult.orchestration.totalToolCalls;
                  runResult.usage = sessionResult.orchestration.totalUsage;
                  runResult.usage.accumulate(sessionResult.requirementsUsage);
                  runResult.usage.accumulate(sessionResult.decompositionUsage);
                  runResult.usage.accumulate(sessionResult.conceptUsage);
                  runResult.usage.accumulate(sessionResult.librarianUsage);
                  runResult.usage.accumulate(sessionResult.developUsage);
                  runResult.emptyTurns = sessionResult.orchestration.emptyTurns;
                  runResult.truncatedTurns = sessionResult.orchestration.truncatedTurns;
                  runResult.subAgentRuns = sessionResult.orchestration.subAgentRuns;
                  runResult.redesigns = sessionResult.orchestration.redesigns;
                  if (sessionResult.requirementsTurns > 0)
                  {
                      runResult.perRoleTurns["requirements"] += sessionResult.requirementsTurns;
                      runResult.perRoleUsage["requirements"].accumulate(
                        sessionResult.requirementsUsage);
                  }
                  if (sessionResult.decompositionTurns > 0)
                  {
                      runResult.perRoleTurns["decomposition"] += sessionResult.decompositionTurns;
                      runResult.perRoleUsage["decomposition"].accumulate(
                        sessionResult.decompositionUsage);
                  }
                  if (sessionResult.conceptTurns > 0)
                  {
                      runResult.perRoleTurns["concept"] += sessionResult.conceptTurns;
                      runResult.perRoleUsage["concept"].accumulate(sessionResult.conceptUsage);
                  }
                  if (sessionResult.librarianTurns > 0)
                  {
                      runResult.perRoleTurns["librarian"] += sessionResult.librarianTurns;
                      runResult.perRoleUsage["librarian"].accumulate(
                        sessionResult.librarianUsage);
                  }
                  for (auto const & [role, turns] : sessionResult.orchestration.perRoleTurns)
                  {
                      runResult.perRoleTurns[role] += turns;
                      if (auto const usageIt
                          = sessionResult.orchestration.perRoleUsage.find(role);
                          usageIt != sessionResult.orchestration.perRoleUsage.end())
                      {
                          runResult.perRoleUsage[role].accumulate(usageIt->second);
                      }
                  }
                  runResult.effectiveTopology =
                    sessionConfig.continuousDevelop ? "continuous" : "hierarchical";
                  if (!sessionResult.completed && !m_cancellation.isCancelled())
                  {
                      // The orchestrator can end a run without its own AgentLoop failing
                      // (global budget, dependency deadlock, product owner stop). Nothing else
                      // reports that to the panel, so the run would silently fall back to Ready.
                      agent::ProviderError errorInfo =
                        agent::classifyErrorText(sessionResult.error, false);
                      if (errorInfo.kind == agent::ProviderErrorKind::Unknown)
                      {
                          // A design-level stop (stall, budget, stalemate) is not a provider
                          // failure; the provider card said "The provider call failed", which
                          // sent the user looking for an API problem that does not exist.
                          errorInfo = {};
                      }
                      m_eventQueue.push(agent::AgentFailedEvent{
                        sessionResult.error.empty() ? "Design session did not complete"
                                                    : sessionResult.error,
                        errorInfo});
                  }
              }
              else
#endif
              {
                  // The fast path runs on the geometry-only surface: a simple primitive needs
                  // neither the planning/variant/knowledge tools nor the full five-phase
                  // workflow prompt, and every tool definition and prompt line is fixed
                  // per-request cost that history compaction can never reclaim.
                  bool const fastSurface = simpleRequest && m_toolCtx != nullptr;
                  tools::ToolRegistry fastRegistry;
                  tools::ToolExecutor fastExecutor(
                    fastRegistry,
                    [this](tools::ToolDefinition const & def, nlohmann::json const & args)
                    { return m_policy.evaluateTool(def, args); });
                  if (fastSurface)
                  {
                      design::registerDesignTools(
                        fastRegistry, *m_toolCtx, design::DesignToolSurface::GeometryOnly);
                  }
                  struct GeometrySurfaceGuard
                  {
                      agent::ContextBuilder & builder;
                      bool previous;
                      ~GeometrySurfaceGuard()
                      {
                          builder.setGeometryToolSurface(previous);
                      }
                  } const surfaceGuard{m_contextBuilder,
                                       m_contextBuilder.geometryToolSurface()};
                  if (fastSurface)
                  {
                      m_contextBuilder.setGeometryToolSurface(true);
                  }
    coro::sync_wait(loop.run(
                    m_conversation,
                    provider,
                    fastSurface ? static_cast<tools::ToolRegistry const &>(fastRegistry)
                                : m_registry,
                    fastSurface ? fastExecutor : m_executor,
                    m_contextBuilder,
                    m_policy,
                    m_eventQueue,
                    runLimits,
                    m_cancellation,
                    agent::AgentRunOptions{
                      .isDesignComplete =
                        [this]() { return m_graph.phase() == design::DesignPhase::Complete; },
                      .confirmCallback =
                        [this](tools::ToolDefinition const &,
                               nlohmann::json const &) -> coro::task<bool> {
                          std::unique_lock<std::mutex> lock(m_confirmMutex);
                          m_confirmCv.wait(lock, [this]() {
                              return m_confirmationResolved || m_cancellation.isCancelled();
                          });
                          bool const ok = m_confirmationApproved && !m_cancellation.isCancelled();
                          m_awaitingConfirmation = false;
                          m_confirmationResolved = false;
                          co_return ok;
                      },
                      .snapshotProvider =
                        [this, supportsVision = runLimits.supportsVision]() {
                            auto snapshot = buildContextSnapshot();
                            snapshot.supportsVision = supportsVision;
                            return snapshot;
                        },
                      .traceRecorder = trace,
                      .runControl = &m_runControl,
                      .secondaryLimitProbe =
                        [this]() -> std::optional<std::pair<agent::AgentLimitKind, std::size_t>> {
                          if (m_toolCtx != nullptr && m_toolCtx->maxViewportReviews != 0
                              && m_toolCtx->viewportReviewsUsed >= m_toolCtx->maxViewportReviews)
                          {
                              return std::make_pair(agent::AgentLimitKind::ViewportReviews,
                                                    m_toolCtx->viewportReviewsUsed);
                          }
                          return std::nullopt;
                      },
                      .steering = &m_steering,
                      .problemSolverProvider = orchestratorProvider.get(),
                      .onStallBlocked =
                        [this](std::string const & reason)
                        {
                            // A run that loops without changing the model gets its open todos
                            // blocked with the reason instead of spinning until the budget ends.
                            for (auto const & item : m_todos.items())
                            {
                                if (item.status == design::TodoStatus::Pending
                                    || item.status == design::TodoStatus::InProgress)
                                {
                                    (void) m_todos.updateItem(
                                      item.id, design::TodoStatus::Blocked, reason);
                                }
                            }
                        }}));
              }
              if (m_toolCtx != nullptr)
              {
                  m_toolCtx->visualJudge = {};
              }
              // Steers the run never reached: hand them to the render thread instead of losing them.
              if (!runResult.leftoverSteers.empty())
              {
                  std::lock_guard<std::mutex> lock(m_leftoverSteersMutex);
                  m_leftoverSteers = std::move(runResult.leftoverSteers);
              }
              if (trace != nullptr)
              {
                  finishSessionTrace(*trace);
                  agent::trace::SessionRunRecord runRec;
                  runRec.runId = "run_" + std::to_string(
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::system_clock::now().time_since_epoch())
                      .count());
                  runRec.label = promptForKnowledge.size() > 40
                                   ? (promptForKnowledge.substr(0, 37) + "...")
                                   : (promptForKnowledge.empty() ? "Design run" : promptForKnowledge);
                  runRec.timestampMs =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::system_clock::now().time_since_epoch())
                      .count();
                  runRec.profile = agent::trace::analyzeTrace(trace->recordsSnapshot());
                  std::lock_guard<std::mutex> lock(m_traceHistoryMutex);
                  m_sessionTraceHistory.addRun(std::move(runRec));
              }
              publishUiSnapshot();
              m_running.store(false);
          });
#endif
    }

#ifdef __EMSCRIPTEN__
    coro::task<void> AgentPanels::runAgentWeb(std::vector<agent::ModelSelection> selections,
                                              std::vector<agent::ProviderProfile> profilesCopy,
                                              std::vector<RunCandidate> candidates,
                                              agent::ProviderConfig legacyCfg,
                                              int legacyProviderIdx,
                                              std::string promptForKnowledge,
                                              int maxOutputTokens,
                                              int thinkingTokens,
                                              int requestTimeoutSeconds,
                                              std::string cacheBreakpointMode)
    {
        (void) maxOutputTokens;
        (void) thinkingTokens;
        (void) requestTimeoutSeconds;
        (void) cacheBreakpointMode;
        std::vector<agent::FallbackProvider::Candidate> providerCandidates;
        for (auto & rc : candidates)
        {
            providerCandidates.push_back(
              agent::FallbackProvider::Candidate{
                rc.label, makeProvider(rc.apiType, std::move(rc.config))});
        }
        if (providerCandidates.empty())
        {
            auto apiType = (legacyProviderIdx == 1) ? agent::ApiType::Anthropic
                                                    : agent::ApiType::OpenAiCompatible;
            providerCandidates.push_back(agent::FallbackProvider::Candidate{
              legacyCfg.model, makeProvider(apiType, std::move(legacyCfg))});
        }

        struct WebConfirmAwaitable
        {
            AgentPanels * self = nullptr;

            bool await_ready() const noexcept
            {
                return self->m_confirmationResolved || self->m_cancellation.isCancelled();
            }

            void await_suspend(std::coroutine_handle<> h) noexcept
            {
                self->m_webConfirmHandle = h;
            }

            bool await_resume() noexcept
            {
                bool const ok = self->m_confirmationApproved && !self->m_cancellation.isCancelled();
                self->m_awaitingConfirmation = false;
                self->m_confirmationResolved = false;
                return ok;
            }
        };

        agent::FallbackProvider provider(std::move(providerCandidates),
                                         retryPolicy(),
                                         [this](agent::RetryNotice const & notice) {
                                             reportProviderRetry(notice);
                                         });
        agent::AgentLimits runLimits = this->runLimits();
        if (!selections.empty())
        {
            auto const & primarySel = selections.front();
            auto pit = std::find_if(profilesCopy.begin(),
                                    profilesCopy.end(),
                                    [&](agent::ProviderProfile const & p) {
                                        return p.id == primarySel.profileId;
                                    });
            if (pit != profilesCopy.end())
            {
                runLimits.supportsVision = agent::modelSupportsVision(*pit, primarySel.model);
            }
        }
        agent::AgentLoop loop;
        if (m_toolCtx != nullptr)
        {
            m_toolCtx->supportsVision = runLimits.supportsVision;
            m_toolCtx->autonomous =
              m_policy.autonomy() == agent::AutonomyLevel::WorkAutonomously;
            if (runLimits.supportsVision)
            {
                m_toolCtx->visualJudge =
                  [&provider, this](
                    std::string const & goal,
                    std::string const & userRequest,
                    std::vector<std::string> const & requirements,
                    std::vector<std::string> const & visualChecks,
                    std::vector<std::pair<std::string, std::vector<std::byte>>> const & views,
                    std::vector<std::pair<std::string, nlohmann::json>> const & viewFraming,
                    std::vector<design::ReferenceImage> const & referenceImages)
                    -> coro::task<design::VisualJudgeResult> {
                    agent::VisionJudge judge(provider);
                    judge.setTraceRecorder(m_liveTraceRecorder.get());
                    std::vector<agent::VisionReferenceImage> refs;
                    refs.reserve(referenceImages.size());
                    for (auto const & ref : referenceImages)
                    {
                        if (!ref.pngBytes.empty())
                        {
                            refs.push_back(agent::VisionReferenceImage{
                              ref.caption.empty() ? ref.prompt : ref.caption,
                              ref.pngBytes,
                              ref.mimeType});
                        }
                    }
                    auto const v = co_await judge.judge(
                      goal,
                      userRequest,
                      requirements,
                      visualChecks,
                      views,
                      viewFraming,
                      refs,
                      m_policy.privacy());
                    co_return design::VisualJudgeResult{
                      v.available, v.passes, v.confidence, v.observed, v.issues, v.error};
                };
            }
            else
            {
                m_toolCtx->visualJudge = {};
            }
        }
        auto const orchestratorCandidates = buildOrchestratorCandidates();
        std::unique_ptr<agent::FallbackProvider> orchestratorProvider;
        if (!orchestratorCandidates.empty())
        {
            std::vector<agent::FallbackProvider::Candidate> orchCands;
            for (auto & rc : orchestratorCandidates)
            {
                orchCands.push_back(agent::FallbackProvider::Candidate{
                  rc.label, makeProvider(rc.apiType, std::move(rc.config))});
            }
            orchestratorProvider = std::make_unique<agent::FallbackProvider>(
              std::move(orchCands),
              retryPolicy(),
              [this](agent::RetryNotice const & notice) { reportProviderRetry(notice); });
        }
        auto * trace = m_liveTraceRecorder.get();
        agent::AgentRunResult const runResult = co_await loop.run(
          m_conversation,
          provider,
          m_registry,
          m_executor,
          m_contextBuilder,
          m_policy,
          m_eventQueue,
          runLimits,
          m_cancellation,
          agent::AgentRunOptions{
            .isDesignComplete =
              [this]() { return m_graph.phase() == design::DesignPhase::Complete; },
            .confirmCallback =
              [this](tools::ToolDefinition const &, nlohmann::json const &) -> coro::task<bool> {
                co_return co_await WebConfirmAwaitable{this};
            },
            .snapshotProvider =
              [this, supportsVision = runLimits.supportsVision]() {
                  auto snapshot = buildContextSnapshot();
                  snapshot.supportsVision = supportsVision;
                  return snapshot;
              },
            .traceRecorder = trace,
            .runControl = &m_runControl,
            .secondaryLimitProbe =
              [this]() -> std::optional<std::pair<agent::AgentLimitKind, std::size_t>> {
                if (m_toolCtx != nullptr && m_toolCtx->maxViewportReviews != 0
                    && m_toolCtx->viewportReviewsUsed >= m_toolCtx->maxViewportReviews)
                {
                    return std::make_pair(agent::AgentLimitKind::ViewportReviews,
                                          m_toolCtx->viewportReviewsUsed);
                }
                return std::nullopt;
            },
            .steering = &m_steering,
            .problemSolverProvider = orchestratorProvider.get(),
            .onStallBlocked =
              [this](std::string const & reason)
              {
                  // A run that loops without changing the model gets its open todos blocked with
                  // the reason instead of spinning until the budget ends.
                  for (auto const & item : m_todos.items())
                  {
                      if (item.status == design::TodoStatus::Pending
                          || item.status == design::TodoStatus::InProgress)
                      {
                          (void) m_todos.updateItem(
                            item.id, design::TodoStatus::Blocked, reason);
                      }
                  }
              }});
        if (trace != nullptr)
        {
            agent::trace::SessionRunRecord runRec;
            runRec.runId = "web_run_" + std::to_string(
              std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
            runRec.label = promptForKnowledge.size() > 40
                             ? (promptForKnowledge.substr(0, 37) + "...")
                             : (promptForKnowledge.empty() ? "Design run" : promptForKnowledge);
            runRec.timestampMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count();
            runRec.profile = agent::trace::analyzeTrace(trace->recordsSnapshot());
            std::lock_guard<std::mutex> lock(m_traceHistoryMutex);
            m_sessionTraceHistory.addRun(std::move(runRec));
        }
        if (m_toolCtx != nullptr)
        {
            m_toolCtx->visualJudge = {};
        }
        if (!runResult.leftoverSteers.empty())
        {
            std::lock_guard<std::mutex> lock(m_leftoverSteersMutex);
            m_leftoverSteers = std::move(runResult.leftoverSteers);
        }
        publishUiSnapshot();
        m_running.store(false);
        co_return;
    }
#endif

} // namespace gladius::ui
