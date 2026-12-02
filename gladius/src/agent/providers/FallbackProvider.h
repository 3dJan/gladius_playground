#pragma once

#include "IAiProvider.h"
#include "RetryPolicy.h"

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace gladius::agent
{
    /// @brief Composite IAiProvider that retries an unresponsive provider and falls back on failure
    class FallbackProvider final : public IAiProvider
    {
      public:
        struct Candidate
        {
            std::string label;
            std::unique_ptr<IAiProvider> provider;
        };

        /**
         * @brief Called before a retry is attempted so the host can report what is happening.
         * @details A retry is invisible work unless it is reported: the panel otherwise looks like
         *          one very slow turn, which is exactly when a user is tempted to stop the run.
         */
        using RetryNoticeCallback = std::function<void(RetryNotice const & notice)>;

        /**
         * @param retryPolicy Attempts per candidate and the fixed wait between them
         * @param retryNotice Invoked before each retry attempt, may be null
         */
        explicit FallbackProvider(std::vector<Candidate> candidates,
                                  RetryPolicy retryPolicy = {},
                                  RetryNoticeCallback retryNotice = nullptr);

        [[nodiscard]] std::string name() const override;

        [[nodiscard]] coro::task<CompletionResponse>
        complete(CompletionRequest const & request,
                 TextDeltaCallback onDelta,
                 io::CancellationToken const & cancellation) override;

      private:
        std::vector<Candidate> m_candidates;
        RetryPolicy m_retryPolicy;
        RetryNoticeCallback m_retryNotice;
    };
} // namespace gladius::agent
