#include "io/ViewportImageExport.h"

#include "io/MeshExportJob.h"
#include "kernel/types.h"

#if defined(GLADIUS_ENABLE_OPENCL)
#include "compute/OpenCLComputeRenderer.h"
#endif

#if defined(GLADIUS_ENABLE_WEBGPU)
#include "compute/RenderBackendSession.h"
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include <zlib.h>

namespace gladius::io
{
    namespace
    {
        class DeflateStream
        {
          public:
            DeflateStream()
            {
                if (deflateInit(&m_stream, Z_BEST_SPEED) != Z_OK)
                {
                    throw std::runtime_error("Unable to initialize PNG compression");
                }
                m_initialized = true;
            }

            ~DeflateStream()
            {
                if (m_initialized)
                {
                    deflateEnd(&m_stream);
                }
            }

            DeflateStream(DeflateStream const &) = delete;
            DeflateStream & operator=(DeflateStream const &) = delete;

            [[nodiscard]] z_stream & get() noexcept
            {
                return m_stream;
            }

          private:
            z_stream m_stream{};
            bool m_initialized{false};
        };

        class PngStreamWriter
        {
          public:
            PngStreamWriter(std::filesystem::path const & path, ViewportImageDimensions dimensions)
                : m_deflate{}
                , m_dimensions{dimensions}
            {
                m_output.open(path, std::ios::binary | std::ios::trunc);
                if (!m_output)
                {
                    throw std::runtime_error("Unable to open PNG output file: " + path.string());
                }

                constexpr std::array<unsigned char, 8> signature{
                  137u, 80u, 78u, 71u, 13u, 10u, 26u, 10u};
                writeBytes(signature.data(), signature.size());

                std::array<unsigned char, 13> header{};
                writeBigEndian32(header.data(), dimensions.width);
                writeBigEndian32(header.data() + 4u, dimensions.height);
                header[8] = 8u;
                header[9] = 6u;
                writeChunk("IHDR", header.data(), static_cast<std::uint32_t>(header.size()));
            }

            PngStreamWriter(PngStreamWriter const &) = delete;
            PngStreamWriter & operator=(PngStreamWriter const &) = delete;

            void appendRgbaRow(std::vector<unsigned char> const & rgba)
            {
                if (rgba.size() != static_cast<std::size_t>(m_dimensions.width) * 4u)
                {
                    throw std::invalid_argument("PNG row width does not match the output dimensions");
                }

                m_rowBuffer.resize(rgba.size() + 1u);
                m_rowBuffer[0] = 0u;
                std::copy(rgba.begin(), rgba.end(), m_rowBuffer.begin() + 1);

                auto & stream = m_deflate.get();
                stream.next_in = m_rowBuffer.data();
                stream.avail_in = static_cast<uInt>(m_rowBuffer.size());
                while (stream.avail_in > 0u)
                {
                    stream.next_out = m_compressedBuffer.data();
                    stream.avail_out = static_cast<uInt>(m_compressedBuffer.size());
                    int const result = deflate(&stream, Z_NO_FLUSH);
                    if (result != Z_OK)
                    {
                        throw std::runtime_error("Unable to compress PNG image data");
                    }

                    auto const compressedSize = m_compressedBuffer.size() - stream.avail_out;
                    if (compressedSize > 0u)
                    {
                        writeChunk("IDAT",
                                   m_compressedBuffer.data(),
                                   static_cast<std::uint32_t>(compressedSize));
                    }
                }
            }

            void finish()
            {
                auto & stream = m_deflate.get();
                int result = Z_OK;
                do
                {
                    stream.next_out = m_compressedBuffer.data();
                    stream.avail_out = static_cast<uInt>(m_compressedBuffer.size());
                    result = deflate(&stream, Z_FINISH);
                    if (result != Z_OK && result != Z_STREAM_END)
                    {
                        throw std::runtime_error("Unable to finish PNG compression");
                    }

                    auto const compressedSize = m_compressedBuffer.size() - stream.avail_out;
                    if (compressedSize > 0u)
                    {
                        writeChunk("IDAT",
                                   m_compressedBuffer.data(),
                                   static_cast<std::uint32_t>(compressedSize));
                    }
                } while (result != Z_STREAM_END);

                writeChunk("IEND", nullptr, 0u);
                m_output.flush();
                if (!m_output)
                {
                    throw std::runtime_error("Unable to finish writing PNG output");
                }
            }

