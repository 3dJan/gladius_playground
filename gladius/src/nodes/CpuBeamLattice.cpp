#include "CpuBeamLattice.h"

#include "BeamLatticeResource.h"

#include <Eigen/Core>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace gladius::nodes
{
    namespace
    {
        using Vector = Eigen::Vector3f;

        Vector getPosition(float4 const & point)
        {
            return {point.x, point.y, point.z};
        }

        struct BeamSample
        {
            float distance;
            Vector gradient;
        };

        Vector getUndefinedGradient()
        {
            return Vector::Constant(std::numeric_limits<float>::quiet_NaN());
        }

        BeamSample evaluateSphere(Vector const & offset, float const radius, bool const differentiate)
        {
            auto const length = offset.norm();
            return {length - radius,
                    differentiate ? (length > 0.f ? Vector(offset / length) : getUndefinedGradient())
                                  : Vector::Zero().eval()};
        }

        BeamSample evaluateBeam(BeamData const & beam, Vector const & point, bool const differentiate)
        {
            Vector const start = getPosition(beam.startPos);
            Vector const end = getPosition(beam.endPos);
            Vector const offset = point - start;
            Vector const rawAxis = end - start;
            auto const length = rawAxis.norm();
            if (length < 1.e-6f)
            {
                return evaluateSphere(offset, std::max(beam.startRadius, beam.endRadius), differentiate);
            }

            Vector const axis = rawAxis / length;
            auto const projection = offset.dot(axis);
            auto const atStart = projection <= 0.f;
            auto const atEnd = projection >= length;
            if (atStart || atEnd)
            {
                auto const capStyle = atStart ? beam.startCapStyle : beam.endCapStyle;
                auto const radius = atStart ? beam.startRadius : beam.endRadius;
                auto sample = evaluateSphere(atStart ? offset : Vector(point - end), radius, differentiate);
                if (capStyle == 2)
                {
                    auto const axialDistance = atStart ? -projection : projection - length;
                    if (axialDistance > sample.distance)
                    {
                        sample = {axialDistance, atStart ? Vector(-axis) : axis};
                    }
                    else if (differentiate && axialDistance == sample.distance)
                    {
                        sample.gradient = getUndefinedGradient();
                    }
                }
                if (differentiate && (projection == 0.f || projection == length))
                {
                    sample.gradient = getUndefinedGradient();
                }
                return sample;
            }

            auto const radiusDelta = beam.endRadius - beam.startRadius;
            auto const radius = std::fma(radiusDelta, projection / length, beam.startRadius);
            auto sample = evaluateSphere(offset - axis * projection, radius, differentiate);
            if (differentiate)
            {
                sample.gradient -= (radiusDelta / length) * axis;
            }
            return sample;
        }

        float getBoundsDistance(BeamBVHNode const & node, Vector const & point, bool const useWebGpuSemantics)
        {
            Vector const min = getPosition(node.boundingBox.min);
            Vector const max = getPosition(node.boundingBox.max);
            if (useWebGpuSemantics)
            {
                return (min - point).cwiseMax(point - max).cwiseMax(0.f).squaredNorm();
            }
            Vector const halfExtent = (max - min) * 0.5f;
            Vector const delta = (point - (min + halfExtent)).cwiseAbs() - halfExtent;
            return std::min(delta.maxCoeff(), 0.f) + delta.cwiseMax(0.f).norm();
        }
    }

    CpuBeamLattice::CpuBeamLattice(BeamLatticeResource const & resource, bool const useWebGpuSemantics)
        : m_beams(resource.getBeams())
        , m_balls(resource.getBalls())
        , m_useWebGpuSemantics(useWebGpuSemantics)
    {
#if defined(GLADIUS_ENABLE_OPENVDB)
        if (!m_useWebGpuSemantics)
        {
            auto const voxels = resource.getVoxelPayload();
            if (!voxels.empty())
            {
                m_voxels.assign(voxels.begin(), voxels.end());
                return;
            }
            if (resource.isUsingVoxelAcceleration() && resource.getBVHNodes().empty())
            {
                throw std::invalid_argument("CPU evaluator: OpenCL beam voxel payload is not prepared");
            }
        }
#endif
        BeamBVHBuilder builder;
        m_bvh = builder.build(m_beams, m_balls,
                              useWebGpuSemantics ? BeamBVHBuilder::BuildParams{} : resource.getBuildParams());
        m_order = builder.getPrimitiveOrdering();
        if (m_bvh.empty())
        {
            throw std::invalid_argument("CPU evaluator: empty beam BVH");
        }
    }

    std::array<float, 4> CpuBeamLattice::evaluate(float3 const position, bool const differentiate) const
    {
        Vector const point{position.x, position.y, position.z};
        if (!point.allFinite())
        {
            auto const undefined = std::numeric_limits<float>::quiet_NaN();
            return {undefined, undefined, undefined, undefined};
        }
        if (!m_voxels.empty())
        {
            return evaluateVoxel(position, differentiate);
        }
        BeamSample best{std::numeric_limits<float>::max(), Vector::Zero()};
        auto const traverse = [&](auto const & self, int const index, float const boundsDistance) -> void
        {
            auto const bound = m_useWebGpuSemantics ? std::max(best.distance, 0.f) : best.distance;
            auto const limit = m_useWebGpuSemantics ? bound * bound : bound;
            if (boundsDistance > limit)
            {
                return;
            }
            auto const & node = m_bvh[static_cast<std::size_t>(index)];
            if (node.isLeaf())
            {
                for (int i = 0; i < node.primitiveCount; ++i)
                {
                    auto const & primitive = m_order[static_cast<std::size_t>(node.primitiveStart + i)];
                    auto const primitiveIndex = static_cast<std::size_t>(primitive.index);
                    auto const sample = [&]
                    {
                        if (primitive.type == BeamPrimitive::BEAM)
                        {
                            return evaluateBeam(m_beams[primitiveIndex], point, differentiate);
                        }
                        auto const & ball = m_balls[primitiveIndex].positionRadius;
                        return evaluateSphere(point - getPosition(ball), ball.w, differentiate);
                    }();
                    if (sample.distance < best.distance)
                    {
                        best = sample;
                    }
                    else if (differentiate && sample.distance == best.distance && sample.gradient != best.gradient)
                    {
                        best.gradient = getUndefinedGradient();
                    }
                }
                return;
            }
            auto const left = getBoundsDistance(m_bvh[static_cast<std::size_t>(node.leftChild)], point, m_useWebGpuSemantics);
            auto const right = getBoundsDistance(m_bvh[static_cast<std::size_t>(node.rightChild)], point, m_useWebGpuSemantics);
            if (m_useWebGpuSemantics && left >= right)
            {
                self(self, node.rightChild, right);
                self(self, node.leftChild, left);
            }
            else
            {
                self(self, node.leftChild, left);
                self(self, node.rightChild, right);
            }
        };
        traverse(traverse, 0, getBoundsDistance(m_bvh.front(), point, m_useWebGpuSemantics));
        return {best.distance, best.gradient.x(), best.gradient.y(), best.gradient.z()};
    }

    std::array<float, 4> CpuBeamLattice::evaluateVoxel(float3 const position, bool const differentiate) const
    {
        Vector const point{position.x, position.y, position.z};
        Vector const origin{m_voxels[0], m_voxels[1], m_voxels[2]};
        Vector const dimensions{m_voxels[3], m_voxels[4], m_voxels[5]};
        float const voxelSize = m_voxels[6];
        bool onCellBoundary = false;
        auto const getIndex = [&](Vector const & sample)
        {
            Vector const local = (sample - origin) / voxelSize;
            Vector const cell = local.array().floor();
            if (differentiate && (local.array() == cell.array()).any())
            {
                onCellBoundary = true;
            }
            if ((cell.array() < 0.f).any() || (cell.array() >= dimensions.array()).any())
            {
                return std::uint32_t{0};
            }
            auto const x = static_cast<std::size_t>(cell.x());
            auto const y = static_cast<std::size_t>(cell.y());
            auto const z = static_cast<std::size_t>(cell.z());
            auto const width = static_cast<std::size_t>(dimensions.x());
            auto const height = static_cast<std::size_t>(dimensions.y());
            return std::bit_cast<std::uint32_t>(m_voxels[9 + (z * height + y) * width + x]);
        };
        BeamSample best{std::numeric_limits<float>::max(), getUndefinedGradient()};
        auto const evaluateCandidate = [&](std::uint32_t const encoded)
        {
            auto const index = (encoded & 0x7fffffffu) - 1u;
            auto const sample = [&]
            {
                if ((encoded >> 31u) == 0u)
                {
                    return evaluateBeam(m_beams[index], point, differentiate);
                }
                auto const & ball = m_balls[index].positionRadius;
                return evaluateSphere(point - getPosition(ball), ball.w, differentiate);
            }();
            if (sample.distance < best.distance)
            {
                best = sample;
            }
            else if (differentiate && sample.distance == best.distance && sample.gradient != best.gradient)
            {
                best.gradient = getUndefinedGradient();
            }
            return sample.distance;
        };
        auto const center = getIndex(point);
        if (center != 0u)
        {
            evaluateCandidate(center);
        }
        float const diagonal = 1.732050808f * voxelSize;
        float const distanceSquared = best.distance * best.distance;
        float const diagonalSquared = diagonal * diagonal;
        bool onExitBoundary = distanceSquared == diagonalSquared;
        if (distanceSquared <= diagonalSquared)
        {
            std::array<std::array<int, 3>, 26> const offsets{{
              {-1, 0, 0}, {1, 0, 0}, {0, -1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1},
              {-1, -1, 0}, {-1, 1, 0}, {1, -1, 0}, {1, 1, 0},
              {-1, 0, -1}, {-1, 0, 1}, {1, 0, -1}, {1, 0, 1},
              {0, -1, -1}, {0, -1, 1}, {0, 1, -1}, {0, 1, 1},
              {-1, -1, -1}, {-1, -1, 1}, {-1, 1, -1}, {-1, 1, 1},
              {1, -1, -1}, {1, -1, 1}, {1, 1, -1}, {1, 1, 1}}};
            float const nearDistance = voxelSize * 0.1f;
            for (auto const & offset : offsets)
            {
                Vector const displacement =
                  Eigen::Vector3i{offset[0], offset[1], offset[2]}.cast<float>() * voxelSize;
                auto const candidate = getIndex(point + displacement);
                if (candidate != 0u && candidate != center)
                {
                    float const distance = evaluateCandidate(candidate);
                    onExitBoundary |= distance == nearDistance;
                    if (distance < nearDistance)
                    {
                        break;
                    }
                }
            }
        }
        if (onCellBoundary || onExitBoundary)
        {
            best.gradient = getUndefinedGradient();
        }
        return {best.distance, best.gradient.x(), best.gradient.y(), best.gradient.z()};
    }
}
