#pragma once

#include "compute/IBoundsService.h"
#include "compute/IComputeRenderer.h"

#include <memory>
#include <string>

namespace gladius::nodes
{
  class Assembly;
}

namespace gladius::compute
{
    /**
     * @brief Owns one selected renderer and its currently usable materialized scene.
     *
     * A replacement scene is materialized before it replaces the current scene. Failed
     * materialization therefore leaves the last usable scene available for presentation while the
     * caller reports the failure. Submitted work must retain any backend resources it needs until
     * terminal completion; this owner only controls submission of future frames.
     */
    class RenderBackendSession
    {
      public:
        explicit RenderBackendSession(std::unique_ptr<IComputeRenderer> renderer,
                                      std::shared_ptr<IBoundsService> boundsService = {});

        [[nodiscard]] ComputeBackendKind getBackendKind() const noexcept;
        [[nodiscard]] RendererCapability getCapabilities() const noexcept;
        [[nodiscard]] bool isAvailable() const noexcept;
        /**
         * @brief Backend-neutral device description used to pick a render quality tier.
         * @details Backends without device introspection return a default-constructed profile,
         *          which leaves the caller on the highest tier.
         */
        [[nodiscard]] GpuDeviceProfile getDeviceProfile() const noexcept;
        [[nodiscard]] bool hasMaterializedScene() const noexcept;
        [[nodiscard]] std::uint64_t getSceneGeneration() const noexcept;
        [[nodiscard]] std::shared_ptr<const RenderSceneSnapshot>
        getSceneSnapshot() const noexcept;
        [[nodiscard]] std::shared_ptr<const RenderParameterSnapshot>
        getParameterSnapshot() const noexcept;
        [[nodiscard]] IBoundsService * getBoundsService() noexcept;
        [[nodiscard]] std::string const & getErrorMessage() const noexcept;

        /// @brief Materialize and atomically replace the active scene on success.
        [[nodiscard]] bool replaceScene(
          RenderSceneSnapshot snapshot,
          std::uint64_t parameterGeneration = 0u) noexcept;

        /// @brief Patch runtime numeric storage without replacing or rematerializing the scene.
        [[nodiscard]] bool updateParameterValues(
          nodes::Assembly const & assembly,
          std::uint64_t parameterGeneration) noexcept;

        /// @brief Submit a frame against the active materialized scene.
        [[nodiscard]] std::unique_ptr<IRenderSubmission> submitFrame(RenderRequest request);

        /// @brief Submit an async 3D SDF precomputation pass for the active materialized scene.
        [[nodiscard]] std::unique_ptr<IRenderSubmission>
        submitSdfPrecomputation(RenderBounds const & bounds,
                                std::uint32_t gridSize,
                                std::uint64_t parameterGeneration,
                                std::uint32_t voxelsPerSlab = 0u);

      private:
        std::unique_ptr<IComputeRenderer> m_renderer;
        std::unique_ptr<IRenderScene> m_scene;
        std::shared_ptr<const RenderSceneSnapshot> m_snapshot;
        std::shared_ptr<const RenderParameterSnapshot> m_parameterSnapshot;
        std::shared_ptr<IBoundsService> m_boundsService;
        std::string m_errorMessage;
    };
}