          private:
            void writeBytes(void const * bytes, std::size_t size)
            {
                m_output.write(static_cast<char const *>(bytes), static_cast<std::streamsize>(size));
                if (!m_output)
                {
                    throw std::runtime_error("Unable to write PNG output");
                }
            }

            void writeBigEndian32(unsigned char * output, std::uint32_t value)
            {
                output[0] = static_cast<unsigned char>((value >> 24u) & 0xffu);
                output[1] = static_cast<unsigned char>((value >> 16u) & 0xffu);
                output[2] = static_cast<unsigned char>((value >> 8u) & 0xffu);
                output[3] = static_cast<unsigned char>(value & 0xffu);
            }

            void writeChunk(char const * type, unsigned char const * data, std::uint32_t size)
            {
                std::array<unsigned char, 4> encodedSize{};
                writeBigEndian32(encodedSize.data(), size);
                writeBytes(encodedSize.data(), encodedSize.size());
                writeBytes(type, 4u);
                if (size > 0u)
                {
                    writeBytes(data, size);
                }

                uLong checksum = crc32(0L, Z_NULL, 0u);
                checksum = crc32(checksum,
                                 reinterpret_cast<Bytef const *>(type),
                                 4u);
                if (size > 0u)
                {
                    checksum = crc32(checksum, data, size);
                }

                std::array<unsigned char, 4> encodedChecksum{};
                writeBigEndian32(encodedChecksum.data(), static_cast<std::uint32_t>(checksum));
                writeBytes(encodedChecksum.data(), encodedChecksum.size());
            }

            DeflateStream m_deflate;
            ViewportImageDimensions m_dimensions;
            std::ofstream m_output;
            std::array<unsigned char, 64u * 1024u> m_compressedBuffer{};
            std::vector<unsigned char> m_rowBuffer;
        };

        class PartialOutputGuard
        {
          public:
            explicit PartialOutputGuard(std::filesystem::path path)
                : m_path{std::move(path)}
            {
            }

            ~PartialOutputGuard()
            {
                if (!m_committed)
                {
                    std::error_code error;
                    std::filesystem::remove(m_path, error);
                }
            }

            void commit() noexcept
            {
                m_committed = true;
            }

          private:
            std::filesystem::path m_path;
            bool m_committed{false};
        };

        [[nodiscard]] bool isCancelled(ViewportImageCancellationPredicate const & shouldCancel)
        {
            return shouldCancel && shouldCancel();
        }

        void report(ViewportImageProgressCallback const & reportProgress,
                    double progress,
                    std::string_view phase)
        {
            if (reportProgress)
            {
                reportProgress(progress, phase);
            }
        }

        void validateFrame(compute::RenderFrame const & frame,
                           ViewportImageDimensions outputDimensions)
        {
            if (!isValidViewportImageDimensions(outputDimensions) || !frame.isValid() ||
                frame.firstRow != 0u || frame.endRow != frame.height ||
                frame.width == 0u || frame.height == 0u || frame.gpuOutputHandle != nullptr ||
                frame.pixels.size() != static_cast<std::size_t>(frame.width) * frame.height)
            {
                throw std::invalid_argument("Viewport image render returned an invalid frame");
            }
        }

