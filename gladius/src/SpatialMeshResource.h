#pragma once

/// @file SpatialMeshResource.h
/// @brief Resource class for mesh geometry with BVH for SDF queries
/// @details Analogous to VdbResource but uses BVH-based spatial acceleration
///          instead of voxel grids for signed distance queries.
///
/// @see MeshBVH.h for the BVH builder
/// @see VdbResource.h for the similar pattern used with OpenVDB grids
/// @see MeshResourceBase.h for the common mesh resource interface

#include "MeshBVH.h"
#include "MeshFwn.h"
#include "MeshResourceBase.h"
#include "MeshSdfMethod.h"
#include "MeshVoxelGrid.h"
#include "MeshVoxelGridManager.h"

#include <memory>
#include <mutex>
#include <span>

namespace gladius
{
    struct MeshNanoVdbSnapshot;
    /// Resource containing mesh geometry with BVH for SDF queries
    /// @details Follows the ResourceBase pattern (same as VdbResource).
    ///          Serializes BVH nodes, triangles, and vertex normals to PrimitiveBuffer
    ///          for GPU access via OpenCL kernels.
    class SpatialMeshResource : public MeshResourceBase
    {
      public:
        enum class NanoVdbBuildResult : std::uint8_t
        {
            NotRequested = 0,
            Built,
            PreflightRejected,
            BuildFailed,
        };

        struct NanoVdbBuildInfo
        {
            NanoVdbBuildResult result = NanoVdbBuildResult::NotRequested;
            std::size_t estimatedBytes = 0u;
            std::size_t budgetBytes = 0u;
            float requestedVoxelSize_mm = 0.0f;
            float suggestedVoxelSize_mm = 0.0f;
            std::string reason;
        };

        /// Construct from pre-built spatial data
        /// @param key Resource identifier
        /// @param data Pre-built BVH and mesh data (moved)
        explicit SpatialMeshResource(ResourceKey key,
                                     SpatialMeshData && data,
                                     NanoVdbBuildPolicy const & nanovdbBuildPolicy = {});

        /// Construct from pre-built spatial data with an explicit SDF evaluation configuration.
        /// @param key Resource identifier
        /// @param data Pre-built BVH and mesh data (moved)
        /// @param evaluationConfig Mesh SDF evaluation configuration used while serializing payload data
        SpatialMeshResource(ResourceKey key,
                            SpatialMeshData && data,
                            MeshSdfEvaluationConfig const & evaluationConfig,
                            NanoVdbBuildPolicy const & nanovdbBuildPolicy = {});

        /// Construct from raw mesh (will build BVH)
        /// @param key Resource identifier
        /// @param vertices Vertex positions
        /// @param indices Triangle indices (3 per triangle)
        SpatialMeshResource(ResourceKey key,
                            std::span<float4 const> vertices,
                            std::span<TriangleIndices const> indices,
                            NanoVdbBuildPolicy const & nanovdbBuildPolicy = {});

        ~SpatialMeshResource() = default;

        /// Get the spatial mesh data
        [[nodiscard]] SpatialMeshData const & getData() const
        {
            return m_data;
        }

        // MeshResourceBase interface
        [[nodiscard]] BoundingBox getBoundingBox() const override
        {
            return m_data.boundingBox;
        }

        [[nodiscard]] size_t getTriangleCount() const override
        {
            return m_data.originalTriangleCount;
        }

        [[nodiscard]] std::string getMeshTypeName() const override
        {
            return "SpatialMesh (BVH)";
        }

        /// Get the mesh bounding box (deprecated - use getBoundingBox())
        [[deprecated("Use getBoundingBox() instead")]]
        BoundingBox const & getBoundingBox_DEPRECATED() const
        {
            return m_data.boundingBox;
        }

        /// Get triangle count (deprecated - use getTriangleCount())
        [[deprecated("Use getTriangleCount() instead")]]
        size_t getTriangleCount_DEPRECATED() const
        {
            return m_data.originalTriangleCount;
        }

        /// Mark resource as needing rebuild (for mesh modification support)
        void invalidate();

        /// Apply a new SDF-evaluation configuration. If @p cfg requires a
        /// different acceleration structure (different method or voxel grid
        /// resolution) this call invalidates the resource so the next load
        /// rebuilds the payload. Pure runtime knobs (inflation, early-exit
        /// toggle) are stored elsewhere and do not trigger a rebuild here.
        /// @return true if the resource was invalidated.
        bool setEvaluationConfig(MeshSdfEvaluationConfig const & cfg);

