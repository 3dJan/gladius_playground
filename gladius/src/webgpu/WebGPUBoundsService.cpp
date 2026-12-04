#include "webgpu/WebGPUBoundsService.h"

#include "webgpu/WebGPUBoundsAnalysis.h"
#include "webgpu/WebGPUSdfEvaluator.h"
#include "webgpu/WebGPUSdfEvaluationRequest.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <future>
#include <functional>
#include <iostream>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace gladius::webgpu
{
    struct WebGPUBoundsService::State
    {
        mutable std::mutex mutex;
        std::shared_ptr<const compute::RenderSceneSnapshot> snapshot;
        std::shared_ptr<const compute::RenderParameterSnapshot> parameters;
        bool hasExplicitParameterSnapshot{};
        std::optional<compute::BoundsResult> cachedResult;
    };

    namespace
    {
        [[nodiscard]] std::array<float, 3>
        gridPoint(compute::RenderEvaluationDomain const & domain,
                  compute::BoundsRequest const & request,
                  std::size_t const x,
                  std::size_t const y,
                  std::size_t const z) noexcept
        {
            auto const coordinate = [](float const minimum,
                                       float const maximum,
                                       std::size_t const index,
                                       std::uint32_t const resolution)
            {
                return minimum + (maximum - minimum) *
                                   (static_cast<float>(index) / static_cast<float>(resolution));
            };

            return {coordinate(domain.min[0], domain.max[0], x, request.probeSettings.resolution[0]),
                    coordinate(domain.min[1], domain.max[1], y, request.probeSettings.resolution[1]),
                    coordinate(domain.min[2], domain.max[2], z, request.probeSettings.resolution[2])};
        }

        [[nodiscard]] compute::BoundsResult makeResultBase(compute::BoundsRequest const & request)
        {
            compute::BoundsResult result;
            result.probeDomain = request.probeDomain;
            result.freshness = request.freshness;
            return result;
        }

        [[nodiscard]] compute::BoundsResult makeError(compute::BoundsRequest const & request,
                                                      compute::BoundsResultStatus const status,
                                                      compute::BoundsErrorCode const errorCode,
                                                      std::string message)
        {
            auto result = makeResultBase(request);
            result.status = status;
            result.errorCode = errorCode;
            result.diagnostics.message = std::move(message);
            return result;
        }

        /// @brief True when re-running the probe for the same model would give the same answer.
        /// @details The classification outcomes come out of the sampled grid, so caching them keeps
        ///          an unbounded model from paying a full probe on every capture. Submission and
        ///          device failures stay uncached so the next request can succeed.
        [[nodiscard]] bool isCacheableOutcome(compute::BoundsResult const & result) noexcept
        {
            // A coarse probe is a one-shot hint for framing; caching it risks it being read back
            // as the answer for the generation.
            if (result.guarantee == compute::BoundsGuarantee::Approximate)
            {
                return false;
            }

            switch (result.errorCode)
            {
            case compute::BoundsErrorCode::DomainClipped:
            case compute::BoundsErrorCode::NoSurface:
            case compute::BoundsErrorCode::NoFiniteDomain:
                return true;
            default:
                return result.status == compute::BoundsResultStatus::Ready;
            }
        }

        void cancelResult(compute::BoundsResult & result)
        {
            result.status = compute::BoundsResultStatus::Cancelled;
            result.source = compute::BoundsSource::None;
            result.guarantee = compute::BoundsGuarantee::None;
            result.errorCode = compute::BoundsErrorCode::Cancelled;
            result.modelBounds.reset();
            result.authoritative = false;
            result.errorBound = std::numeric_limits<float>::quiet_NaN();
            result.diagnostics.message = "WebGPU bounds submission was cancelled";
        }

        /// @brief Reports the two costs of a probe separately: the GPU probe scales with graph
        ///        complexity per sample, the CPU post-pass only with sample count.
        void logProbeOutcome(compute::BoundsResult const & result)
        {
            std::cerr << "[Bounds] " << compute::toString(result.status)
                      << " probeMs=" << result.diagnostics.probeMs
                      << " analyzeMs=" << result.diagnostics.analyzeMs
                      << " analysisSteps=" << result.diagnostics.analysisStepCount
                      << " samples=" << result.diagnostics.probeCount
                      << " tiles=" << result.diagnostics.tileCount
                      << " projected=" << result.diagnostics.projectedCount << std::endl;
        }

        [[nodiscard]] compute::AsyncTask<compute::BoundsResult> determineBoundsAsync(
          std::shared_ptr<WebGPUComputeContext> context,
          std::shared_ptr<const compute::RenderSceneSnapshot> snapshot,
                    std::shared_ptr<const compute::RenderParameterSnapshot> parameters,
          compute::BoundsRequest request,
          std::atomic_bool const & cancelRequested)
        {
            auto result = makeResultBase(request);
            if (cancelRequested.load(std::memory_order_acquire))
            {
                cancelResult(result);
                co_return result;
            }

            auto const dimensions = calculateProbeGridDimensions(request);
            if (!dimensions.has_value())
            {
                co_return makeError(request,
                                    compute::BoundsResultStatus::Invalid,
                                    compute::BoundsErrorCode::InvalidRequest,
                                    "WebGPU bounds probe resolution exceeds the supported tiled limit");
            }

            if (!context || !context->isValid())
            {
                co_return makeError(request,
                                    compute::BoundsResultStatus::Unavailable,
                                    compute::BoundsErrorCode::Unavailable,
                                    "WebGPU bounds service has no valid compute context");
            }
            if (!snapshot || !snapshot->isValid())
            {
                co_return makeError(request,
                                    compute::BoundsResultStatus::Invalid,
                                    compute::BoundsErrorCode::NoScene,
                                    "WebGPU bounds service has no valid analytic scene snapshot");
            }
            if (!parameters || !parameters->isValid() ||
                parameters->sceneGeneration != request.freshness.sceneGeneration ||
                parameters->parameterGeneration != request.freshness.parameterGeneration ||
                parameters->values.size() != snapshot->parameterValues.size())
            {
                co_return makeError(request,
                                    compute::BoundsResultStatus::Stale,
                                    compute::BoundsErrorCode::Stale,
                                    "WebGPU bounds request does not match the published parameter snapshot");
            }

            std::array<float, 3> const extent{
              request.probeDomain.max[0] - request.probeDomain.min[0],
              request.probeDomain.max[1] - request.probeDomain.min[1],
              request.probeDomain.max[2] - request.probeDomain.min[2]};
            if (!std::isfinite(extent[0]) || !std::isfinite(extent[1]) ||
                !std::isfinite(extent[2]) || extent[0] <= 0.0f || extent[1] <= 0.0f ||
                extent[2] <= 0.0f)
            {
                co_return makeError(request,
                                    compute::BoundsResultStatus::Invalid,
                                    compute::BoundsErrorCode::NoFiniteDomain,
                                    "WebGPU bounds probe domain has a non-finite extent");
            }

            std::vector<float> values(dimensions->count,
                                      std::numeric_limits<float>::quiet_NaN());
            auto const & pointDimensions = dimensions->points;
                        auto baseRequest = makeSdfEvaluationRequest(
                            *snapshot, *parameters, request.probeSettings.isoValue);
            WebGPUSdfEvaluator evaluator{context};

            auto const probeStart = std::chrono::steady_clock::now();
            bool const completed = co_await evaluator.evaluateGeneratedAsync(
              baseRequest,
              dimensions->count,
              [&](std::size_t const offset,
                  std::size_t const count,
                  std::vector<std::array<float, 3>> & positions)
              {
                  auto const planeSize = static_cast<std::size_t>(pointDimensions[0]) *
                                         static_cast<std::size_t>(pointDimensions[1]);
                  positions.reserve(count);
                  for (std::size_t index = offset; index < offset + count; ++index)
                  {
                      auto const z = index / planeSize;
                      auto const y = (index / pointDimensions[0]) % pointDimensions[1];
                      auto const x = index % pointDimensions[0];
                      positions.push_back(
                        gridPoint(request.probeDomain, request, x, y, z));
                  }
              },
              [&](std::size_t const offset, std::vector<float> && batchValues)
              {
                  std::copy(batchValues.begin(),
                            batchValues.end(),
                            values.begin() + static_cast<std::ptrdiff_t>(offset));
                  result.diagnostics.probeCount += batchValues.size();
                  ++result.diagnostics.tileCount;
              },
              [&cancelRequested]()
              {
                  return cancelRequested.load(std::memory_order_acquire);
              },
              request.batchPoints);
            auto const probeEnd = std::chrono::steady_clock::now();
            if (!completed || cancelRequested.load(std::memory_order_acquire))
            {
                cancelResult(result);
                co_return result;
            }

            // The post-pass walks the whole sampled grid twice, which on its own freezes the UI for
            // hundreds of milliseconds at 256^3. Stepping it by z layer lets the preview keep
            // painting while it runs.
            auto const analyzeStart = std::chrono::steady_clock::now();
            auto const analysisSlicesPerStep = request.analysisSlabsPerStep != 0u
                                                 ? static_cast<std::size_t>(request.analysisSlabsPerStep)
                                                 : DEFAULT_ANALYSIS_SLICES_PER_STEP;
            ProbeGridAnalyzer analyzer{request, *dimensions, values};
            while (analyzer.advance(analysisSlicesPerStep))
            {
                if (cancelRequested.load(std::memory_order_acquire))
                {
                    cancelResult(result);
                    co_return result;
                }
                co_await compute::AsyncYield{};
            }

            result.diagnostics.probeMs = std::chrono::duration<double, std::milli>(
                                           probeEnd - probeStart)
                                           .count();
            result.diagnostics.analyzeMs = std::chrono::duration<double, std::milli>(
                                             std::chrono::steady_clock::now() - analyzeStart)
                                             .count();
            result.diagnostics.analysisStepCount = analyzer.getStepCount();
            auto classified = classifyProbeAnalysis(request, analyzer.analyze(), std::move(result));
            logProbeOutcome(classified);
            co_return classified;
        }

        class WebGPUBoundsSubmission final : public compute::IBoundsSubmission
        {
          public:
            using ResultPoll = std::function<std::optional<compute::BoundsResult>(bool)>;

            WebGPUBoundsSubmission(ResultPoll poll,
                                   std::shared_ptr<const compute::RenderSceneSnapshot> snapshot,
                                   std::shared_ptr<const compute::RenderParameterSnapshot> parameters,
                                   std::function<void(compute::BoundsResult const &)> publish,
                                   std::shared_ptr<std::atomic_bool> cancelRequested)
                : m_poll{std::move(poll)}
                , m_snapshot{std::move(snapshot)}
                , m_parameters{std::move(parameters)}
                , m_publish{std::move(publish)}
                , m_cancelRequested{std::move(cancelRequested)}
            {
            }

            explicit WebGPUBoundsSubmission(compute::BoundsResult result)
                : m_status{compute::BoundsSubmissionStatus::Failed}
                , m_result{std::move(result)}
            {
            }

            ~WebGPUBoundsSubmission() override
            {
                if (getStatus() == compute::BoundsSubmissionStatus::Pending)
                {
                    try
                    {
                        wait();
                    }
                    catch (...)
                    {
                    }
                }
            }

            void progress() noexcept override
            {
                std::scoped_lock lock{m_mutex};
                pollLocked(false);
            }

            [[nodiscard]] compute::BoundsSubmissionStatus getStatus() const noexcept override
            {
                std::scoped_lock lock{m_mutex};
                const_cast<WebGPUBoundsSubmission *>(this)->pollLocked(false);
                return m_status;
            }

            void requestCancellation() noexcept override
            {
                if (m_cancelRequested)
                {
                    m_cancelRequested->store(true, std::memory_order_release);
                }
            }

            void wait() override
            {
                std::scoped_lock lock{m_mutex};
                pollLocked(true);
            }

            [[nodiscard]] std::optional<compute::BoundsResult> takeResult() override
            {
                std::scoped_lock lock{m_mutex};
                pollLocked(false);
                if (m_status == compute::BoundsSubmissionStatus::Pending)
                {
                    return std::nullopt;
                }
                return std::exchange(m_result, std::nullopt);
            }

            [[nodiscard]] std::string getErrorMessage() const override
            {
                std::scoped_lock lock{m_mutex};
                return m_errorMessage;
            }

          private:
            void pollLocked(bool const block)
            {
                if (m_status != compute::BoundsSubmissionStatus::Pending || !m_poll)
                {
                    return;
                }

                try
                {
                    auto polled = m_poll(block);
                    if (!polled.has_value())
                    {
                        return;
                    }
                    m_poll = nullptr;
                    auto result = std::move(*polled);
                    if (m_cancelRequested &&
                        m_cancelRequested->load(std::memory_order_acquire))
                    {
                        cancelResult(result);
                        m_result = std::move(result);
                        m_status = compute::BoundsSubmissionStatus::Cancelled;
                    }
                    else
                    {
                        m_result = std::move(result);
                        if (m_result->status == compute::BoundsResultStatus::Cancelled)
                        {
                            m_errorMessage = m_result->diagnostics.message;
                            m_status = compute::BoundsSubmissionStatus::Cancelled;
                            return;
                        }
                        if (m_result->status != compute::BoundsResultStatus::Ready)
                        {
                            m_errorMessage = m_result->diagnostics.message;
                        }
                        if (m_publish && isCacheableOutcome(*m_result))
                        {
                            m_publish(*m_result);
                        }
                        m_status = compute::BoundsSubmissionStatus::Succeeded;
                    }
                }
                catch (std::exception const & error)
                {
                    m_status = compute::BoundsSubmissionStatus::Failed;
                    m_errorMessage = error.what();
                }
                catch (...)
                {
                    m_status = compute::BoundsSubmissionStatus::Failed;
                    m_errorMessage = "WebGPU bounds submission failed";
                }
            }

            mutable std::mutex m_mutex;
            ResultPoll m_poll;
            std::shared_ptr<const compute::RenderSceneSnapshot> m_snapshot;
            std::shared_ptr<const compute::RenderParameterSnapshot> m_parameters;
            std::function<void(compute::BoundsResult const &)> m_publish;
            std::shared_ptr<std::atomic_bool> m_cancelRequested;
            mutable compute::BoundsSubmissionStatus m_status{
              compute::BoundsSubmissionStatus::Pending};
            std::optional<compute::BoundsResult> m_result;
            std::string m_errorMessage;
        };
    }

    WebGPUBoundsService::WebGPUBoundsService(std::shared_ptr<WebGPUComputeContext> context)
        : m_context{std::move(context)}
        , m_state{std::make_shared<State>()}
    {
    }

    compute::RendererCapability WebGPUBoundsService::getCapabilities() const noexcept
    {
        return compute::RendererCapability::BoundingBoxDetermination;
    }

    bool WebGPUBoundsService::isAvailable() const noexcept
    {
        return m_context && m_context->isValid();
    }

    void WebGPUBoundsService::setSceneSnapshot(
      std::shared_ptr<const compute::RenderSceneSnapshot> snapshot) noexcept
    {
        std::scoped_lock lock{m_state->mutex};
        try
        {
            if (snapshot)
            {
                m_state->parameters = std::make_shared<const compute::RenderParameterSnapshot>(
                  compute::RenderParameterSnapshot{.sceneGeneration = snapshot->sceneGeneration,
                                                   .parameterGeneration = 0u,
                                                   .values = snapshot->parameterValues});
            }
            else
            {
                m_state->parameters.reset();
            }
            m_state->hasExplicitParameterSnapshot = false;
            m_state->snapshot = std::move(snapshot);
        }
        catch (...)
        {
            m_state->parameters.reset();
            m_state->hasExplicitParameterSnapshot = false;
            m_state->snapshot = std::move(snapshot);
        }
    }

    void WebGPUBoundsService::setParameterSnapshot(
      std::shared_ptr<const compute::RenderParameterSnapshot> snapshot) noexcept
    {
        std::scoped_lock lock{m_state->mutex};
        m_state->parameters = std::move(snapshot);
        m_state->hasExplicitParameterSnapshot = m_state->parameters != nullptr;
    }

    std::optional<compute::BoundsResult>
    WebGPUBoundsService::getCachedResult(
      compute::RenderFreshnessStamp const & freshness) const noexcept
    {
        std::scoped_lock lock{m_state->mutex};
        // Terminal-but-unusable outcomes are cached too, so a caller can ask why the extent is not
        // trustworthy. Every consumer still has to check isUsable() before using the bounds.
        if (!m_state->cachedResult.has_value() ||
            !m_state->cachedResult->isTerminal() ||
            !m_state->cachedResult->freshness.hasSameModelGeneration(freshness))
        {
            return std::nullopt;
        }
        return m_state->cachedResult;
    }

    std::unique_ptr<compute::IBoundsSubmission>
    WebGPUBoundsService::submit(compute::BoundsRequest request)
    {
        if (request.density == compute::BoundsProbeDensity::InterimCoarse)
        {
            // The coarse pass differs from the authoritative one only in grid density, so the
            // domain, iso value and thresholds stay identical and its box is comparable.
            auto const resolution = std::clamp(request.interimResolution == 0u
                                                 ? compute::DEFAULT_INTERIM_BOUNDS_RESOLUTION
                                                 : request.interimResolution,
                                               compute::MIN_INTERIM_BOUNDS_RESOLUTION,
                                               compute::MAX_INTERIM_BOUNDS_RESOLUTION);
            request.probeSettings.resolution = {resolution, resolution, resolution};
            // The shipped sub-micrometre surface tolerance is meaningless on a 10-20 mm cell: no sample
            // lands that close to the surface and no cell edge straddles it, so the coarse probe reports
            // "empty" for a model that is plainly present. One cell of tolerance keeps the coarse box
            // conservative at the density it actually sampled, which is all camera framing needs.
            request.probeSettings.surfaceThreshold =
                compute::coarseSurfaceThreshold(request.probeDomain, resolution);
        }
        if (!request.isValid())
        {
            return std::make_unique<WebGPUBoundsSubmission>(makeError(
              request,
              compute::BoundsResultStatus::Invalid,
              compute::BoundsErrorCode::InvalidRequest,
              "WebGPU bounds request is invalid"));
        }
        if (!isAvailable())
        {
            return std::make_unique<WebGPUBoundsSubmission>(makeError(
              request,
              compute::BoundsResultStatus::Unavailable,
              compute::BoundsErrorCode::Unavailable,
              "WebGPU bounds service is unavailable"));
        }

        std::shared_ptr<const compute::RenderSceneSnapshot> snapshot;
        std::shared_ptr<const compute::RenderParameterSnapshot> parameters;
        bool hasExplicitParameterSnapshot{};
        {
            std::scoped_lock lock{m_state->mutex};
            snapshot = m_state->snapshot;
            parameters = m_state->parameters;
            hasExplicitParameterSnapshot = m_state->hasExplicitParameterSnapshot;
        }
        if (!snapshot)
        {
            return std::make_unique<WebGPUBoundsSubmission>(makeError(
              request,
              compute::BoundsResultStatus::Invalid,
              compute::BoundsErrorCode::NoScene,
              "WebGPU bounds service has no published scene snapshot"));
        }
        if (!hasExplicitParameterSnapshot && parameters &&
            parameters->sceneGeneration == request.freshness.sceneGeneration)
        {
            parameters = std::make_shared<const compute::RenderParameterSnapshot>(
              compute::RenderParameterSnapshot{
                                .sceneGeneration = parameters->sceneGeneration,
                                .parameterGeneration = request.freshness.parameterGeneration,
                                .values = parameters->values});
        }
        if (snapshot->sceneGeneration != request.freshness.sceneGeneration)
        {
            return std::make_unique<WebGPUBoundsSubmission>(makeError(
              request,
              compute::BoundsResultStatus::Stale,
              compute::BoundsErrorCode::Stale,
              "WebGPU bounds request does not match the published scene snapshot"));
        }
        if (!parameters || !parameters->isValid() ||
            parameters->sceneGeneration != request.freshness.sceneGeneration ||
            parameters->parameterGeneration != request.freshness.parameterGeneration ||
            parameters->values.size() != snapshot->parameterValues.size())
        {
            return std::make_unique<WebGPUBoundsSubmission>(makeError(
              request,
              compute::BoundsResultStatus::Stale,
              compute::BoundsErrorCode::Stale,
              "WebGPU bounds request does not match the published parameter snapshot"));
        }
        if (!compute::hasCapability(snapshot->requiredCapabilities,
                                   compute::RendererCapability::AnalyticRendering))
        {
            return std::make_unique<WebGPUBoundsSubmission>(makeError(
              request,
              compute::BoundsResultStatus::Invalid,
              compute::BoundsErrorCode::UnsupportedGraph,
              "WebGPU bounds currently supports analytic scene snapshots only"));
        }

        try
        {
            auto const state = m_state;
            auto cancelRequested = std::make_shared<std::atomic_bool>(false);
            auto publish = [state](compute::BoundsResult const & result)
            {
                std::scoped_lock lock{state->mutex};
                state->cachedResult = result;
            };
#ifdef __EMSCRIPTEN__
            // Single-threaded browser: the probe is a coroutine advanced by progress()/getStatus(), so
            // GPU readbacks suspend and return control to the JS event loop instead of blocking it.
            auto const pumpBudgetMs = request.pumpBudgetMs;
            auto task = std::make_shared<compute::AsyncTask<compute::BoundsResult>>(
                            determineBoundsAsync(m_context, snapshot, parameters, request, *cancelRequested));
            WebGPUBoundsSubmission::ResultPoll poll =
              [cancelRequested, task, pumpBudgetMs](bool const) -> std::optional<compute::BoundsResult>
            {
                // A tier budget lets one UI frame drive several runnable steps of the probe, which
                // matters because the post-pass slabs never park on the GPU. Without a budget the
                // shipped single-step-per-frame behaviour is kept so the desktop path is unchanged.
                auto const deadline = std::chrono::steady_clock::now() +
                                      std::chrono::microseconds{
                                        static_cast<long long>(pumpBudgetMs * 1000.0f)};
                do
                {
                    if (cancelRequested->load(std::memory_order_acquire))
                    {
                        task->step();
                        break;
                    }
                } while (task->step() && pumpBudgetMs > 0.0f &&
                         std::chrono::steady_clock::now() < deadline);
                if (!task->done())
                {
                    return std::nullopt;
                }
                return task->take();
            };
#else
            auto future = std::make_shared<std::future<compute::BoundsResult>>(std::async(
              std::launch::async,
              [context = m_context, snapshot, parameters, request, cancelRequested]()
              {
                  return compute::runBlocking(
                  determineBoundsAsync(context, snapshot, parameters, request, *cancelRequested),
                    [context] { context->processEvents(); });
              }));
            WebGPUBoundsSubmission::ResultPoll poll =
              [future](bool const block) -> std::optional<compute::BoundsResult>
            {
                if (!block &&
                    future->wait_for(std::chrono::milliseconds{0}) != std::future_status::ready)
                {
                    return std::nullopt;
                }
                return future->get();
            };
#endif
            return std::make_unique<WebGPUBoundsSubmission>(std::move(poll),
                                                              std::move(snapshot),
                                                              std::move(parameters),
                                                              std::move(publish),
                                                              std::move(cancelRequested));
        }
        catch (std::exception const & error)
        {
            return std::make_unique<WebGPUBoundsSubmission>(makeError(
              request,
              compute::BoundsResultStatus::Failed,
              compute::BoundsErrorCode::DispatchFailed,
              std::string{"Unable to submit WebGPU bounds work: "} + error.what()));
        }
        catch (...)
        {
            return std::make_unique<WebGPUBoundsSubmission>(makeError(
              request,
              compute::BoundsResultStatus::Failed,
              compute::BoundsErrorCode::DispatchFailed,
              "Unable to submit WebGPU bounds work"));
        }
    }
}
