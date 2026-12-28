#include "CpuMeshDistance.h"

#include "CpuFwnDistance.h"
#include "CpuNanoVdbView.h"
#include "CpuTriangleProjection.h"
#include "MeshNanoVdbSnapshot.h"
#include "SpatialMeshResource.h"

#include <Eigen/Core>
#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>

namespace gladius::nodes
{
    namespace
    {
        using Vector = Eigen::Vector3f;

        Vector getPosition(float4 const & value)
        {
            return {value.x, value.y, value.z};
        }

        float getBoundsDistance(Vector const & point, MeshBVHNode const & node)
        {
            return (getPosition(node.bboxMin) - point).cwiseMax(point - getPosition(node.bboxMax))
              .cwiseMax(0.f).squaredNorm();
        }

        Vector getPseudoNormal(SpatialMeshData const & data, std::size_t const index, MeshProjection const & best)
        {
            Vector const face = getPosition(data.triangles[index].faceNormal);
            Vector normal = face;
            if (best.vertex >= 0)
            {
                auto const & vertices = data.triangleIndices[index];
                std::array const indices{vertices.i0, vertices.i1, vertices.i2};
                auto const vertex = static_cast<std::size_t>(indices[static_cast<std::size_t>(best.vertex)]);
                if (vertex < data.vertexNormals.size())
                {
                    normal = getPosition(data.vertexNormals[vertex].normal);
                }
            }
            else if (best.edge >= 0)
            {
                auto const & neighbor = data.edgeNeighborNormals[index * 3 + static_cast<std::size_t>(best.edge)].normal;
                if (neighbor.w > 0.5f)
                {
                    normal += getPosition(neighbor);
                }
            }
            return normal.squaredNorm() < 1.e-10f ? face : normal;
        }
    }

    CpuMeshDistance::CpuMeshDistance(SpatialMeshResource const & resource, bool const useWebGpuSemantics)
        : m_inflation(useWebGpuSemantics ? 0.f : resource.evaluationConfig().inflationDistance)
    {
        auto const & data = resource.getData();
        if (data.nodes.empty() || data.triangles.empty() ||
            data.triangleIndices.size() != data.triangles.size() ||
            data.edgeNeighborNormals.size() != data.triangles.size() * 3 ||
            !std::isfinite(m_inflation))
        {
            throw std::invalid_argument("CPU evaluator: invalid mesh BVH");
        }
        auto const validate = [&](auto const & self, std::size_t const index, unsigned const depth) -> bool
        {
            if (index >= data.nodes.size() || depth >= 62u)
            {
                return false;
            }
            auto const & node = data.nodes[index];
            if (node.isLeaf())
            {
                return node.primStart >= 0 && node.primCount > 0 &&
                       static_cast<std::size_t>(node.primStart) + static_cast<std::size_t>(node.primCount) <=
                         data.triangles.size();
            }
            return self(self, static_cast<std::size_t>(node.leftChild), depth + 1u) &&
                   self(self, static_cast<std::size_t>(node.rightChild), depth + 1u);
        };
        if (!validate(validate, 0, 0))
        {
            throw std::invalid_argument("CPU evaluator: invalid mesh BVH node");
        }
        m_data.nodes = data.nodes;
        m_data.triangles = data.triangles;
        m_data.triangleIndices = data.triangleIndices;
        m_data.vertexNormals = data.vertexNormals;
        m_data.edgeNeighborNormals = data.edgeNeighborNormals;

        if (useWebGpuSemantics)
        {
            m_mode = Mode::PureBvh;
            return;
        }
        auto const & config = resource.evaluationConfig();
        switch (config.method)
        {
        case MeshSdfMethod::PureBVH:
            m_mode = Mode::PureBvh;
            break;
        case MeshSdfMethod::VoxelAccelerated:
            m_voxelGrid = resource.getVoxelGridSnapshot();
            if (!m_voxelGrid)
            {
                throw std::invalid_argument("CPU evaluator: OpenCL mesh voxel grid is not prepared");
            }
            m_mode = Mode::VoxelAccelerated;
            break;
        case MeshSdfMethod::FastWindingNumber:
        {
            auto const snapshot = resource.getFwnSnapshot();
            if (!snapshot)
            {
                throw std::invalid_argument("CPU evaluator: OpenCL FWN aggregates are not prepared");
            }
            m_fwn = std::make_shared<CpuFwnDistance const>(
              std::move(snapshot), config.fwnBeta, config.fwnFarFieldFactor);
            m_mode = Mode::FastWindingNumber;
            break;
        }
        case MeshSdfMethod::NanoVDB:
        {
#if defined(GLADIUS_ENABLE_OPENVDB)
            auto const snapshot = resource.getNanoVdbSnapshot();
            if (snapshot)
            {
                m_nanoVdb = std::make_shared<CpuNanoVdbView const>(*snapshot, false);
                m_mode = Mode::NanoVdb;
            }
            else if (resource.hasNanoVdbBuildIssue())
            {
                m_mode = Mode::DegradedNanoVdbBvh;
            }
            else
            {
                throw std::invalid_argument("CPU evaluator: OpenCL NanoVDB grid is not prepared");
            }
#else
            m_mode = Mode::DegradedNanoVdbBvh;
#endif
            break;
        }
        }
    }

