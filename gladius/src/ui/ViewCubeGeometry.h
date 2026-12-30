#pragma once

#include <algorithm>
#include <array>
#include <cmath>

#include <imgui.h>

namespace gladius::ui::view_cube
{
    inline constexpr float CUBE_SIZE = 96.0f;
    inline constexpr float CUBE_RADIUS = 23.0f;
    inline constexpr float PI = 3.14159265358979323846f;

    struct Vec3
    {
        float x{};
        float y{};
        float z{};
    };

    struct Face
    {
        std::array<int, 4> corners{};
        Vec3 normal{};
        char const * label{};
        float pitch{};
        float yaw{};
    };

    inline constexpr std::array<Face, 6> FACE_LIST{
      Face{{4, 5, 6, 7}, {0, 0, 1}, "TOP", PI * 0.5f, 0.f},
      Face{{1, 0, 3, 2}, {0, 0, -1}, "BOTTOM", -PI * 0.5f, 0.f},
      Face{{0, 1, 5, 4}, {0, -1, 0}, "FRONT", 0.f, -PI * 0.5f},
      Face{{2, 3, 7, 6}, {0, 1, 0}, "BACK", 0.f, PI * 0.5f},
      Face{{1, 2, 6, 5}, {1, 0, 0}, "RIGHT", 0.f, 0.f},
      Face{{0, 4, 7, 3}, {-1, 0, 0}, "LEFT", 0.f, PI}};

    inline constexpr std::array<std::array<int, 2>, 12> EDGE_LIST{
      std::array<int, 2>{0, 1}, std::array<int, 2>{1, 2}, std::array<int, 2>{2, 3},
      std::array<int, 2>{3, 0}, std::array<int, 2>{4, 5}, std::array<int, 2>{5, 6},
      std::array<int, 2>{6, 7}, std::array<int, 2>{7, 4}, std::array<int, 2>{0, 4},
      std::array<int, 2>{1, 5}, std::array<int, 2>{2, 6}, std::array<int, 2>{3, 7}};

    inline ImVec2 offset(ImVec2 a, ImVec2 b)
    {
        return ImVec2{a.x + b.x, a.y + b.y};
    }

    inline float dot(Vec3 a, Vec3 b)
    {
        return a.x * b.x + a.y * b.y + a.z * b.z;
    }

    inline float length(Vec3 a)
    {
        return std::sqrt(dot(a, a));
    }

    inline Vec3 normalize(Vec3 a)
    {
        float const len = length(a);
        return len > 0.f ? Vec3{a.x / len, a.y / len, a.z / len} : a;
    }

    /// @brief Unit cube corners ordered so that each face lists four consecutive coplanar points.
    inline constexpr std::array<Vec3, 8> CORNERS{
      Vec3{-1.f, -1.f, -1.f},
      Vec3{1.f, -1.f, -1.f},
      Vec3{1.f, 1.f, -1.f},
      Vec3{-1.f, 1.f, -1.f},
      Vec3{-1.f, -1.f, 1.f},
      Vec3{1.f, -1.f, 1.f},
      Vec3{1.f, 1.f, 1.f},
      Vec3{-1.f, 1.f, 1.f}};

    inline Vec3 cornerAt(int index)
    {
        return CORNERS[static_cast<std::size_t>(index)];
    }

    inline ImVec2 project(Vec3 point, Vec3 right, Vec3 up, ImVec2 center)
    {
        return ImVec2{center.x + dot(point, right) * CUBE_RADIUS,
                       center.y - dot(point, up) * CUBE_RADIUS};
    }

    inline bool pointInQuad(ImVec2 point, std::array<ImVec2, 4> const & quad)
    {
        int crossings = 0;
        for (std::size_t i = 0; i < quad.size(); ++i)
        {
            ImVec2 const a = quad[i];
            ImVec2 const b = quad[(i + 1) % quad.size()];
            if ((a.y > point.y) != (b.y > point.y))
            {
                float const xAtY = a.x + (point.y - a.y) * (b.x - a.x) / (b.y - a.y);
                if (xAtY > point.x)
                {
                    ++crossings;
                }
            }
        }
        return (crossings & 1) != 0;
    }

    inline float quadArea(std::array<ImVec2, 4> const & quad)
    {
        float area = 0.f;
        for (std::size_t i = 0; i < quad.size(); ++i)
        {
            ImVec2 const a = quad[i];
            ImVec2 const b = quad[(i + 1) % quad.size()];
            area += a.x * b.y - b.x * a.y;
        }
        return std::abs(area) * 0.5f;
    }

    inline float distanceToSegment(ImVec2 point, ImVec2 a, ImVec2 b)
    {
        float const dx = b.x - a.x;
        float const dy = b.y - a.y;
        float const lengthSq = dx * dx + dy * dy;
        float const t = lengthSq > 0.f
                           ? std::clamp(((point.x - a.x) * dx + (point.y - a.y) * dy) / lengthSq,
                                         0.f,
                                         1.f)
                           : 0.f;
        return std::hypot(point.x - (a.x + t * dx), point.y - (a.y + t * dy));
    }

    inline bool containsCorner(std::array<int, 4> const & corners, int corner)
    {
        return std::find(corners.begin(), corners.end(), corner) != corners.end();
    }

    struct CubeView
    {
        Vec3 eyeDirection{};
        Vec3 right{};
        Vec3 up{};
        std::array<ImVec2, 8> projected{};
        std::array<std::array<ImVec2, 4>, 6> projectedFaces{};
        std::array<bool, 6> faceVisible{};
        std::array<float, 6> faceArea{};
    };

