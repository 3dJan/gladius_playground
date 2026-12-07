#include "webgpu/WebGPULargeStackTask.h"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <stdexcept>
#include <thread>

namespace gladius::webgpu
{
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
        // Run on a dedicated std::thread so the worker gets a fresh (default-sized) stack.
        // A custom stack size is not portable across platforms, so it is not applied here.
        std::thread worker{callable};
        worker.join();
    }
}
