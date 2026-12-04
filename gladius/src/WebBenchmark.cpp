#if defined(__EMSCRIPTEN__) && defined(GLADIUS_ENABLE_WEBGPU)

#include "WebBenchmark.h"
#include "WebBenchmarkConfig.h"
#include "WebBenchmarkReport.h"
#include "WebBenchmarkScene.h"

#include "compute/RenderQualityTier.h"
#include "webgpu/WebGPUComputeContext.h"
#include "webgpu/WebGPUDeviceCapabilities.h"

#include <emscripten.h>
#include <emscripten/html5.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace gladius
{
    /**
     * @brief Frame-paced state machine that runs the benchmark corpus inside the browser.
     *
     * @details Browsers cannot block, so the pump runs one state-machine transition per JS turn
     *          (`emscripten_async_call`) and polls the poll-only submission API; `wait()` returns
     *          immediately under Emscripten. The UI main loop is paused while frames are measured
     *          so the reported wall time is the render itself rather than ImGui plus render.
     */
    class WebBenchmark::Impl
    {
      public:
        bool start(std::string const & runJson)
        {
            if (m_running)
            {
                return false;
            }

            m_samples.clear();
            m_configurations.clear();
            m_notes.clear();
            m_reportJson.clear();
            m_error.clear();
            m_configIndex = 0u;
            m_frameIndex = 0u;
            m_phase = Phase::WaitingForDevice;

            std::optional<WebBenchRequest> request = parseWebBenchRequest(runJson, m_error);
            if (!request.has_value())
            {
                publish("Benchmark failed: " + m_error);
                finish();
                return false;
            }

            m_reportDirectory = request->reportDirectory;
            m_reportName = request->reportName;
            m_request = request;

            // Only the settings the quality tier cannot change are chosen here. The tier itself is
            // resolved once the device has answered, because `auto` derives it from the adapter.
            m_settings = request->lowQualityPath ? createWebBenchLqSettings() : createWebBenchHqSettings();
            if (request->quality >= 0.0f)
            {
                m_settings.quality = request->quality;
            }
            m_runInfo.quality = m_settings.quality;
            m_runInfo.warmupFrames = request->warmupFrames;
            m_runInfo.maxTravelDistanceMm = m_settings.maxTravelDistance;
            m_runInfo.workgroupShape = m_settings.workgroupShape.toString();
            m_runInfo.lowQualityPath = request->lowQualityPath;

            m_context = std::make_shared<webgpu::WebGPUComputeContext>();

            m_running = true;
            publish("Benchmark requested; waiting for the GPU device.");
            emscripten_async_call(&Impl::onJsTurn, this, 0);
            return true;
        }

        void tick()
        {
            if (!m_running)
            {
                return;
            }

            // One transition per JS turn: the WebGPU completion callbacks are delivered by the event
            // loop, so a tight polling loop would starve them and every measured completion would be
            // stamped when the polling loop happened to yield instead of when the work finished.
            try
            {
                step();
            }
            catch (std::exception const & exception)
            {
                m_error = exception.what();
                publish("Benchmark stopped: " + m_error);
                finish();
                return;
            }

            if (m_running)
            {
                emscripten_async_call(&Impl::onJsTurn, this, 0);
            }
        }

        [[nodiscard]] bool isRunning() const noexcept
        {
            return m_running;
        }

        [[nodiscard]] std::string const & getReportJson() const noexcept
        {
            return m_reportJson;
        }

        [[nodiscard]] std::string getProgressLine() const
        {
            return m_progress;
        }

        [[nodiscard]] std::string getReportPath() const
        {
            return m_reportDirectory.empty() ? std::string {} : m_reportDirectory + '/' + m_reportName;
        }

      private:
        using Clock = std::chrono::steady_clock;

        enum class Phase
        {
            WaitingForDevice,
            PreparingScene,
            WaitingForBounds,
            Warmup,
            Timed,
            Instrumented,
        };

        /// @brief Runs one state-machine transition; true when a submission completed.
        bool step()
        {
            switch (m_phase)
            {
            case Phase::WaitingForDevice:
                if (!m_context->completeDeviceInitialization())
                {
                    if (!m_context->isInitializing())
                    {
                        throw std::runtime_error("WebGPU unavailable: " + m_context->getErrorMessage());
                    }
                    return false;
                }
                collectDeviceInfo();
                if (!resolveQualityTier())
                {
                    return false;
                }
                m_configurations = buildWebBenchConfigurations(*m_request, mTierSettings, m_notes);
                if (m_configurations.empty())
                {
                    throw std::runtime_error("no benchmark model was found under /gladius/examples/implicit");
                }
                publish("Benchmark queued: " + std::to_string(m_configurations.size()) + " configurations.");
                m_phase = Phase::PreparingScene;
                return true;
            case Phase::PreparingScene:
                return prepareScene();
            case Phase::WaitingForBounds:
                return pumpBounds();
            case Phase::Warmup:
            case Phase::Timed:
            case Phase::Instrumented:
                return runFrame();
            }
            return false;
        }

        bool prepareScene()
        {
            auto const & configuration = current();
            m_scene = std::make_unique<WebBenchmarkScene>(m_context);
            m_scene->load(configuration.path);
            m_bounds = m_scene->submitBoundsProbe();
            if (!m_bounds)
            {
                m_notes.push_back(configuration.model + " has no bounds service; using default bounds");
                startConfiguration();
                return true;
            }
            m_phase = Phase::WaitingForBounds;
            return true;
        }

        bool pumpBounds()
        {
            m_bounds->progress();
            auto const status = m_bounds->getStatus();
            if (status == compute::BoundsSubmissionStatus::Pending)
            {
                return false;
            }
            auto const result = m_bounds->takeResult();
            if (result.has_value() && result->isUsable() && result->modelBounds.has_value())
            {
                m_scene->applyBoundsResult(*result);
            }
            else
            {
                // The probe fails the same way for every model, so only the first occurrence is
                // recorded; the sample's `boundsSource` says which bounds a frame actually used.
                auto const failure = describeBoundsFailure(result, *m_bounds);
                if (!containsUnusableBoundsNote())
                {
                    m_notes.push_back("bounds probe unusable (" + failure
                                      + "), using default bounds; first model: " + current().model);
                }
            }
            m_bounds.reset();
            startConfiguration();
            return true;
        }

        /// @brief True when an unusable-bounds note has already been recorded.
        [[nodiscard]] bool containsUnusableBoundsNote() const
        {
            return std::any_of(m_notes.begin(), m_notes.end(), [](std::string const & note)
                               { return note.rfind("bounds probe unusable (", 0) == 0; });
        }

        /// @brief Machine readable reason for a bounds probe that did not yield usable bounds.
        [[nodiscard]] static std::string describeBoundsFailure(std::optional<compute::BoundsResult> const & result,
                                                               compute::IBoundsSubmission & submission)
        {
            if (result.has_value())
            {
                auto reason = std::string { compute::toString(result->status) };
                if (result->errorCode != compute::BoundsErrorCode::None)
                {
                    reason += ", " + std::string { compute::toString(result->errorCode) };
                }
                if (!result->diagnostics.message.empty())
                {
                    reason += ": " + result->diagnostics.message;
                }
                return reason;
            }
            return submission.getErrorMessage().empty() ? "no result"
                                                        : submission.getErrorMessage();
        }

        bool runFrame()
        {
            if (!m_submission)
            {
                auto const & configuration = current();
                bool const instrumented = m_phase == Phase::Instrumented;
                auto const framed = configuration.framedResolution != 0u
                                      ? configuration.framedResolution
                                      : configuration.resolution;
                m_submission = m_scene->submitFrame(framed,
                                                   framed,
                                                   m_settings,
                                                   !instrumented,
                                                   instrumented);
                if (!m_submission)
                {
                    throw std::runtime_error("The renderer refused the frame for " + configurationName());
                }
                m_frameStartedAt = Clock::now();
                pauseUiLoop();
                return false;
            }

            m_submission->progress();
            auto const status = m_submission->getStatus();
            if (status == compute::RenderSubmissionStatus::Pending)
            {
                return false;
            }
            if (status != compute::RenderSubmissionStatus::Succeeded)
            {
                throw std::runtime_error("Frame failed for " + configurationName() + ": "
                                         + m_submission->getErrorMessage());
            }

            auto const wallMs = elapsedMs(Clock::now() - m_frameStartedAt);
            if (m_phase == Phase::Warmup)
            {
                m_submission.reset();
                if (++m_frameIndex >= m_runInfo.warmupFrames)
                {
                    m_frameIndex = 0u;
                    m_phase = Phase::Timed;
                }
                return true;
            }

            if (m_phase == Phase::Timed)
            {
                m_wallTimes.push_back(wallMs);
                if (auto const timing = m_submission->getFrameTiming(); timing.has_value())
                {
                    m_workDoneTimes.push_back(timing->submitToWorkDoneMs);
                    if (timing->gpuTimestampsAvailable)
                    {
                        m_gpuTimes.push_back(timing->gpuPassMs);
                    }
                }
                m_submission.reset();
                if (++m_frameIndex >= current().iterations)
                {
                    m_frameIndex = 0u;
                    m_phase = Phase::Instrumented;
                }
                return true;
            }

            if (auto const metrics = m_submission->getFrameMetrics(); metrics.has_value())
            {
                m_sample.totalRays = metrics->totalRays;
                m_sample.totalSteps = metrics->totalSteps;
                m_sample.totalHits = metrics->totalHits;
                m_sample.shadowTaps = metrics->shadowTaps;
                m_sample.aoTaps = metrics->aoTaps;
                m_sample.refinementTaps = metrics->refinementTaps;
            }
            m_submission.reset();
            finalizeSample();
            return true;
        }

        void startConfiguration()
        {
            m_sample = BenchSample {};
            m_sample.model = current().model;
            m_sample.resolution = current().resolution;
            m_sample.framedResolution = current().framedResolution;
            m_sample.boundsSource = m_scene->describeModelBounds();
            m_wallTimes.clear();
            m_workDoneTimes.clear();
            m_gpuTimes.clear();
            m_frameIndex = 0u;
            m_phase = Phase::Warmup;
            publish("Measuring " + configurationName() + " (" + std::to_string(current().iterations)
                    + " frames of " + std::to_string(m_sample.framedResolution) + ')');
        }

        void finalizeSample()
        {
            auto const & configuration = current();
            m_sample.iterations = static_cast<std::uint32_t>(m_wallTimes.size());
            std::sort(m_wallTimes.begin(), m_wallTimes.end());
            m_sample.medianWallMs = benchmarkPercentile(m_wallTimes, 0.5);
            m_sample.p5WallMs = benchmarkPercentile(m_wallTimes, 0.05);
            m_sample.p95WallMs = benchmarkPercentile(m_wallTimes, 0.95);
            if (!m_wallTimes.empty())
            {
                m_sample.minWallMs = m_wallTimes.front();
                m_sample.maxWallMs = m_wallTimes.back();
            }
            std::sort(m_workDoneTimes.begin(), m_workDoneTimes.end());
            m_sample.medianWorkDoneMs = benchmarkPercentile(m_workDoneTimes, 0.5);
            std::sort(m_gpuTimes.begin(), m_gpuTimes.end());
            m_sample.medianGpuMs = benchmarkPercentile(m_gpuTimes, 0.5);
            m_samples.push_back(m_sample);

            std::ostringstream line;
            line << configurationName() << ": medianWallMs=" << m_sample.medianWallMs
                 << " medianWorkDoneMs=" << m_sample.medianWorkDoneMs
                 << " stepsPerSecond=" << benchmarkStepsPerSecond(m_sample)
                 << " hits=" << m_sample.totalHits;
            publish(line.str());

            // A large gap means the completion callback was observed late (backgrounded tab, UI
            // loop interference). Say so instead of reporting the inflated wall time as a result.
            if (m_sample.medianWorkDoneMs > 0.0 && m_sample.medianWallMs > 3.0 * m_sample.medianWorkDoneMs)
            {
                m_notes.push_back(configurationName()
                                  + " wall time greatly exceeds queue time; keep the browser tab in the"
                                    " foreground while measuring");
            }

            if (m_configIndex + 1u >= m_configurations.size())
            {
                finish();
                return;
            }
            ++m_configIndex;
            auto const sameModel = m_configurations[m_configIndex].model == configuration.model;
            if (sameModel)
            {
                startConfiguration();
                return;
            }
            m_scene.reset();
            m_phase = Phase::PreparingScene;
        }

        /**
         * @brief Resolves the quality tier from the adapter and applies its budgets.
         * @details Must run after the device answered: a browser reports its limits on the device,
         *          which is only available once the asynchronous request has resolved, and the
         *          `auto` selection derives the tier from those limits.
         */
        bool resolveQualityTier()
        {
            auto const & capabilities = m_context->getDeviceCapabilities();
            auto const profile = buildDeviceProfile(capabilities);
            auto const selection = compute::qualityTierSelectionFromString(m_request->tier);
            auto const tier = compute::chooseQualityTier(profile, selection);
            mTierSettings = compute::settingsForQualityTier(tier);

            // Order matters: the tier sets the step ceilings and shading shortcuts, then the explicit
            // query overrides win over them.
            compute::applyQualityTierSettings(m_settings, mTierSettings);
            m_settings.flags |= m_request->renderFlags;
            if (m_request->maxRaySteps != 0u)
            {
                m_settings.maxRaySteps = m_request->maxRaySteps;
                m_settings.previewMaxRaySteps = std::min(m_settings.previewMaxRaySteps,
                                                         m_request->maxRaySteps);
            }

            m_runInfo.renderFlags = m_settings.flags;
            m_runInfo.maxRaySteps = m_settings.maxRaySteps;
            m_runInfo.previewMaxRaySteps = m_settings.previewMaxRaySteps;
            m_runInfo.qualityTierSelection = compute::qualityTierSelectionToString(selection);
            m_runInfo.qualityTier = compute::qualityTierToString(tier);
            m_runInfo.tierRenderScaleFactor = mTierSettings.renderScaleFactor;
            m_runInfo.tierPreviewScaleFactor = mTierSettings.previewScaleFactor;
            m_runInfo.tierBrowserDispatchPixels = mTierSettings.browserDispatchPixels;
            m_runInfo.tierPrebakeGridSize = mTierSettings.prebakeGridSize;
            m_runInfo.tierMaxFramePixels = mTierSettings.maxFramePixels;
            m_runInfo.deviceProfile = describeDeviceProfile(profile);

            std::ostringstream line;
            line << "quality tier " << m_runInfo.qualityTier
                 << " (selection " << m_runInfo.qualityTierSelection
                 << ", renderScale " << m_runInfo.tierRenderScaleFactor
                 << ", maxRaySteps " << m_settings.maxRaySteps
                 << ", flags " << m_settings.flags
                 << ", dispatchPixels " << mTierSettings.browserDispatchPixels
                 << ", prebakeGrid " << mTierSettings.prebakeGridSize << ')';
            m_notes.push_back(line.str());
            publish(line.str());
            return true;
        }

        /**
         * @brief The tier policy's device profile, built from the adapter the harness already holds.
         * @details Mirrors what the app derives in `RenderWindow::refreshQualityTier` without
         *          depending on the render window: the harness has no ImGui surface, so
         *          `compactSurface` stays false, and no calibration sample exists yet, so
         *          `measuredStepsPerSecond` stays 0.
         */
        [[nodiscard]] compute::GpuDeviceProfile
        buildDeviceProfile(webgpu::WebGPUDeviceCapabilities const & capabilities)
        {
            auto profile = compute::GpuDeviceProfile {};
            profile.available = capabilities.hasUsableLimits();
            profile.mobileClass = capabilities.isMobileClass();
            profile.compactSurface = false;
            profile.gpuTimestampsAvailable = m_context->supportsTimestampQueries();
            profile.subgroupMaxSize = capabilities.subgroupMaxSize;
            return profile;
        }

        /// @brief One readable line describing the facts @ref buildDeviceProfile derived.
        [[nodiscard]] static std::string describeDeviceProfile(compute::GpuDeviceProfile const & profile)
        {
            std::ostringstream line;
            line << "available=" << (profile.available ? 1 : 0)
                 << " mobile=" << (profile.mobileClass ? 1 : 0)
                 << " compact=" << (profile.compactSurface ? 1 : 0)
                 << " gpuTimestamps=" << (profile.gpuTimestampsAvailable ? 1 : 0)
                 << " subgroupMax=" << profile.subgroupMaxSize
                 << " measuredStepsPerSecond=" << profile.measuredStepsPerSecond;
            return line.str();
        }

        void collectDeviceInfo()
        {
            auto const & capabilities = m_context->getDeviceCapabilities();
            m_runInfo.userAgent = readWebBenchUserAgent();
            m_runInfo.deviceDescription = capabilities.describe();
            m_runInfo.backend = webBenchBackendTypeName(capabilities.backendType);
            m_runInfo.adapterType = webBenchAdapterTypeName(capabilities.adapterType);
            m_runInfo.vendor = capabilities.vendor;
            m_runInfo.architecture = capabilities.architecture;
            m_runInfo.device = capabilities.device;
            m_runInfo.description = capabilities.description;
            m_runInfo.maxTextureDimension3D = capabilities.maxTextureDimension3D;
            m_runInfo.maxComputeInvocationsPerWorkgroup = capabilities.maxComputeInvocationsPerWorkgroup;
            m_runInfo.maxComputeWorkgroupsPerDimension = capabilities.maxComputeWorkgroupsPerDimension;
            m_runInfo.maxStorageBufferBindingSize = capabilities.maxStorageBufferBindingSize;
            m_runInfo.maxBufferSize = capabilities.maxBufferSize;
            m_runInfo.subgroupMinSize = capabilities.subgroupMinSize;
            m_runInfo.subgroupMaxSize = capabilities.subgroupMaxSize;
            m_runInfo.adapterInfoAvailable = capabilities.available;
            m_runInfo.gpuTimestampsAvailable = m_context->supportsTimestampQueries();
            m_runInfo.float32Filterable = m_context->supportsFloat32Filterable();
            if (!capabilities.available)
            {
                // TODO: once the adapter capabilities work lands everywhere, an unavailable
                // adapter info block should be treated as a report error instead of a note.
                m_notes.push_back("the adapter did not report GetInfo()/GetLimits() identity");
            }
        }

        void finish()
        {
            m_running = false;
            m_submission.reset();
            m_bounds.reset();
            m_scene.reset();
            m_context.reset();
            resumeUiLoop();

            m_runInfo.notes = m_notes;
            m_reportJson = buildBenchmarkReport(m_samples, m_runInfo, m_error);
            auto const reportPath = getReportPath();
            if (!reportPath.empty() && !writeBenchmarkReport(reportPath, m_reportJson))
            {
                m_notes.push_back("the report file could not be written to " + reportPath);
                m_reportJson = buildBenchmarkReport(m_samples, m_runInfo, m_error);
            }
            EM_ASM(
                {
                    var json = UTF8ToString($0);
                    console.log('GLADIUS_WEB_BENCH_JSON_BEGIN');
                    console.log(json);
                    console.log('GLADIUS_WEB_BENCH_JSON_END');
                    if (typeof Module['gladiusOnWebBenchFinished'] === 'function')
                    {
                        Module['gladiusOnWebBenchFinished'](json, UTF8ToString($1));
                    }
                },
                m_reportJson.c_str(),
                reportPath.c_str());
        }

        void publish(std::string message) const
        {
            m_progress = "Gladius web benchmark: " + std::move(message);
            EM_ASM(
                {
                    if (typeof Module['gladiusOnWebBenchProgress'] === 'function')
                    {
                        Module['gladiusOnWebBenchProgress'](UTF8ToString($0));
                    }
                },
                m_progress.c_str());
        }

        [[nodiscard]] WebBenchConfiguration & current()
        {
            return m_configurations[m_configIndex];
        }

        [[nodiscard]] std::string configurationName() const
        {
            auto const & configuration = m_configurations[m_configIndex];
            auto name = configuration.model + " @ " + std::to_string(configuration.resolution);
            if (configuration.framedResolution != 0u && configuration.framedResolution != configuration.resolution)
            {
                // The tier scaled the frame; say so, otherwise two runs look like the same frame size.
                name += " (framed " + std::to_string(configuration.framedResolution) + ')';
            }
            return name;
        }

        void pauseUiLoop() const
        {
            if (m_uiPaused)
            {
                return;
            }
            m_uiPaused = true;
            emscripten_pause_main_loop();
        }

        void resumeUiLoop() const
        {
            if (!m_uiPaused)
            {
                return;
            }
            m_uiPaused = false;
            emscripten_resume_main_loop();
        }

        [[nodiscard]] static double elapsedMs(Clock::duration const & duration)
        {
            return std::chrono::duration<double, std::milli>(duration).count();
        }

        /// @brief The browser pump: benchmark work for one JS turn.
        static void onJsTurn(void * userData)
        {
            WebBenchmark::getInstance().tick();
        }

        std::shared_ptr<webgpu::WebGPUComputeContext> m_context;
        std::unique_ptr<WebBenchmarkScene> m_scene;
        std::unique_ptr<compute::IRenderSubmission> m_submission;
        std::unique_ptr<compute::IBoundsSubmission> m_bounds;
        std::vector<WebBenchConfiguration> m_configurations;
        std::vector<BenchSample> m_samples;
        std::vector<double> m_wallTimes;
        std::vector<double> m_workDoneTimes;
        std::vector<double> m_gpuTimes;
        compute::RenderSettingsSnapshot m_settings {};
        compute::QualityTierSettings mTierSettings {};
        std::optional<WebBenchRequest> m_request;
        BenchSample m_sample {};
        BenchRunInfo m_runInfo {};
        std::string m_reportJson;
        mutable std::string m_progress;
        std::string m_error;
        std::string m_reportDirectory;
        std::string m_reportName;
        std::vector<std::string> m_notes;
        std::size_t m_configIndex {};
        std::uint32_t m_frameIndex {};
        Phase m_phase { Phase::WaitingForDevice };
        Clock::time_point m_frameStartedAt {};
        bool m_running {};
        mutable bool m_uiPaused {};
    };

    WebBenchmark & WebBenchmark::getInstance()
    {
        static WebBenchmark instance;
        return instance;
    }

    WebBenchmark::WebBenchmark() = default;

    WebBenchmark::~WebBenchmark()
    {
        delete m_impl;
    }

    bool WebBenchmark::start(std::string const & runJson)
    {
        if (m_impl != nullptr && m_impl->isRunning())
        {
            return false;
        }
        delete m_impl;
        m_impl = new Impl();
        return m_impl->start(runJson);
    }

    bool WebBenchmark::tick()
    {
        if (m_impl == nullptr)
        {
            return false;
        }
        m_impl->tick();
        return m_impl->isRunning();
    }

    bool WebBenchmark::isRunning() const noexcept
    {
        return m_impl != nullptr && m_impl->isRunning();
    }

    bool WebBenchmark::isFinished() const noexcept
    {
        return m_impl != nullptr && !m_impl->isRunning();
    }

    std::string const & WebBenchmark::getReportJson() const noexcept
    {
        static std::string const empty;
        return m_impl != nullptr ? m_impl->getReportJson() : empty;
    }

    std::string WebBenchmark::getProgressLine() const
    {
        return m_impl != nullptr ? m_impl->getProgressLine() : std::string {};
    }

    std::string WebBenchmark::getReportPath() const
    {
        return m_impl != nullptr ? m_impl->getReportPath() : std::string {};
    }
}

extern "C"
{
    /// @brief Starts an in-page benchmark run; @p runJson comes from the shell's query parameters.
    EMSCRIPTEN_KEEPALIVE int gladiusWebBenchStart(char const * runJson)
    {
        return gladius::WebBenchmark::getInstance().start(runJson != nullptr ? runJson : "") ? 1 : 0;
    }

    /// @brief True while a run is in progress, so the page can poll without parsing text.
    EMSCRIPTEN_KEEPALIVE int gladiusWebBenchIsRunning()
    {
        return gladius::WebBenchmark::getInstance().isRunning() ? 1 : 0;
    }
}

#endif
