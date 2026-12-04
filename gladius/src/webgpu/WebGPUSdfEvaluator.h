#pragma once

#include "compute/AsyncTask.h"
#include "compute/SdfEvaluation.h"
#include "webgpu/WebGPUComputeContext.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace gladius::webgpu
{
    /**
     * @brief Evaluates generated analytic SDF functions at arbitrary world-space points.
     *
     * Unlike the render backends, this class returns the model's scalar distance directly and
     * does not perform ray marching, shading, or pixel packing.
     */
    class WebGPUSdfEvaluator final
    {
      public:
        using PositionBatchSource =
          std::function<void(std::size_t, std::size_t, std::vector<std::array<float, 3>> &)>;
        using ArgumentBatchSource = std::function<void(std::size_t, std::size_t, std::vector<float> &)>;
        using ValueBatchSink = std::function<void(std::size_t, std::vector<float> &&)>;
        using ColorBatchSink =
          std::function<void(std::size_t, std::vector<std::array<float, 3>> &&)>;
        using CancellationPredicate = std::function<bool()>;

        WebGPUSdfEvaluator();
        explicit WebGPUSdfEvaluator(std::shared_ptr<WebGPUComputeContext> context);
        ~WebGPUSdfEvaluator();

        WebGPUSdfEvaluator(WebGPUSdfEvaluator const &) = delete;
        WebGPUSdfEvaluator & operator=(WebGPUSdfEvaluator const &) = delete;

        [[nodiscard]] bool isAvailable() const noexcept;
        [[nodiscard]] std::string getErrorMessage() const;
        [[nodiscard]] compute::SdfEvaluationResult evaluate(compute::SdfEvaluationRequest request) const;

        /// @brief Evaluate generated positions in bounded batches, retaining GPU buffers between batches.
        [[nodiscard]] bool evaluateGenerated(compute::SdfEvaluationRequest const& request,
                     std::size_t pointCount,
                     PositionBatchSource positionSource,
                     ValueBatchSink valueSink,
                     CancellationPredicate shouldCancel = {}) const;

        /// @brief Evaluate generated positions and return the model RGB output in bounded batches.
        [[nodiscard]] bool evaluateColorsGenerated(
          compute::SdfEvaluationRequest const & request,
          std::size_t pointCount,
          PositionBatchSource positionSource,
          ColorBatchSink colorSink,
          CancellationPredicate shouldCancel = {}) const;

        /// @brief Coroutine variant of evaluateGenerated. Suspends during GPU readbacks instead of blocking.
        /// The evaluator must outlive the returned task.
        /// @param maxBatchPoints Samples per GPU batch. 0 keeps the shipped default; lower values
        ///        yield the GPU to the UI more often at the cost of more map/demaps.
        [[nodiscard]] compute::AsyncTask<bool> evaluateGeneratedAsync(
          compute::SdfEvaluationRequest request,
          std::size_t pointCount,
          PositionBatchSource positionSource,
          ValueBatchSink valueSink,
          CancellationPredicate shouldCancel = {},
          std::uint32_t maxBatchPoints = 0u) const;

        /// @brief Coroutine variant of evaluateColorsGenerated. Suspends during GPU readbacks instead of blocking.
        /// The evaluator must outlive the returned task.
        [[nodiscard]] compute::AsyncTask<bool> evaluateColorsGeneratedAsync(
          compute::SdfEvaluationRequest request,
          std::size_t pointCount,
          PositionBatchSource positionSource,
          ColorBatchSink colorSink,
          CancellationPredicate shouldCancel = {},
          std::uint32_t maxBatchPoints = 0u) const;

        /// @brief Evaluate one graph function at flattened argument records through its own entry point.
        [[nodiscard]] compute::FunctionEvaluationResult
          evaluateFunction(compute::FunctionEvaluationRequest request) const;

      private:
        using RawValueBatchSink = std::function<void(std::size_t, std::vector<float> &&)>;

        /// @brief Shipped samples per GPU batch, used when a caller requests none.
        static constexpr std::uint32_t DEFAULT_BATCH_POINTS = 16u * 1024u;
        /// Smallest batch worth dispatching; below this the per-batch fences dominate.
        static constexpr std::uint32_t MIN_BATCH_POINTS = 256u;
        /**
         * @brief Largest batch a caller may ask for.
         * @details A batch is one dispatch plus one readback fence, so a bigger batch is fewer queue
         *          round trips at the cost of coarser cancellation. The ceiling keeps the staging
         *          buffers bounded while still letting a quality tier raise the batch above the
         *          shipped default, which is what a tile-based GPU wants.
         */
        static constexpr std::uint32_t MAX_BATCH_POINTS = 512u * 1024u;

        /// @brief Clamp a requested batch size. Values below MIN_BATCH_POINTS select the shipped
        /// default so a tier setting can never produce a pathological batch count.
        static constexpr std::uint32_t resolveBatchPoints(std::uint32_t requested)
        {
            if (requested < MIN_BATCH_POINTS)
            {
                return DEFAULT_BATCH_POINTS;
            }
            return std::min(requested, MAX_BATCH_POINTS);
        }

        /// @brief Shared batching path: \p argumentComponents == 0 feeds positions, otherwise argument records.
        [[nodiscard]] compute::AsyncTask<bool> evaluateGeneratedImpl(
          compute::SdfEvaluationRequest request,
          std::size_t pointCount,
          std::size_t outputComponents,
          PositionBatchSource positionSource,
          RawValueBatchSink valueSink,
          CancellationPredicate shouldCancel,
          std::uint32_t maxBatchPoints = 0u) const;

        [[nodiscard]] compute::AsyncTask<bool> evaluateGeneratedImpl(
          compute::SdfEvaluationRequest request,
          std::size_t pointCount,
          std::size_t outputComponents,
          std::size_t argumentComponents,
          PositionBatchSource positionSource,
          ArgumentBatchSource argumentSource,
          RawValueBatchSink valueSink,
          CancellationPredicate shouldCancel,
          std::uint32_t maxBatchPoints = 0u) const;

        [[nodiscard]] compute::AsyncTask<bool> evaluateRecordImpl(
          compute::FunctionEvaluationRequest request,
          std::size_t sampleCount,
          ArgumentBatchSource argumentSource,
          RawValueBatchSink valueSink,
          CancellationPredicate shouldCancel) const;

        /// One cached compute pipeline for a generated evaluator shader. The bind group layout
        /// carries size-dependent minBindingSize values, so they are part of the key.
        struct PipelineCacheEntry
        {
            std::uint64_t shaderHash{};
            std::size_t shaderSize{};
            bool hasMeshPayloads{};
            bool hasBeamPayloads{};
            bool hasImagePayloads{};
            bool recordMode{};
            std::size_t batchCapacity{};
            std::size_t parameterCount{};
            std::size_t outputComponents{};
            std::size_t argumentComponents{};
            wgpu::ComputePipeline pipeline;
            wgpu::BindGroupLayout bindGroupLayout;
        };

        std::shared_ptr<WebGPUComputeContext> m_context;

        // Bounded cache of generated evaluator pipelines, guarded because evaluation may run
        // from several sampling coroutines.
        mutable std::mutex m_pipelineCacheMutex;
        mutable std::vector<PipelineCacheEntry> m_pipelineCache;
    };
}
