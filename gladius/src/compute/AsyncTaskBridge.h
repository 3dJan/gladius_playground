#pragma once

#include "AsyncTask.h"

#include <coroutine>
#include <utility>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

namespace gladius::compute
{
    /**
     * Awaitable adapter that runs a compute::AsyncTask to completion from any
     * coroutine type, including libcoro::task. Direct co_await of an AsyncTask
     * only works inside another AsyncTask (its promise exposes the shared
     * scheduler); this adapter drives the task step by step instead.
     *
     * On native builds every step is followed by @p pump, which must advance the
     * external work the task waits for (e.g. WebGPU event processing). In the
     * browser each step runs on its own JS turn via emscripten_async_call, so
     * spontaneous WebGPU callbacks can fire between steps.
     */
    template <typename T, typename Pump>
    class AsyncTaskDriveAwaitable
    {
      public:
        AsyncTaskDriveAwaitable(AsyncTask<T> task, Pump pump)
            : m_task(std::move(task))
            , m_pump(std::move(pump))
        {
        }

        AsyncTaskDriveAwaitable(AsyncTaskDriveAwaitable const&) = delete;
        AsyncTaskDriveAwaitable& operator=(AsyncTaskDriveAwaitable const&) = delete;

        [[nodiscard]] bool await_ready() const noexcept
        {
            return m_task.done();
        }

        void await_suspend(std::coroutine_handle<> h)
        {
#ifdef __EMSCRIPTEN__
            m_handle = h;
            emscripten_async_call(onJsTurn, this, 0);
#else
            while (!m_task.done())
            {
                m_task.step();
                if (!m_task.done())
                {
                    m_pump();
                }
            }
            h.resume();
#endif
        }

        T await_resume()
        {
            return m_task.take();
        }

      private:
#ifdef __EMSCRIPTEN__
        static void onJsTurn(void * userData)
        {
            auto * self = static_cast<AsyncTaskDriveAwaitable *>(userData);
            if (!self->m_task.done())
            {
                self->m_task.step();
            }
            if (self->m_task.done())
            {
                auto const h = self->m_handle;
                h.resume();
            }
            else
            {
                self->m_pump();
                emscripten_async_call(onJsTurn, self, 0);
            }
        }
#endif

        AsyncTask<T> m_task;
        Pump m_pump;
        std::coroutine_handle<> m_handle{};
    };

    /// Bridges an AsyncTask into the awaiting coroutine. @p pump is unused in the browser.
    template <typename T, typename Pump>
    AsyncTaskDriveAwaitable<T, std::decay_t<Pump>> driveAsyncTask(AsyncTask<T> task, Pump && pump)
    {
        return AsyncTaskDriveAwaitable<T, std::decay_t<Pump>>{std::move(task),
                                                              std::forward<Pump>(pump)};
    }
} // namespace gladius::compute
