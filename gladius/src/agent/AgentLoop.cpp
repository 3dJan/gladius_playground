#include "AgentRunSession.h"

#include "ObservationStallDetector.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <string_view>
#include <utility>

namespace gladius::agent
{
    namespace
    {
        /// @brief Phrases that make a text-only reply a question to the user
        constexpr std::array<std::string_view, 8> WAIT_PHRASES = {"please confirm",
                                                                  "please tell me",
                                                                  "let me know",
                                                                  "would you like",
                                                                  "do you want",
                                                                  "should i",
                                                                  "which option",
                                                                  "waiting for your"};

        /// @brief Marks conversation text the user injected while the run was already going
        constexpr char const * STEERING_MARKER =
          "[USER STEERING MESSAGE - the user changed course mid-run. Re-plan against this before "
          "the next tool call.] ";

        /// @brief Guidance appended after a turn the model cut off at its output limit
        /// @details A cut-off answer drops the tail of the last tool call's arguments, which surfaces
        ///          as a confusing "argument is required" failure. Tell the model to split its work.
        constexpr char const * TRUNCATION_GUIDANCE =
          "Your previous answer hit the model output limit, so the last tool call may have arrived "
          "incomplete. Keep single tool calls short: emit a program snippet one helper function at a "
          "time (root function last) instead of the whole program, and avoid repeating large "
          "snippets you already sent.";

        constexpr std::size_t MAX_AUTONOMOUS_NUDGES = 8;
        constexpr std::size_t MAX_CONTEXT_OVERFLOW_RETRIES = 3;
        /// @brief An unattended run cannot ask the user to shrink the context, so it walks the
        ///        whole shrinking ladder instead of stopping at the supervised retry count.
        constexpr std::size_t MAX_AUTONOMOUS_CONTEXT_OVERFLOW_RETRIES = 16;
        constexpr std::size_t DEFAULT_SUMMARY_MAX_CHARS = 8000;

        /// @brief Always reduces a finite budget; zero is either unlimited or a documented default.
        [[nodiscard]] std::size_t tightenBudget(std::size_t current,
                                                std::size_t observed,
                                                std::size_t defaultValue = 0) noexcept
        {
            if (current > 0)
            {
                return std::max<std::size_t>(1, current / 2);
            }
            std::size_t const basis = defaultValue > 0 ? defaultValue : observed;
            return std::max<std::size_t>(1, basis / 2);
        }

        /// @brief Tightens a request budget without putting its fixed overhead above the budget.
        [[nodiscard]] std::size_t tightenRequestBudget(std::size_t current,
                                                       std::size_t observed,
                                                       std::size_t fixed) noexcept
        {
            if (current > 0)
            {
                return current <= fixed ? current : std::max(fixed + 1, current / 2);
            }
            std::size_t const variable = observed > fixed ? observed - fixed : 0;
            return fixed + std::max<std::size_t>(1, variable / 2);
        }

        constexpr int kAutonomousGraceModelTurns = 4;
        constexpr std::size_t kAutonomousGraceToolCalls = 16;
        constexpr auto kAutonomousGraceWallTime = std::chrono::minutes(2);

        /// @brief Guidance injected when the model repeats the same observation without progress
        constexpr char const * STALL_NUDGE =
          "You are repeating the same tool call or reasoning without changing the model. Stop "
          "re-inspecting: state your best hypothesis in one or two sentences, then either make a "
          "concrete edit, mark the current todo blocked with the reason, or ask the user. Do not "
          "re-issue a call you already issued with the same arguments.";

        /// @brief Drops fenced code blocks, which carry code rather than prose to the user
        [[nodiscard]] std::string stripCodeFences(std::string const & text)
        {
            std::string out;
            out.reserve(text.size());
            bool inFence = false;
            std::size_t lineStart = 0;
            while (lineStart < text.size())
            {
                std::size_t lineEnd = text.find('\n', lineStart);
                if (lineEnd == std::string::npos)
                {
                    lineEnd = text.size();
                }
                std::string_view const line(text.data() + lineStart, lineEnd - lineStart);
                std::size_t const first = line.find_first_not_of(" \t");
                bool const isFence =
                  first != std::string_view::npos && line.substr(first).starts_with("```");
                if (isFence)
                {
                    inFence = !inFence;
                }
                else if (!inFence)
                {
                    out.append(line);
                    out.push_back('\n');
                }
                lineStart = lineEnd + 1;
            }
            return out;
        }

        /// @brief True when `needle` occurs in `haystack` as whole words
        [[nodiscard]] bool containsWordSequence(std::string const & haystack, std::string_view needle)
        {
            auto const isWord = [](char c) {
                return std::isalnum(static_cast<unsigned char>(c)) != 0;
            };
            std::size_t pos = haystack.find(needle);
            while (pos != std::string::npos)
            {
                bool const leftOk = pos == 0 || !isWord(haystack[pos - 1]);
                std::size_t const end = pos + needle.size();
                bool const rightOk = end >= haystack.size() || !isWord(haystack[end]);
                if (leftOk && rightOk)
                {
                    return true;
                }
                pos = haystack.find(needle, pos + 1);
            }
            return false;
        }

        /**
         * @brief True when a text-only reply reads as a question to the user.
         * @details A reply with no tool call is only the end of a run because the model wants
         *          something from the user. Statements that merely close out the turn are not
         *          questions, and the panel should not claim the agent is waiting for those.
         */
        [[nodiscard]] bool isRequestForUserInput(std::string const & text)
        {
            std::string const prose = stripCodeFences(text);
            if (prose.find('?') != std::string::npos)
            {
                return true;
            }
            std::string normalized;
            normalized.reserve(prose.size());
            bool lastWasSpace = true;
            for (char c : prose)
            {
                auto const uc = static_cast<unsigned char>(c);
                if (std::isspace(uc) != 0)
                {
                    if (!lastWasSpace)
                    {
                        normalized.push_back(' ');
                    }
                    lastWasSpace = true;
                }
                else
                {
                    normalized.push_back(static_cast<char>(std::tolower(uc)));
                    lastWasSpace = false;
                }
            }
            return std::any_of(WAIT_PHRASES.begin(),
                               WAIT_PHRASES.end(),
                               [&](std::string_view phrase) {
                                   return containsWordSequence(normalized, phrase);
                               });
        }