        void downsampleRow(compute::RenderFrame const & frame,
                           ViewportImageDimensions outputDimensions,
                           std::uint32_t outputRow,
                           std::vector<unsigned char> & rgba)
        {
            auto const sourceTop =
              static_cast<double>(outputRow) * frame.height / outputDimensions.height;
            auto const sourceBottom =
              static_cast<double>(outputRow + 1u) * frame.height / outputDimensions.height;
            rgba.resize(static_cast<std::size_t>(outputDimensions.width) * 4u);

            for (std::uint32_t x = 0u; x < outputDimensions.width; ++x)
            {
                auto const sourceLeft =
                  static_cast<double>(x) * frame.width / outputDimensions.width;
                auto const sourceRight =
                  static_cast<double>(x + 1u) * frame.width / outputDimensions.width;
                std::array<double, 4> channels{};

                auto const firstSourceRow = static_cast<std::uint32_t>(std::floor(sourceTop));
                auto const lastSourceRow =
                  std::min(frame.height, static_cast<std::uint32_t>(std::ceil(sourceBottom)));
                auto const firstSourceColumn = static_cast<std::uint32_t>(std::floor(sourceLeft));
                auto const lastSourceColumn =
                  std::min(frame.width, static_cast<std::uint32_t>(std::ceil(sourceRight)));

                for (std::uint32_t sourceY = firstSourceRow; sourceY < lastSourceRow; ++sourceY)
                {
                    auto const verticalWeight =
                      std::min(sourceBottom, static_cast<double>(sourceY + 1u)) -
                      std::max(sourceTop, static_cast<double>(sourceY));
                    for (std::uint32_t sourceX = firstSourceColumn;
                         sourceX < lastSourceColumn;
                         ++sourceX)
                    {
                        auto const horizontalWeight =
                          std::min(sourceRight, static_cast<double>(sourceX + 1u)) -
                          std::max(sourceLeft, static_cast<double>(sourceX));
                        auto const weight = verticalWeight * horizontalWeight;
                        auto const pixelIndex =
                          static_cast<std::size_t>(sourceY) * frame.width + sourceX;
                        auto const pixel = frame.pixels[pixelIndex];
                        for (std::uint32_t channel = 0u; channel < channels.size(); ++channel)
                        {
                            channels[channel] +=
                              static_cast<double>((pixel >> (channel * 8u)) & 0xffu) * weight;
                        }
                    }
                }

                auto const sampleArea = (sourceRight - sourceLeft) * (sourceBottom - sourceTop);
                auto const outputIndex = static_cast<std::size_t>(x) * 4u;
                for (std::uint32_t channel = 0u; channel < channels.size(); ++channel)
                {
                    rgba[outputIndex + channel] = static_cast<unsigned char>(
                      std::clamp(std::lround(channels[channel] / sampleArea), 0l, 255l));
                }
            }
        }

        void encodeFrameToPng(compute::RenderFrame const & frame,
                              ViewportImageDimensions outputDimensions,
                              std::filesystem::path const & outputPath,
                              ViewportImageCancellationPredicate const & shouldCancel,
                              ViewportImageProgressCallback const & reportProgress)
        {
            validateFrame(frame, outputDimensions);
            if (outputPath.empty())
            {
                throw std::invalid_argument("Viewport image export requires an output path");
            }

            PartialOutputGuard partialOutput{outputPath};
            PngStreamWriter png{outputPath, outputDimensions};
            std::vector<unsigned char> row;
            for (std::uint32_t y = 0u; y < outputDimensions.height; ++y)
            {
                if (isCancelled(shouldCancel))
                {
                    throw MeshExportCancelled{};
                }

                downsampleRow(frame, outputDimensions, y, row);
                png.appendRgbaRow(row);
                if ((y + 1u) % 8u == 0u || y + 1u == outputDimensions.height)
                {
                    auto const fraction =
                      static_cast<double>(y + 1u) / outputDimensions.height;
                    report(reportProgress,
                           0.65 + 0.33 * fraction,
                           "Downsampling and encoding PNG");
                }
            }

            if (isCancelled(shouldCancel))
            {
                throw MeshExportCancelled{};
            }
            png.finish();
            partialOutput.commit();
            report(reportProgress, 0.99, "Finishing PNG file");
        }

#if defined(GLADIUS_ENABLE_WEBGPU)
        [[nodiscard]] compute::AsyncTask<void> encodeFrameToPngAsync(
          compute::RenderFrame frame,
          ViewportImageDimensions outputDimensions,
          std::filesystem::path outputPath,
          ViewportImageCancellationPredicate shouldCancel,
          ViewportImageProgressCallback reportProgress)
        {
            validateFrame(frame, outputDimensions);
            if (outputPath.empty())
            {
                throw std::invalid_argument("Viewport image export requires an output path");
            }

            PartialOutputGuard partialOutput{outputPath};
            PngStreamWriter png{outputPath, outputDimensions};
            std::vector<unsigned char> row;
            for (std::uint32_t y = 0u; y < outputDimensions.height; ++y)
            {
                if (isCancelled(shouldCancel))
                {
                    throw MeshExportCancelled{};
                }

                downsampleRow(frame, outputDimensions, y, row);
                png.appendRgbaRow(row);
                if ((y + 1u) % 4u == 0u || y + 1u == outputDimensions.height)
                {
                    auto const fraction =
                      static_cast<double>(y + 1u) / outputDimensions.height;
                    report(reportProgress,
                           0.65 + 0.33 * fraction,
                           "Downsampling and encoding PNG");
                    if (y + 1u < outputDimensions.height)
                    {
                        co_await compute::AsyncYield{};
                    }
                }
            }

            if (isCancelled(shouldCancel))
            {
                throw MeshExportCancelled{};
            }
            png.finish();
            partialOutput.commit();
            report(reportProgress, 0.99, "Finishing PNG file");
        }
#endif
    }

