#include "CpuFwnDistance.h"

#include <Eigen/Geometry>
#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>

namespace gladius::nodes
{
    namespace
    {
        using Vector = Eigen::Vector3f;
        constexpr float PI = 3.14159265358979323846f;

        float getAabbDistanceSquared(Vector const & point, MeshBVHNode const & node)
        {
            float distance = 0.f;
            for (int axis = 0; axis < 3; ++axis)
            {
                float const value = point[axis];
                float const low = axis == 0 ? node.bboxMin.x : axis == 1 ? node.bboxMin.y : node.bboxMin.z;
                float const high = axis == 0 ? node.bboxMax.x : axis == 1 ? node.bboxMax.y : node.bboxMax.z;
                float const clamped = std::clamp(value, low, high);
                float const offset = value - clamped;
                distance += offset * offset;
            }
            return distance;
        }

        Vector getPosition(float4 const & value)
        {
            return {value.x, value.y, value.z};
        }

        float solidAngleAtOrigin(Vector const & a, Vector const & b, Vector const & c)
        {
            float const la = a.norm();
            float const lb = b.norm();
            float const lc = c.norm();
            float const numerator = a.dot(b.cross(c));
            float const denominator =
              la * lb * lc + a.dot(b) * lc + b.dot(c) * la + c.dot(a) * lb;
            return 2.f * std::atan2(numerator, denominator);
        }
    }

    CpuFwnDistance::CpuFwnDistance(std::shared_ptr<MeshFwnSnapshot const> snapshot,
                                   float const beta,
                                   float const farFieldFactor)
        : m_snapshot(std::move(snapshot))
        , m_beta(beta)
        , m_farFieldFactor(farFieldFactor)
    {
    }

    bool CpuFwnDistance::isSignCacheReady() const noexcept
    {
        return m_snapshot && m_snapshot->signCacheReady &&
               !m_snapshot->signCacheWords.empty() &&
               std::abs(m_snapshot->signCacheBeta - m_beta) <= 1.0e-4f;
    }

    float CpuFwnDistance::getFarFieldDistance(SpatialMeshData const & data) const
    {
        if (data.nodes.empty())
        {
            return 0.f;
        }
        float const dx = data.boundingBox.max.x - data.boundingBox.min.x;
        float const dy = data.boundingBox.max.y - data.boundingBox.min.y;
        float const dz = data.boundingBox.max.z - data.boundingBox.min.z;
        return m_farFieldFactor * 0.5f * std::sqrt(dx * dx + dy * dy + dz * dz);
    }

    int CpuFwnDistance::lookupSignCache(SpatialMeshData const & data,
                                         Vector const & point,
                                         float const unsignedDistance) const
    {
        if (!m_snapshot || !m_snapshot->signCacheReady ||
            m_snapshot->signCacheResolution <= 0 || unsignedDistance <= 0.f ||
            std::abs(m_snapshot->signCacheBeta - m_beta) > 1.0e-4f || data.nodes.empty())
        {
            return 0;
        }
        auto const & root = data.nodes.front();
        Vector const bboxMin = getPosition(root.bboxMin);
        Vector const bboxMax = getPosition(root.bboxMax);
        Vector const extent = bboxMax - bboxMin;
        if (extent.x() <= 0.f || extent.y() <= 0.f || extent.z() <= 0.f)
        {
            return 0;
        }
        if (point.x() < bboxMin.x() || point.y() < bboxMin.y() || point.z() < bboxMin.z() ||
            point.x() > bboxMax.x() || point.y() > bboxMax.y() || point.z() > bboxMax.z())
        {
            return 0;
        }
        float const resolution = static_cast<float>(m_snapshot->signCacheResolution);
        Vector const cellSize = extent / resolution;
        if (unsignedDistance <= 0.5f * cellSize.norm())
        {
            return 0;
        }
        int const maxCell = m_snapshot->signCacheResolution - 1;
        auto const cell = [&](int axis)
        {
            float const normalized = (point[axis] - bboxMin[axis]) / extent[axis];
            return std::clamp(static_cast<int>(std::floor(normalized * resolution)), 0, maxCell);
        };
        int const cellX = cell(0);
        int const cellY = cell(1);
        int const cellZ = cell(2);
        int const cellIndex =
          cellX + m_snapshot->signCacheResolution *
                     (cellY + m_snapshot->signCacheResolution * cellZ);
        std::size_t const wordIndex = static_cast<std::size_t>(cellIndex) >> 4;
        if (wordIndex >= m_snapshot->signCacheWords.size())
        {
            return 0;
        }
        unsigned const bitShift = static_cast<unsigned>(cellIndex & 15) * 2u;
        unsigned const state = (m_snapshot->signCacheWords[wordIndex] >> bitShift) & 3u;
        if (state == 0u)
        {
            return 0;
        }
        return state == 2u ? 1 : -1;
    }