        /// @brief True when the provider answered successfully but produced nothing usable
        [[nodiscard]] bool isEmptyCompletion(CompletionResponse const & response)
        {
            return response.toolCalls.empty() && response.text.empty();
        }

        /**
         * @brief True when the text looks like the opening of an answer that was cut off
         * @details Cut-off text without a stop reason typically ends mid-sentence ("I'll create
         *          the variants:" or "...is essentially a block with"). A complete short answer
         *          ("Done") is not treated as cut off. Used only to nudge autonomous runs, which
         *          have nothing to lose by asking for the next tool call again.
         */
        [[nodiscard]] bool endsMidWord(std::string const & text)
        {
            std::string_view const view(text);
            auto const trimmed = view.substr(0, view.find_last_not_of(" \t\r\n") + 1);
            if (trimmed.empty())
            {
                return false;
            }
            char const last = trimmed.back();
            // A sentence-shaped opener: an unfinished clause ending on a colon or dash, or a
            // trailing word of at least three words with no sentence-ending punctuation.
            if (last == ':' || last == '-' || last == ',')
            {
                return true;
            }
            return !std::ispunct(static_cast<unsigned char>(last))
                   && (std::count(trimmed.begin(), trimmed.end(), ' ') >= 2);
        }
    } // namespace

    namespace detail
    {
        RunSession::RunSession(Conversation & conversation,
                               IAiProvider & provider,
                               tools::ToolRegistry const & registry,
                               tools::ToolExecutor const & executor,
                               ContextBuilder const & contextBuilder,
                               PermissionPolicy const & policy,
                               AgentEventQueue & eventQueue,
                               AgentLimits const & limits,
                               io::CancellationToken const & cancellation,
                               AgentRunOptions options)
          : m_conversation(conversation)
          , m_provider(provider)
          , m_registry(registry)
          , m_executor(executor)
          , m_policy(policy)
          , m_eventQueue(eventQueue)
          , m_limits(limits)
          , m_cancellation(cancellation)
          , m_options(std::move(options))
          , m_trace(m_options.traceRecorder)
          , m_runControl(m_options.runControl)
          , m_steering(m_options.steering)
          , m_problemSolver(m_options.problemSolverProvider)
          , m_contextBuilder(contextBuilder)
          , m_turnCap(limits.maxModelTurns)
          , m_toolCap(limits.maxToolCalls)
          , m_stallDetector(limits.stallRepeatThreshold)
          , m_segmentStart(std::chrono::steady_clock::now())
          , m_wallCap(limits.maxWallTime)
          , m_compactor(provider)
          , m_initiallyComplete(m_options.isDesignComplete ? m_options.isDesignComplete() : false)
        {
        }

        void RunSession::pushFailure(std::string const & error, bool cancelled)
        {
            m_eventQueue.push(AgentFailedEvent{error, classifyErrorText(error, false, cancelled)});
        }

        void RunSession::drainLeftoverSteers()
        {
            if (m_steering != nullptr)
            {
                m_result.leftoverSteers = m_steering->drain();
            }
        }

        AgentRunResult RunSession::finishRun()
        {
            drainLeftoverSteers();
            return std::move(m_result);
        }

        void RunSession::recordNote(std::string const & kind, nlohmann::json fields) const
        {
            if (m_trace != nullptr)
            {
                m_trace->recordNote(kind, std::move(fields));
            }
        }

        void RunSession::rememberAssistantText(std::string const & text)
        {
            if (!text.empty())
            {
                m_lastAssistantText = text;
            }
            m_result.finalMessage = m_lastAssistantText;
        }

        bool RunSession::turnBudgetAvailable() const noexcept
        {
            return m_turnCap <= 0
                   || m_result.modelTurns - m_turnSegmentBase
                        < static_cast<std::size_t>(m_turnCap);
        }

        std::chrono::steady_clock::duration RunSession::segmentElapsed() const noexcept
        {
            return std::chrono::steady_clock::now() - m_segmentStart - m_pausedInSegment;
        }

        std::string RunSession::buildBudgetWarning() const
        {
            std::vector<std::string> parts;
            if (m_turnCap > 0)
            {
                std::size_t const used = m_result.modelTurns - m_turnSegmentBase;
                std::size_t const cap = static_cast<std::size_t>(m_turnCap);
                std::size_t const remaining = cap > used ? cap - used : 0;
                if (remaining <= 2 || used * 4 >= cap * 3)
                {
                    parts.push_back("model turns " + std::to_string(used) + "/"
                                    + std::to_string(cap) + " (" + std::to_string(remaining)
                                    + " remaining)");
                }
            }
            if (m_toolCap > 0)
            {
                std::size_t const used = m_result.toolCalls - m_toolSegmentBase;
                std::size_t const remaining = m_toolCap > used ? m_toolCap - used : 0;
                if (remaining <= 4 || used * 4 >= m_toolCap * 3)
                {
                    parts.push_back("tool calls " + std::to_string(used) + "/"
                                    + std::to_string(m_toolCap) + " (" + std::to_string(remaining)
                                    + " remaining)");
                }
            }
            if (m_wallCap.count() > 0)
            {
                auto const elapsed =
                  std::chrono::duration_cast<std::chrono::seconds>(segmentElapsed());
                auto const cap = std::chrono::duration_cast<std::chrono::seconds>(m_wallCap);
                if (elapsed.count() * 4 >= cap.count() * 3)
                {
                    parts.push_back("wall time " + std::to_string(elapsed.count()) + "s/"
                                    + std::to_string(cap.count()) + "s");
                }
            }
            if (parts.empty())
            {
                return {};
            }
            std::string warning = "Approaching execution budget (";
            for (std::size_t i = 0; i < parts.size(); ++i)
            {
                if (i > 0)
                {
                    warning += ", ";
                }
                warning += parts[i];
            }
            warning +=
              "). Wrap up your current work, validate, and call the completion tool soon.";
            return warning;
        }

