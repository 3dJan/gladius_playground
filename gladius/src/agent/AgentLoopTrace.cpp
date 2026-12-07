#include "AgentRunSession.h"

#include <cstdint>
#include <string>
#include <utility>
#include <variant>

namespace gladius::agent::detail
{
    nlohmann::json buildTurnRecord(trace::AgentTraceRecorder & recorder,
                                   std::size_t turnIndex,
                                   std::int64_t turnStartMs,
                                   std::int64_t buildMs,
                                   CompletionRequest const & request,
                                   CompletionResponse const & response,
                                   ContextBuildStats const & contextStats,
                                   std::string const & modelName,
                                   std::string const & roleName,
                                   std::string const & phaseName,
                                   std::string const & taskId,
                                   bool escalated)
    {
        auto const usage = response.usage;
        auto const timing = response.timing;
        nlohmann::json record = {
          {"turnIndex", turnIndex},
          {"startedMarkMs", turnStartMs},
          {"durationMs", recorder.mark() - turnStartMs},
          {"buildMs", buildMs},
          {"completionMs", timing.totalMs},
          {"ttftMs", timing.ttftMs},
          {"firstTokenMs", timing.firstTokenMs},
          {"firstContentMs", timing.firstContentMs},
          {"streamEvents", timing.streamEvents},
          {"thinkingChars", timing.thinkingChars},
          {"textChars", timing.textChars},
          {"toolJsonChars", timing.toolJsonChars},
          {"stopReason", response.stopReason},
          {"success", response.success},
          {"toolCallsIssued", response.toolCalls.size()},
          {"model", modelName},
          {"provider", response.providerName},
          {"role", roleName},
          {"phase", phaseName},
          {"taskId", taskId},
          {"escalated", escalated},
          {"systemPromptHash", trace::systemPromptHash(request.systemPrompt)},
          {"context",
           {{"imagesKept", contextStats.imagesKept},
            {"imagesDropped", contextStats.imagesDropped},
            {"messagesSent", contextStats.messagesSent},
            {"messagesPruned", contextStats.messagesPruned},
            {"payloadBytes", contextStats.payloadBytes},
            {"imageBytesSent", contextStats.imageBytesSent}}},
          {"promptBytes", trace::breakdownRequest(request).toJson()},
          {"usage",
           {{"inputTokens", usage.inputTokens},
            {"outputTokens", usage.outputTokens},
            {"cacheReadTokens", usage.cacheReadTokens},
            {"cacheWriteTokens", usage.cacheWriteTokens},
            {"totalPromptTokens", usage.totalPromptTokens()}}}};
        if (!response.error.empty())
        {
            record["error"] = response.error;
        }
        if (recorder.promptDumpEnabled())
        {
            nlohmann::json messages = nlohmann::json::array();
            for (auto const & msg : request.messages)
            {
                nlohmann::json parts = nlohmann::json::array();
                for (auto const & part : msg.parts)
                {
                    if (auto const * text = std::get_if<TextContent>(&part))
                    {
                        parts.push_back({{"type", "text"}, {"text", text->text}});
                    }
                    else if (auto const * image = std::get_if<ImageContent>(&part))
                    {
                        parts.push_back({{"type", "image"},
                                         {"mimeType", image->mimeType},
                                         {"bytes", image->data.size()}});
                    }
                    else if (auto const * call = std::get_if<ToolCall>(&part))
                    {
                        parts.push_back({{"type", "tool_call"},
                                         {"name", call->name},
                                         {"arguments", call->arguments}});
                    }
                    else if (auto const * result = std::get_if<ToolResult>(&part))
                    {
                        parts.push_back({{"type", "tool_result"}, {"value", result->value}});
                    }
                }
                messages.push_back({{"role", static_cast<int>(msg.role)},
                                    {"parts", std::move(parts)}});
            }
            record["request"] = {{"systemPrompt", request.systemPrompt},
                                 {"messages", std::move(messages)},
                                 {"conversationMessages", request.conversationMessages}};
            if (!response.reasoning.empty())
            {
                record["reasoning"] = response.reasoning;
            }
        }
        return record;
    }
} // namespace gladius::agent::detail
