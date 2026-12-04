#pragma once

#if defined(__EMSCRIPTEN__) && defined(GLADIUS_ENABLE_WEBGPU)

#include "compute/BoundingBoxContracts.h"
#include "compute/IBoundsService.h"
#include "compute/IComputeRenderer.h"
#include "compute/RenderBackendSession.h"
#include "compute/RenderContracts.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>

namespace gladius
{
    class Document;

    namespace webgpu
    {
        class WebGPUComputeContext;
    }

    /// @brief High-quality settings matching the native benchmark's neutral render path.
    [[nodiscard]] compute::RenderSettingsSnapshot createWebBenchHqSettings();

    /// @brief Low-quality settings matching the native benchmark's `GLADIUS_BENCH_LQ` path.
    [[nodiscard]] compute::RenderSettingsSnapshot createWebBenchLqSettings();

    /**
     * @brief One benchmark model materialized through the application's WebGPU render path.
     *
     * @details Mirrors `tests/unittests/WebGPURayMarchHarness.h`, which cannot be reused here
     *          because gtests are not built under Emscripten. Keeping the recipe identical is
     *          what makes the browser numbers comparable with the native corpus.
     *
     *          All submissions are polled, never waited on: in the browser the completion
     *          callbacks are only delivered by the event loop, so blocking would deadlock it.
     */
    class WebBenchmarkScene
    {
      public:
        explicit WebBenchmarkScene(std::shared_ptr<webgpu::WebGPUComputeContext> context);

        /// @brief Loads and materializes one model; throws when it cannot be rendered.
        void load(std::filesystem::path const & modelPath);

        /// @brief Requests one full frame and returns the polled submission.
        [[nodiscard]] std::unique_ptr<compute::IRenderSubmission>
        submitFrame(std::uint32_t width,
                    std::uint32_t height,
                    compute::RenderSettingsSnapshot const & settings,
                    bool collectGpuTiming,
                    bool collectMetrics);

        /// @brief Starts the model-bounds probe; polled like the frame submissions.
        [[nodiscard]] std::unique_ptr<compute::IBoundsSubmission> submitBoundsProbe();

        /// @brief Applies a usable bounds result, falling back to the shipped default bounds.
        void applyBoundsResult(compute::BoundsResult const & result);

        [[nodiscard]] std::uint64_t getSceneGeneration() const noexcept;

        [[nodiscard]] compute::RenderBounds const & getModelBounds() const noexcept;

        [[nodiscard]] std::string describeModelBounds() const;

      private:
        [[nodiscard]] compute::RenderRequest buildRequest(std::uint32_t width,
                                                          std::uint32_t height,
                                                          compute::RenderSettingsSnapshot const & settings,
                                                          bool collectGpuTiming,
                                                          bool collectMetrics) const;

        std::shared_ptr<webgpu::WebGPUComputeContext> m_context;
        std::shared_ptr<Document> m_document;
        std::unique_ptr<compute::RenderBackendSession> m_session;
        compute::RenderBounds m_modelBounds{.min = {0.0f, 0.0f, 0.0f},
                                            .max = {400.0f, 400.0f, 400.0f}};
        std::optional<float> m_boundsErrorBound{};
        bool m_boundsFromProbe{false};
    };
}

#endif
