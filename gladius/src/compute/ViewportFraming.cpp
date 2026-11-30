#include "ViewportFraming.h"

#include "../Document.h"
#include "IBoundsService.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace gladius::compute
{
    ViewportBounds resolveViewportBounds(Document & document)
    {
        ViewportBounds result;
        result.bounds = RenderBounds{.min = {-40.0f, -40.0f, -40.0f},
                                     .max = {40.0f, 40.0f, 40.0f}};

        try
        {
            if (auto const probed = document.computeModelBoundsBlocking();
                probed && probed->isUsable() && probed->modelBounds.has_value()
                && probed->modelBounds->isValid())
            {
                result.bounds = *probed->modelBounds;
                result.source = "model_bounds";
                return result;
            }

            auto const bbox = document.computeBoundingBox();
            RenderBounds const computedBounds{
              .min = {bbox.min.x, bbox.min.y, bbox.min.z},
              .max = {bbox.max.x, bbox.max.y, bbox.max.z}};
            if (computedBounds.isValid())
            {
                result.bounds = computedBounds;
                result.source = "computed_bounding_box";
                return result;
            }
            result.warning = "Model bounds were unavailable; the evaluation-domain fallback sets the capture scale.";
        }
        catch (std::exception const & ex)
        {
            result.warning = std::string("Model bounds lookup failed: ") + ex.what()
                             + "; the evaluation-domain fallback sets the capture scale.";
        }
        return result;
    }

    compute::AsyncTask<ViewportBounds> resolveViewportBoundsAsync(Document & document)
    {
        ViewportBounds result;
        result.bounds = RenderBounds{.min = {-40.0f, -40.0f, -40.0f},
                                     .max = {40.0f, 40.0f, 40.0f}};

        try
        {
#if defined(GLADIUS_ENABLE_WEBGPU)
            auto const probed = co_await document.computeModelBoundsAsync();
#else
            std::optional<compute::BoundsResult> probed;
#endif
            if (probed && probed->isUsable() && probed->modelBounds.has_value()
                && probed->modelBounds->isValid())
            {
                result.bounds = *probed->modelBounds;
                result.source = "model_bounds";
                co_return result;
            }

            auto const bbox = document.computeBoundingBox();
            RenderBounds const computedBounds{
              .min = {bbox.min.x, bbox.min.y, bbox.min.z},
              .max = {bbox.max.x, bbox.max.y, bbox.max.z}};
            if (computedBounds.isValid())
            {
                result.bounds = computedBounds;
                result.source = "computed_bounding_box";
                co_return result;
            }
            result.warning = "Model bounds were unavailable; the evaluation-domain fallback sets the capture scale.";
        }
        catch (std::exception const & ex)
        {
            result.warning = std::string("Model bounds lookup failed: ") + ex.what()
                             + "; the evaluation-domain fallback sets the capture scale.";
        }
        co_return result;
    }

    OrthographicFrame fitOrthographicFrame(RenderCamera camera,
                                           RenderBounds const & bounds,
                                           std::uint32_t const width,
                                           std::uint32_t const height,
                                           float const margin)
    {
        if (!bounds.isValid() || width == 0u || height == 0u || !camera.isValid()
            || !std::isfinite(margin) || margin < 1.0f)
        {
            throw std::invalid_argument("Orthographic framing requires valid bounds, camera, dimensions, and margin");
        }

        auto normalize = [](std::array<float, 3> const & vector)
        {
            double const length = std::sqrt(static_cast<double>(vector[0]) * vector[0]
                                            + static_cast<double>(vector[1]) * vector[1]
                                            + static_cast<double>(vector[2]) * vector[2]);
            if (!std::isfinite(length) || length <= 1.0e-12)
            {
                throw std::invalid_argument("Orthographic camera basis must be finite and non-zero");
            }
            return std::array<double, 3>{
              static_cast<double>(vector[0]) / length,
              static_cast<double>(vector[1]) / length,
              static_cast<double>(vector[2]) / length};
        };
        auto const right = normalize(camera.rightDirection);
        auto const up = normalize(camera.upDirection);
        double minRight = std::numeric_limits<double>::max();
        double maxRight = std::numeric_limits<double>::lowest();
        double minUp = std::numeric_limits<double>::max();
        double maxUp = std::numeric_limits<double>::lowest();

        for (std::size_t corner = 0u; corner < 8u; ++corner)
        {
            std::array<double, 3> point{};
            for (std::size_t axis = 0u; axis < 3u; ++axis)
            {
                point[axis] = static_cast<double>((corner & (1u << axis)) != 0u
                                                    ? bounds.max[axis]
                                                    : bounds.min[axis]);
            }
            double const rightPosition = point[0] * right[0] + point[1] * right[1] + point[2] * right[2];
            double const upPosition = point[0] * up[0] + point[1] * up[1] + point[2] * up[2];
            minRight = std::min(minRight, rightPosition);
            maxRight = std::max(maxRight, rightPosition);
            minUp = std::min(minUp, upPosition);
            maxUp = std::max(maxUp, upPosition);
        }

        double const mmPerPixel = std::max((maxRight - minRight) / width,
                                           (maxUp - minUp) / height)
                                  * margin;
        double const widthMm = mmPerPixel * width;
        double const heightMm = mmPerPixel * height;
        if (!std::isfinite(mmPerPixel) || mmPerPixel <= 0.0
            || widthMm > std::numeric_limits<float>::max()
            || heightMm > std::numeric_limits<float>::max())
        {
            throw std::invalid_argument("Orthographic framing dimensions are not representable");
        }

        OrthographicFrame result;
        result.camera = camera;
        result.camera.projection = ProjectionMode::Orthographic;
        result.widthMm = static_cast<float>(widthMm);
        result.heightMm = static_cast<float>(heightMm);
        result.mmPerPixel = static_cast<float>(mmPerPixel);
        result.settings.orthoWidthMm = result.widthMm;
        result.settings.orthoHeightMm = result.heightMm;
        return result;
    }
} // namespace gladius::compute
