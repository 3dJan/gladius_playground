#include "webgpu/WebGPULargeStackTask.h"

#ifndef __EMSCRIPTEN__
#include <pthread.h>
#endif

#include <algorithm>
#include <cstddef>
#include <exception>
#include <stdexcept>

namespace gladius::webgpu
{
#ifndef __EMSCRIPTEN__
    namespace
    {
        /// @brief Callable and exception shared between the calling thread and the worker.
        struct TaskContext
        {
            std::function<void ()> const & callable;
            std::exception_ptr exception;
        };

        void * runTaskOnThread(void * rawContext)
        {
            auto & context = *static_cast<TaskContext *>(rawContext);
            try
            {
                context.callable();
            }
            catch (...)
            {
                context.exception = std::current_exception();
            }
            return nullptr;
        }
    }
#endif

    WebGpuLargeStackTask::WebGpuLargeStackTask(std::size_t stackSize)
        : m_stackSize(stackSize)
    {
    }

    std::size_t WebGpuLargeStackTask::getStackSize() const noexcept
    {
        return m_stackSize;
    }

    void WebGpuLargeStackTask::run(std::function<void ()> const & callable) const
    {
#ifdef __EMSCRIPTEN__
        callable();
#else
        pthread_attr_t attributes{};
        if (pthread_attr_init(&attributes) != 0)
        {
            callable();
            return;
        }

        std::size_t const stackSize = std::max(getStackSize(), static_cast<std::size_t>(PTHREAD_STACK_MIN));
        bool const stackSizeApplied = pthread_attr_setstacksize(&attributes, stackSize) == 0;

        TaskContext context{callable, {}};
        pthread_t thread{};
        int const createResult = pthread_create(&thread, stackSizeApplied ? &attributes : nullptr,
                                                &runTaskOnThread, &context);
        pthread_attr_destroy(&attributes);

        if (createResult != 0)
        {
            callable();
            return;
        }

#ifdef __APPLE__
        pthread_setname_np("WebGpuLargeStackTask");
#endif

        pthread_join(thread, nullptr);

        if (context.exception)
        {
            std::rethrow_exception(context.exception);
        }
#endif
    }
}
