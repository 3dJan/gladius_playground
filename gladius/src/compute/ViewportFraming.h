#pragma once

#include "AsyncTask.h"
#include "BoundsFailure.h"
#include "RenderContracts.h"

#include <cstdint>
#include <optional>
#include <string>

namespace gladius
{
    class Document;
}

namespace gladius::compute
{
    /// @brief Bounds and provenance used to frame an agent inspection capture.
    struct ViewportBounds
    {
        RenderBounds bounds;
        std::string source = "evaluation_domain_fallback";
        std::string warning;
        /// @brief True when `bounds` is an authoritative measurement of the model.
        bool authoritative{};
        /// @brief Why a bounds probe could not be trusted, when a probe ran and failed.
        std::optional<BoundsFailureDiagnostic> failure;

        /// @brief Provenance for tool output: source, box, and any bounds diagnostics.
        [[nodiscard]] nlohmann::json toJson() const;
    };

    /// @brief Exact orthographic view-plane dimensions and scale for a capture.
    struct OrthographicFrame
    {
        RenderCamera camera;
        RenderSettingsSnapshot settings;
        float widthMm = 0.0f;
        float heightMm = 0.0f;
        float mmPerPixel = 0.0f;
    };

    /// @brief Resolve model bounds and retain whether an evaluation-domain fallback was needed.
    [[nodiscard]] ViewportBounds resolveViewportBounds(Document & document,
                                                       bool usePreviewTarget = false);

    /// @brief Non-blocking variant usable from the single-threaded browser build.
    [[nodiscard]] compute::AsyncTask<ViewportBounds> resolveViewportBoundsAsync(
      Document & document,
      bool usePreviewTarget = false);

    /// @brief Fit an orthographic view plane around the projected bounds with a proportional margin.
    [[nodiscard]] OrthographicFrame fitOrthographicFrame(RenderCamera camera,
                                                        RenderBounds const & bounds,
                                                        std::uint32_t width,
                                                        std::uint32_t height,
                                                        float margin = 1.2f);
} // namespace gladius::compute