        void RunSession::injectPendingLimitWarning()
        {
            if (m_pendingLimitWarning.empty())
            {
                return;
            }
            m_conversation.appendUserText(m_pendingLimitWarning);
            m_pendingLimitWarning.clear();
        }

        void RunSession::applyContinue() noexcept
        {
            if (m_runControl != nullptr && m_runControl->consumeContinueUnlimited())
            {
                m_turnCap = 0;
                m_toolCap = 0;
                m_wallCap = std::chrono::milliseconds::zero();
            }
            m_turnSegmentBase = m_result.modelTurns;
            m_toolSegmentBase = m_result.toolCalls;
            m_segmentStart = std::chrono::steady_clock::now();
            m_pausedInSegment = std::chrono::milliseconds::zero();
        }

        coro::task<bool> RunSession::hitLimit(AgentLimitKind kind,
                                             std::string error,
                                             std::size_t used)
        {
            m_result.error = std::move(error);
            if (m_policy.autonomy() == AutonomyLevel::WorkAutonomously)
            {
                if (m_autonomousGraceUsed.insert(kind).second)
                {
                    switch (kind)
                    {
                        case AgentLimitKind::ModelTurns:
                            m_turnSegmentBase = m_result.modelTurns;
                            m_turnCap =
                              std::max(2, std::min(m_turnCap, kAutonomousGraceModelTurns));
                            break;
                        case AgentLimitKind::ToolCalls:
                            m_toolSegmentBase = m_result.toolCalls;
                            m_toolCap = std::max<std::size_t>(
                              4, std::min<std::size_t>(m_toolCap, kAutonomousGraceToolCalls));
                            break;
                        case AgentLimitKind::WallTime:
                            m_segmentStart = std::chrono::steady_clock::now();
                            m_pausedInSegment = std::chrono::milliseconds::zero();
                            m_wallCap = std::max(
                              std::chrono::milliseconds(std::chrono::seconds(30)),
                              std::min(m_wallCap,
                                       std::chrono::duration_cast<std::chrono::milliseconds>(
                                         kAutonomousGraceWallTime)));
                            break;
                        case AgentLimitKind::ViewportReviews:
                            m_secondaryLimitSuppressed = true;
                            if (m_turnCap <= 0
                                || static_cast<std::size_t>(m_turnCap)
                                       - (m_result.modelTurns - m_turnSegmentBase)
                                     > static_cast<std::size_t>(kAutonomousGraceModelTurns))
                            {
                                m_turnSegmentBase = m_result.modelTurns;
                                m_turnCap = kAutonomousGraceModelTurns;
                            }
                            break;
                    }
                    recordNote("autonomous_limit_grace_warning",
                               {{"kind", agentLimitLabel(kind)}, {"used", used}});
                    m_pendingLimitWarning =
                      "WARNING: You have reached the " + std::string(agentLimitLabel(kind))
                      + " limit (" + std::to_string(used)
                      + " used). You are in autonomous mode and have been granted a brief final "
                        "grace budget. Do NOT start new explorations or large refactors. "
                        "Immediately finalize your current work, run validation if needed, and "
                        "call the completion mechanism for this role: "
                        + ContextBuilder::roleCompletionGuidance(m_contextBuilder.role());
                    m_result.error.clear();
                    co_return false;
                }
                pushFailure(m_result.error);
                co_return true;
            }
            if (m_runControl == nullptr)
            {
                pushFailure(m_result.error);
                co_return true;
            }
            m_eventQueue.push(AgentLimitReachedEvent{kind, m_result.error, used});
            m_runControl->requestPause();
            co_await m_runControl->waitForResume(m_cancellation);
            applyContinue();
            if (m_cancellation.isCancelled())
            {
                m_result.cancelled = true;
                m_result.error = "Agent run cancelled";
                pushFailure(m_result.error, true);
                co_return true;
            }
            // Continuing is not a failure: the limit text only stays in the event.
            m_result.error.clear();
            co_return false;
        }

        coro::task<void> RunSession::pauseIfRequested()
        {
            if (m_runControl == nullptr)
            {
                co_return;
            }
            auto const before = std::chrono::steady_clock::now();
            co_await m_runControl->waitForResume(m_cancellation);
            m_pausedInSegment += std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - before);
        }

        coro::task<bool> RunSession::enterTurn()
        {
            if (!turnBudgetAvailable())
            {
                if (co_await hitLimit(AgentLimitKind::ModelTurns,
                                      "Maximum model turn limit reached",
                                      m_result.modelTurns - m_turnSegmentBase))
                {
                    co_return true;
                }
            }

            // Pause is cooperative: it takes effect between turns and between tool calls, never
            // in the middle of a tool that is already mutating the document.
            co_await pauseIfRequested();

            if (m_cancellation.isCancelled())
            {
                m_result.cancelled = true;
                m_result.error = "Agent run cancelled";
                pushFailure(m_result.error, true);
                co_return true;
            }

            if (m_wallCap.count() > 0 && segmentElapsed() > m_wallCap)
            {
                auto const elapsed =
                  std::chrono::duration_cast<std::chrono::milliseconds>(segmentElapsed());
                if (co_await hitLimit(AgentLimitKind::WallTime,
                                      "Agent wall-time limit reached",
                                      static_cast<std::size_t>(elapsed.count())))
                {
                    co_return true;
                }
            }

            if (!m_secondaryLimitSuppressed && m_options.secondaryLimitProbe)
            {
                if (auto const hit = m_options.secondaryLimitProbe(); hit.has_value())
                {
                    if (co_await hitLimit(hit->first,
                                          std::string("Maximum ") + agentLimitLabel(hit->first)
                                            + " limit reached",
                                          hit->second))
                    {
                        co_return true;
                    }
                }
            }

            injectPendingLimitWarning();
            injectSteering();
            co_return false;
        }

