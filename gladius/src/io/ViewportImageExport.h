#pragma once

#include "compute/RenderContracts.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string_view>

#if defined(GLADIUS_ENABLE_OPENCL)
#include "compute/RenderSession.h"
#endif

#if defined(GLADIUS_ENABLE_WEBGPU)
#include "compute/AsyncTask.h"
#endif

namespace gladius::compute
{
    class RenderBackendSession;
}

namespace gladius::io
{
    inline constexpr std::uint32_t MAX_VIEWPORT_IMAGE_WIDTH = 7680u;
    inline constexpr std::uint32_t MAX_VIEWPORT_IMAGE_HEIGHT = 4320u;
    inline constexpr std::uint32_t VIEWPORT_IMAGE_SUPERSAMPLE_NUMERATOR = 7u;
    inline constexpr std::uint32_t VIEWPORT_IMAGE_SUPERSAMPLE_DENOMINATOR = 5u;
    inline constexpr std::uint32_t VIEWPORT_IMAGE_DISPATCH_PIXEL_BUDGET = 256u * 1024u;

    struct ViewportImageDimensions
    {
        std::uint32_t width{};
        std::uint32_t height{};

        [[nodiscard]] bool operator==(ViewportImageDimensions const &) const noexcept = default;
    };

    using ViewportImageCancellationPredicate = std::function<bool()>;
    using ViewportImageProgressCallback = std::function<void(double, std::string_view)>;

    [[nodiscard]] bool isValidViewportImageDimensions(ViewportImageDimensions dimensions) noexcept;
    [[nodiscard]] compute::RenderRequest makeViewportImageRenderRequest(
      compute::RenderRequest request,
      ViewportImageDimensions outputDimensions);

    void writeViewportImagePng(compute::RenderFrame const & frame,
                               ViewportImageDimensions outputDimensions,
                               std::filesystem::path const & outputPath,
                               ViewportImageCancellationPredicate shouldCancel,
                               ViewportImageProgressCallback reportProgress);

#if defined(GLADIUS_ENABLE_OPENCL)
    void exportViewportImageOpenCL(compute::SharedRenderSession session,
                                   compute::RenderRequest request,
                                   ViewportImageDimensions outputDimensions,
                                   std::filesystem::path outputPath,
                                   ViewportImageCancellationPredicate shouldCancel,
                                   ViewportImageProgressCallback reportProgress);
#endif

#if defined(GLADIUS_ENABLE_WEBGPU)
    [[nodiscard]] compute::AsyncTask<void> exportViewportImageWebGPUAsync(
      compute::RenderBackendSession * session,
      compute::RenderRequest request,
      ViewportImageDimensions outputDimensions,
      std::filesystem::path outputPath,
      ViewportImageCancellationPredicate shouldCancel,
      ViewportImageProgressCallback reportProgress);
#endif
}
