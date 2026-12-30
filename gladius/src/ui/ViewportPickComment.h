#pragma once

#include "compute/RenderContracts.h"
#include "design/SurfaceInspection.h"
#include "nodes/PickAttribution.h"
#include "nodes/ThicknessEvaluator.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <future>
#include <imgui.h>
#include <limits>
#include <nlohmann/json.hpp>
#include <span>

namespace gladius::ui
{
    /// Project a point in the displayed image and clip the resulting ray to the model bounds.
    [[nodiscard]] inline std::optional<nodes::SurfaceRay> makeSurfacePickRay(
      ImVec2 const pixel,
      ImVec2 const min,
      ImVec2 const max,
      compute::RenderCamera const & camera,
      float const scale,
      compute::RenderBounds const & bounds)
    {
        float const width = max.x - min.x;
        float const height = max.y - min.y;
        if (!(width > 0.f && height > 0.f && std::isfinite(width) && std::isfinite(height) &&
              scale > 0.f && std::isfinite(scale)) || !camera.isValid() || !bounds.isFiniteOrdered() ||
            !(pixel.x >= min.x && pixel.x < max.x && pixel.y >= min.y && pixel.y < max.y))
        {
            return std::nullopt;
        }
        float const x = ((pixel.x - min.x) / width - 0.5f) * scale;
        float const y = (0.5f - (pixel.y - min.y) / height) * scale * height / width;
        auto origin = camera.eyePosition;
        auto direction = camera.forwardDirection;
        for (std::size_t i = 0; i < 3; ++i)
        {
            auto & value =
              camera.projection == compute::ProjectionMode::Orthographic ? origin : direction;
            value[i] += x * camera.rightDirection[i] + y * camera.upDirection[i];
        }
        auto const length = std::hypot(direction[0], direction[1], direction[2]);
        if (!std::isfinite(length) || length <= 0.f)
        {
            return std::nullopt;
        }
        float enter = 0.f;
        float exit = std::numeric_limits<float>::max();
        float const padding = 0.01f;
        for (std::size_t i = 0; i < 3; ++i)
        {
            direction[i] /= length;
            auto const low = bounds.min[i] - padding;
            auto const high = bounds.max[i] + padding;
            if (direction[i] == 0.f)
            {
                if (origin[i] < low || origin[i] > high)
                {
                    return std::nullopt;
                }
                continue;
            }
            float const a = (low - origin[i]) / direction[i];
            float const b = (high - origin[i]) / direction[i];
            enter = std::max(enter, std::min(a, b));
            exit = std::min(exit, std::max(a, b));
        }
        if (!(enter < exit) || !std::isfinite(exit))
        {
            return std::nullopt;
        }
        return nodes::SurfaceRay{{origin[0] + enter * direction[0],
                                  origin[1] + enter * direction[1],
                                  origin[2] + enter * direction[2]},
                                 {direction[0], direction[1], direction[2]},
                                 exit - enter};
    }

    /// Project a world-space point into the displayed image.
    /// Inverse of makeSurfacePickRay for an orthonormal camera basis.
    [[nodiscard]] inline std::optional<ImVec2> projectSurfacePointToImage(
      nodes::float3 const point,
      ImVec2 const min,
      ImVec2 const max,
      compute::RenderCamera const & camera,
      float const scale)
    {
        float const width = max.x - min.x;
        float const height = max.y - min.y;
        if (!(width > 0.f && height > 0.f && std::isfinite(width) && std::isfinite(height) &&
              scale > 0.f && std::isfinite(scale)) || !camera.isValid() ||
            !std::isfinite(point.x) || !std::isfinite(point.y) || !std::isfinite(point.z))
        {
            return std::nullopt;
        }
        std::array<float, 3> const relative{
          point.x - camera.eyePosition[0],
          point.y - camera.eyePosition[1],
          point.z - camera.eyePosition[2]};
        auto const dot = [&relative](std::array<float, 3> const & axis)
        {
            return relative[0] * axis[0] + relative[1] * axis[1] + relative[2] * axis[2];
        };
        float x = dot(camera.rightDirection);
        float y = dot(camera.upDirection);
        float const forward = dot(camera.forwardDirection);
        if (!std::isfinite(forward) ||
            (camera.projection == compute::ProjectionMode::Perspective ? !(forward > 0.f)
                                                                        : forward < 0.f))
        {
            return std::nullopt;
        }
        if (camera.projection == compute::ProjectionMode::Perspective)
        {
            x /= forward;
            y /= forward;
        }
        if (!std::isfinite(x) || !std::isfinite(y))
        {
            return std::nullopt;
        }
        ImVec2 const pixel{min.x + width * (0.5f + x / scale),
                            min.y + height * 0.5f - y * width / scale};
        if (!(pixel.x >= min.x && pixel.x < max.x && pixel.y >= min.y && pixel.y < max.y))
        {
            return std::nullopt;
        }
        return pixel;
    }

    struct StagedSurfaceComment
    {
        std::uint64_t documentIdentity{};
        std::uint64_t documentVersion{};
        std::uint64_t previewRevision{};
        nlohmann::json context;
        std::vector<std::byte> sectionPng;
        std::string sectionStatus;

        [[nodiscard]] bool isCurrent(Document const & document) const;
    };

    class ViewportPickComment
    {
      public:
        using Stage = std::function<bool(std::string const &, StagedSurfaceComment const &)>;

        void bind(std::shared_ptr<Document> document, Stage stage);
        void renderMenu();
        void setEnabled(bool enabled);
        [[nodiscard]] bool isEnabled() const noexcept
        {
            return m_enabled;
        }
        void render(ImVec2 imageMin,
                    ImVec2 imageMax,
                    bool canPick,
                    std::uint64_t viewRevision,
                    compute::RenderCamera const & camera,
                    float projectionScale,
                    std::optional<compute::RenderBounds> const & bounds);
        [[nodiscard]] std::span<nodes::PickContribution const> highlights() const;
        [[nodiscard]] std::shared_ptr<nodes::CpuSurfaceTrace const> getProbe() const;

      private:
        struct Request
        {
            ImVec2 pixel{};
            ImVec2 imageMin{};
            ImVec2 imageMax{};
            std::uint64_t viewRevision{};
            std::uint64_t documentIdentity{};
            std::uint64_t documentVersion{};
            std::uint64_t previewRevision{};

            [[nodiscard]] bool matchesView(Request const & other) const;
            [[nodiscard]] bool isCurrent(Request const & other) const;
        };

        struct Result
        {
            std::shared_ptr<design::SurfaceInspectionSnapshot const> snapshot;
            Request request;
            nodes::float3 point{};
            std::vector<nodes::PickContribution> highlights;
            std::shared_ptr<nodes::CpuSurfaceTrace const> probe;
            StagedSurfaceComment comment;
            std::string error;
            bool hit{};
            bool pin{};
        };

        void renderComment();

        std::weak_ptr<Document> m_document;
        Stage m_stage;
        bool m_enabled{};
        std::future<Result> m_work;
        std::optional<Result> m_pendingPick;
        std::shared_ptr<design::SurfaceInspectionSnapshot const> m_snapshot;
        std::optional<Result> m_hover;
        std::optional<Result> m_pin;
        std::optional<Result> m_probe;
        std::optional<Request> m_queuedClick;
        std::string m_text;
        std::string m_message;
    };
}