        void RunSession::injectSteering()
        {
            if (m_steering == nullptr)
            {
                return;
            }
            // Steering enters the conversation at a turn boundary, after the previous turn's
            // tool_use/tool_result pairs are complete and before the request is built.
            auto steers = m_steering->drain();
            if (steers.empty())
            {
                return;
            }
            std::size_t textBytes = 0;
            std::size_t images = 0;
            for (auto & steer : steers)
            {
                textBytes += steer.text.size();
                images += steer.images.size();
                m_conversation.appendUserText(STEERING_MARKER + std::move(steer.text));
                for (auto & image : steer.images)
                {
                    m_conversation.appendUserImage(std::move(image.data),
                                                   std::move(image.mimeType));
                }
            }
            m_result.steersApplied += steers.size();
            recordNote("steering_applied",
                       {{"turnIndex", m_result.modelTurns + 1},
                        {"count", steers.size()},
                        {"textBytes", textBytes},
                        {"images", images}});
        }

        void RunSession::syncProviderConversation()
        {
            auto const & msgs = m_conversation.messages();
            if (m_syncedConversationSize > msgs.size())
            {
                m_providerConversation.clear();
                m_syncedConversationSize = 0;
                m_historySummary.clear();
                m_historySummaryProducedWith = allPrivacyAllowed();
                m_summarizedThrough = 1;
                m_compactionNotBefore = 0;
                m_contextBuilder.setSummary("");
            }
            for (; m_syncedConversationSize < msgs.size(); ++m_syncedConversationSize)
            {
                m_providerConversation.append(msgs[m_syncedConversationSize]);
            }
        }

        coro::task<void> RunSession::maybeCompactHistory(ContextBuildStats const & stats,
                                                         DesignContextSnapshot const & snapshot,
                                                         bool force)
        {
            ContextPolicy const & policy = m_contextBuilder.contextPolicy();
            if (!policy.llmCompaction)
            {
                co_return;
            }
            std::size_t const chunk = policy.summarizeChunkMessages > 0
                                        ? policy.summarizeChunkMessages
                                        : policy.pruneChunkMessages;
            // The opening message is the design request itself and is never summarized away.
            std::size_t const from = std::max<std::size_t>(1, m_summarizedThrough);
            std::size_t const firstSent = stats.firstSent;
            if (firstSent <= from
                || (!force && (firstSent - from < chunk || firstSent < m_compactionNotBefore)))
            {
                co_return;
            }
            auto const & all = m_providerConversation.messages();
            std::vector<Message> window(all.begin() + static_cast<std::ptrdiff_t>(from),
                                        all.begin() + static_cast<std::ptrdiff_t>(firstSent));
            std::size_t const maxChars = policy.summaryMaxChars > 0 ? policy.summaryMaxChars : 8000;
            CompactionResult const result = co_await m_compactor.compact(
              m_historySummary,
              window,
              maxChars,
              snapshot.supportsVision,
              m_cancellation,
              m_policy.privacy(),
              m_historySummaryProducedWith,
              m_trace);
            if (result.ok)
            {
                m_historySummary = result.summary;
                m_historySummaryProducedWith = m_policy.privacy();
                m_summarizedThrough = firstSent;
                m_contextBuilder.setSummary(m_historySummary, m_historySummaryProducedWith);
                m_result.usage.accumulate(result.usage);
                recordNote("history_compaction",
                           {{"prunePoint", firstSent},
                            {"messages", result.summarizedMessages},
                            {"summaryChars", result.summary.size()},
                            {"inputTokens", result.usage.inputTokens},
                            {"newInputTokens", result.usage.inputTokens},
                            {"cachedInputTokens", result.usage.cacheReadTokens},
                            {"outputTokens", result.usage.outputTokens},
                            {"totalPromptTokens", result.usage.totalPromptTokens()},
                            {"tokenCost", trace::tokenCostToJson(result.usage)}});
            }
            else
            {
                // A failing endpoint must not be re-asked every turn: require another full window
                // of silent drops before the next attempt. The request is pruned silently either
                // way, so the failed summary costs nothing beyond the window it failed to fold.
                m_compactionNotBefore = firstSent + chunk;
                recordNote("history_compaction_failed",
                           {{"prunePoint", firstSent},
                            {"messages", result.summarizedMessages},
                            {"error", result.error}});
            }
        }

        DesignContextSnapshot RunSession::latchedSnapshot(DesignContextSnapshot snapshot)
        {
            if (m_havePromptLatch)
            {
                snapshot.isIncremental = m_latchIncremental;
                snapshot.autonomy = m_latchAutonomy;
            }
            else
            {
                m_latchIncremental = snapshot.isIncremental;
                m_latchAutonomy = snapshot.autonomy;
                m_havePromptLatch = true;
            }
            return snapshot;
        }

        bool RunSession::becameDesignComplete() const
        {
            // Completion is scoped to this run: a design that was already complete when the run
            // started must not terminate a run for a follow-up request.
            return m_options.isDesignComplete != nullptr && !m_initiallyComplete
                   && m_options.isDesignComplete();
        }

