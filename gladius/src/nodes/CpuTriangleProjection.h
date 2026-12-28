#pragma once

#include "MeshBVH.h"

#include <Eigen/Core>
#include <algorithm>
#include <array>
#include <limits>

namespace gladius::nodes
{
    struct MeshProjection
    {
        Eigen::Vector3f point = Eigen::Vector3f::Zero();
        float distanceSquared = std::numeric_limits<float>::max();
        int edge = -1;
        int vertex = -1;
        bool insideFace{};
    };

    [[nodiscard]] inline MeshProjection projectTriangle(Eigen::Vector3f const & point,
                                                        MeshTriangle const & triangle,
                                                        TriangleIndices const & triangleIndices)
    {
        using Vector = Eigen::Vector3f;
        auto const getPosition = [](float4 const & value)
        {
            return Vector{value.x, value.y, value.z};
        };
        std::array<Vector, 3> const vertices{
          getPosition(triangle.v0), getPosition(triangle.v1), getPosition(triangle.v2)};
        std::array const indices{
          triangleIndices.i0, triangleIndices.i1, triangleIndices.i2};
        Vector const e0 = vertices[1] - vertices[0];
        Vector const e1 = vertices[2] - vertices[0];
        Vector const offset = vertices[0] - point;
        auto const a = e0.squaredNorm();
        auto const b = e0.dot(e1);
        auto const c = e1.squaredNorm();
        auto const d = e0.dot(offset);
        auto const e = e1.dot(offset);
        auto const det = a * c - b * b;
        auto const s = b * e - c * d;
        auto const t = b * d - a * e;
        if (s >= 0.f && t >= 0.f && s + t <= det && det > 1.e-10f)
        {
            Vector const projected = vertices[0] + (s / det) * e0 + (t / det) * e1;
            return {projected, (point - projected).squaredNorm(), -1, -1,
                    s > 0.f && t > 0.f && s + t < det};
        }

        MeshProjection closest;
        for (int edge = 0; edge < 3; ++edge)
        {
            auto start = static_cast<std::size_t>(edge);
            auto end = (start + 1) % vertices.size();
            // Shared edges must project identically from either incident triangle, including rounding.
            if (indices[end] < indices[start])
            {
                std::swap(start, end);
            }
            Vector const axis = vertices[end] - vertices[start];
            auto const lengthSquared = axis.squaredNorm();
            auto const fraction = lengthSquared > 0.f
                                    ? std::clamp((point - vertices[start]).dot(axis) / lengthSquared, 0.f, 1.f)
                                    : 0.f;
            Vector const projected = fraction == 0.f ? vertices[start]
                                     : fraction == 1.f ? vertices[end]
                                                       : Vector(vertices[start] + fraction * axis);
            auto const distanceSquared = (point - projected).squaredNorm();
            if (distanceSquared < closest.distanceSquared)
            {
                auto const vertex = fraction == 0.f ? static_cast<int>(start)
                                    : fraction == 1.f ? static_cast<int>(end)
                                                      : -1;
                closest = {projected, distanceSquared, edge, vertex, false};
            }
        }
        return closest;
    }
}
