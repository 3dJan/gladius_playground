#include "AgentRunSession.h"

#include "../io/ImageNormalizer.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gladius::agent
{
    namespace
    {
        /// @brief Keeps trace error strings short so one failure cannot bloat every later line
        [[nodiscard]] std::string trimForTrace(std::string const & text)
        {
            constexpr std::size_t MAX_TRACE_ERROR_CHARS = 240;
            if (text.size() <= MAX_TRACE_ERROR_CHARS)
            {
                return text;
            }
            return text.substr(0, MAX_TRACE_ERROR_CHARS) + "...";
        }

        /// @brief Reads a string member without throwing on a foreign JSON type
        [[nodiscard]] std::optional<std::string> readString(nlohmann::json const & value,
                                                            char const * key)
        {
            auto const it = value.find(key);
            if (it == value.end() || !it->is_string())
            {
                return std::nullopt;
            }
            return it->get<std::string>();
        }

        /// @brief Reads an integer member without throwing on a foreign JSON type
        [[nodiscard]] std::optional<std::int64_t> readInt(nlohmann::json const & value,
                                                          char const * key)
        {
            auto const it = value.find(key);
            if (it == value.end() || !it->is_number_integer())
            {
                return std::nullopt;
            }
            return it->get<std::int64_t>();
        }

        /// @brief True when a tool result reports success; a missing marker counts as success
        [[nodiscard]] bool toolResultSucceeded(nlohmann::json const & result)
        {
            if (!result.is_object())
            {
                // A bare payload carries no failure marker of its own
                return true;
            }
            auto const it = result.find("success");
            if (it == result.end())
            {
                return true;
            }
            if (it->is_boolean())
            {
                return it->get<bool>();
            }
            if (it->is_string())
            {
                return it->get<std::string>() != "false";
            }
            if (it->is_number())
            {
                return it->get<double>() != 0.0;
            }
            return true;
        }

        /// @brief Image produced by a tool call, appended only after the whole tool exchange
        struct PendingImage
        {
            std::string caption;
            std::string label;
            ImageContent image;
        };

        [[nodiscard]] ImageContentKind imageKindForTool(std::string const & toolName) noexcept
        {
            if (toolName == "generate_reference_image")
            {
                return ImageContentKind::Reference;
            }
            if (toolName == "capture_viewport" || toolName == "inspect_plane_intersection"
                || toolName == "set_program_snippet" || toolName == "set_program_snippets")
            {
                return ImageContentKind::Viewport;
            }
            return ImageContentKind::Unknown;
        }
    } // namespace

    namespace detail
    {
        coro::task<ToolCallOutcome> RunSession::executeSingleToolCall(ToolCall const & call)
        {
            ToolCallOutcome outcome;
            auto const toolPtr = m_registry.getTool(call.name);
            if (toolPtr)
            {
                tools::ToolDefinition const def = toolPtr->definition();
                outcome.policyName = tools::toString(def.policy);
                tools::PolicyDecision const pd = m_policy.evaluateTool(def, call.arguments);
                if (!pd.allowed)
                {
                    outcome.denied = true;
                    outcome.result = {{"success", false}, {"error", pd.reason}};
                }
                else if (m_policy.requiresConfirmation(def, call.arguments))
                {
                    m_eventQueue.push(UserDecisionRequiredEvent{
                      call.id, "Confirm tool execution: " + def.name, def, call.arguments});
                    bool const approved = m_options.confirmCallback
                                            ? co_await m_options.confirmCallback(def, call.arguments)
                                            : false;
                    if (!approved)
                    {
                        outcome.denied = true;
                        outcome.result = {{"success", false},
                                          {"error", "User declined tool execution"}};
                    }
                    else
                    {
                        outcome.result =
                          co_await m_executor.execute(call.name, call.arguments, m_cancellation);
                    }
                }
                else
                {
                    outcome.result =
                      co_await m_executor.execute(call.name, call.arguments, m_cancellation);
                }
            }
            else
            {
                outcome.result =
                  co_await m_executor.execute(call.name, call.arguments, m_cancellation);
            }
            outcome.success = toolResultSucceeded(outcome.result);
            extractImage(call, outcome);
            co_return outcome;
        }

        void RunSession::extractImage(ToolCall const & call, ToolCallOutcome & outcome)
        {
            auto & result = outcome.result;
            if (!result.is_object() || !result.contains("base64")
                || !result["base64"].is_string())
            {
                return;
            }
            std::string const encoded = result["base64"].get<std::string>();
            // The payload is huge and useless once decoded: it never reaches the conversation or
            // the event queue, even when the call failed or decoding fails.
            result.erase("base64");
            if (!outcome.success)
            {
                return;
            }
            std::string const mime = readString(result, "mimeType").value_or("image/png");
            auto bytes = decodeBase64(encoded);
            if (bytes.empty())
            {
                result["imageError"] = "The tool returned an undecodable image payload";
                return;
            }
            // A capture is worth far fewer tokens than it costs bytes, and repeated captures are what
            // push a long run past the endpoint's context and request-body limits. Shrink it where it
            // enters the conversation, so neither the request nor the history carries the full size.
            io::ImageNormalisation const normalised = io::normaliseImageForRequest(bytes, mime);
            outcome.image = ImageContent{std::move(normalised.bytes),
                                         std::move(normalised.mimeType),
                                         imageKindForTool(call.name)};
            if (!m_limits.supportsVision)
            {
                result["imageAttached"] = false;
                result["visionUnsupported"] = true;
                result["note"] =
                  "The active model does not support vision inputs; image was not sent.";
                return;
            }
            result["imageAttached"] = true;
            std::string label = "Image from " + call.name;
            if (auto const camera = readString(result, "camera"); camera.has_value())
            {
                label += " (camera: " + *camera;
                if (result.contains("width") && result.contains("height"))
                {
                    label += ", " + std::to_string(readInt(result, "width").value_or(0)) + "x"
                             + std::to_string(readInt(result, "height").value_or(0));
                }
                label += ")";
            }
            if (auto const nodeId = readString(result, "nodeId");
                nodeId.has_value() && !nodeId->empty())
            {
                label += " [nodeId: " + *nodeId + "]";
            }
            if (auto const variantId = readString(result, "variantId");
                variantId.has_value() && !variantId->empty())
            {
                label += " [variantId: " + *variantId + "]";
            }
            label += ". Inspect the geometry directly against the design requirements.";
            outcome.imageLabel = std::move(label);
        }

        void RunSession::traceToolCall(ToolCall const & call,
                                       TurnContext const & turn,
                                       ToolCallOutcome const & outcome,
                                       std::int64_t startedMark)
        {
            if (m_trace == nullptr)
            {
                return;
            }
            nlohmann::json record = {
              {"turnIndex", turn.turnIndex},
              {"startedMarkMs", startedMark},
              {"durationMs", m_trace->mark() - startedMark},
              {"callId", call.id},
              {"name", call.name},
              {"policy", outcome.policyName},
              {"role", turn.roleName},
              {"phase", turn.phase},
              {"taskId", turn.taskId},
              {"success", outcome.success},
              {"denied", outcome.denied},
              {"argsBytes", call.arguments.dump().size()},
              {"resultBytes", outcome.result.dump().size()}};
            if (outcome.result.is_object())
            {
                std::size_t validationBytes = 0;
                for (auto const * key : {"validationErrors", "validationSummary"})
                {
                    if (outcome.result.contains(key))
                    {
                        validationBytes += outcome.result[key].dump().size();
                    }
                }
                if (validationBytes > 0)
                {
                    record["validationPayloadBytes"] = validationBytes;
                }
                if (outcome.result.contains("candidateSnippet"))
                {
                    record["candidateSnippetBytes"] =
                      outcome.result["candidateSnippet"].dump().size();
                }
            }
            if (!outcome.success && outcome.result.is_object()
                && outcome.result.contains("error") && outcome.result["error"].is_string())
            {
                record["error"] =
                  trimForTrace(outcome.result["error"].get<std::string>());
            }
            m_trace->recordToolCall(std::move(record));
        }

        void RunSession::appendUnansweredToolResults(std::vector<ToolCall> const & calls,
                                                     std::size_t firstUnanswered,
                                                     std::string const & reason)
        {
            // An assistant message that issued tool calls must be answered one-for-one: the
            // conversation outlives the run, and an unanswered tool_use is rejected by providers.
            for (std::size_t i = firstUnanswered; i < calls.size(); ++i)
            {
                m_conversation.appendToolResult(calls[i].id,
                                                {{"success", false}, {"error", reason}});
            }
        }

        coro::task<TurnOutcome> RunSession::executeToolCalls(std::vector<ToolCall> const & calls,
                                                             TurnContext const & turn,
                                                             bool & turnHadFailure)
        {
            std::vector<PendingImage> pendingImages;
            TurnOutcome outcome = TurnOutcome::Proceed;
            for (std::size_t i = 0; i < calls.size(); ++i)
            {
                auto const & call = calls[i];
                co_await pauseIfRequested();
                if (m_cancellation.isCancelled())
                {
                    m_result.cancelled = true;
                    m_result.error = "Agent run cancelled";
                    pushFailure(m_result.error, true);
                    appendUnansweredToolResults(
                      calls, i, "Run cancelled before this tool call executed");
                    outcome = TurnOutcome::End;
                    break;
                }

                if (m_toolCap != 0 && m_result.toolCalls - m_toolSegmentBase >= m_toolCap)
                {
                    if (co_await hitLimit(AgentLimitKind::ToolCalls,
                                          "Maximum tool-call limit reached",
                                          m_result.toolCalls - m_toolSegmentBase))
                    {
                        appendUnansweredToolResults(
                          calls, i, "Tool-call limit reached before this tool call executed");
                        outcome = TurnOutcome::End;
                        break;
                    }
                }

                // A cut-off answer drops the tail of the last call's arguments; executing the
                // partial call would mutate the document with whatever survived the cut.
                if (turn.truncated && i + 1 == calls.size())
                {
                    m_conversation.appendToolResult(
                      call.id,
                      {{"success", false},
                       {"error",
                        "This tool call was cut off by the model output limit and was not "
                        "executed; re-issue it with complete arguments."}});
                    recordNote("truncated_tool_call_skipped",
                               {{"turnIndex", turn.turnIndex}, {"name", call.name}});
                    break;
                }

                ++m_result.toolCalls;
                m_eventQueue.push(ToolCallStartedEvent{call.id, call.name, call.arguments});

                // A mutating tool proves the agent acted on what it observed, so it clears the
                // repetition streaks before the result is even known.
                if (auto const tool = m_registry.getTool(call.name);
                    tool != nullptr
                    && (tool->definition().policy == tools::ToolPolicy::ModelModification
                        || tool->definition().policy
                             == tools::ToolPolicy::DesignGraphModification))
                {
                    m_stallDetector.noteMutation();
                }
                else if (call.name == "update_todo_item")
                {
                    // Marking a todo done or blocked is a decision, not progress bookkeeping.
                    if (auto const it = call.arguments.find("status");
                        it != call.arguments.end() && it->is_string())
                    {
                        auto const status = it->get<std::string>();
                        if (status == "done" || status == "blocked")
                        {
                            m_stallDetector.noteMutation();
                        }
                    }
                }

                std::int64_t const toolStartMs = m_trace ? m_trace->mark() : 0;
                ToolCallOutcome const callOutcome = co_await executeSingleToolCall(call);
                traceToolCall(call, turn, callOutcome, toolStartMs);
                nlohmann::json result = callOutcome.result;
                // Observed before the failure annotation below so repeated results keep hashing
                // equal; the annotation is diagnostics, not new information.
                m_stallDetector.observeToolResult(call.name, result);
                if (!callOutcome.success)
                {
                    turnHadFailure = true;
                    // An identical failing call re-issued unchanged is the clearest stall
                    // signal: the model must change the call or the approach, so say so in
                    // the result instead of waiting for it to notice on its own.
                    std::string const signature = call.name + '\0' + call.arguments.dump();
                    std::size_t const repeats = ++m_identicalFailureCounts[signature];
                    if (repeats >= 2 && result.is_object())
                    {
                        result["repeatFailureCount"] = repeats;
                        result["repeatFailureNote"] =
                          "This exact call (same tool, same arguments) has now failed "
                          + std::to_string(repeats)
                          + " times. Re-issuing it unchanged cannot succeed: fix the cause of "
                            "the error above, or change the arguments or approach.";
                    }
                }
                else
                {
                    m_identicalFailureCounts.erase(call.name + '\0' + call.arguments.dump());
                }
                m_eventQueue.push(ToolCallCompletedEvent{
                  call.id, call.name, result, callOutcome.success});

                m_conversation.appendToolResult(call.id, result);
                if (callOutcome.image.has_value())
                {
                    pendingImages.push_back(
                      PendingImage{call.name, callOutcome.imageLabel, *callOutcome.image});
                }

                if (becameDesignComplete())
                {
                    m_result.completed = true;
                    m_eventQueue.push(AgentCompletedEvent{m_result.finalMessage});
                    appendUnansweredToolResults(
                      calls, i + 1, "Design completed before this tool call executed");
                    outcome = TurnOutcome::End;
                    break;
                }
            }

            // Images are user messages, so they may only follow the complete tool exchange:
            // injecting one between two tool results breaks the provider's message ordering.
            for (auto & pending : pendingImages)
            {
                m_eventQueue.push(ImageGeneratedEvent{pending.image, pending.caption});
                if (m_limits.supportsVision)
                {
                    m_conversation.appendUserLabeledImage(std::move(pending.label),
                                                          std::move(pending.image.data),
                                                          std::move(pending.image.mimeType),
                                                          pending.image.kind);
                }
            }
            co_return outcome;
        }
    } // namespace detail
} // namespace gladius::agent
