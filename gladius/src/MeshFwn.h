#pragma once

#include <cstdint>
#include <vector>

namespace gladius
{
    /// Immutable host snapshot of the Fast-Winding-Number data used by the OpenCL renderer.
    /// Aggregates use the GPU layout: 8 floats per BVH node.
    struct MeshFwnSnapshot
    {
        std::vector<float> aggregates;
        std::vector<std::uint32_t> signCacheWords;
        int signCacheResolution{64};
        float signCacheBeta{2.f};
        bool signCacheReady{false};
    };
}
