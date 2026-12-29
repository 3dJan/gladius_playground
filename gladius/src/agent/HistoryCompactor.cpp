#include "HistoryCompactor.h"

#include "PrivacyFilter.h"
#include "trace/AgentTrace.h"

#include <algorithm>
#include <utility>

namespace gladius::agent
{
    namespace
    {
        constexpr char const * const kHistoryCompactionSystemPrompt =
          "You are the memory of a 3D engineering design agent. Your only job is to rewrite a "
          "conversation history into one compressed summary that a design model will continue "
          "from.\n"
          "Preserve, in this order and with no editorializing:\n"
          "- Decisions made and their rationale (design choices, rejected alternatives, parameter "
          "values chosen);\n"
          "- Quantified facts discovered (measurements, wall thicknesses, bounds, validation "
          "results, requirement values);\n"
          "- The current state of the model/document and of any plan or task list;\n"
          "- Open questions, risks and unfinished steps the design model must pick up.\n"
          "Discard greetings, narration, repeated tool chatter and anything the surviving messages "
          "already say. Stay factual: never invent information that is not in the input.\n"
          "When the input contains rendered images, fold each one into a single sentence "
          "describing what it shows; images never justify a separate section.\n"
          "Answer with the summary text alone: no preamble, no title, no bullet about the "
          "summary itself. Write plain text, in at most the requested number of characters.";

        /// @brief Per-message character caps that keep one huge tool dump from crowding out the rest
        constexpr std::size_t kTextCharCap = 4000;
        constexpr std::size_t kToolArgumentCharCap = 1000;
        constexpr std::size_t kToolResultCharCap = 2000;

        [[nodiscard]] std::string clip(std::string const & text, std::size_t limit)
        {
            if (text.size() <= limit)
            {
                return text;
            }
            return text.substr(0, limit) + "\n... (clipped, " + std::to_string(text.size() - limit)
              + " more characters)";
        }

        [[nodiscard]] char const * roleLabel(MessageRole role) noexcept
        {
            switch (role)
            {
            case MessageRole::System:
                return "system";
            case MessageRole::User:
                return "user";
            case MessageRole::Assistant:
                return "assistant";
            case MessageRole::Tool:
                return "tool";
            }
            return "message";
        }

        /**
         * @brief Renders one dropped message into the side conversation
         * @details Text and tool payloads become clipped text; an image becomes either the image
         *          itself (so a vision model can describe it) or a labeled placeholder. Anything a
         *          model cannot consume without its bytes must stay consumable as a description.
         */
        void renderMessage(Message const & message,
                           std::vector<Content> & parts,
                           bool supportsVision,
                           PrivacySettings const & privacy)
        {
            std::string line = std::string("[") + roleLabel(message.role) + "] ";
            bool lineStarted = false;
            for (auto const & part : message.parts)
            {
                if (auto const * text = std::get_if<TextContent>(&part))
                {
                    if (!lineStarted)
                    {
                        lineStarted = true;
                    }
                    line += clip(text->text, kTextCharCap);
                    line += "\n";
                    continue;
                }
                if (auto const * call = std::get_if<ToolCall>(&part))
                {
                    lineStarted = true;
                    line += "tool call ";
                    line += privacy.allowModelMetadata ? call->name : "[name withheld]";
                    line += "(" + clip(call->arguments.dump(), kToolArgumentCharCap) + ")\n";
                    continue;
                }
                if (auto const * result = std::get_if<ToolResult>(&part))
                {
                    lineStarted = true;
                    line += "tool result ";
                    line += privacy.allowModelMetadata ? result->callId : "[call id withheld]";
                    line += ": " + clip(result->value.dump(), kToolResultCharCap) + "\n";
                    continue;
                }
                if (auto const * image = std::get_if<ImageContent>(&part))
                {
                    // Flush the pending text line before switching to an image part
                    if (lineStarted)
                    {
                        parts.emplace_back(TextContent{std::move(line)});
                        line.clear();
                        lineStarted = false;
                    }
                    if (supportsVision && !image->data.empty())
                    {
                        parts.emplace_back(ImageContent{image->data,
                                                        image->mimeType.empty() ? "image/png"
                                                                                : image->mimeType,
                                                        image->kind});
                    }
                    else
                    {
                        lineStarted = true;
                        line += "<image omitted";
                        if (privacy.allowModelMetadata)
                        {
                            line += ": " + std::to_string(image->data.size()) + " bytes";
                        }
                        line += ">\n";
                    }
                }
            }
            if (lineStarted)
            {
                parts.emplace_back(TextContent{std::move(line)});
            }
        }
    } // namespace

