#include "RetryPolicy.h"

#include <algorithm>
#include <chrono>
#include <thread>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

namespace gladius::agent
{
    bool isRetryableError(ProviderErrorKind kind) noexcept
    {
        switch (kind)
        {
        case ProviderErrorKind::Network:
        case ProviderErrorKind::Timeout:
        case ProviderErrorKind::RateLimited:
            return true;
        default:
            return false;
        }
    }

    bool isRetryableError(ProviderError const & error) noexcept
    {
        return error.isSet() && isRetryableError(error.kind);
    }

#ifndef __EMSCRIPTEN__
    void RetryDelayAwaitable::await_suspend(std::coroutine_handle<> handle)
    {
        // Slices keep a stop request responsive: the delay itself is user configured and can be
        // tens of seconds, which is far too long to sit in one uninterrupted sleep.
        constexpr auto kCancelSlice = std::chrono::milliseconds(100);
        auto remaining = m_delay;
        while (remaining > std::chrono::milliseconds::zero() && !m_cancellation.isCancelled())
        {
            auto const slice = std::min(remaining, kCancelSlice);
            std::this_thread::sleep_for(slice);
            remaining -= slice;
        }
        handle.resume();
    }
#else
    void RetryDelayAwaitable::await_suspend(std::coroutine_handle<> handle)
    {
        m_handle = handle;
        // The browser owns the only thread here, so the delay is a JS timer; the token is re-checked
        // when it fires because a running timer cannot be cancelled.
        emscripten_async_call(onJsTimer,
                              this,
                              static_cast<int>(std::min<long long>(m_delay.count(),
                                                                   2147483647LL)));
    }

    void RetryDelayAwaitable::onJsTimer(void * userData)
    {
        auto * self = static_cast<RetryDelayAwaitable *>(userData);
        self->m_handle.resume();
    }
#endif
} // namespace gladius::agent
