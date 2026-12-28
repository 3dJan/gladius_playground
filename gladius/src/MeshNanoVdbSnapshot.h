#pragma once

#if defined(GLADIUS_ENABLE_OPENVDB)
#include <nanovdb/NanoVDB.h>
#include <nanovdb/util/GridHandle.h>
#endif

namespace gladius
{
#if defined(GLADIUS_ENABLE_OPENVDB)
    /// Immutable host-owned copies of the NanoVDB grids serialized by SpatialMeshResource.
    struct MeshNanoVdbSnapshot
    {
        nanovdb::GridHandle<> nearSdf;
        nanovdb::GridHandle<> farFaceIndex;
        nanovdb::GridHandle<> nearFaceIndex;
        float nearSdfScaling{1.f};
        float farFaceIndexScaling{1.f};
        float nearFaceIndexScaling{1.f};
    };
#else
    struct MeshNanoVdbSnapshot
    {
    };
#endif
}