        /// Currently-applied evaluation configuration.
        [[nodiscard]] MeshSdfEvaluationConfig const & evaluationConfig() const noexcept
        {
            return m_evaluationConfig;
        }

        /// Update the runtime NanoVDB build policy used by subsequent rebuilds.
        void setNanoVdbBuildPolicy(NanoVdbBuildPolicy const & buildPolicy) noexcept
        {
            m_nanovdbBuildPolicy = buildPolicy;
        }

        [[nodiscard]] NanoVdbBuildPolicy const & getNanoVdbBuildPolicy() const noexcept
        {
            return m_nanovdbBuildPolicy;
        }

        [[nodiscard]] NanoVdbBuildInfo const & getNanoVdbBuildInfo() const noexcept
        {
            return m_nanovdbBuildInfo;
        }

        [[nodiscard]] bool hasNanoVdbBuildIssue() const noexcept
        {
            return m_nanovdbBuildInfo.result == NanoVdbBuildResult::PreflightRejected ||
                   m_nanovdbBuildInfo.result == NanoVdbBuildResult::BuildFailed;
        }

        [[nodiscard]] bool isNanoVdbSatisfiedWithoutGrid() const noexcept
        {
            return hasNanoVdbBuildIssue();
        }

        /// Mesh topology diagnostics captured during BVH construction.
        [[nodiscard]] MeshQualityDiagnostics const & getMeshQualityDiagnostics() const noexcept
        {
            return m_data.quality;
        }

        /// True when the source mesh has topology that can make signed SDF sign ambiguous.
        [[nodiscard]] bool hasMeshQualityIssues() const noexcept
        {
            return m_data.quality.hasIssues();
        }

        /// Format mesh-quality diagnostics into a user-facing message. Returns an empty string
        /// when the mesh has no recorded quality issues.
        [[nodiscard]] std::string formatMeshQualityMessage(
          std::string const & displayName) const;

        /// Format the current NanoVDB issue into a user-facing message. Returns an empty string
        /// when the resource has no NanoVDB build issue.
        [[nodiscard]] std::string formatNanoVdbBuildMessage(
          std::string const & displayName) const;

        /// Rebuild BVH from updated mesh data
        /// @param vertices Updated vertex positions
        /// @param indices Updated triangle indices
        void rebuild(std::span<float4 const> vertices,
                     std::span<TriangleIndices const> indices);
        
        /// Override write to track base offset for voxel grid build
        void write(Primitives & primitives) override;
        
        /// Get voxel grid build parameters (valid after write)
        /// @return Build parameters with adjusted offsets, or nullopt if not ready
        [[nodiscard]] std::optional<MeshVoxelGridBuildParams> getVoxelGridBuildParams() const;

        /// Get FWN aggregate build parameters (valid after write)
        /// @return Build parameters with adjusted offsets, or nullopt if not ready
        [[nodiscard]] std::optional<MeshFwnAggregateBuildParams> getFwnAggregateBuildParams() const;

        /// Check if FWN aggregate build is needed
        [[nodiscard]] bool needsFwnAggregateBuild() const { return m_needsFwnAggregateBuild; }

        /// Mark FWN aggregates as built and publish the immutable host snapshot.
        /// When @p primitiveData is provided, copy the GPU-built records from the
        /// read-back primitive buffer; otherwise compute the equivalent layout from
        /// the host BVH for direct callers and tests.
        void markFwnAggregatesBuilt(std::span<float const> primitiveData = {});

        /// Immutable FWN data for the current payload, or null when unavailable.
        [[nodiscard]] std::shared_ptr<MeshFwnSnapshot const> getFwnSnapshot() const;

        /// Immutable NanoVDB grids for the current payload, or null when not built.
        [[nodiscard]] std::shared_ptr<MeshNanoVdbSnapshot const> getNanoVdbSnapshot() const;
        
        /// Check if voxel grid build is needed
        [[nodiscard]] bool needsVoxelGridBuild() const { return m_needsVoxelGridBuild; }
        
        /// Publish the completed GPU cache from the host primitive buffer.
        void markVoxelGridBuilt(std::span<float const> primitiveData);

        [[nodiscard]] std::shared_ptr<MeshVoxelGridSnapshot const> getVoxelGridSnapshot() const
        {
            std::lock_guard const lock{m_voxelGridMutex};
            return m_voxelGridSnapshot;
        }

        /// Get FWN sign-cache build parameters (valid after write)
        /// @return Build parameters with adjusted offsets, or nullopt if not ready
        [[nodiscard]] std::optional<MeshSignCacheBuildParams> getSignCacheBuildParams() const;

