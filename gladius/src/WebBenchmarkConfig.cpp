#if defined(__EMSCRIPTEN__) && defined(GLADIUS_ENABLE_WEBGPU)

#include "WebBenchmarkConfig.h"

#include "FileSystemUtils.h"

#include <nlohmann/json.hpp>

#include <emscripten.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace gladius
{
    namespace
    {
        constexpr char const * EXAMPLES_SUBDIRECTORY = "implicit";

        /// @brief Caps a square frame into the tier's pixel budget, as the app's coordinator does.
        [[nodiscard]] std::uint32_t fitResolutionToTierBudget(const std::uint32_t resolution,
                                                              const std::uint32_t maxPixels)
        {
            if (maxPixels == 0u || static_cast<std::uint64_t>(resolution) * resolution <= maxPixels)
            {
                return resolution;
            }
            auto width = std::uint32_t {};
            auto height = std::uint32_t {};
            if (!compute::fitViewportToPixelBudget(resolution, resolution, maxPixels, width, height))
            {
                return 1;
            }
            return std::min(width, height);
        }

        [[nodiscard]] std::uint32_t readUint(nlohmann::json const & config,
                                             char const * key,
                                             std::uint32_t fallback)
        {
            return config.contains(key) && config[key].is_number() ? config[key].get<std::uint32_t>()
                                                                   : fallback;
        }

        [[nodiscard]] float readFloat(nlohmann::json const & config, char const * key, float fallback)
        {
            return config.contains(key) && config[key].is_number() ? config[key].get<float>() : fallback;
        }

        [[nodiscard]] std::string readString(nlohmann::json const & config,
                                             char const * key,
                                             std::string fallback)
        {
            return config.contains(key) && config[key].is_string() ? config[key].get<std::string>()
                                                                   : std::move(fallback);
        }

        template <typename Type>
        [[nodiscard]] std::vector<Type> readArray(nlohmann::json const & config, char const * key);

        template <>
        std::vector<std::string> readArray<std::string>(nlohmann::json const & config, char const * key)
        {
            std::vector<std::string> result;
            if (config.contains(key) && config[key].is_array())
            {
                for (auto const & entry : config[key])
                {
                    if (entry.is_string())
                    {
                        result.push_back(entry.get<std::string>());
                    }
                }
            }
            return result;
        }

        template <>
        std::vector<std::uint32_t> readArray<std::uint32_t>(nlohmann::json const & config, char const * key)
        {
            std::vector<std::uint32_t> result;
            if (config.contains(key) && config[key].is_array())
            {
                for (auto const & entry : config[key])
                {
                    if (entry.is_number())
                    {
                        result.push_back(entry.get<std::uint32_t>());
                    }
                }
            }
            return result;
        }

        /// @brief Accepts an absolute path, an examples-relative path, or a bare model name.
        [[nodiscard]] std::filesystem::path resolveModelPath(std::string const & model,
                                                             std::filesystem::path const & implicitRoot)
        {
            auto path = std::filesystem::path { model };
            if (path.is_absolute() || std::filesystem::is_regular_file(path))
            {
                return path;
            }

            auto withExtension = [](std::filesystem::path candidate)
            {
                if (!candidate.has_extension())
                {
                    candidate += ".3mf";
                }
                return candidate;
            };

            auto candidate = withExtension(implicitRoot / path);
            if (std::filesystem::is_regular_file(candidate))
            {
                return candidate;
            }
            return withExtension(std::filesystem::path { getAppDir() } / "examples" / path);
        }
    }

    std::optional<WebBenchRequest> parseWebBenchRequest(std::string const & runJson, std::string & error)
    {
        auto const config = nlohmann::json::parse(runJson, nullptr, false);
        if (config.is_discarded())
        {
            error = "the benchmark request is not valid JSON";
            return std::nullopt;
        }

        WebBenchRequest request;
        request.models = readArray<std::string>(config, "models");
        request.resolutions = readArray<std::uint32_t>(config, "resolutions");
        request.iterations = readUint(config, "iterations", 5u);
        request.warmupFrames = readUint(config, "warmup", 2u);
        request.quality = readFloat(config, "quality", -1.0f);
        request.lowQualityPath = readUint(config, "lowQuality", 0u) != 0u;
        request.tier = readString(config, "tier", "");
        request.renderFlags = readUint(config, "renderFlags", 0u);
        request.maxRaySteps = readUint(config, "maxRaySteps", 0u);
        request.reportDirectory = readString(config, "reportDir", "/gladius/web-bench");
        request.reportName = readString(config, "reportName", "gladius-web-bench.json");
        if (request.resolutions.empty())
        {
            request.resolutions = {256u, 512u, 1024u};
        }
        return request;
    }

    std::vector<WebBenchConfiguration>
    buildWebBenchConfigurations(WebBenchRequest const & request,
                                compute::QualityTierSettings const & tierSettings,
                                std::vector<std::string> & notes)
    {
        auto const examplesRoot = std::filesystem::path { getAppDir() } / "examples";
        auto const implicitRoot = examplesRoot / EXAMPLES_SUBDIRECTORY;
        (void) syncEmbeddedExamples(examplesRoot);

        std::vector<std::filesystem::path> paths;
        if (request.models.empty())
        {
            std::error_code error {};
            if (std::filesystem::is_directory(implicitRoot, error))
            {
                for (auto const & entry : std::filesystem::directory_iterator { implicitRoot })
                {
                    if (entry.is_regular_file() && entry.path().extension() == ".3mf")
                    {
                        paths.push_back(entry.path());
                    }
                }
            }
            std::sort(paths.begin(), paths.end());
        }
        else
        {
            for (auto const & model : request.models)
            {
                paths.push_back(resolveModelPath(model, implicitRoot));
            }
        }

        std::vector<WebBenchConfiguration> configurations;
        for (auto const & path : paths)
        {
            if (!std::filesystem::is_regular_file(path))
            {
                notes.push_back("model not found: " + path.string());
                continue;
            }
            for (auto const resolution : request.resolutions)
            {
                configurations.push_back(WebBenchConfiguration {
                  .path = path,
                  .model = path.filename().string(),
                  .resolution = resolution,
                  .framedResolution = fitResolutionToTierBudget(
                    tierScaledResolution(resolution, tierSettings.renderScaleFactor),
                    tierSettings.maxFramePixels),
                  .iterations = request.iterations });
            }
        }
        return configurations;
    }


    uint32_t tierScaledResolution(const uint32_t resolution, const float renderScaleFactor)
    {
        if (!std::isfinite(renderScaleFactor) || renderScaleFactor >= 1.0f)
        {
            return resolution;
        }
        if (renderScaleFactor <= 0.0f)
        {
            return 1;
        }
        return std::max(1u, static_cast<uint32_t>(static_cast<float>(resolution) * renderScaleFactor + 0.5f));
    }

    char const * webBenchAdapterTypeName(wgpu::AdapterType const type) noexcept
    {
        switch (type)
        {
        case wgpu::AdapterType::DiscreteGPU:
            return "discrete";
        case wgpu::AdapterType::IntegratedGPU:
            return "integrated";
        case wgpu::AdapterType::CPU:
            return "cpu";
        case wgpu::AdapterType::Unknown:
            break;
        }
        return "unknown";
    }

    char const * webBenchBackendTypeName(wgpu::BackendType const type) noexcept
    {
        switch (type)
        {
        case wgpu::BackendType::WebGPU:
            return "webgpu";
        case wgpu::BackendType::D3D11:
            return "d3d11";
        case wgpu::BackendType::D3D12:
            return "d3d12";
        case wgpu::BackendType::Metal:
            return "metal";
        case wgpu::BackendType::Vulkan:
            return "vulkan";
        case wgpu::BackendType::OpenGLES:
            return "opengles";
        case wgpu::BackendType::OpenGL:
            return "opengl";
        case wgpu::BackendType::Null:
            return "null";
        case wgpu::BackendType::Undefined:
            break;
        }
        return "undefined";
    }

    std::string readWebBenchUserAgent()
    {
        auto const * raw = reinterpret_cast<char const *>(EM_ASM_PTR(
          {
              var bytes = new TextEncoder().encode(String(navigator.userAgent));
              var ptr = _malloc(bytes.length + 1);
              HEAPU8.set(bytes, ptr);
              HEAPU8[ptr + bytes.length] = 0;
              return ptr;
          }));
        if (raw == nullptr)
        {
            return {};
        }
        std::string const result { raw };
        std::free(const_cast<char *>(raw));
        return result;
    }
}

#endif