    /// @brief Projects the unit cube using the same basis as OrbitalCamera::computeViewBasis().
    inline CubeView computeCubeView(float pitch, float yaw, ImVec2 center)
    {
        CubeView view;
        float const cosPitch = std::cos(pitch);
        view.eyeDirection = {
          std::cos(yaw) * cosPitch, std::sin(yaw) * cosPitch, std::sin(pitch)};
        view.right = {-std::sin(yaw), std::cos(yaw), 0.f};
        view.up = {-std::cos(yaw) * std::sin(pitch),
                    -std::sin(yaw) * std::sin(pitch),
                    cosPitch};

        for (int index = 0; index < 8; ++index)
        {
            view.projected[static_cast<std::size_t>(index)] =
              project(cornerAt(index), view.right, view.up, center);
        }

        for (std::size_t i = 0; i < FACE_LIST.size(); ++i)
        {
            for (std::size_t j = 0; j < FACE_LIST[i].corners.size(); ++j)
            {
                view.projectedFaces[i][j] =
                  view.projected[static_cast<std::size_t>(FACE_LIST[i].corners[j])];
            }
            view.faceVisible[i] = dot(FACE_LIST[i].normal, view.eyeDirection) > 0.001f;
            view.faceArea[i] = quadArea(view.projectedFaces[i]);
        }
        return view;
    }

    struct CubeHit
    {
        int corner{-1};
        int edge{-1};
        int face{-1};
    };

    struct EdgeInfo
    {
        std::array<int, 2> corners{};
        bool visible{};
        bool hovered{};
    };

    inline std::array<EdgeInfo, 12> collectEdges(CubeView const & view, int hoveredEdge)
    {
        std::array<EdgeInfo, 12> result{};
        for (std::size_t i = 0; i < EDGE_LIST.size(); ++i)
        {
            result[i].corners = EDGE_LIST[i];
            result[i].hovered = hoveredEdge == static_cast<int>(i);
            for (std::size_t f = 0; f < FACE_LIST.size(); ++f)
            {
                if (!view.faceVisible[f])
                {
                    continue;
                }
                if (containsCorner(FACE_LIST[f].corners, EDGE_LIST[i][0]) &&
                    containsCorner(FACE_LIST[f].corners, EDGE_LIST[i][1]))
                {
                    result[i].visible = true;
                    break;
                }
            }
        }
        return result;
    }

    /// @brief Classifies a screen-space point as a corner, edge, or face of the cube.
    inline CubeHit hitTestCube(CubeView const & view, ImVec2 point)
    {
        CubeHit hit;

        float bestCornerDistance = 8.0f;
        for (std::size_t i = 0; i < view.projected.size(); ++i)
        {
            bool cornerVisible = false;
            for (std::size_t f = 0; f < FACE_LIST.size(); ++f)
            {
                if (view.faceVisible[f] &&
                    containsCorner(FACE_LIST[f].corners, static_cast<int>(i)))
                {
                    cornerVisible = true;
                    break;
                }
            }
            if (!cornerVisible)
            {
                continue;
            }
            float const dist =
              std::hypot(point.x - view.projected[i].x, point.y - view.projected[i].y);
            if (dist < bestCornerDistance)
            {
                bestCornerDistance = dist;
                hit.corner = static_cast<int>(i);
            }
        }
        if (hit.corner >= 0)
        {
            return hit;
        }

        float bestEdgeDistance = 5.0f;
        auto const edgeInfo = collectEdges(view, -1);
        for (std::size_t i = 0; i < edgeInfo.size(); ++i)
        {
            if (!edgeInfo[i].visible)
            {
                continue;
            }
            float const dist =
              distanceToSegment(point,
                                 view.projected[static_cast<std::size_t>(edgeInfo[i].corners[0])],
                                 view.projected[static_cast<std::size_t>(edgeInfo[i].corners[1])]);
            if (dist < bestEdgeDistance)
            {
                bestEdgeDistance = dist;
                hit.edge = static_cast<int>(i);
            }
        }
        if (hit.edge >= 0)
        {
            return hit;
        }

        for (std::size_t i = 0; i < FACE_LIST.size(); ++i)
        {
            if (view.faceVisible[i] && pointInQuad(point, view.projectedFaces[i]))
            {
                hit.face = static_cast<int>(i);
                break;
            }
        }
        return hit;
    }

    /// @brief Camera pitch/yaw that brings the clicked face, edge, or corner towards the viewer.
    inline bool viewForHit(CubeHit const & hit, float & pitch, float & yaw)
    {
        if (hit.corner >= 0)
        {
            Vec3 const direction = cornerAt(hit.corner);
            pitch = std::asin(std::clamp(direction.z / length(direction), -1.f, 1.f));
            yaw = std::atan2(direction.y, direction.x);
            return true;
        }
        if (hit.edge >= 0)
        {
            auto const & edge = EDGE_LIST[static_cast<std::size_t>(hit.edge)];
            Vec3 const a = cornerAt(edge[0]);
            Vec3 const b = cornerAt(edge[1]);
            Vec3 const direction{(a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f, (a.z + b.z) * 0.5f};
            pitch = std::asin(std::clamp(direction.z / length(direction), -1.f, 1.f));
            yaw = std::atan2(direction.y, direction.x);
            return true;
        }
        if (hit.face >= 0)
        {
            auto const & face = FACE_LIST[static_cast<std::size_t>(hit.face)];
            pitch = face.pitch;
            yaw = face.yaw;
            return true;
        }
        return false;
    }
} // namespace gladius::ui::view_cube