        /// Check if FWN sign-cache build is needed
        [[nodiscard]] bool needsSignCacheBuild() const { return m_needsSignCacheBuild; }

        /// Check whether the current evaluation method uses Fast Winding Number.
        [[nodiscard]] bool usesFastWindingNumber() const noexcept
        {
            return m_evaluationConfig.method == MeshSdfMethod::FastWindingNumber;
        }

        /// Check whether the current evaluation method can consume the FWN sign cache.
        [[nodiscard]] bool usesFwnSignCache() const noexcept
        {
            return usesFastWindingNumber() && m_evaluationConfig.fwnUseSignCache;
        }

        /// Advance FWN sign-cache build progress after a build step was queued.
        /// The final step queues markMeshSignCacheReady, which patches
        /// @ref signCacheReadyHostOffset() on the GPU buffer once the bitmap is
        /// fully populated.
        void markSignCacheBuildQueued(MeshSignCacheBuildParams const & params,
                                       std::span<float const> primitiveData = {});

        /// Absolute primitive-data index of the header slot that holds the
        /// sign-cache data offset. Writing the absolute sign-cache data offset
        /// to this slot in the GPU primitive buffer flips the cache from
        /// "not ready" (0) to "ready" for the kernel.
        [[nodiscard]] int signCacheReadyHostOffset() const;

        /// Absolute primitive-data index of the header slot storing the FWN beta
        /// used to produce the currently ready sign cache.
        [[nodiscard]] int signCacheBetaHostOffset() const;

      protected:
        /// Serialize to PrimitiveBuffer for GPU access
        void loadImpl() override;

      private:
        void setVoxelGridSnapshot(std::shared_ptr<MeshVoxelGridSnapshot const> snapshot);
        SpatialMeshData m_data;
        bool m_needsRebuild = false;
        
        /// Voxel grid tracking
        /// @note Thread safety: Access to m_needsVoxelGridBuild is serialized by
        ///       m_computeMutex in ComputeCore when called during document refresh.
        ///       The flag is only modified during single-threaded resource loading
        ///       (loadImpl, write) or under the compute mutex (markVoxelGridBuilt).
        bool m_needsVoxelGridBuild = true;
        mutable std::mutex m_voxelGridMutex;
        std::shared_ptr<MeshVoxelGridSnapshot const> m_voxelGridSnapshot;
        mutable std::mutex m_fwnSnapshotMutex;
        std::shared_ptr<MeshFwnSnapshot const> m_fwnSnapshot;
        mutable std::mutex m_nanoVdbSnapshotMutex;
        mutable std::shared_ptr<MeshNanoVdbSnapshot const> m_nanoVdbSnapshot;
        int m_dataBaseOffset = 0;  ///< Base offset in primitives.data when written
        
        /// Cached local offsets (relative to m_payloadData.data start)
        size_t m_headerStart = 0;
        size_t m_nodesOffset = 0;
        size_t m_trianglesOffset = 0;
        size_t m_normalsOffset = 0;
        size_t m_indicesOffset = 0;
        size_t m_edgeNeighborsOffset = 0;
        size_t m_fwnAggregatesOffset = 0;
        size_t m_voxelDataOffset = 0;
        size_t m_voxelCount = 0;
        size_t m_signCacheDataOffset = 0;
        size_t m_nanovdbGridOffset = 0;  ///< Local float offset of the NanoVDB grid in m_payloadData (0 = not built)
        size_t m_nanovdbNearSdfCount = 0;
        size_t m_nanovdbFarFaceIndexStart = 0;
        size_t m_nanovdbFarFaceIndexCount = 0;
        size_t m_nanovdbNearFaceIndexStart = 0;
        size_t m_nanovdbNearFaceIndexCount = 0;
        float m_nanovdbNearSdfScaling = 0.f;
        float m_nanovdbFarFaceIndexScaling = 0.f;
        float m_nanovdbNearFaceIndexScaling = 0.f;
        NanoVdbBuildPolicy m_nanovdbBuildPolicy{};
        NanoVdbBuildInfo m_nanovdbBuildInfo{};
        bool m_needsFwnAggregateBuild = false;
        bool m_needsSignCacheBuild = true;
        int m_signCacheNextWord = 0;

        void resetSignCacheBuildProgress();

        /// Active evaluation configuration. Determines whether a voxel grid is
        /// allocated during loadImpl() and at what resolution.
        MeshSdfEvaluationConfig m_evaluationConfig{};
    };
}
