#pragma once

#include "compute/RenderContracts.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string_view>
#include <vector>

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
    inline constexpr std::uint32_t MAX_VIEWPORT_IMAGE_TILE_DIMENSION = 2048u;

    struct ViewportImageDimensions
    {
        std::uint32_t width{};
        std::uint32_t height{};

        [[nodiscard]] bool operator==(ViewportImageDimensions const &) const noexcept = default;
    };

    struct ViewportImageTile
    {
        std::uint32_t left{};
        std::uint32_t top{};
        ViewportImageDimensions dimensions{};
    };

    using ViewportImageCancellationPredicate = std::function<bool()>;
    using ViewportImageProgressCallback = std::function<void(double, std::string_view)>;

    [[nodiscard]] bool isValidViewportImageDimensions(ViewportImageDimensions dimensions) noexcept;
    [[nodiscard]] std::vector<ViewportImageTile>
    makeViewportImageTileLayout(ViewportImageDimensions renderDimensions);
    [[nodiscard]] compute::RenderRequest makeViewportImageRenderRequest(
      compute::RenderRequest request,
      ViewportImageDimensions outputDimensions);
    /// Build a camera/frustum-cropped request for one tile of a full viewport render.
    [[nodiscard]] compute::RenderRequest makeViewportImageTileRenderRequest(
      compute::RenderRequest request,
      std::uint32_t tileLeft,
      std::uint32_t tileTop,
      ViewportImageDimensions tileDimensions);

    void writeViewportImagePng(compute::RenderFrame const & frame,
                               ViewportImageDimensions outputDimensions,
                               std::filesystem::path const & outputPath,
                               ViewportImageCancellationPredicate shouldCancel,
                               ViewportImageProgressCallback reportProgress);

#if defined(GLADIUS_ENABLE_OPENCL)
    void exportViewportImageOpenCL(gladius::SharedRenderSession session,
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
