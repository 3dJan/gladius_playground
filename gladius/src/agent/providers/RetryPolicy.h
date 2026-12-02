#pragma once

#include "../io/CancellationToken.h"
#include "ProviderError.h"

#include <chrono>
#include <coroutine>

namespace gladius::agent
{
    /**
     * @brief How often a provider may be asked again when it does not answer, and how long to wait.
     * @details Endpoints fail transiently all the time: a socket drop, a gateway 502, a 429 or a
     *          local server that is still loading a model. Retrying the same provider recovers from
     *          those, while retrying a rejected key or a missing model only wastes the user's time,
     *          so the policy pairs an attempt count with a classification check.
     */
    struct RetryPolicy
    {
        /// @brief Attempts per provider, the first one included; `<= 1` switches retrying off
        int maxAttempts = 3;
        /// @brief Fixed wait between attempts; `<= 0` retries immediately
        std::chrono::milliseconds delay{2000};

        /// @brief True when a failing provider gets another attempt
        [[nodiscard]] bool isRetryEnabled() const noexcept
        {
            return maxAttempts > 1;
        }

        /// @brief Attempts allowed by this policy, never less than one
        [[nodiscard]] std::size_t attemptCount() const noexcept
        {
            return maxAttempts > 1 ? static_cast<std::size_t>(maxAttempts) : 1u;
        }
    };

    /// @brief One automatic retry the composite provider is about to make, for the host to report
    struct RetryNotice
    {
        std::string providerLabel;
        /// @brief Attempt that is about to run, the first retry being 2
        std::size_t attempt = 0;
        std::size_t maxAttempts = 0;
        /// @brief Classified reason the previous attempt failed
        ProviderError error;
    };

    /// @brief True when asking the same provider again can plausibly succeed
    /// @details Only transport-shaped failures qualify; anything the provider answered deliberately
    ///          (a rejected key, an unknown model, a quota, an oversized prompt) needs the user.
    [[nodiscard]] bool isRetryableError(ProviderErrorKind kind) noexcept;

    /// @brief True when the classified failure is worth retrying; unset errors are not retryable
    [[nodiscard]] bool isRetryableError(ProviderError const & error) noexcept;

    /**
     * @brief Awaitable that waits out a retry delay without losing the cancellation signal.
     * @details Native builds block the run thread, which carries nothing but the agent loop, and
     *          sleep in short slices so a stop click lands within one slice instead of after the
     *          whole delay. Browser builds must never block the single browser thread, so the
     *          delay runs as a JS timer and the coroutine is resumed by it.
     */
    class RetryDelayAwaitable
    {
      public:
        RetryDelayAwaitable(std::chrono::milliseconds delay,
                            io::CancellationToken const & cancellation) noexcept
            : m_delay(delay)
            , m_cancellation(cancellation)
        {
        }

        RetryDelayAwaitable(RetryDelayAwaitable const &) = delete;
        RetryDelayAwaitable & operator=(RetryDelayAwaitable const &) = delete;

        [[nodiscard]] bool await_ready() const noexcept
        {
            return m_delay <= std::chrono::milliseconds::zero() || m_cancellation.isCancelled();
        }

        void await_suspend(std::coroutine_handle<> handle);

        void await_resume() noexcept
        {
        }

      private:
#ifdef __EMSCRIPTEN__
        static void onJsTimer(void * userData);
#endif

#ifdef __EMSCRIPTEN__
        std::coroutine_handle<> m_handle{};
#endif
        std::chrono::milliseconds m_delay;
        io::CancellationToken const & m_cancellation;
    };

    /// @brief Awaitable form of a retry delay
    [[nodiscard]] inline RetryDelayAwaitable waitForRetry(std::chrono::milliseconds delay,
                                                          io::CancellationToken const & cancellation)
    {
        return RetryDelayAwaitable{delay, cancellation};
    }
} // namespace gladius::agent
