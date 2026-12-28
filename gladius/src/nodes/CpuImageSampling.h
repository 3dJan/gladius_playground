#pragma once

#include "types.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>

namespace gladius::nodes
{
    struct CpuVoxelImage
    {
        float3 dimensions;
        std::function<float(int, int, int)> voxelAt;
    };

    /// Sample a serialized dense image stack. The returned components are value and UVW partials.
    [[nodiscard]] std::array<float, 4> sampleCpuImage(std::span<std::uint32_t const> payload,
                                                     std::array<int, 3> const & tiles,
                                                     bool linear,
                                                     std::size_t channel,
                                                     float3 uvw,
                                                     bool differentiate);

    /// Sample a scalar index-space grid using the OpenCL image-sampling convention.
    [[nodiscard]] std::array<float, 4> sampleCpuVoxelImage(CpuVoxelImage const & image,
                                                          std::array<int, 3> const & tiles,
                                                          float3 uvw,
                                                          bool differentiate);
}