    bool CpuMeshDistance::isUsingFwnSignCache() const noexcept
    {
        return m_fwn && m_fwn->isSignCacheReady();
    }

    std::array<float, 4> CpuMeshDistance::evaluate(float3 const position,
                                                 bool const differentiate,
                                                 bool const unsignedDistance) const
    {
        Vector const point{position.x, position.y, position.z};
        auto const undefined = std::numeric_limits<float>::quiet_NaN();
        if (!point.allFinite())
        {
            return {undefined, undefined, undefined, undefined};
        }
        if (m_mode == Mode::FastWindingNumber)
        {
            return evaluateFwn(position, differentiate, unsignedDistance);
        }
        if (m_mode == Mode::NanoVdb)
        {
            return evaluateNanoVdb(position, differentiate, unsignedDistance);
        }
        bool onVoxelBoundary = false;
        if (m_voxelGrid)
        {
            auto const & header = m_voxelGrid->header;
            Vector const dimensions{header.dimX, header.dimY, header.dimZ};
            Vector const local =
              (point - Vector{header.originX, header.originY, header.originZ}) * header.invVoxelSize;
            Vector const cell = local.array().floor();
            auto const nonnegative = (cell.array() >= 0.f).all();
            onVoxelBoundary = differentiate && nonnegative &&
                              (local.array() <= dimensions.array()).all() &&
                              (local.array() == cell.array()).any();
            if (nonnegative && (cell.array() < dimensions.array()).all())
            {
                auto const x = static_cast<std::size_t>(cell.x());
                auto const y = static_cast<std::size_t>(cell.y());
                auto const z = static_cast<std::size_t>(cell.z());
                auto const width = static_cast<std::size_t>(header.dimX);
                auto const height = static_cast<std::size_t>(header.dimY);
                auto const & cached = m_voxelGrid->cells[(z * height + y) * width + x];
                if (cached.nearestTriIndex >= 0.f &&
                    cached.nearestTriIndex < static_cast<float>(m_data.triangles.size()) &&
                    std::abs(cached.approxSignedDist) > header.threshold)
                {
                    auto const index = static_cast<std::size_t>(cached.nearestTriIndex);
                    auto const projected =
                      projectTriangle(point, m_data.triangles[index], m_data.triangleIndices[index]);
                    Vector const offset = point - projected.point;
                    auto const length = std::sqrt(projected.distanceSquared);
                    auto const sign = cached.approxSignedDist < 0.f ? -1.f : 1.f;
                    auto const signedDistance = sign * length - m_inflation;
                    auto const value = unsignedDistance ? std::abs(signedDistance) : signedDistance;
                    if (!differentiate)
                    {
                        return {value};
                    }
                    if (onVoxelBoundary || length == 0.f || (unsignedDistance && signedDistance == 0.f))
                    {
                        return {value, undefined, undefined, undefined};
                    }
                    auto const unsignedSign = unsignedDistance && signedDistance < 0.f ? -1.f : 1.f;
                    Vector const gradient = (sign * unsignedSign / length) * offset;
                    return {value, gradient.x(), gradient.y(), gradient.z()};
                }
            }
        }
        return evaluateBvh(point, differentiate, unsignedDistance, m_inflation, onVoxelBoundary);
    }