    bool isValidViewportImageDimensions(ViewportImageDimensions const dimensions) noexcept
    {
        return dimensions.width > 0u && dimensions.height > 0u &&
               dimensions.width <= MAX_VIEWPORT_IMAGE_WIDTH &&
               dimensions.height <= MAX_VIEWPORT_IMAGE_HEIGHT &&
               static_cast<std::uint64_t>(dimensions.width) * dimensions.height <=
                 static_cast<std::uint64_t>(MAX_VIEWPORT_IMAGE_WIDTH) * MAX_VIEWPORT_IMAGE_HEIGHT;
    }

    std::vector<ViewportImageTile>
    makeViewportImageTileLayout(ViewportImageDimensions const renderDimensions)
    {
        constexpr auto maxRenderWidth =
          (MAX_VIEWPORT_IMAGE_WIDTH * VIEWPORT_IMAGE_SUPERSAMPLE_NUMERATOR +
           VIEWPORT_IMAGE_SUPERSAMPLE_DENOMINATOR - 1u) /
          VIEWPORT_IMAGE_SUPERSAMPLE_DENOMINATOR;
        constexpr auto maxRenderHeight =
          (MAX_VIEWPORT_IMAGE_HEIGHT * VIEWPORT_IMAGE_SUPERSAMPLE_NUMERATOR +
           VIEWPORT_IMAGE_SUPERSAMPLE_DENOMINATOR - 1u) /
          VIEWPORT_IMAGE_SUPERSAMPLE_DENOMINATOR;
        if (renderDimensions.width == 0u || renderDimensions.height == 0u ||
            renderDimensions.width > maxRenderWidth || renderDimensions.height > maxRenderHeight ||
            static_cast<std::uint64_t>(renderDimensions.width) * renderDimensions.height >
              static_cast<std::uint64_t>(maxRenderWidth) * maxRenderHeight)
        {
            throw std::invalid_argument("Viewport image render dimensions are invalid");
        }

        auto const tileColumns =
          (renderDimensions.width + MAX_VIEWPORT_IMAGE_TILE_DIMENSION - 1u) /
          MAX_VIEWPORT_IMAGE_TILE_DIMENSION;
        auto const tileRows =
          (renderDimensions.height + MAX_VIEWPORT_IMAGE_TILE_DIMENSION - 1u) /
          MAX_VIEWPORT_IMAGE_TILE_DIMENSION;
        auto const tileWidth = (renderDimensions.width + tileColumns - 1u) / tileColumns;
        auto const tileHeight = (renderDimensions.height + tileRows - 1u) / tileRows;

        std::vector<ViewportImageTile> tiles;
        tiles.reserve(static_cast<std::size_t>(tileColumns) * tileRows);
        for (std::uint32_t top = 0u; top < renderDimensions.height; top += tileHeight)
        {
            auto const height = std::min(tileHeight, renderDimensions.height - top);
            for (std::uint32_t left = 0u; left < renderDimensions.width; left += tileWidth)
            {
                auto const width = std::min(tileWidth, renderDimensions.width - left);
                tiles.push_back({.left = left, .top = top, .dimensions = {width, height}});
            }
        }
        return tiles;
    }

