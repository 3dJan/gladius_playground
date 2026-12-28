#include "CpuNanoVdbView.h"

#include "CpuTriangleProjection.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace gladius::nodes
{
    namespace
    {
        using Vector = Eigen::Vector3f;
        constexpr float FAR_FIELD_LIMIT_MM = 20.f;
        constexpr float NEAR_FACE_LIMIT_MM = 0.5f;
    }

    CpuNanoVdbView::CpuNanoVdbView(MeshNanoVdbSnapshot const & snapshot,
                                     bool const disableInterpolation)
        : m_disableInterpolation(disableInterpolation)
    {
#if defined(GLADIUS_ENABLE_OPENVDB)
        m_nearSdf = snapshot.nearSdf.grid<float>();
        m_farFaceIndex = snapshot.farFaceIndex.grid<int32_t>();
        m_nearFaceIndex = snapshot.nearFaceIndex.grid<int32_t>();
        m_nearSdfScaling = snapshot.nearSdfScaling;
        m_farFaceIndexScaling = snapshot.farFaceIndexScaling;
        m_nearFaceIndexScaling = snapshot.nearFaceIndexScaling;
        if (!m_nearSdf || !m_farFaceIndex || !m_nearFaceIndex ||
            !(m_nearSdfScaling > 0.f) || !(m_farFaceIndexScaling > 0.f) ||
            !(m_nearFaceIndexScaling > 0.f))
        {
            throw std::invalid_argument("CPU evaluator: invalid NanoVDB grid snapshot");
        }
#else
        (void) snapshot;
        throw std::invalid_argument("CPU evaluator: NanoVDB is not available in this build");
#endif
    }

    std::array<float, 4> CpuNanoVdbView::evaluate(float3 const pointValue,
                                                   SpatialMeshData const & mesh,
                                                   bool const differentiate) const
    {
#if defined(GLADIUS_ENABLE_OPENVDB)
        auto const undefined = std::numeric_limits<float>::quiet_NaN();
        Vector const point{pointValue.x, pointValue.y, pointValue.z};
        if (!point.allFinite())
        {
            return {undefined, undefined, undefined, undefined};
        }

        auto nearAccessor = m_nearSdf->getAccessor();
        auto farAccessor = m_farFaceIndex->getAccessor();
        auto nearFaceAccessor = m_nearFaceIndex->getAccessor();

        Vector const posVoxel = point * m_nearSdfScaling;
        float nearValue = 0.f;
        Vector nearGradient = Vector::Zero();
        bool nearGradientDefined = true;
        if (m_disableInterpolation)
        {
            auto const coord = nanovdb::Coord{static_cast<int>(posVoxel.x()),
                                               static_cast<int>(posVoxel.y()),
                                               static_cast<int>(posVoxel.z())};
            nearValue = nearAccessor.getValue(coord) / m_nearSdfScaling;
            bool const onBoundary =
              posVoxel.x() == std::floor(posVoxel.x()) ||
              posVoxel.y() == std::floor(posVoxel.y()) ||
              posVoxel.z() == std::floor(posVoxel.z());
            nearGradient = Vector::Zero();
            nearGradientDefined = !onBoundary;
        }
        else
        {
            float const floorX = std::floor(posVoxel.x());
            float const floorY = std::floor(posVoxel.y());
            float const floorZ = std::floor(posVoxel.z());
            auto const x = static_cast<int>(floorX);
            auto const y = static_cast<int>(floorY);
            auto const z = static_cast<int>(floorZ);
            float const rx = posVoxel.x() - floorX;
            float const ry = posVoxel.y() - floorY;
            float const rz = posVoxel.z() - floorZ;
            auto const read = [&](int const offsetX, int const offsetY, int const offsetZ)
            { return nearAccessor.getValue(nanovdb::Coord{x + offsetX, y + offsetY, z + offsetZ}); };
            float const c000 = read(0, 0, 0);
            float const c100 = read(1, 0, 0);
            float const c110 = read(1, 1, 0);
            float const c010 = read(0, 1, 0);
            float const c001 = read(0, 0, 1);
            float const c101 = read(1, 0, 1);
            float const c111 = read(1, 1, 1);
            float const c011 = read(0, 1, 1);

            float const c00 = c000 + (c100 - c000) * rx;
            float const c10 = c010 + (c110 - c010) * rx;
            float const c01 = c001 + (c101 - c001) * rx;
            float const c11 = c011 + (c111 - c011) * rx;
            float const c0 = c00 + (c10 - c00) * ry;
            float const c1 = c01 + (c11 - c01) * ry;
            nearValue = (c0 + (c1 - c0) * rz) / m_nearSdfScaling;

            if (differentiate)
            {
                float const dx0 = (c100 - c000) + ((c110 - c010) - (c100 - c000)) * ry;
                float const dx1 = (c101 - c001) + ((c111 - c011) - (c101 - c001)) * ry;
                float const dx = dx0 + (dx1 - dx0) * rz;
                float const dy0 = (c010 - c000) + ((c110 - c100) - (c010 - c000)) * rx;
                float const dy1 = (c011 - c001) + ((c111 - c101) - (c011 - c001)) * rx;
                float const dy = dy0 + (dy1 - dy0) * rz;
                float const dz0 = (c001 - c000) + ((c101 - c100) - (c001 - c000)) * rx;
                float const dz1 = (c011 - c010) + ((c111 - c110) - (c011 - c010)) * rx;
                float const dz = dz0 + (dz1 - dz0) * ry;
                nearGradient = Vector{dx, dy, dz};
            }
        }
        float const signess = nearValue > 0.f ? 1.f : nearValue < 0.f ? -1.f : 0.f;

        struct FaceDistance
        {
            float distance{std::sqrt(std::numeric_limits<float>::max())};
            Vector gradient{Vector::Zero()};
            bool gradientDefined{false};
        };

        auto const closestFaceDistance = [&](auto const & accessor,
                                              float const scaling) -> FaceDistance
        {
            MeshProjection best;
            bool ambiguous = false;
            bool valid = false;
            float const voxelSize = 1.f / scaling;
            for (int x = -1; x <= 1; ++x)
            {
                for (int y = -1; y <= 1; ++y)
                {
                    for (int z = -1; z <= 1; ++z)
                    {
                        Vector const stencil{point.x() + static_cast<float>(x) * voxelSize,
                                              point.y() + static_cast<float>(y) * voxelSize,
                                              point.z() + static_cast<float>(z) * voxelSize};
                        Vector const gridPosition = stencil * scaling;
                        auto const faceIndex = accessor.getValue(
                          nanovdb::Coord{static_cast<int>(gridPosition.x()),
                                          static_cast<int>(gridPosition.y()),
                                          static_cast<int>(gridPosition.z())});
                        if (faceIndex < 0 ||
                            static_cast<std::size_t>(faceIndex) >= mesh.triangles.size())
                        {
                            continue;
                        }
                        auto const candidate = projectTriangle(
                          point,
                          mesh.triangles[static_cast<std::size_t>(faceIndex)],
                          mesh.triangleIndices[static_cast<std::size_t>(faceIndex)]);
                        if (!valid || candidate.distanceSquared < best.distanceSquared)
                        {
                            best = candidate;
                            valid = true;
                            ambiguous = false;
                        }
                        else if (candidate.distanceSquared == best.distanceSquared &&
                                 candidate.point != best.point)
                        {
                            ambiguous = true;
                        }
                    }
                }
            }
            FaceDistance result;
            if (!valid)
            {
                return result;
            }
            result.distance = std::sqrt(best.distanceSquared);
            if (result.distance > 0.f && !ambiguous)
            {
                result.gradient = (point - best.point) / result.distance;
                result.gradientDefined = true;
            }
            return result;
        };

        FaceDistance const far = closestFaceDistance(farAccessor, m_farFaceIndexScaling);
        float resultValue = nearValue;
        Vector resultGradient = nearGradient;
        bool gradientDefined = nearGradientDefined;
        if (far.distance > FAR_FIELD_LIMIT_MM)
        {
            resultValue = far.distance * signess;
            resultGradient = signess * far.gradient;
            gradientDefined = far.gradientDefined && signess != 0.f;
        }
        else if (std::abs(far.distance) > NEAR_FACE_LIMIT_MM)
        {
            FaceDistance const near =
              closestFaceDistance(nearFaceAccessor, m_nearFaceIndexScaling);
            bool const useNear = near.distance <= far.distance;
            resultValue = std::min(near.distance, far.distance) * signess;
            FaceDistance const & selected = useNear ? near : far;
            resultGradient = signess * selected.gradient;
            gradientDefined = selected.gradientDefined && signess != 0.f;
        }
        else
        {
            resultValue = nearValue;
            resultGradient = nearGradient;
            gradientDefined = nearGradientDefined;
        }

        if (!differentiate)
        {
            return {resultValue};
        }
        if (!gradientDefined || !resultGradient.allFinite())
        {
            return {resultValue, undefined, undefined, undefined};
        }
        return {resultValue, resultGradient.x(), resultGradient.y(), resultGradient.z()};
#else
        (void) pointValue;
        (void) mesh;
        (void) differentiate;
        throw std::invalid_argument("CPU evaluator: NanoVDB is not available in this build");
#endif
    }
}