    std::array<float, 4> CpuMeshDistance::evaluateBvh(Eigen::Vector3f const & point,
                                                      bool const differentiate,
                                                      bool const unsignedDistance,
                                                      float const inflation,
                                                      bool const onVoxelBoundary) const
    {
        auto const undefined = std::numeric_limits<float>::quiet_NaN();
        MeshProjection best;
        std::optional<std::size_t> bestIndex;
        bool ambiguous = false;
        auto const traverse = [&](auto const & self, std::size_t const index, float const boundsDistance) -> void
        {
            if (boundsDistance > best.distanceSquared)
            {
                return;
            }
            auto const & node = m_data.nodes[index];
            if (node.isLeaf())
            {
                for (int i = 0; i < node.primCount; ++i)
                {
                    auto const triangle = static_cast<std::size_t>(node.primStart + i);
                    auto const candidate =
                      projectTriangle(point, m_data.triangles[triangle], m_data.triangleIndices[triangle]);
                    if (candidate.distanceSquared < best.distanceSquared)
                    {
                        best = candidate;
                        bestIndex = triangle;
                        ambiguous = false;
                    }
                    else if (candidate.distanceSquared == best.distanceSquared && candidate.point != best.point)
                    {
                        ambiguous = true;
                    }
                }
                return;
            }
            auto const left = static_cast<std::size_t>(node.leftChild);
            auto const right = static_cast<std::size_t>(node.rightChild);
            auto const leftDistance = getBoundsDistance(point, m_data.nodes[left]);
            auto const rightDistance = getBoundsDistance(point, m_data.nodes[right]);
            if (leftDistance < rightDistance)
            {
                self(self, left, leftDistance);
                self(self, right, rightDistance);
            }
            else
            {
                self(self, right, rightDistance);
                self(self, left, leftDistance);
            }
        };
        traverse(traverse, 0, getBoundsDistance(point, m_data.nodes.front()));
        if (!bestIndex)
        {
            return {undefined, undefined, undefined, undefined};
        }

        Vector const offset = point - best.point;
        Vector const normal = getPseudoNormal(m_data, *bestIndex, best);
        auto const orientation = offset.dot(normal);
        auto const sign = orientation < 0.f ? -1.f : 1.f;
        auto const length = std::sqrt(best.distanceSquared);
        auto const signedDistance = sign * length - inflation;
        auto const value = unsignedDistance ? std::abs(signedDistance) : signedDistance;
        if (!differentiate)
        {
            return {value};
        }
        if (onVoxelBoundary || ambiguous || (unsignedDistance && signedDistance == 0.f) ||
            (length == 0.f && !best.insideFace) ||
            (length > 0.f && orientation == 0.f && (!unsignedDistance || inflation != 0.f)))
        {
            return {value, undefined, undefined, undefined};
        }
        Vector gradient = length > 0.f ? Vector(sign * offset / length) : normal;
        if (unsignedDistance && signedDistance < 0.f)
        {
            gradient = -gradient;
        }
        return {value, gradient.x(), gradient.y(), gradient.z()};
    }

    std::array<float, 4> CpuMeshDistance::evaluateFwn(float3 const position,
                                                     bool const differentiate,
                                                     bool const unsignedDistance) const
    {
        auto const undefined = std::numeric_limits<float>::quiet_NaN();
        Vector const point{position.x, position.y, position.z};
        auto const magnitude = evaluateBvh(point, differentiate, false, 0.f, false);
        if (!std::isfinite(magnitude[0]))
        {
            return {undefined, undefined, undefined, undefined};
        }
        float const signedMagnitude = magnitude[0];
        float const unsignedMagnitude = std::abs(signedMagnitude);
        float const pseudoSign = signedMagnitude < 0.f ? -1.f : 1.f;
        auto const signResult = m_fwn->evaluateSign(m_data, position, unsignedMagnitude, pseudoSign);
        float const signedDistance = signResult.sign * unsignedMagnitude - m_inflation;
        float const value = unsignedDistance ? std::abs(signedDistance) : signedDistance;
        if (!differentiate)
        {
            return {value};
        }
        if (!std::isfinite(magnitude[1]) || !std::isfinite(magnitude[2]) ||
            !std::isfinite(magnitude[3]) || signResult.ambiguous || unsignedMagnitude == 0.f)
        {
            return {value, undefined, undefined, undefined};
        }
        Vector const magnitudeGradient{pseudoSign * magnitude[1],
                                        pseudoSign * magnitude[2],
                                        pseudoSign * magnitude[3]};
        Vector gradient = signResult.sign * magnitudeGradient;
        if (unsignedDistance && signedDistance < 0.f)
        {
            gradient = -gradient;
        }
        return {value, gradient.x(), gradient.y(), gradient.z()};
    }

    std::array<float, 4> CpuMeshDistance::evaluateNanoVdb(float3 const position,
                                                         bool const differentiate,
                                                         bool const unsignedDistance) const
    {
        auto const undefined = std::numeric_limits<float>::quiet_NaN();
        auto const field = m_nanoVdb->evaluate(position, m_data, differentiate);
        if (!std::isfinite(field[0]))
        {
            return {field[0], undefined, undefined, undefined};
        }
        float const signedDistance = field[0] - m_inflation;
        float const value = unsignedDistance ? std::abs(signedDistance) : signedDistance;
        if (!differentiate)
        {
            return {value};
        }
        if (!std::isfinite(field[1]) || !std::isfinite(field[2]) || !std::isfinite(field[3]) ||
            (unsignedDistance && signedDistance == 0.f))
        {
            return {value, undefined, undefined, undefined};
        }
        Vector gradient{field[1], field[2], field[3]};
        if (unsignedDistance && signedDistance < 0.f)
        {
            gradient = -gradient;
        }
        return {value, gradient.x(), gradient.y(), gradient.z()};
    }
}
