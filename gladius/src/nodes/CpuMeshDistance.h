#pragma once

#include "MeshBVH.h"
#include "types.h"

#include <array>
#include <memory>

namespace gladius
{
    class SpatialMeshResource;
    struct MeshVoxelGridSnapshot;
}

namespace gladius::nodes
{
    class CpuFwnDistance;
    class CpuNanoVdbView;

    class CpuMeshDistance
    {
      public:
        enum class Mode
        {
            PureBvh,
            VoxelAccelerated,
            FastWindingNumber,
            NanoVdb,
            DegradedNanoVdbBvh
        };

        CpuMeshDistance(SpatialMeshResource const & resource, bool useWebGpuSemantics);

        /// Returns the field and the three position partials.
        [[nodiscard]] std::array<float, 4> evaluate(float3 point, bool differentiate, bool unsignedDistance) const;

        [[nodiscard]] Mode getMode() const noexcept
        {
            return m_mode;
        }
        [[nodiscard]] bool isUsingFwnSignCache() const noexcept;

      private:
        [[nodiscard]] std::array<float, 4> evaluateBvh(Eigen::Vector3f const & point,
                                                       bool differentiate,
                                                       bool unsignedDistance,
                                                       float inflation,
                                                       bool onVoxelBoundary) const;
        [[nodiscard]] std::array<float, 4> evaluateFwn(float3 point,
                                                        bool differentiate,
                                                        bool unsignedDistance) const;
        [[nodiscard]] std::array<float, 4> evaluateNanoVdb(float3 point,
                                                            bool differentiate,
                                                            bool unsignedDistance) const;

        SpatialMeshData m_data;
        std::shared_ptr<MeshVoxelGridSnapshot const> m_voxelGrid;
        std::shared_ptr<CpuFwnDistance const> m_fwn;
        std::shared_ptr<CpuNanoVdbView const> m_nanoVdb;
        float m_inflation;
        Mode m_mode{Mode::PureBvh};
    };
}
