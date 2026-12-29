#pragma once

#include "../io/CancellationToken.h"
#include "Conversation.h"
#include "PermissionPolicy.h"
#include "providers/IAiProvider.h"

#include <coro/coro.hpp>
#include <cstddef>
#include <string>
#include <utility>

namespace gladius::agent
{
    namespace trace
    {
        class AgentTraceRecorder;
    }

    /// @brief Outcome of one LLM compaction of a history window the budgets dropped
    struct CompactionResult
    {
        /**
         * @brief False on cancellation, provider failure or an empty answer
         * @details A failed compaction must only cost the summary: the caller keeps the previous
         *          summary (empty on the first attempt) and the request keeps being pruned
         *          silently exactly as before. It must never fail the run.
         */
        bool ok = false;
        /// @brief Replacement rolling summary; empty when `ok` is false
        std::string summary;
        TokenUsage usage;
        /// @brief Number of dropped messages folded into the summary
        std::size_t summarizedMessages = 0;
        /// @brief Why the compaction failed; empty on success
        std::string error;
    };

    /**
     * @brief Sums the pruned history up with an LLM instead of losing it silently
     * @details Calls the active provider in a fresh toolless, text-only conversation, the same
     *          pattern as the VisionJudge. The instruction is byte-constant and all varying content
     *          goes into the user message, so repeated compactions of a long session keep their own
     *          prompt cache valid. Older pictures become one-line descriptions when the model can
     *          see them and labeled placeholders otherwise.
     */
    class HistoryCompactor
    {
      public:
        explicit HistoryCompactor(IAiProvider & provider)
            : m_provider(provider)
        {
        }

        /**
         * @brief Rewrites `previousSummary` together with `dropped` into one replacement summary
         * @param previousSummary The rolling summary so far; empty on the first compaction
         * @param dropped The window the history budgets just dropped, oldest first
         * @param maxSummaryChars Target cap the summary should stay under
         * @param supportsVision False when the model cannot see images, which renders them as
         *                       placeholders instead of asking for descriptions
         * @param privacy Provider-bound privacy controls; omitted for the legacy all-allowed default
         * @param previousSummaryProducedWith Privacy settings used for `previousSummary`; unknown
         *        legacy provenance requires every category to be allowed before it is reused
         * @param trace Optional trace sink; every compaction call is recorded as an `llm_call`
         *        note with its token cost, and with the complete request and response when the
         *        recorder's conversation dump is enabled
         */
        [[nodiscard]] coro::task<CompactionResult> compact(
          std::string const & previousSummary,
          std::vector<Message> const & dropped,
          std::size_t maxSummaryChars,
          bool supportsVision,
          io::CancellationToken const & cancellation,
          PrivacySettings const & privacy = {},
          PrivacySettings const & previousSummaryProducedWith = allPrivacyAllowed(),
          trace::AgentTraceRecorder * trace = nullptr) const;

      private:
        IAiProvider & m_provider;
    };
} // namespace gladius::agent