        bool RunSession::planEscalation(bool stallRequested)
        {
            if (m_problemSolver == nullptr)
            {
                return false;
            }
            bool const triggerEscalation = m_consecutiveFailedTurns >= 2
                                           || m_emptyCompletionRetries > 0
                                           || m_previousTurnTruncated
                                           || stallRequested;
            if (triggerEscalation)
            {
                // Sticky window for escalated turns to avoid ping-pong cache thrashing.
                m_escalatedTurnsRemaining = std::max<std::size_t>(m_escalatedTurnsRemaining, 2);
            }
            bool useProblemSolver = false;
            if (m_escalatedTurnsRemaining > 0)
            {
                useProblemSolver = true;
                --m_escalatedTurnsRemaining;
            }
            if (useProblemSolver && !m_wasEscalated)
            {
                recordNote("model_escalated",
                           {{"turnIndex", m_result.modelTurns},
                            {"model", m_problemSolver->name()}});
            }
            else if (!useProblemSolver && m_wasEscalated)
            {
                recordNote("model_deescalated",
                           {{"turnIndex", m_result.modelTurns}, {"model", m_provider.name()}});
            }
            m_wasEscalated = useProblemSolver;
            return useProblemSolver;
        }

        bool RunSession::handleStallDetection(CompletionResponse const & response)
        {
            m_stallDetector.observeText(response.text);
            if (!response.reasoning.empty())
            {
                m_stallDetector.observeText(response.reasoning);
            }
            for (auto const & call : response.toolCalls)
            {
                m_stallDetector.observeToolCall(call.name, call.arguments);
            }

            if (m_stallDetector.check() == ObservationStallDetector::Verdict::None)
            {
                return false;
            }

            // A streak after an earlier escalation means the model kept looping even after the
            // nudge: block the current todo instead of spending more turns on it.
            if (m_stallDetector.hasEscalated())
            {
                if (!m_result.stallBlocked)
                {
                    m_result.stallBlocked = true;
                    m_stallBlockEndsRun = true;
                    std::string const reason =
                      "Repeated the same observation without changing the model, even after "
                      "escalation (stall escalations: "
                      + std::to_string(m_result.stallEscalations) + ")";
                    recordNote("stall_blocked",
                               {{"turnIndex", m_result.modelTurns},
                                {"repeats", m_stallDetector.worstRepeatCount()},
                                {"reason",
                                 ObservationStallDetector::toString(m_stallDetector.reason())}});
                    if (m_options.onStallBlocked)
                    {
                        m_options.onStallBlocked(reason);
                    }
                    m_conversation.appendUserText(
                      std::string(STALL_NUDGE)
                      + " You repeated the same observation again, so the current todo has been "
                        "marked blocked. Report the blockage and stop iterating on it.");
                }
                // Keep the streak counting so further repeats stay covered, but do not escalate
                // again: the block already happened.
                return false;
            }

            ++m_result.stallEscalations;
            m_stallEscalationRequested = true;
            auto const stallReason = m_stallDetector.reason();
            m_stallDetector.noteEscalation();
            recordNote("stall_escalated",
                       {{"turnIndex", m_result.modelTurns},
                        {"repeats", m_stallDetector.worstRepeatCount()},
                        {"reason", ObservationStallDetector::toString(stallReason)}});
            std::string nudge = STALL_NUDGE;
            if (m_options.stallReanchorProvider)
            {
                std::string const reanchor = m_options.stallReanchorProvider();
                if (!reanchor.empty())
                {
                    nudge += "\n\n";
                    nudge += reanchor;
                }
            }
            m_conversation.appendUserText(nudge);
            return true;
        }