    compute::RenderRequest makeViewportImageRenderRequest(
      compute::RenderRequest request,
      ViewportImageDimensions const outputDimensions)
    {
        if (!isValidViewportImageDimensions(outputDimensions))
        {
            throw std::invalid_argument("Viewport image dimensions must be between 1 and 7680x4320");
        }
        if (!request.isValid())
        {
            throw std::invalid_argument("Viewport image render request is invalid");
        }

        auto const renderWidthNumerator =
          static_cast<std::uint64_t>(outputDimensions.width) *
          VIEWPORT_IMAGE_SUPERSAMPLE_NUMERATOR;
        auto const renderHeightNumerator =
          static_cast<std::uint64_t>(outputDimensions.height) *
          VIEWPORT_IMAGE_SUPERSAMPLE_NUMERATOR;
        auto const renderWidth =
          (renderWidthNumerator + VIEWPORT_IMAGE_SUPERSAMPLE_DENOMINATOR - 1u) /
          VIEWPORT_IMAGE_SUPERSAMPLE_DENOMINATOR;
        auto const renderHeight =
          (renderHeightNumerator + VIEWPORT_IMAGE_SUPERSAMPLE_DENOMINATOR - 1u) /
          VIEWPORT_IMAGE_SUPERSAMPLE_DENOMINATOR;
        if (renderWidth > std::numeric_limits<std::uint32_t>::max() ||
            renderHeight > std::numeric_limits<std::uint32_t>::max())
        {
            throw std::invalid_argument("Supersampled viewport dimensions exceed the supported range");
        }

        auto & settings = request.settings;
        settings.flags &= ~(static_cast<std::uint32_t>(RF_USE_PRECOMPUTED_SDF) |
                            compute::RENDER_FLAG_FAST_SHADOW |
                            compute::RENDER_FLAG_FAST_AO |
                            compute::RENDER_FLAG_DISABLE_SHADOWS |
                            compute::RENDER_FLAG_DISABLE_AO);
        if (settings.mode == compute::RenderMode::PrecomputedSdf ||
            settings.mode == compute::RenderMode::DistanceInitialized)
        {
            settings.mode = compute::RenderMode::FullModel;
        }
        request.skipCpuReadback = false;
        request.collectGpuTiming = false;
        request.collectMetrics = false;
        settings.quality = 1.0f;
        settings.maxRaySteps = compute::MAX_RAY_STEPS;
        settings.previewMaxRaySteps = compute::MAX_RAY_STEPS;
        settings.ambientOcclusionEnabled = true;
        settings.aoTapCount = compute::DEFAULT_AO_TAPS;
        settings.aoFastTapCount = compute::DEFAULT_AO_TAPS;
        settings.shadowsEnabled = true;
        settings.shadowTapCount = compute::DEFAULT_SHADOW_TAPS;
        settings.shadowFastTapCount = compute::DEFAULT_SHADOW_TAPS;

        request.viewport = {.width = static_cast<std::uint32_t>(renderWidth),
                            .height = static_cast<std::uint32_t>(renderHeight),
                            .firstRow = 0u,
                            .endRow = static_cast<std::uint32_t>(renderHeight)};
        request.maxPixelsPerDispatch = VIEWPORT_IMAGE_DISPATCH_PIXEL_BUDGET;
        if (!request.isValid())
        {
            throw std::invalid_argument("Supersampled viewport image request is invalid");
        }
        return request;
    }

    compute::RenderRequest makeViewportImageTileRenderRequest(
      compute::RenderRequest request,
      std::uint32_t const tileLeft,
      std::uint32_t const tileTop,
      ViewportImageDimensions const tileDimensions)
    {
        if (!request.isValid() || request.viewport.firstRow != 0u ||
            request.viewport.endRow != request.viewport.height ||
            tileDimensions.width == 0u || tileDimensions.height == 0u ||
            tileLeft > request.viewport.width ||
            tileDimensions.width > request.viewport.width - tileLeft ||
            tileTop > request.viewport.height ||
            tileDimensions.height > request.viewport.height - tileTop)
        {
            throw std::invalid_argument("Viewport image tile is outside the full render dimensions");
        }

        auto const fullWidth = request.viewport.width;
        auto const fullHeight = request.viewport.height;
        auto const horizontalDenominator = std::max(fullWidth - 1u, 1u);
        auto const verticalDenominator = std::max(fullHeight - 1u, 1u);
        auto const horizontalRatio =
          static_cast<float>(tileDimensions.width > 1u ? tileDimensions.width - 1u : 1u) /
          static_cast<float>(horizontalDenominator);
        auto const verticalRatio =
          static_cast<float>(tileDimensions.height > 1u ? tileDimensions.height - 1u : 1u) /
          static_cast<float>(verticalDenominator);
        auto const horizontalCenter =
          tileDimensions.width > 1u
            ? (static_cast<float>(tileLeft) +
               0.5f * static_cast<float>(tileDimensions.width - 1u)) /
                static_cast<float>(horizontalDenominator) -
                0.5f
            : static_cast<float>(tileLeft) / static_cast<float>(horizontalDenominator) - 0.5f +
                0.5f * horizontalRatio;
        auto const verticalCenter =
          tileDimensions.height > 1u
            ? 0.5f -
                (static_cast<float>(tileTop) +
                 0.5f * static_cast<float>(tileDimensions.height - 1u)) /
                  static_cast<float>(verticalDenominator)
            : 0.5f - static_cast<float>(tileTop) / static_cast<float>(verticalDenominator) -
                0.5f * verticalRatio;

        auto const horizontalOffset = request.frustum.horizontalScale * horizontalCenter;
        auto const verticalOffset = request.frustum.verticalScale * verticalCenter;
        for (std::size_t axis = 0u; axis < 3u; ++axis)
        {
            auto const offset =
              request.camera.rightDirection[axis] * horizontalOffset +
              request.camera.upDirection[axis] * verticalOffset;
            if (request.camera.projection == compute::ProjectionMode::Orthographic)
            {
                request.camera.eyePosition[axis] += offset;
            }
            else
            {
                request.camera.forwardDirection[axis] += offset;
            }
        }

        request.frustum.horizontalScale *= horizontalRatio;
        request.frustum.verticalScale *= verticalRatio;
        request.viewport = {.width = tileDimensions.width,
                            .height = tileDimensions.height,
                            .firstRow = 0u,
                            .endRow = tileDimensions.height};
        if (!request.isValid())
        {
            throw std::invalid_argument("Viewport image tile render request is invalid");
        }
        return request;
    }

