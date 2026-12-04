#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace gladius
{
    /**
     * @brief Aggregated timings and ray-march counters for one benchmark configuration.
     *
     * @details Field names and units match the schemaVersion 1 samples written by
     *          `tests/unittests/WebGPURayMarchPerf_tests.cpp`, so `scripts/bench_compare.py`
     *          can compare a browser run against a native baseline. The extra throughput
     *          fields exist because browser builds cannot use GPU timestamp queries.
     */
    struct BenchSample
    {
        std::string model;
        std::uint32_t resolution{};
        /// Resolution actually framed: @ref resolution scaled by the quality tier's render scale.
        std::uint32_t framedResolution{};
        std::uint32_t iterations{};
        /// End-to-end latency from request to delivered frame; what the user experiences.
        double medianWallMs{};
        double p5WallMs{};
        double p95WallMs{};
        double minWallMs{};
        double maxWallMs{};
        /// GPU queue time from submission until the queue signalled work completion.
        double medianWorkDoneMs{};
        double medianGpuMs{};
        std::uint64_t totalRays{};
        std::uint64_t totalSteps{};
        std::uint64_t totalHits{};
        std::uint64_t shadowTaps{};
        std::uint64_t aoTaps{};
        std::uint64_t refinementTaps{};
        /// How the model bounds used for framing were obtained ("probe" or "fallback").
        std::string boundsSource;
    };

    /// @brief Everything a report needs to be attributable to one device and one run recipe.
    struct BenchRunInfo
    {
        std::string userAgent;
        std::string deviceDescription;
        std::string backend;
        std::string adapterType;
        std::string vendor;
        std::string architecture;
        std::string device;
        std::string description;
        std::uint32_t maxTextureDimension3D{};
        std::uint32_t maxComputeInvocationsPerWorkgroup{};
        std::uint32_t maxComputeWorkgroupsPerDimension{};
        std::uint64_t maxStorageBufferBindingSize{};
        std::uint64_t maxBufferSize{};
        std::uint32_t subgroupMinSize{};
        std::uint32_t subgroupMaxSize{};
        bool adapterInfoAvailable{};
        bool gpuTimestampsAvailable{};
        bool float32Filterable{};
        /// @brief Device facts the quality tier was derived from, as one readable line.
        std::string deviceProfile;

        std::uint32_t renderFlags{};
        std::uint32_t maxRaySteps{};
        std::uint32_t previewMaxRaySteps{};
        std::uint32_t warmupFrames{};
        float quality{1.0f};
        float maxTravelDistanceMm{};
        std::string workgroupShape;
        bool lowQualityPath{};
        bool skipCpuReadback{};

        /// @brief Requested quality tier selection: auto, low, medium or high.
        std::string qualityTierSelection;
        /// @brief Tier the run actually used: low, medium or high.
        std::string qualityTier;
        /// @brief Tier render scale; samples are framed at resolution * this scale.
        float tierRenderScaleFactor{1.0f};
        /// @brief Tier preview scale, recorded for completeness (benchmarked frames are settled).
        float tierPreviewScaleFactor{1.0f};
        /// @brief Row-band pixel count the tier asks the browser path to dispatch at a time.
        std::uint32_t tierBrowserDispatchPixels{};
        /// @brief Precomputed-SDF grid edge the tier asks for; 0 keeps the shipped heuristic.
        std::uint32_t tierPrebakeGridSize{};
        /// @brief Largest frame area the tier allows.
        std::uint32_t tierMaxFramePixels{};

        std::vector<std::string> notes;
    };

    /**
     * @brief Renders the report as a schemaVersion 1 JSON document.
     * @param error Optional failure reason; emitted as `error` when the run stopped early.
     */
    [[nodiscard]] std::string buildBenchmarkReport(std::vector<BenchSample> const & samples,
                                                   BenchRunInfo const & runInfo,
                                                   std::string const & error);

    /// @brief Writes the report into the browser virtual filesystem; false when it cannot.
    bool writeBenchmarkReport(std::filesystem::path const & filePath, std::string const & reportJson);

    /// @brief Percentile of an already sorted sample list, matching the native comparator.
    [[nodiscard]] double benchmarkPercentile(std::vector<double> const & sortedValues, double fraction);

    /**
     * @brief Device independent ray-march throughput of a sample, in shader steps per second.
     *
     * @details Browser builds have no timestamp queries, and `medianWallMs` also contains the
     *          scheduling gap between the submission and the turn that observes its completion,
     *          which grows when the tab is not in the foreground. The queue lifetime
     *          (`medianWorkDoneMs`) excludes that gap, so it is the basis for the cross-device
     *          figure; wall time is the fallback when it is missing.
     */
    [[nodiscard]] double benchmarkStepsPerSecond(BenchSample const & sample);
}