        coro::task<TurnOutcome>
        RunSession::handleProviderFailure(CompletionResponse const & response,
                                          ContextBuildStats const & stats,
                                          DesignContextSnapshot const & snapshot)
        {
            if (response.success)
            {
                // The tightened policy was only needed to get past the overflow: once a turn
                // fits again, the run goes back to its configured window instead of keeping the
                // degraded one (which, in autonomous mode, would strip every later image).
                if (m_contextPolicyBeforeOverflow.has_value())
                {
                    m_contextBuilder.setContextPolicy(*m_contextPolicyBeforeOverflow);
                    m_contextPolicyBeforeOverflow.reset();
                }
                co_return TurnOutcome::Proceed;
            }
            ProviderError const errInfo =
              response.errorInfo.isSet()
                ? response.errorInfo
                : classifyErrorText(response.error, false, false, response.providerName);
            bool const isHttp400 = response.error.find("HTTP 400") != std::string::npos;
            bool const autonomous = m_policy.autonomy() == AutonomyLevel::WorkAutonomously;
            // The fixed part (system prompt, tool schemas, live context) is never pruned, so a
            // request whose fixed part alone fills the window cannot be saved by shrinking the
            // history: retrying would only cycle until the cap and then fail with the same error.
            ContextPolicy const & currentPolicy = m_contextBuilder.contextPolicy();
            std::size_t const contextBudget = currentPolicy.maxContextTokens;
            std::size_t const payloadBudget = currentPolicy.maxPayloadBytes;
            bool const fixedTokenOverflows = contextBudget > 0 && stats.fixedTokens >= contextBudget;
            bool const fixedPayloadOverflows
              = payloadBudget > 0 && stats.fixedPayloadBytes >= payloadBudget;
            bool const fixedPartOverflows = fixedTokenOverflows || fixedPayloadOverflows;
            bool const canShrinkMore = !fixedPartOverflows
                                    && (stats.messagesSent > 0 || stats.imageBytesSent > 0
                                        || !m_historySummary.empty());
            std::size_t const overflowRetryCap = autonomous
                                                   ? MAX_AUTONOMOUS_CONTEXT_OVERFLOW_RETRIES
                                                   : MAX_CONTEXT_OVERFLOW_RETRIES;
            bool const canCompactAndRetry =
              (errInfo.kind == ProviderErrorKind::ContextLengthExceeded
               || (isHttp400 && errInfo.kind == ProviderErrorKind::Unknown))
              && canShrinkMore
              && m_contextOverflowRetries < overflowRetryCap;
            if (canCompactAndRetry)
            {
                ++m_contextOverflowRetries;
                if (!m_contextPolicyBeforeOverflow.has_value())
                {
                    m_contextPolicyBeforeOverflow = m_contextBuilder.contextPolicy();
                }
                ContextPolicy tightened = m_contextBuilder.contextPolicy();
                tightened.imagePruneChunk = 1;
                tightened.maxHistoryMessages =
                  tightenBudget(tightened.maxHistoryMessages, stats.messagesSent);
                tightened.pruneChunkMessages =
                  tightenBudget(tightened.pruneChunkMessages, stats.messagesSent);
                tightened.pruneChunkMessages = std::max<std::size_t>(
                  1, std::min(tightened.pruneChunkMessages, tightened.maxHistoryMessages));
                std::size_t const variableBytes = stats.payloadBytes > stats.fixedPayloadBytes
                                                    ? stats.payloadBytes - stats.fixedPayloadBytes
                                                    : 0;
                std::size_t const observedTokens = stats.fixedTokens + variableBytes / 4;
                tightened.maxContextTokens = tightenRequestBudget(
                  tightened.maxContextTokens, observedTokens, stats.fixedTokens);
                // Halving the token budget does nothing when the images are what overflowed: the
                // endpoint refuses a body it cannot read before it counts any tokens. The byte budget
                // is the one that can actually shrink the request, and it is the only one that reaches
                // the opening message the user's attachments live in.
                tightened.maxPayloadBytes = tightenRequestBudget(
                  tightened.maxPayloadBytes, stats.payloadBytes, stats.fixedPayloadBytes);
                // The rolling summary already absorbed the older history, but an overflow means it
                // grew too large to fit alongside the tail, so demand a smaller one next time.
                tightened.summaryMaxChars = tightenBudget(
                  tightened.summaryMaxChars, 0, DEFAULT_SUMMARY_MAX_CHARS);
                tightened.maxImagesInHistory = (autonomous || m_contextOverflowRetries >= 2) ? 0 : 1;
                tightened.dropHistoryImages = autonomous || m_contextOverflowRetries >= 2;
                m_contextBuilder.setContextPolicy(tightened);
                if (!m_historySummary.empty() && tightened.summaryMaxChars > 0
                    && m_historySummary.size() > tightened.summaryMaxChars)
                {
                    std::size_t cut = tightened.summaryMaxChars;
                    while (cut > 0
                           && (static_cast<unsigned char>(m_historySummary[cut]) & 0xC0u) == 0x80u)
                    {
                        --cut;
                    }
                    m_historySummary.resize(cut);
                    m_contextBuilder.setSummary(m_historySummary, m_historySummaryProducedWith);
                }
                // Tighten first, then measure the new prune boundary so maybeCompactHistory
                // actually folds the newly-dropped messages into the rolling summary before
                // retrying. This runs for every autonomy level: a retry that silently drops
                // history loses the model's memory of it, and an interactive user would only
                // find out after the fact.
                ContextBuildStats nextStats;
                (void) m_contextBuilder.build(
                  m_providerConversation, m_registry, m_policy.privacy(), snapshot, &nextStats);
                bool const madeProgress = nextStats.messagesPruned > stats.messagesPruned
                                          || nextStats.payloadBytes < stats.payloadBytes
                                          || nextStats.imagesDropped > stats.imagesDropped
                                          || nextStats.toolResultsTruncated
                                               > stats.toolResultsTruncated;
                if (!madeProgress)
                {
                    m_result.error = response.error.empty() ? "Provider completion failed"
                                                            : response.error;
                    if (stats.messagesSent == 1)
                    {
                        m_result.error +=
                          " The remaining conversation message is too large for the configured "
                          "context and cannot be reduced further. Shorten the request or choose a "
                          "model with a larger context window.";
                    }
                    else
                    {
                        m_result.error +=
                          " The overflow retry could not reduce the request further.";
                    }
                    m_eventQueue.push(AgentFailedEvent{m_result.error, errInfo});
                    co_return TurnOutcome::End;
                }
                co_await maybeCompactHistory(nextStats, snapshot, /*force=*/true);
                recordNote("context_overflow_retry",
                           {{"turnIndex", m_result.modelTurns},
                            {"attempt", m_contextOverflowRetries},
                            {"newMaxHistoryMessages", tightened.maxHistoryMessages},
                            {"newMaxContextTokens", tightened.maxContextTokens},
                            {"newMaxPayloadBytes", tightened.maxPayloadBytes},
                            {"payloadBytes", stats.payloadBytes},
                            {"imageBytesSent", stats.imageBytesSent}});
                co_return TurnOutcome::Retry;
            }
            m_result.error =
              response.error.empty() ? "Provider completion failed" : response.error;
            if (errInfo.kind == ProviderErrorKind::ContextLengthExceeded)
            {
                // Retrying cannot help, so say what actually does not fit instead of leaving the
                // provider's generic overflow text as the only clue. Unrelated request errors
                // (for example a protocol error in the history) must keep their own message
                // instead of being blamed on a budget.
                if (fixedTokenOverflows)
                {
                    m_result.error += " The request overhead alone (system prompt, tool schemas and "
                                      "live context, about "
                                   + std::to_string(stats.fixedTokens)
                                   + " tokens) fills the configured context budget of "
                                   + std::to_string(contextBudget)
                                   + " tokens, so history compaction cannot help. Pick a model with "
                                     "a larger context window, or reduce the registered tools.";
                }
                if (fixedPayloadOverflows)
                {
                    m_result.error += " The fixed request overhead alone (system prompt, tool schemas and "
                                      "live context, "
                                   + std::to_string(stats.fixedPayloadBytes)
                                   + " bytes) fills the configured payload budget of "
                                   + std::to_string(payloadBudget)
                                   + " bytes, so history compaction cannot help. Reduce the registered tools "
                                     "or raise the payload budget.";
                }
            }
            if (stats.messagesSent == 1
                && errInfo.kind == ProviderErrorKind::ContextLengthExceeded)
            {
                m_result.error +=
                  " One conversation message remains too large after history pruning. Shorten "
                  "the opening request or attached content, or use a larger context window.";
            }
            m_eventQueue.push(AgentFailedEvent{m_result.error, errInfo});
            co_return TurnOutcome::End;
        }

