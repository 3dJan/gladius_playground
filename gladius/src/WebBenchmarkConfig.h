#pragma once

#if defined(__EMSCRIPTEN__) && defined(GLADIUS_ENABLE_WEBGPU)

#include "compute/RenderQualityTier.h"
#include "webgpu/WebGPUDeviceCapabilities.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace gladius
{
    /**
     * @brief Benchmark request the HTML shell builds from the page's query parameters.
     *
     * @details The shell owns URL parsing so the runner stays independent of the browser API;
     *          the request arrives as one JSON string at the exported entry point.
     */
    struct WebBenchRequest
    {
        std::vector<std::string> models;
        std::vector<std::uint32_t> resolutions;
        std::uint32_t iterations{};
        std::uint32_t warmupFrames{};
        /// Negative when `quality` was not requested, which keeps the selected render path's value.
        float quality{-1.0f};
        bool lowQualityPath{};
        /**
         * @brief Quality tier requested by `?tier=`; empty or unknown means `auto`.
         * @details Resolved with `compute::qualityTierSelectionFromString`, so the harness and the
         *          app's own device-quality setting share one spelling.
         */
        std::string tier;
        std::uint32_t renderFlags{};
        std::uint32_t maxRaySteps{};
        std::string reportDirectory;
        std::string reportName;
    };

    /// @brief Parses the shell's JSON; nullopt plus @p error when the request is unusable.
    [[nodiscard]] std::optional<WebBenchRequest> parseWebBenchRequest(std::string const & runJson,
                                                                     std::string & error);

    /// @brief One measured configuration: one packaged model at one frame size.
    struct WebBenchConfiguration
    {
        std::filesystem::path path;
        std::string model;
        /// @brief Resolution requested by the query; also the resolution samples are normalized to.
        std::uint32_t resolution{};
        /**
         * @brief Resolution actually framed: @ref resolution scaled by the tier's render scale.
         * @details A quality tier lowers the resolution the app submits; a benchmark that ignored
         *          that would time every tier at the same pixel count. Samples stay comparable
         *          across tiers because their throughput is normalized back to @ref resolution.
         */
        std::uint32_t framedResolution{};
        std::uint32_t iterations{};
    };

    /**
     * @brief Expands a request into configurations from the CMRC-packaged example documents.
     * @param tierSettings Budgets of the resolved quality tier; they size the framed resolution.
     * @param notes Receives human readable notes about models that could not be resolved.
     */
    [[nodiscard]] std::vector<WebBenchConfiguration>
    buildWebBenchConfigurations(WebBenchRequest const & request,
                                compute::QualityTierSettings const & tierSettings,
                                std::vector<std::string> & notes);

    /// @brief @p resolution scaled by a tier's render scale, clamped to at least one pixel.
    [[nodiscard]] uint32_t tierScaledResolution(uint32_t resolution, float renderScaleFactor);

    /// @brief Stable device-independent names for the adapter enums recorded in the report.
    [[nodiscard]] char const * webBenchAdapterTypeName(wgpu::AdapterType type) noexcept;
    [[nodiscard]] char const * webBenchBackendTypeName(wgpu::BackendType type) noexcept;

    /// @brief The browser's `navigator.userAgent`, the only host identity a page can read itself.
    [[nodiscard]] std::string readWebBenchUserAgent();
}

#endif