    void writeViewportImagePng(compute::RenderFrame const & frame,
                               ViewportImageDimensions const outputDimensions,
                               std::filesystem::path const & outputPath,
                               ViewportImageCancellationPredicate shouldCancel,
                               ViewportImageProgressCallback reportProgress)
    {
        encodeFrameToPng(
          frame, outputDimensions, outputPath, shouldCancel, reportProgress);
    }

#if defined(GLADIUS_ENABLE_OPENCL)
    void exportViewportImageOpenCL(gladius::SharedRenderSession session,
                                   compute::RenderRequest request,
                                   ViewportImageDimensions const outputDimensions,
                                   std::filesystem::path outputPath,
                                   ViewportImageCancellationPredicate shouldCancel,
                                   ViewportImageProgressCallback reportProgress)
    {
        if (!session)
        {
            throw std::invalid_argument("OpenCL viewport export requires a render session");
        }
        if (!request.isValid() || !isValidViewportImageDimensions(outputDimensions))
        {
            throw std::invalid_argument("OpenCL viewport export request is invalid");
        }
        if (isCancelled(shouldCancel))
        {
            throw MeshExportCancelled{};
        }

        report(reportProgress, 0.02, "Preparing OpenCL render");
        compute::OpenCLComputeRenderer renderer{std::move(session)};
        if (!renderer.isAvailable())
        {
            throw std::runtime_error("OpenCL viewport renderer is unavailable");
        }

        auto submission = renderer.submitFrame(std::move(request));
        report(reportProgress, 0.05, "Rendering supersampled viewport");
        auto status = submission->getStatus();
        bool cancellationRequested = false;
        while (status == compute::RenderSubmissionStatus::Pending)
        {
            if (isCancelled(shouldCancel) && !cancellationRequested)
            {
                cancellationRequested = true;
                submission->requestCancellation();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            status = submission->getStatus();
        }

        if (cancellationRequested || status == compute::RenderSubmissionStatus::Cancelled ||
            isCancelled(shouldCancel))
        {
            throw MeshExportCancelled{};
        }
        if (status != compute::RenderSubmissionStatus::Succeeded)
        {
            auto const error = submission->getErrorMessage();
            throw std::runtime_error(error.empty() ? "OpenCL viewport render failed"
                                                   : "OpenCL viewport render failed: " + error);
        }

        auto frame = submission->takeFrame();
        if (!frame.has_value())
        {
            throw std::runtime_error("OpenCL viewport render returned no image data");
        }
        report(reportProgress, 0.65, "Downsampling and encoding PNG");
        encodeFrameToPng(*frame, outputDimensions, outputPath, shouldCancel, reportProgress);
    }
#endif

#if defined(GLADIUS_ENABLE_WEBGPU)
    compute::AsyncTask<void> exportViewportImageWebGPUAsync(
      compute::RenderBackendSession * session,
      compute::RenderRequest request,
      ViewportImageDimensions const outputDimensions,
      std::filesystem::path outputPath,
      ViewportImageCancellationPredicate shouldCancel,
      ViewportImageProgressCallback reportProgress)
    {
        if (session == nullptr || !session->isAvailable() || !session->hasMaterializedScene())
        {
            throw std::runtime_error("WebGPU viewport renderer has no available scene");
        }
        if (!request.isValid() || !isValidViewportImageDimensions(outputDimensions))
        {
            throw std::invalid_argument("WebGPU viewport export request is invalid");
        }
        if (outputPath.empty())
        {
            throw std::invalid_argument("Viewport image export requires an output path");
        }

        report(reportProgress, 0.01, "Preparing WebGPU render");
        std::vector<std::uint32_t> pixels(request.viewport.pixelCount());
        auto const width = request.viewport.width;
        auto const height = request.viewport.height;
        auto const tiles = makeViewportImageTileLayout({width, height});
        auto const totalPixels = static_cast<std::size_t>(width) * height;
        std::size_t completedPixels = 0u;

        for (auto const & tile : tiles)
        {
            auto const currentTileWidth = tile.dimensions.width;
            auto const currentTileHeight = tile.dimensions.height;
            auto tileRequest = makeViewportImageTileRenderRequest(
              request, tile.left, tile.top, tile.dimensions);
            auto const rowsPerBand =
              std::max(1u, VIEWPORT_IMAGE_DISPATCH_PIXEL_BUDGET / currentTileWidth);

            for (std::uint32_t firstRow = 0u; firstRow < currentTileHeight;)
            {
                if (isCancelled(shouldCancel))
                {
                    throw MeshExportCancelled{};
                }

                auto bandRequest = tileRequest;
                auto const endRow = std::min(currentTileHeight, firstRow + rowsPerBand);
                bandRequest.viewport.firstRow = firstRow;
                bandRequest.viewport.endRow = endRow;

                auto submission = session->submitFrame(std::move(bandRequest));
                bool cancellationRequested = false;
                auto status = submission->getStatus();
                while (status == compute::RenderSubmissionStatus::Pending)
                {
                    if (isCancelled(shouldCancel) && !cancellationRequested)
                    {
                        cancellationRequested = true;
                        submission->requestCancellation();
                    }
                    submission->progress();
                    status = submission->getStatus();
                    if (status == compute::RenderSubmissionStatus::Pending)
                    {
                        co_await compute::AsyncYield{};
                    }
                }

                if (cancellationRequested || status == compute::RenderSubmissionStatus::Cancelled ||
                    isCancelled(shouldCancel))
                {
                    throw MeshExportCancelled{};
                }
                if (status != compute::RenderSubmissionStatus::Succeeded)
                {
                    auto const error = submission->getErrorMessage();
                    throw std::runtime_error(error.empty() ? "WebGPU viewport render failed"
                                                           : "WebGPU viewport render failed: " + error);
                }

                auto frame = submission->takeFrame();
                if (!frame.has_value() || !frame->isValid() ||
                    frame->width != currentTileWidth || frame->height != currentTileHeight ||
                    frame->firstRow != firstRow || frame->endRow != endRow ||
                    frame->gpuOutputHandle != nullptr)
                {
                    throw std::runtime_error("WebGPU viewport render returned an invalid row band");
                }
                for (std::uint32_t row = firstRow; row < endRow; ++row)
                {
                    auto const sourceOffset =
                      static_cast<std::size_t>(row - firstRow) * currentTileWidth;
                    auto const destinationOffset =
                      static_cast<std::size_t>(tile.top + row) * width + tile.left;
                    std::copy_n(frame->pixels.data() + sourceOffset,
                                currentTileWidth,
                                pixels.data() + destinationOffset);
                }

                completedPixels +=
                  static_cast<std::size_t>(currentTileWidth) * (endRow - firstRow);
                auto const fraction =
                  static_cast<double>(completedPixels) / static_cast<double>(totalPixels);
                report(reportProgress, 0.02 + 0.62 * fraction, "Rendering supersampled viewport");
                firstRow = endRow;
                co_await compute::AsyncYield{};
            }
        }

        compute::RenderFrame frame{.width = width,
                                   .height = height,
                                   .firstRow = 0u,
                                   .endRow = height,
                                   .freshness = request.freshness,
                                   .pixels = std::move(pixels)};
        co_await encodeFrameToPngAsync(std::move(frame),
                                       outputDimensions,
                                       std::move(outputPath),
                                       std::move(shouldCancel),
                                       std::move(reportProgress));
    }
#endif
}
