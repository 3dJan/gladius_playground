#pragma once

#include "MeshBVH.h"
#include "MeshNanoVdbSnapshot.h"
#include "types.h"

#include <array>

#if defined(GLADIUS_ENABLE_OPENVDB)
#include <nanovdb/NanoVDB.h>
#endif

namespace gladius::nodes
{
    /// Host mirror of the OpenCL NanoVDB companion path in sdf.cl.
    class CpuNanoVdbView
    {
      public:
        CpuNanoVdbView(MeshNanoVdbSnapshot const & snapshot, bool disableInterpolation);

        /// Returns the field and three position partials. The value includes the grid scaling.
        [[nodiscard]] std::array<float, 4> evaluate(float3 point,
                                                     SpatialMeshData const & mesh,
                                                     bool differentiate) const;

      private:
#if defined(GLADIUS_ENABLE_OPENVDB)
        using NearSdfGrid = nanovdb::NanoGrid<float>;
        using FaceIndexGrid = nanovdb::NanoGrid<int32_t>;
        NearSdfGrid const * m_nearSdf{};
        FaceIndexGrid const * m_farFaceIndex{};
        FaceIndexGrid const * m_nearFaceIndex{};
#endif
        float m_nearSdfScaling{1.f};
        float m_farFaceIndexScaling{1.f};
        float m_nearFaceIndexScaling{1.f};
        bool m_disableInterpolation{false};
    };
}