        coro::task<TurnOutcome> RunSession::handleEmptyCompletion(CompletionResponse const & response,
                                                                  std::string const & providerName)
        {
            if (!isEmptyCompletion(response))
            {
                co_return TurnOutcome::Proceed;
            }
            // Nothing to act on: retry a bounded number of times, then report a failure. Ending
            // the run as "completed" here would leave the user with an empty document.
            ++m_result.emptyTurns;
            bool const canRetry = m_emptyCompletionRetries < m_limits.emptyAnswerRetries
                                  && !becameDesignComplete() && turnBudgetAvailable();
            if (canRetry)
            {
                ++m_emptyCompletionRetries;
                recordNote("empty_completion_retry",
                           {{"turnIndex", m_result.modelTurns},
                            {"retry", m_emptyCompletionRetries},
                            {"stopReason", response.stopReason}});
                // Same endpoint, same request: asking again immediately usually lands in the
                // same fault, so the shared retry delay is awaited first.
                m_eventQueue.push(ProviderRetryEvent{
                  providerName,
                  m_emptyCompletionRetries + 1,
                  m_limits.emptyAnswerRetries + 1,
                  describeEmptyCompletion(response.stopReason, response.providerName)});
                co_await waitForRetry(m_limits.retry.delay, m_cancellation);
                m_conversation.appendUserText(
                  "Your last reply was empty and contained no tool call. Continue now: issue the "
                  "next tool calls as a single tool_use response. When the current role is complete, "
                  + ContextBuilder::roleCompletionGuidance(m_contextBuilder.role()));
                co_return TurnOutcome::Retry;
            }
            m_result.error = isTruncatedStopReason(response.stopReason)
                               ? "Model returned an empty answer at its output limit"
                               : "Model returned an empty answer";
            m_eventQueue.push(AgentFailedEvent{
              m_result.error,
              describeEmptyCompletion(response.stopReason, response.providerName)});
            co_return TurnOutcome::End;
        }

        coro::task<TurnOutcome> RunSession::finishTextOnlyTurn(bool truncated, bool cutOffMidSentence)
        {
            // In autonomous mode a question is never a stopping point: either the model asked
            // something or the design is still unfinished, and both mean "decide and continue".
            // A turn cut off at the output limit is never a valid stopping point either: it may
            // end mid-sentence before the tool call that advances the phase (or that signals
            // finish_design), so in autonomous mode the run must be nudged to re-issue the call.
            bool const asksSomething = isRequestForUserInput(m_result.finalMessage);
            bool const designPending =
              m_options.isDesignComplete != nullptr && !m_initiallyComplete;
            bool const cutOff = truncated || cutOffMidSentence;
            if (m_policy.autonomy() == AutonomyLevel::WorkAutonomously
                && !becameDesignComplete() && m_autonomousNudges < MAX_AUTONOMOUS_NUDGES
                && (asksSomething || designPending || cutOff))
            {
                ++m_autonomousNudges;
                recordNote("autonomous_nudge",
                           {{"turnIndex", m_result.modelTurns}, {"nudge", m_autonomousNudges}});
                m_conversation.appendUserText(
                  std::string("The user is away in autonomous mode. Do not wait for user input or "
                              "ask permission. Decide autonomously, execute the next tools, and use "
                              "the completion mechanism for this role: ")
                  + ContextBuilder::roleCompletionGuidance(m_contextBuilder.role())
                  + (cutOff ? std::string(TRUNCATION_GUIDANCE) : std::string()));
                co_return TurnOutcome::Retry;
            }
            m_result.completed = true;
            // A text-only answer that asks something is the agent waiting on the user: the run is
            // over and nothing moves until they answer, so the UI has to show the question.
            bool const awaitingUserReply =
              asksSomething && m_policy.autonomy() != AutonomyLevel::WorkAutonomously
              && !becameDesignComplete();
            if (awaitingUserReply)
            {
                recordNote("awaiting_user_reply", {{"turnIndex", m_result.modelTurns}});
            }
            m_eventQueue.push(AgentCompletedEvent{m_result.finalMessage, awaitingUserReply});
            co_return TurnOutcome::End;
        }

