#pragma once

#include <cstdint>
#include <string_view>

namespace gladius::webgpu
{
    /// @brief Stable FNV-1a hash of WGSL source, used as a shader/pipeline cache key.
    [[nodiscard]] inline std::uint64_t hashWgslSource(std::string_view const source) noexcept
    {
        std::uint64_t hash = 14695981039346656037ull;
        for (unsigned char const byte : source)
        {
            hash ^= static_cast<std::uint64_t>(byte);
            hash *= 1099511628211ull;
        }
        return hash == 0u ? 1u : hash;
    }
}
