#pragma once

#include "MeshBVH.h"
#include "MeshFwn.h"
#include "types.h"

#include <Eigen/Core>
#include <memory>

namespace gladius::nodes
{
    class CpuFwnDistance
    {
      public:
        struct SignResult
        {
            float sign{1.f};
            bool signCacheUsed{};
            bool windingUsed{};
            bool ambiguous{};
        };

        CpuFwnDistance(std::shared_ptr<MeshFwnSnapshot const> snapshot,
                        float beta,
                        float farFieldFactor);

        [[nodiscard]] SignResult evaluateSign(SpatialMeshData const & data,
                                               float3 point,
                                               float unsignedDistance,
                                               float pseudoSign) const;
        [[nodiscard]] bool isSignCacheReady() const noexcept;

      private:
        [[nodiscard]] float getFarFieldDistance(SpatialMeshData const & data) const;
        [[nodiscard]] int lookupSignCache(SpatialMeshData const & data,
                                          Eigen::Vector3f const & point,
                                          float unsignedDistance) const;
        [[nodiscard]] float computeWinding(SpatialMeshData const & data,
                                            Eigen::Vector3f const & point,
                                            float nearFieldDistance,
                                            bool & ambiguous) const;

        std::shared_ptr<MeshFwnSnapshot const> m_snapshot;
        float m_beta;
        float m_farFieldFactor;
    };
}
