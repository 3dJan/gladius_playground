#pragma once

#include "BeamBVH.h"
#include "types.h"

#include <array>
#include <vector>

namespace gladius
{
    class BeamLatticeResource;
}

namespace gladius::nodes
{
    class CpuBeamLattice
    {
      public:
        CpuBeamLattice(BeamLatticeResource const & resource, bool useWebGpuSemantics);

        /// Returns the field and its world-space partials, which may be undefined at a seam.
        [[nodiscard]] std::array<float, 4> evaluate(float3 point, bool differentiate) const;

      private:
        [[nodiscard]] std::array<float, 4> evaluateVoxel(float3 point, bool differentiate) const;

        std::vector<BeamData> m_beams;
        std::vector<BallData> m_balls;
        std::vector<BeamBVHNode> m_bvh;
        std::vector<BeamPrimitive> m_order;
        std::vector<float> m_voxels;
        bool m_useWebGpuSemantics;
    };
}