        coro::task<AgentRunResult> RunSession::execute()
        {
            while (true)
            {
                if (co_await enterTurn())
                {
                    co_return finishRun();
                }

                DesignContextSnapshot snapshot = latchedSnapshot(
                  m_options.snapshotProvider ? m_options.snapshotProvider()
                                             : DesignContextSnapshot{});
                if (snapshot.budgetWarningSummary.empty())
                {
                    snapshot.budgetWarningSummary = buildBudgetWarning();
                }
                syncProviderConversation();
                std::int64_t const buildStartMs = m_trace ? m_trace->mark() : 0;
                ContextBuildStats contextStats;
                // The live snapshot rides along as an ephemeral request tail: it is regenerated
                // every turn, so committing it into the conversation would both bloat the prefix
                // and invalidate the cached history on every state change.
                CompletionRequest const request = m_contextBuilder.build(
                  m_providerConversation,
                  m_registry,
                  m_policy.privacy(),
                  snapshot,
                  &contextStats,
                  /*appendLiveContext=*/true);
                co_await maybeCompactHistory(contextStats, snapshot);
                std::int64_t const buildMs =
                  m_trace ? m_trace->mark() - buildStartMs : 0;

                ++m_result.modelTurns;
                if (m_trace != nullptr && m_previousTurnHadFailure)
                {
                    m_trace->recordNote("retry_after_failure",
                                        {{"turnIndex", m_result.modelTurns}});
                }
                m_previousTurnHadFailure = false;

                // A stall detected on a previous turn feeds this turn's escalation window.
                bool const stallEscalation = m_stallEscalationRequested;
                m_stallEscalationRequested = false;
                bool const useProblemSolver = planEscalation(stallEscalation);
                IAiProvider & activeProvider =
                  useProblemSolver ? *m_problemSolver : m_provider;

                CompletionResponse const response = co_await activeProvider.complete(
                  request,
                  [&](std::string const & delta) {
                      m_eventQueue.push(TextDeltaEvent{delta});
                  },
                  m_cancellation);
                m_result.usage.accumulate(response.usage);
                if (!response.providerName.empty())
                {
                    m_result.providerName = response.providerName;
                }

                TurnContext turn;
                turn.turnIndex = m_result.modelTurns;
                turn.roleName = agentRoleName(m_contextBuilder.role());
                turn.taskId =
                  !snapshot.scopeNodeId.empty() ? snapshot.scopeNodeId : snapshot.designPhase;
                turn.phase = snapshot.designPhase;
                turn.truncated = isTruncatedStopReason(response.stopReason);
                if (turn.truncated)
                {
                    ++m_result.truncatedTurns;
                }
                m_previousTurnTruncated = turn.truncated;

                std::string const modelName = activeProvider.name();
                std::string const providerName =
                  response.providerName.empty() ? activeProvider.name() : response.providerName;

                if (m_trace != nullptr)
                {
                    m_trace->recordTurn(buildTurnRecord(*m_trace,
                                                        turn.turnIndex,
                                                        buildStartMs,
                                                        buildMs,
                                                        request,
                                                        response,
                                                        contextStats,
                                                        modelName,
                                                        turn.roleName,
                                                        turn.phase,
                                                        turn.taskId,
                                                        useProblemSolver));
                }

                if (m_cancellation.isCancelled())
                {
                    m_result.cancelled = true;
                    m_result.error = "Agent run cancelled";
                    pushFailure(m_result.error, true);
                    co_return finishRun();
                }

                switch (co_await handleProviderFailure(response, contextStats, snapshot))
                {
                    case TurnOutcome::Retry: continue;
                    case TurnOutcome::End: co_return finishRun();
                    case TurnOutcome::Proceed: break;
                }
                m_contextOverflowRetries = 0;

                switch (co_await handleEmptyCompletion(response, providerName))
                {
                    case TurnOutcome::Retry: continue;
                    case TurnOutcome::End: co_return finishRun();
                    case TurnOutcome::Proceed: break;
                }
                m_emptyCompletionRetries = 0;

                if (!response.reasoning.empty())
                {
                    m_eventQueue.push(ReasoningEvent{response.reasoning});
                }
                // Stall detection runs before the tool calls execute: a streak of identical
                // observations must trigger escalation even on the turn that would repeat one.
                m_stallEscalationRequested = handleStallDetection(response);
                m_conversation.appendAssistant(response.text, response.toolCalls);
                rememberAssistantText(response.text);

                if (response.toolCalls.empty())
                {
                    // A cut-off turn is not only detectable via stopReason: some providers (or
                    // proxies that flatten streaming deltas) never report finish_reason, yet the
                    // text stops mid-word. The last token ending mid-identifier is a strong signal
                    // that the answer was cut off, so autonomous runs re-ask instead of completing.
                    switch (co_await finishTextOnlyTurn(turn.truncated, endsMidWord(response.text)))
                    {
                        case TurnOutcome::Retry: continue;
                        case TurnOutcome::End: co_return finishRun();
                        case TurnOutcome::Proceed: break;
                    }
                }
                m_autonomousNudges = 0;

                bool turnHadFailure = false;
                if (co_await executeToolCalls(response.toolCalls, turn, turnHadFailure)
                    == TurnOutcome::End)
                {
                    co_return finishRun();
                }

                if (turn.truncated)
                {
                    recordNote("truncation_nudge", {{"turnIndex", m_result.modelTurns}});
                    m_conversation.appendUserText(TRUNCATION_GUIDANCE);
                }
                m_previousTurnHadFailure = turnHadFailure;
                m_consecutiveFailedTurns =
                  turnHadFailure ? (m_consecutiveFailedTurns + 1) : 0;

                // A stall block ends the run segment cleanly: the todo is already marked
                // blocked and the model was told to stop iterating, so further turns would
                // only spend budget on work that is already declared unproductive.
                if (m_stallBlockEndsRun)
                {
                    co_return finishRun();
                }
            }
        }
    } // namespace detail

    coro::task<AgentRunResult> AgentLoop::run(Conversation & conversation,
                                              IAiProvider & provider,
                                              tools::ToolRegistry const & registry,
                                              tools::ToolExecutor const & executor,
                                              ContextBuilder const & contextBuilder,
                                              PermissionPolicy const & policy,
                                              AgentEventQueue & eventQueue,
                                              AgentLimits const & limits,
                                              io::CancellationToken const & cancellation,
                                              AgentRunOptions options)
    {
        detail::RunSession session(conversation,
                                   provider,
                                   registry,
                                   executor,
                                   contextBuilder,
                                   policy,
                                   eventQueue,
                                   limits,
                                   cancellation,
                                   std::move(options));
        co_return co_await session.execute();
    }
} // namespace gladius::agent
