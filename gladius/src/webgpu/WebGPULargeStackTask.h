#pragma once

#include <cstddef>
#include <functional>

namespace gladius::webgpu
{
    /**
     * @brief Runs a callable on a worker thread with a large stack.
     *
     * Shader compilers recurse once per expression nesting level. Dawn's tint resolver needs
     * roughly 1-2 KB per level, which is more than the default ~512 KB stack a worker thread
     * gets on macOS, so compiling a deeply nested shader on a worker thread crashes with a
     * stack guard page fault instead of reporting a shader error.
     */
    class WebGpuLargeStackTask final
    {
      public:
        /// @brief Stack size to reserve for the worker thread.
        static constexpr std::size_t DEFAULT_STACK_SIZE = 8U * 1024U * 1024U;

        explicit WebGpuLargeStackTask(std::size_t stackSize = DEFAULT_STACK_SIZE);

        /// @brief Run the callable on a large stack, rethrowing any exception it raised.
        void run(std::function<void ()> const & callable) const;

      private:
        [[nodiscard]] std::size_t getStackSize() const noexcept;

        std::size_t m_stackSize;
    };
}