    float CpuFwnDistance::computeWinding(SpatialMeshData const & data,
                                         Vector const & point,
                                         float const nearFieldDistance,
                                         bool & ambiguous) const
    {
        ambiguous = false;
        if (data.nodes.empty() || !m_snapshot ||
            m_snapshot->aggregates.size() < data.nodes.size() * 8u)
        {
            return 0.f;
        }
        std::array<int, 128> stack{};
        int stackTop = 0;
        stack[stackTop++] = 0;
        float windingSum = 0.f;
        float const betaSquared = m_beta * m_beta;
        float const invFourPi = 1.f / (4.f * PI);
        float const nearFieldSquared =
          nearFieldDistance > 0.f ? nearFieldDistance * nearFieldDistance : -1.f;

        while (stackTop > 0)
        {
            int const nodeIndex = stack[--stackTop];
            if (nodeIndex < 0 || static_cast<std::size_t>(nodeIndex) >= data.nodes.size())
            {
                continue;
            }
            auto const & node = data.nodes[static_cast<std::size_t>(nodeIndex)];
            float const aabbDistanceSquared = getAabbDistanceSquared(point, node);
            auto const base = static_cast<std::size_t>(nodeIndex) * 8u;
            auto const & aggregates = m_snapshot->aggregates;
            Vector const weightedNormalSum{aggregates[base + 0u],
                                            aggregates[base + 1u],
                                            aggregates[base + 2u]};
            float const radius = aggregates[base + 3u];
            Vector const areaCentroidSum{aggregates[base + 4u],
                                          aggregates[base + 5u],
                                          aggregates[base + 6u]};
            float const totalArea = aggregates[base + 7u];
            if (totalArea <= 0.f)
            {
                continue;
            }
            Vector const centroid = areaCentroidSum / totalArea;
            Vector const difference = centroid - point;
            float const distanceSquared = difference.squaredNorm();
            bool const inNearField =
              nearFieldSquared > 0.f && aabbDistanceSquared < nearFieldSquared;
            if (!inNearField && distanceSquared > betaSquared * radius * radius &&
                distanceSquared > 0.f)
            {
                Vector const dipoleNormal = 0.5f * weightedNormalSum;
                windingSum += invFourPi * difference.dot(dipoleNormal) /
                               (distanceSquared * std::sqrt(distanceSquared));
                continue;
            }

            int const leftChild = node.leftChild;
            int const rightChild = node.rightChild;
            bool const isLeaf = leftChild == -1 && rightChild == -1;
            if (isLeaf)
            {
                int const end = node.primStart + node.primCount;
                for (int i = node.primStart; i < end; ++i)
                {
                    if (i < 0 || static_cast<std::size_t>(i) >= data.triangles.size())
                    {
                        continue;
                    }
                    auto const & triangle = data.triangles[static_cast<std::size_t>(i)];
                    Vector const v0 = getPosition(triangle.v0) - point;
                    Vector const v1 = getPosition(triangle.v1) - point;
                    Vector const v2 = getPosition(triangle.v2) - point;
                    windingSum += invFourPi * solidAngleAtOrigin(v0, v1, v2);
                }
            }
            else
            {
                float leftDistanceSquared = FLT_MAX;
                float rightDistanceSquared = FLT_MAX;
                if (leftChild >= 0 && static_cast<std::size_t>(leftChild) < data.nodes.size())
                {
                    leftDistanceSquared =
                      getAabbDistanceSquared(point, data.nodes[static_cast<std::size_t>(leftChild)]);
                }
                if (rightChild >= 0 && static_cast<std::size_t>(rightChild) < data.nodes.size())
                {
                    rightDistanceSquared =
                      getAabbDistanceSquared(point, data.nodes[static_cast<std::size_t>(rightChild)]);
                }
                int const nearChild =
                  leftDistanceSquared <= rightDistanceSquared ? leftChild : rightChild;
                int const farChild =
                  leftDistanceSquared <= rightDistanceSquared ? rightChild : leftChild;
                if (farChild >= 0 && stackTop < static_cast<int>(stack.size()))
                {
                    stack[stackTop++] = farChild;
                }
                if (nearChild >= 0 && stackTop < static_cast<int>(stack.size()))
                {
                    stack[stackTop++] = nearChild;
                }
            }
        }
        ambiguous = std::abs(windingSum - 0.5f) <= 1.0e-4f;
        return windingSum;
    }

    CpuFwnDistance::SignResult CpuFwnDistance::evaluateSign(SpatialMeshData const & data,
                                                            float3 const pointValue,
                                                            float const unsignedDistance,
                                                            float const pseudoSign) const
    {
        Vector const point{pointValue.x, pointValue.y, pointValue.z};
        if (!m_snapshot || data.nodes.empty() ||
            m_snapshot->aggregates.size() < data.nodes.size() * 8u)
        {
            return {pseudoSign, false, false, true};
        }
        float const farFieldDistance = getFarFieldDistance(data);
        if (farFieldDistance > 0.f && unsignedDistance > farFieldDistance)
        {
            return {pseudoSign, false, false, false};
        }
        int const cachedSign = lookupSignCache(data, point, unsignedDistance);
        if (cachedSign != 0)
        {
            return {cachedSign > 0 ? -1.f : 1.f, true, false, false};
        }
        float const sceneExtentX = data.nodes.front().bboxMax.x - data.nodes.front().bboxMin.x;
        float const sceneExtentY = data.nodes.front().bboxMax.y - data.nodes.front().bboxMin.y;
        float const sceneExtentZ = data.nodes.front().bboxMax.z - data.nodes.front().bboxMin.z;
        float const sceneDiagonal =
          std::sqrt(sceneExtentX * sceneExtentX + sceneExtentY * sceneExtentY +
                     sceneExtentZ * sceneExtentZ);
        int const resolution = m_snapshot->signCacheResolution;
        float const approxCellDiagonal =
          resolution > 0
            ? std::sqrt((sceneExtentX / resolution) * (sceneExtentX / resolution) +
                         (sceneExtentY / resolution) * (sceneExtentY / resolution) +
                         (sceneExtentZ / resolution) * (sceneExtentZ / resolution))
            : sceneDiagonal * (1.f / 64.f);
        float const nearFieldCap = std::max(2.f * approxCellDiagonal, 0.01f * sceneDiagonal);
        float const nearFieldDistance =
          unsignedDistance < nearFieldCap ? std::min(4.f * unsignedDistance, nearFieldCap) : 0.f;
        bool ambiguous = false;
        float const winding = computeWinding(data, point, nearFieldDistance, ambiguous);
        return {winding > 0.5f ? -1.f : 1.f, false, true, ambiguous};
    }
}