    coro::task<CompactionResult> HistoryCompactor::compact(
      std::string const & previousSummary,
      std::vector<Message> const & dropped,
      std::size_t maxSummaryChars,
      bool supportsVision,
      io::CancellationToken const & cancellation,
      PrivacySettings const & privacy,
      PrivacySettings const & previousSummaryProducedWith,
      trace::AgentTraceRecorder * trace) const
    {
        CompactionResult result;
        if (dropped.empty())
        {
            result.error = "No messages to summarize";
            co_return result;
        }
        if (cancellation.isCancelled())
        {
            result.error = "Compaction cancelled";
            co_return result;
        }

        std::map<std::string, std::string> toolNamesByCallId;
        for (auto const & message : dropped)
        {
            for (auto const & part : message.parts)
            {
                if (auto const * call = std::get_if<ToolCall>(&part))
                {
                    toolNamesByCallId[call->id] = call->name;
                }
            }
        }
        std::vector<Message> filteredDropped;
        filteredDropped.reserve(dropped.size());
        for (auto const & message : dropped)
        {
            filteredDropped.push_back(
              filterMessageForPrivacy(message, privacy, toolNamesByCallId));
        }

        std::vector<Content> parts;
        if (privacy.allowConversationText && privacy.allowModelMetadata
            && privacy.allowValidationResults
            && isSummaryAllowed(previousSummaryProducedWith, privacy) && !previousSummary.empty())
        {
            std::string block = "The existing summary of the conversation so far:\n";
            block += clip(previousSummary, std::max<std::size_t>(1024, maxSummaryChars));
            block += "\nFold it into the new summary.\n";
            parts.emplace_back(TextContent{std::move(block)});
        }
        std::string header = "Conversation messages to summarize (oldest first, "
                             + std::to_string(dropped.size()) + " messages):";
        parts.reserve(dropped.size() * 2);
        parts.emplace_back(TextContent{std::move(header)});
        for (auto const & message : filteredDropped)
        {
            renderMessage(message, parts, supportsVision, privacy);
        }
        parts.emplace_back(TextContent{"Rewrite the above into one summary of at most "
                                        + std::to_string(maxSummaryChars) + " characters."});

        CompletionRequest request;
        request.systemPrompt = kHistoryCompactionSystemPrompt;
        request.messages.push_back(Message{MessageRole::User, std::move(parts)});
        request.conversationMessages = 0;

        auto const recordCall = [&](CompletionRequest const & sentRequest,
                                      CompletionResponse const & sentResponse,
                                      std::int64_t startedMark)
        {
            if (trace == nullptr)
            {
                return;
            }
            nlohmann::json fields = {{"caller", "history_compactor"},
                                      {"durationMs", trace->mark() - startedMark},
                                      {"tokenCost", trace::tokenCostToJson(sentResponse.usage)}};
            if (trace->promptDumpEnabled())
            {
                fields["request"] = trace::requestToTraceJson(sentRequest);
                fields["response"] = trace::responseToTraceJson(sentResponse);
            }
            trace->recordNote("llm_call", std::move(fields));
        };

        std::int64_t const callStart = trace != nullptr ? trace->mark() : 0;
        CompletionResponse response = co_await m_provider.complete(request, nullptr, cancellation);
        recordCall(request, response, callStart);
        result.usage = response.usage;
        result.summarizedMessages = dropped.size();

        if (!response.success && (supportsVision || dropped.size() > 16))
        {
            // A huge dropped window (or embedded images) can itself overflow the compactor's
            // context window. Retry once with text-only recent messages so compaction still
            // produces a usable summary instead of failing.
            std::vector<Content> retryParts;
            if (privacy.allowConversationText && privacy.allowModelMetadata
                && privacy.allowValidationResults
                && isSummaryAllowed(previousSummaryProducedWith, privacy) && !previousSummary.empty())
            {
                std::string block = "The existing summary of the conversation so far:\n";
                block += clip(previousSummary, std::max<std::size_t>(1024, maxSummaryChars));
                block += "\nFold it into the new summary.\n";
                retryParts.emplace_back(TextContent{std::move(block)});
            }
            std::size_t const startIdx = dropped.size() > 16 ? (dropped.size() - 16) : 0;
            retryParts.emplace_back(
              TextContent{"Conversation messages to summarize (most recent "
                          + std::to_string(dropped.size() - startIdx) + " of "
                          + std::to_string(dropped.size()) + " messages):"});
            for (std::size_t i = startIdx; i < filteredDropped.size(); ++i)
            {
                renderMessage(filteredDropped[i], retryParts, /*supportsVision=*/false, privacy);
            }
            retryParts.emplace_back(
              TextContent{"Rewrite the above into one summary of at most "
                          + std::to_string(maxSummaryChars) + " characters."});
            CompletionRequest retryReq;
            retryReq.systemPrompt = kHistoryCompactionSystemPrompt;
            retryReq.messages.push_back(Message{MessageRole::User, std::move(retryParts)});
            retryReq.conversationMessages = 0;
            std::int64_t const retryStart = trace != nullptr ? trace->mark() : 0;
            CompletionResponse const retryResp =
              co_await m_provider.complete(retryReq, nullptr, cancellation);
            recordCall(retryReq, retryResp, retryStart);
            result.usage.accumulate(retryResp.usage);
            if (retryResp.success)
            {
                response = retryResp;
            }
        }

        if (!response.success)
        {
            result.error = response.error.empty() ? "Compactor call failed" : response.error;
            co_return result;
        }

        std::string summary = response.text;
        auto const first = summary.find_first_not_of(" \t\n\r");
        auto const last = summary.find_last_not_of(" \t\n\r");
        summary = first == std::string::npos ? std::string{}
                                            : summary.substr(first, last - first + 1);
        if (summary.empty())
        {
            result.error = "Compactor returned an empty summary";
            co_return result;
        }
        if (maxSummaryChars > 0 && summary.size() > maxSummaryChars)
        {
            // The model was asked for a cap but may ignore it. Keeping the overlong answer would
            // make compaction a net token loss, so cut on a UTF-8 boundary instead of failing.
            std::size_t cut = maxSummaryChars;
            while (cut > 0
                   && (static_cast<unsigned char>(summary[cut]) & 0xC0u) == 0x80u)
            {
                --cut;
            }
            summary.resize(cut);
        }
        if (summary.empty())
        {
            result.error = "Compactor summary was empty after truncation";
            co_return result;
        }
        result.ok = true;
        result.summary = std::move(summary);
        co_return result;
    }
} // namespace gladius::agent