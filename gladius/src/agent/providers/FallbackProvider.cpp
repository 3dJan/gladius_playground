#include "FallbackProvider.h"

namespace gladius::agent
{
    namespace
    {
        /// @brief Names the attempts a candidate got when more than one was needed
        [[nodiscard]] std::string attemptSuffix(std::size_t attempt)
        {
            return attempt > 1 ? " (after " + std::to_string(attempt) + " attempts)"
                                : std::string{};
        }
    } // namespace

    FallbackProvider::FallbackProvider(std::vector<Candidate> candidates,
                                       RetryPolicy retryPolicy,
                                       RetryNoticeCallback retryNotice)
        : m_candidates(std::move(candidates))
        , m_retryPolicy(retryPolicy)
        , m_retryNotice(std::move(retryNotice))
    {
    }

    std::string FallbackProvider::name() const
    {
        if (m_candidates.empty())
        {
            return "fallback(empty)";
        }
        return m_candidates.front().label;
    }

    coro::task<CompletionResponse>
    FallbackProvider::complete(CompletionRequest const & request,
                               TextDeltaCallback onDelta,
                               io::CancellationToken const & cancellation)
    {
        if (m_candidates.empty())
        {
            std::string const text = "No AI providers configured";
            co_return CompletionResponse{
              {}, {}, "", false, text, classifyErrorText(text, false)};
        }

        std::size_t const maxAttempts = m_retryPolicy.attemptCount();
        std::string combinedErrors;
        for (std::size_t i = 0; i < m_candidates.size(); ++i)
        {
            auto & cand = m_candidates[i];
            if (!cand.provider)
            {
                continue;
            }

            for (std::size_t attempt = 1; attempt <= maxAttempts; ++attempt)
            {
                if (cancellation.isCancelled())
                {
                    co_return CompletionResponse{{}, {}, "", false, "Cancelled"};
                }

                std::string bufferedDelta;
                bool emittedDelta = false;
                TextDeltaCallback guardedDelta = [&](std::string const & delta) {
                    emittedDelta = true;
                    bufferedDelta += delta;
                    if (onDelta)
                    {
                        onDelta(delta);
                    }
                };

                CompletionResponse resp
                  = co_await cand.provider->complete(request, guardedDelta, cancellation);
                if (resp.providerName.empty())
                {
                    resp.providerName = cand.label;
                }
                if (resp.success || cancellation.isCancelled())
                {
                    co_return resp;
                }
                if (!resp.errorInfo.isSet())
                {
                    resp.errorInfo = classifyErrorText(resp.error, false, false, cand.label);
                }

                if (attempt < maxAttempts && !cancellation.isCancelled()
                    && isRetryableError(resp.errorInfo))
                {
                    // A retried stream re-emits its text, so the host must drop what the failed
                    // attempt already showed before the next attempt starts writing.
                    if (m_retryNotice)
                    {
                        m_retryNotice(
                          RetryNotice{cand.label, attempt + 1, maxAttempts, resp.errorInfo});
                    }
                    co_await waitForRetry(m_retryPolicy.delay, cancellation);
                    continue;
                }

                if (!combinedErrors.empty())
                {
                    combinedErrors += " | ";
                }
                combinedErrors += cand.label + ": " + resp.error + attemptSuffix(attempt);

                if (emittedDelta && onDelta && i + 1 < m_candidates.size())
                {
                    onDelta("\n[Provider failed, switching to fallback...]\n");
                }
                break;
            }
        }

        co_return CompletionResponse{
          {}, {}, "", false, combinedErrors, classifyErrorText(combinedErrors, false)};
    }
} // namespace gladius::agent
