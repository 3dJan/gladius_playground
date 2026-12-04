#include "WebBenchmarkReport.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>

namespace gladius
{
    double benchmarkPercentile(std::vector<double> const & sortedValues, double const fraction)
    {
        if (sortedValues.empty())
        {
            return 0.0;
        }
        auto const last = static_cast<double>(sortedValues.size() - 1u);
        auto const index = static_cast<std::size_t>(std::clamp(fraction * last, 0.0, last));
        return sortedValues[index];
    }

    namespace
    {
        [[nodiscard]] nlohmann::json toJson(BenchSample const & sample)
        {
            auto const rays = static_cast<double>(sample.totalRays);
            auto const safeRays = rays > 0.0 ? rays : 0.0;
            auto json = nlohmann::json {
              { "model", sample.model },
              { "resolution", sample.resolution },
              { "framedResolution", sample.framedResolution != 0u ? sample.framedResolution : sample.resolution },
              { "iterations", sample.iterations },
              { "medianWallMs", sample.medianWallMs },
              { "p5WallMs", sample.p5WallMs },
              { "p95WallMs", sample.p95WallMs },
              { "minWallMs", sample.minWallMs },
              { "maxWallMs", sample.maxWallMs },
              { "medianWorkDoneMs", sample.medianWorkDoneMs },
              { "medianGpuMs", sample.medianGpuMs },
              { "totalRays", sample.totalRays },
              { "totalSteps", sample.totalSteps },
              { "totalHits", sample.totalHits },
              { "shadowTaps", sample.shadowTaps },
              { "aoTaps", sample.aoTaps },
              { "refinementTaps", sample.refinementTaps },
              { "stepsPerRay", safeRays > 0.0 ? static_cast<double>(sample.totalSteps) / safeRays : 0.0 },
              { "hitsPerRay", safeRays > 0.0 ? static_cast<double>(sample.totalHits) / safeRays : 0.0 },
            };
            // Additive fields are ignored by scripts/bench_compare.py, which keeps native
            // baselines valid.
            json["stepsPerSecond"] = benchmarkStepsPerSecond(sample);
            json["hitFraction"] = safeRays > 0.0 ? static_cast<double>(sample.totalHits) / safeRays : 0.0;
            if (!sample.boundsSource.empty())
            {
                json["boundsSource"] = sample.boundsSource;
            }
            return json;
        }

        [[nodiscard]] nlohmann::json toJson(BenchRunInfo const & runInfo)
        {
            return nlohmann::json {
              { "userAgent", runInfo.userAgent },
              { "deviceDescription", runInfo.deviceDescription },
              { "backend", runInfo.backend },
              { "adapterType", runInfo.adapterType },
              { "vendor", runInfo.vendor },
              { "architecture", runInfo.architecture },
              { "device", runInfo.device },
              { "description", runInfo.description },
              { "adapterInfoAvailable", runInfo.adapterInfoAvailable },
              { "gpuTimestampsAvailable", runInfo.gpuTimestampsAvailable },
              { "float32Filterable", runInfo.float32Filterable },
              { "maxTextureDimension3D", runInfo.maxTextureDimension3D },
              { "maxComputeInvocationsPerWorkgroup", runInfo.maxComputeInvocationsPerWorkgroup },
              { "maxComputeWorkgroupsPerDimension", runInfo.maxComputeWorkgroupsPerDimension },
              { "maxStorageBufferBindingSize", runInfo.maxStorageBufferBindingSize },
              { "maxBufferSize", runInfo.maxBufferSize },
              { "subgroupMinSize", runInfo.subgroupMinSize },
              { "subgroupMaxSize", runInfo.subgroupMaxSize },
              { "renderFlags", runInfo.renderFlags },
              { "maxRaySteps", runInfo.maxRaySteps },
              { "previewMaxRaySteps", runInfo.previewMaxRaySteps },
              { "warmupFrames", runInfo.warmupFrames },
              { "quality", runInfo.quality },
              { "maxTravelDistanceMm", runInfo.maxTravelDistanceMm },
              { "workgroupShape", runInfo.workgroupShape },
              { "lowQualityPath", runInfo.lowQualityPath },
              { "skipCpuReadback", runInfo.skipCpuReadback },
              { "qualityTierSelection", runInfo.qualityTierSelection },
              { "qualityTier", runInfo.qualityTier },
              { "tierRenderScaleFactor", runInfo.tierRenderScaleFactor },
              { "tierPreviewScaleFactor", runInfo.tierPreviewScaleFactor },
              { "tierBrowserDispatchPixels", runInfo.tierBrowserDispatchPixels },
              { "tierPrebakeGridSize", runInfo.tierPrebakeGridSize },
              { "tierMaxFramePixels", runInfo.tierMaxFramePixels },
              { "deviceProfile", runInfo.deviceProfile },
              { "notes", runInfo.notes },
            };
        }
    }

    std::string buildBenchmarkReport(std::vector<BenchSample> const & samples,
                                     BenchRunInfo const & runInfo,
                                     std::string const & error)
    {
        nlohmann::json report {
          { "schemaVersion", 1 },
          { "device", toJson(runInfo) },
          { "samples", nlohmann::json::array() },
        };
        for (auto const & sample : samples)
        {
            report["samples"].push_back(toJson(sample));
        }
        if (!error.empty())
        {
            report["error"] = error;
        }
        return report.dump(2);
    }

    double benchmarkStepsPerSecond(BenchSample const & sample)
    {
        auto const basisMs = sample.medianWorkDoneMs > 0.0 ? sample.medianWorkDoneMs : sample.medianWallMs;
        if (basisMs <= 0.0)
        {
            return 0.0;
        }
        return static_cast<double>(sample.totalSteps) / (basisMs / 1000.0);
    }

    bool writeBenchmarkReport(std::filesystem::path const & filePath, std::string const & reportJson)
    {
        std::error_code error {};
        if (!filePath.parent_path().empty())
        {
            std::filesystem::create_directories(filePath.parent_path(), error);
        }
        std::ofstream out { filePath, std::ios::binary };
        if (!out)
        {
            return false;
        }
        out << reportJson << '\n';
        return static_cast<bool>(out);
    }
}
