#pragma once

#include "BackupManager.h"
#include "BitmapChannel.h"
#include "Mesh.h"
#include "MeshSdfMethod.h"
#include "PreviewRenderTarget.h"
#include "compute/AsyncTask.h"
#include "compute/BoundingBoxContracts.h"
#include "compute/BoundsFailure.h"
#include "compute/ComputeBackend.h"
#include "compute/RenderContracts.h"
#include "compute/types.h"
#if defined(GLADIUS_ENABLE_OPENCL)
#include "compute/ComputeCore.h"
#else
namespace gladius
{
    class ComputeCore;
}
#endif

namespace gladius::webgpu
{
    class WebGPUContourGenerator;
}
namespace gladius::compute
{
    class IBackendRuntime;
    struct ResolvedPlaneIntersection;
}
#include "io/3mf/Importer3mf.h"
#include "io/3mf/ImageStackCreator.h"
#include "io/3mf/ResourceDependencyGraph.h"
#include "io/3mf/SaveSnapshot.h"
#include "io/MeshExportJob.h"
#include "io/MeshExportRequest.h"
#include "io/SurfaceExtractionOptions.h"
#include "slicer/GridContourBuilder.h"
#include "nodes/Assembly.h"
#include "nodes/BuildItem.h"
#include "nodes/IssueList.h"
#include "nodes/Model.h"
#include "ui/GLView.h"

#include <lib3mf_implicit.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <mutex>
#include <optional>

namespace gladius
{
    /// Tokens for assembly mutex access
    using AssemblyToken = std::lock_guard<std::mutex>;
    using OptionalAssemblyToken = std::optional<AssemblyToken>;

    /// Monotonically increasing counter identifying each structural graph edit.
    /// Incremented on the UI thread; read by background workers to detect staleness.
    using StructuralEditEpoch = std::atomic<uint64_t>;

    /// Controls debounce timing for structural edit dispatch.
    /// All members are accessed on the UI thread only.
    struct StructuralEditDebouncer
    {
        std::atomic<bool> pending{false};
        std::atomic<std::chrono::steady_clock::time_point> lastEditTime{};
        std::chrono::milliseconds debounceDelay{50};
    };

    namespace vdb
    {
        struct TriangleMesh;
    }
    class ParameterNotFoundException : public std::exception
    {
      public:
        const char * what() const noexcept override
        {
            return "Parameter could not be found";
        }
    };

    class ParameterAndModelNotFound : public ParameterNotFoundException
    {
      public:
        char const * what() const noexcept override
        {
            return "Parameter could not be found. The model name does not match a model in "
                   "this assembly";
        }
    };

    class ParameterAndNodeNotFound : public ParameterNotFoundException
    {
      public:
        char const * what() const noexcept override
        {
            return "Parameter could not be found. The node name does not match to a node in "
                   "this model.";
        }
    };

    class ParameterCouldNotBeConvertedToFloat : public ParameterNotFoundException
    {
      public:
        char const * what() const noexcept override
        {
            return "The parameter could not be converted to a float";
        }
    };

    class ParameterCouldNotBeConvertedToVector : public ParameterNotFoundException
    {
      public:
        char const * what() const noexcept override
        {
            return "The parameter could not be converted to a Vector";
        }
    };

    class ParameterCouldNotBeConvertedToString : public ParameterNotFoundException
    {
      public:
        char const * what() const noexcept override
        {
            return "The parameter could not be converted to a double";
        }
    };

    class Document
    {
      public:
        /**
         * @brief Waits until the assembly mutex can be locked and returns a token that keeps it
         * locked.
         *
         * @return AssemblyToken An RAII token that keeps the mutex locked for its lifetime
         */
        AssemblyToken waitForAssemblyToken() const;

        /**
         * @brief Attempts to acquire a lock on the assembly mutex without waiting.
         *
         * This method tries to lock the mutex without blocking. If the mutex is already locked,
         * it returns an empty optional. Otherwise, it returns an optional containing a token
         * that keeps the mutex locked.
         *
         * @return OptionalAssemblyToken An optional that contains a token if the lock was acquired
         */
        OptionalAssemblyToken requestAssemblyToken() const;

        void resetGeneratorContext();
        explicit Document(std::shared_ptr<ComputeCore> core);
        explicit Document(events::SharedLogger logger);

        /// @brief Associates the document with the application-selected backend runtime.
        void setBackendRuntime(compute::IBackendRuntime * runtime) noexcept
        {
            m_backendRuntime = runtime;
        }

        /// @return The application-selected backend runtime, or null when none is set.
        [[nodiscard]] compute::IBackendRuntime * getBackendRuntime() const noexcept
        {
            return m_backendRuntime;
        }

        /// @brief Stores serialized Design Agent session state to embed in saved .3mf archives.
        void setAgentSessionJson(std::string json);

        /// @brief Returns serialized Design Agent session state loaded from or staged for .3mf.
        [[nodiscard]] std::string getAgentSessionJson() const;

        /// Blocks until any in-flight asynchronous file-load / model-refresh worker
        /// has finished before member teardown begins. Without this, the implicit
        /// std::future destructors join the workers only after members declared after
        /// them (e.g. m_isLoading, m_buildItems) are already destroyed, which is a
        /// use-after-free hazard while the worker is still running.
        ~Document();

        [[nodiscard]] bool refreshModelIfNoCompilationIsRunning();

        /// Signal that a structural graph edit occurred.
        /// Increments the edit epoch and arms the debouncer for background dispatch.
        void signalStructuralEdit();

        /// @return true if a structural edit is pending dispatch (debouncer armed).
        [[nodiscard]] bool hasStructuralEditPending() const;

        /// Dispatch the background structural update if the debounce window has elapsed.
        /// Call this once per frame from the main loop.
        /// @return true if a compilation was actually launched.
        bool dispatchStructuralUpdateIfReady();

        /// @return Current structural edit epoch value.
        [[nodiscard]] uint64_t structuralEditEpoch() const;

        void load(std::filesystem::path filename);
        void loadNonBlocking(std::filesystem::path filename);
        void merge(std::filesystem::path filename);

        /// Import functions from another file without triggering recompilation.
        /// Use when the caller will create additional nodes before compilation.
        void mergeOnly(std::filesystem::path filename);

        /// Merge a library file and resolve the best matching imported function.
        /// Does NOT trigger recompilation — the caller is expected to create a
        /// FunctionCall node and let the flag-driven mechanism handle it.
        /// @param filename  Path to the .3mf library file.
        /// @param targetFunctionName  Display name to match (empty = first new).
        /// @return FunctionMatch with the resolved function (id==0 on failure).
        [[nodiscard]] nodes::FunctionMatch
        mergeAndResolve(std::filesystem::path filename,
                        std::string const & targetFunctionName);


        /**
         * @brief Check if a file is currently being loaded asynchronously
         * @return true if a file load is in progress
         */
        [[nodiscard]] bool isLoadingInProgress() const;

        /**
         * @brief Get the last loading error message if any
         * @return Error message or empty string if no error
         */
        [[nodiscard]] std::string getLoadingError() const;
        void saveAs(std::filesystem::path filename, bool writeThumbnail = true);

        /// @brief Renders and encodes a thumbnail using the selected backend.
        [[nodiscard]] PlainImage createThumbnailPng(std::uint32_t size = 256);
        /// @brief Renders a PNG using the selected backend and requested view.
        /// @param settings backend-neutral settings; only the translucency and ray-march parts are
        ///        applied to an OpenCL core, because that backend keeps its rendering settings in
        ///        its resources.
        [[nodiscard]] PlainImage createThumbnailPng(
          std::uint32_t width,
          std::uint32_t height,
          std::optional<compute::RenderCamera> camera = {},
          std::optional<compute::RenderSettingsSnapshot> settings = {});

#if defined(GLADIUS_ENABLE_WEBGPU)
        /// @brief Renders a WebGPU PNG thumbnail without blocking; drives GPU readback via
        ///        coroutine yields, so it is usable from the single-threaded browser build.
        [[nodiscard]] compute::AsyncTask<PlainImage> createThumbnailPngAsync(
          std::uint32_t width,
          std::uint32_t height,
          std::optional<compute::RenderCamera> camera = {},
          std::optional<compute::RenderSettingsSnapshot> settings = {},
          bool usePreviewTarget = false);
#endif
        /// @return The selected backend, or no value if no runtime/core is available.
        [[nodiscard]] std::optional<compute::ComputeBackendKind> getBackendKind() const noexcept;

#if defined(GLADIUS_ENABLE_WEBGPU)
        /// @brief Non-blocking WebGPU bounds probe; awaitable from the browser event loop.
        [[nodiscard]] compute::AsyncTask<std::optional<compute::BoundsResult>> computeModelBoundsAsync(
          bool usePreviewTarget = false);
#endif

        /**
         * @brief Why the most recent bounds probe could not be trusted, if it could not.
         * @details Probing costs a full grid sample, so the reason is remembered by whichever call
         *          ran the probe instead of re-probing per agent turn. Empty when the last probe for
         *          the current model was authoritative or no probe has run.
         */
        [[nodiscard]] std::optional<compute::BoundsFailureDiagnostic> getBoundsFailure() const;

        /// @brief Bounds diagnostics of the most recent thumbnail capture, if it needed a fallback.
        [[nodiscard]] std::optional<compute::BoundsFailureDiagnostic> getCaptureBoundsFailure() const;

        /**
         * @brief Captures independent document data for background native 3MF serialization.
         * @throws std::runtime_error if the document has no assembly or Lib3MF model.
         */
        [[nodiscard]] io::SaveSnapshot createSaveSnapshot() const;

        /// @return Monotonically increasing version of persisted document changes.
        [[nodiscard]] uint64_t saveVersion() const;

        /// @return Identity of the logical document contents currently loaded in this object.
        [[nodiscard]] io::DocumentIdentity documentIdentity() const;

        /**
         * @brief Applies bookkeeping for a completed background save.
         * @return true when the saved snapshot is still the current document version.
         */
        bool completeSave(std::filesystem::path filename,
                  io::DocumentIdentity snapshotDocumentIdentity,
                  uint64_t snapshotVersion);

        void newModel();
        void newEmptyModel();
        void newFromTemplate();

        /// @brief Backend-neutral result of compiling the current model's GPU program.
        struct ProgramCompileResult
        {
            bool ok{};
            std::string backend;
            std::string message;
        };

        /// @brief Refreshes the model and compiles its GPU program on the selected backend.
        /// OpenCL compiles the slicer program; WebGPU lowers the flattened graph to WGSL and
        /// compiles it inside a Dawn validation error scope.
        [[nodiscard]] ProgramCompileResult compileModelProgramBlocking();

        /// @return The domain the selected backend evaluates the model on.
        [[nodiscard]] compute::RenderEvaluationDomain getEvaluationDomain() const;

        /// @return true if the parameter values were successfully pushed to the GPU
        bool updateParameter();
        void updateParameterRegistration();
        void updatePayload();
        void refreshModelBlocking();

        void exportAsStl(std::filesystem::path const & filename);
        void exportAsStl(std::filesystem::path const & filename,
                         io::StlExportOptions const & options,
                         io::MeshExportCancellationPredicate shouldCancel = {});
        /// @brief Export a geometry-only 3MF mesh through the selected WebGPU backend.
        void exportAs3mf(std::filesystem::path const & filename,
                         io::StlExportOptions const & options,
                         io::MeshExportCancellationPredicate shouldCancel = {});
        void exportMesh(io::MeshExportRequest const & request,
                io::MeshExportCancellationPredicate shouldCancel = {},
                io::MeshExportProgressCallback reportProgress = {});
#if defined(GLADIUS_ENABLE_WEBGPU)
        /// @brief Non-blocking mesh export for WebGPU backends. Drive it with io::SteppedMeshExportJob.
        [[nodiscard]] compute::AsyncTask<void> exportMeshAsync(io::MeshExportRequest request,
                                                                io::MeshExportCancellationPredicate shouldCancel = {},
                                                                io::MeshExportProgressCallback reportProgress = {});
#endif

        void markFileAsChanged();

        /// @brief Check if the file has unsaved changes.
        [[nodiscard]] bool isFileChanged() const { return m_fileChanged; }

        void invalidatePrimitiveData();
        nodes::SharedAssembly getAssembly() const;
        nodes::SharedAssembly getFlatAssembly() const;
        /// @brief Returns the assembly to render in the preview window (filtered when a preview target is active).
        [[nodiscard]] nodes::SharedAssembly getPreviewAssembly() const;
        /// @brief Returns the flattened assembly to render in the preview window (filtered when a preview target is active).
        [[nodiscard]] nodes::SharedAssembly getPreviewFlatAssembly() const;
        /// @brief Returns all selectable preview render targets for the current 3MF document.
        [[nodiscard]] std::vector<PreviewRenderTargetOption> getPreviewRenderTargetOptions() const;
        /// @brief Returns the currently active preview render target.
        [[nodiscard]] PreviewRenderTarget getPreviewRenderTarget() const;
        /// @brief Selects which portion of the 3MF document is shown in the preview window.
        /// Keeps the canonical assembly, saving, exporting, and slicing on the full document.
        void setPreviewRenderTarget(PreviewRenderTarget const & target);
        /// @brief Returns true if @p target is currently hidden in the preview window.
        [[nodiscard]] bool isPreviewTargetHidden(PreviewRenderTarget const & target) const;
        /// @brief Shows or hides @p target in the preview window without affecting the document.
        void setPreviewTargetHidden(PreviewRenderTarget const & target, bool hidden);
        /// @brief Returns true if at least one preview target is hidden.
        [[nodiscard]] bool hasHiddenPreviewTargets() const;
        /// @brief Returns a snapshot of all currently hidden preview targets.
        [[nodiscard]] std::vector<PreviewRenderTarget> getHiddenPreviewTargets() const;
        /// @brief Restores a previously captured hidden preview target set and rebuilds the preview assembly.
        void setHiddenPreviewTargets(std::vector<PreviewRenderTarget> const & hiddenTargets);
        /// @brief Clears all hidden preview targets and resets to Full Document.
        void showAllPreviewTargets();
        /// @brief Monotonic counter incremented whenever the active preview target or hidden set changes.
        [[nodiscard]] std::uint64_t previewTargetRevision() const noexcept;
        /// @brief Re-enumerates selectable preview render targets from the current 3MF model.
        void refreshPreviewRenderTargetOptions();
        /// @brief Copy runtime numeric values into the cached flattened model without rebuilding its graph.
        void updateFlatAssemblyParameterValues();

        /**
         * @brief Get the current assembly filename
         * @return The current assembly filename if available, empty optional otherwise
         */
        std::optional<std::filesystem::path> getCurrentAssemblyFilename() const;

        float getFloatParameter(ResourceId modelId,
                                std::string const & nodeName,
                                std::string const & parameterName);

        void setFloatParameter(ResourceId modelId,
                               std::string const & nodeName,
                               std::string const & parameterName,
                               float value);

        std::string & getStringParameter(ResourceId modelId,
                                         std::string const & nodeName,
                                         std::string const & parameterName);

        void setStringParameter(ResourceId modelId,
                                std::string const & nodeName,
                                std::string const & parameterName,
                                std::string const & value);

        nodes::float3 & getVector3fParameter(ResourceId modelId,
                                             std::string const & nodeName,
                                             std::string const & parameterName);

        void setVector3fParameter(ResourceId modelId,
                                  std::string const & nodeName,
                                  std::string const & parameterName,
                                  nodes::float3 const & value);

        [[nodiscard]] PolyLines generateContour(float z,
                                                nodes::SliceParameter const & sliceParameter);

        /// WebGPU contour path used when no OpenCL core is available. Evaluates the
        /// flattened model analytically on a grid via WebGPU and extracts contours on
        /// the CPU through GridContourBuilder.
        [[nodiscard]] PolyLines generateContourWebGpu(float z,
                                                                                                            nodes::SliceParameter const & sliceParameter,
                                                                                                            std::optional<compute::RenderBounds> modelBounds =
                                                                                                                std::nullopt);

        /// Evaluates a 2D XY signed-distance grid at height @p z (mm) over @p clippingArea
        /// using the active backend, for plane-intersection inspection and validation.
        [[nodiscard]] std::optional<slicer::SdfGrid> sampleSdfSlice(float z,
                                                                    float4 clippingArea,
                                                                    int width = 128,
                                                                    int height = 128);

        /// Evaluates the model SDF on an arbitrary resolved intersection plane for area/contour metrics.
        [[nodiscard]] std::vector<float> sampleSdfPlane(
          compute::ResolvedPlaneIntersection const & plane,
          std::uint32_t sampleWidth = 256u,
          std::uint32_t sampleHeight = 256u,
          bool usePreviewTarget = false);

#if defined(GLADIUS_ENABLE_WEBGPU)
        /// Asynchronously evaluates the model SDF on an arbitrary resolved intersection plane.
        [[nodiscard]] compute::AsyncTask<std::vector<float>> sampleSdfPlaneAsync(
          compute::ResolvedPlaneIntersection const & plane,
          std::uint32_t sampleWidth = 256u,
          std::uint32_t sampleHeight = 256u,
          bool usePreviewTarget = false);
#endif

        /// Runs a blocking analytic bounds probe on the WebGPU backend for the current
        /// flattened assembly. Returns std::nullopt when no WebGPU bounds service is
        /// available or the probe did not complete.
        [[nodiscard]] std::optional<compute::BoundsResult> computeModelBoundsBlocking(
          bool usePreviewTarget = false);

        /// @brief Like computeModelBoundsBlocking but only returns results whose extent is a
        /// usable numeric measurement (carrying an error margin). Returns std::nullopt for
        /// placeholders, fallbacks, clipped or otherwise unusable outcomes.
        [[nodiscard]] std::optional<compute::BoundsResult> computeProbeBoundsIfUsable();

        [[nodiscard]] BoundingBox computeBoundingBox();

        [[nodiscard]] Mesh generateMesh() const;

        [[nodiscard]] BitmapChannels & getBitmapChannels();

        [[nodiscard]] nodes::GeneratorContext & getGeneratorContext();

        [[nodiscard]] SharedComputeContext getComputeContext() const;

        [[nodiscard]] events::SharedLogger getSharedLogger() const;

        [[nodiscard]] std::shared_ptr<ComputeCore> getCore();

        void set3mfModel(Lib3MF::PModel model);

        [[nodiscard]] Lib3MF::PModel get3mfModel() const;

        nodes::Model & createNewFunction();
        nodes::Model & createLevelsetFunction(std::string const & name);
        nodes::Model & copyFunction(nodes::Model const & sourceModel, std::string const & name);
        nodes::Model & wrapExistingFunction(nodes::Model & sourceModel, std::string const & name);

        void injectSmoothingKernel(std::string const & kernel);

        nodes::BuildItems::iterator addBuildItem(nodes::BuildItem && item);

        [[nodiscard]] nodes::BuildItems const & getBuildItems() const;
        void clearBuildItems();

        void replaceMeshResource(ResourceKey const & key, SharedMesh mesh);

        std::optional<ResourceKey> addMeshResource(std::filesystem::path const & filename);
#if defined(GLADIUS_ENABLE_OPENVDB)
        ResourceKey addMeshResource(vdb::TriangleMesh && mesh, std::string const & name);
#endif

        void deleteResource(ResourceId id);
        void deleteResource(ResourceKey key);

        void deleteFunction(ResourceId id);

        ResourceManager & getResourceManager();
        ResourceManager const & getResourceManager() const;

        void addBoundingBoxAsMesh();
        void addCustomBoxMesh(float width,
                              float height,
                              float depth,
                              float startX = 0.0f,
                              float startY = 0.0f,
                              float startZ = 0.0f);

        void addMeshAsBeamLattice(std::filesystem::path const & stlFilename, float beamRadius);

        ResourceKey addImageStackResource(std::filesystem::path const & path);

        /// Import image stack with padding support - returns ImportResult for notification handling
        io::ImportResult addImageStackResourceWithPadding(std::filesystem::path const & path);

        // syncing of the 3MF model with the document

        /**
         * @brief Updates the 3MF model with the current state of the document.
         *
         */
        void update3mfModel();

        /**
         * @brief Updates the document from the 3MF model.
         *
         */
        void updateDocumentFrom3mfModel(bool skipImplicitFunctions = false);

        /**
         * @brief Checks if a resource can be safely deleted, without dependencies.
         * @param key The key of the resource to check.
         * @return Result containing removal possibility and dependent items.
         */
        gladius::io::CanResourceBeRemovedResult isItSafeToDeleteResource(ResourceKey key);

        /**
         * @brief Removes all resources that are not used by any build item.
         *
         * This method identifies resources that are not directly or indirectly referenced
         * by any build item and removes them from the model. It uses the ResourceDependencyGraph
         * to find unused resources and safely delete them.
         *
         * @return The number of resources that were removed
         */
        std::size_t removeUnusedResources();

        /**
         * @brief Updates the resource dependency graph and finds all unused resources.
         *
         * This method is a public version that updates the dependency graph and returns
         * unused resources without deleting them.
         *
         * @return Vector of resource pointers that can be safely removed.
         */
        std::vector<Lib3MF::PResource> findUnusedResources();

        /**
         * @brief Get a stable snapshot of the ResourceDependencyGraph.
         *
         * @return A shared snapshot, or an empty pointer if the graph is not available.
         */
        [[nodiscard]] std::shared_ptr<const gladius::io::ResourceDependencyGraph>
        getResourceDependencyGraphSnapshot() const;

        /**
         * @brief Get the ResourceDependencyGraph object.
         * @return A pointer to the graph, or nullptr if it is not available.
         * @note Prefer getResourceDependencyGraphSnapshot() when retaining the graph.
         */
        [[nodiscard]] const gladius::io::ResourceDependencyGraph *
        getResourceDependencyGraph() const;

        /**
         * @brief Rebuilds the dependency graph for the current 3MF model
         *
         * Creates a new ResourceDependencyGraph and builds the graph for the currently loaded 3MF
         * model. This is used to track dependencies between resources for safe resource deletion.
         */
        void rebuildResourceDependencyGraph();

        /**
         * @brief Mark validation as needing to be re-run.
         *
         * Called when the graph structure changes (nodes added/removed, connections changed).
         * The next call to validateAssemblyIfDirty() will re-run validation.
         */
        void markValidationDirty();

        /**
         * @brief Validate the assembly only if marked dirty.
         *
         * Efficient method for UI use - only re-validates when the graph has changed.
         * Clears the dirty flag after validation.
         *
         * @param context The validation context (Interactive, FileLoad, or Api)
         * @return True if the assembly is valid, false otherwise
         */
        bool validateAssemblyIfDirty(nodes::ValidationContext context = nodes::ValidationContext::Interactive);

        /**
         * @brief Validates the current assembly
         *
         * Validates the assembly using the nodes::Validator.
         * Populates the issue list with any validation errors.
         * When called during file loading or API operations, also logs events.
         *
         * @param context The validation context (Interactive, FileLoad, or Api)
         * @return True if the assembly is valid, false otherwise
         */
        bool validateAssembly(nodes::ValidationContext context = nodes::ValidationContext::Interactive);

        /**
         * @brief Get the issue list containing validation errors and warnings
         *
         * @return Reference to the issue list
         */
        nodes::IssueList& getIssueList();

        /**
         * @brief Get the issue list containing validation errors and warnings (const version)
         *
         * @return Const reference to the issue list
         */
        nodes::IssueList const& getIssueList() const;

        /**
         * @brief Get the backup manager instance
         *
         * @return BackupManager& Reference to the backup manager
         */
        BackupManager & getBackupManager();

        /**
         * @brief Get the backup manager instance (const version)
         *
         * @return const BackupManager& Const reference to the backup manager
         */
        const BackupManager & getBackupManager() const;

        /**
         * @brief Set whether the application is running in UI mode
         *
         * This determines whether automatic backups should be created.
         * When false (API/library mode), no backups are created.
         *
         * @param uiMode True if UI is active, false for API/library usage
         */
        void setUiMode(bool uiMode);

        /**
         * @brief Check if the application is running in UI mode
         *
         * @return true if UI mode is active, false otherwise
         */
        bool isUiMode() const;

        /// Set the mesh-repair configuration that any subsequent 3MF import will
        /// apply to triangle meshes before BVH construction. Defaults to all-disabled.
        void setMeshRepairConfig(mesh_repair::MeshRepairConfig const & cfg)
        {
            m_meshRepairConfig = cfg;
        }

        [[nodiscard]] mesh_repair::MeshRepairConfig const & getMeshRepairConfig() const noexcept
        {
            return m_meshRepairConfig;
        }

        /// Set the mesh-SDF evaluation configuration that subsequent 3MF imports
        /// apply while constructing spatial mesh resources.
        void setMeshSdfEvaluationConfig(MeshSdfEvaluationConfig const & cfg)
        {
            m_meshSdfEvaluationConfig = cfg;
        }

        [[nodiscard]] MeshSdfEvaluationConfig const & getMeshSdfEvaluationConfig() const noexcept
        {
            return m_meshSdfEvaluationConfig;
        }

        /// Runtime NanoVDB build policy derived from the current caller context and compute
        /// device limits.
        [[nodiscard]] NanoVdbBuildPolicy getNanoVdbBuildPolicy() const;

        /// Summarize NanoVDB build issues on currently loaded mesh resources, if any.
        [[nodiscard]] NanoVdbBuildIssueSummary getNanoVdbBuildIssueSummary() const;

        /// Summarize mesh topology diagnostics on currently loaded mesh resources, if any.
        [[nodiscard]] MeshQualityIssueSummary getMeshQualityIssueSummary() const;

        /// Queue applying the mesh-SDF evaluation configuration to existing mesh resources.
        /// Heavy resource rebuild/upload work is folded into the debounced background refresh so
        /// the UI can keep showing the current preview.
        /// @return Number of mesh resources that need a background update.
        std::size_t queueMeshSdfEvaluationConfigUpdate(MeshSdfEvaluationConfig const & cfg);

        void updateFlatAssembly();
        [[nodiscard]] nodes::SharedAssembly flattenAssembly(nodes::Assembly const & source) const;
        void rebuildPreviewAssemblyLocked(NanoVdbBuildPolicy const & nanoVdbBuildPolicy);
        void refreshPreviewRenderTargetOptionsLocked();

      private:
#if defined(GLADIUS_ENABLE_WEBGPU)
        void exportWebGpuMesh(io::MeshExportRequest const & request,
                              io::MeshExportCancellationPredicate shouldCancel = {},
                              io::MeshExportProgressCallback reportProgress = {});
        compute::AsyncTask<void> exportWebGpuMeshAsync(io::MeshExportRequest request,
                                                       io::MeshExportCancellationPredicate shouldCancel = {},
                                                       io::MeshExportProgressCallback reportProgress = {});
#endif

        enum class RefreshMode
        {
            Normal,
            InteractiveFirst
        };

        [[nodiscard]] nodes::VariantParameter &
        findParameterOrThrow(ResourceId modelId,
                             std::string const & nodeName,
                             std::string const & parameterName);

        void loadImpl(const std::filesystem::path & filename);
        void mergeImpl(const std::filesystem::path & filename);
        [[nodiscard]] bool refreshModelAsync();
        [[nodiscard]] bool canScheduleModelRefresh();
        [[nodiscard]] bool schedulePreparedModelRefresh();
                [[nodiscard]] bool prepareAssemblyForRefresh(
                    nodes::ValidationContext context = nodes::ValidationContext::Interactive);
        /// @brief prepareAssemblyForRefresh() body for callers that already hold the
        /// assembly mutex; the mutex is not recursive so it must not be re-locked here.
        [[nodiscard]] bool prepareAssemblyForRefreshLocked(
            nodes::ValidationContext context = nodes::ValidationContext::Interactive);
        void loadAllMeshResources();
        void refreshWorker(RefreshMode refreshMode = RefreshMode::Normal);
        [[nodiscard]] std::optional<MeshSdfEvaluationConfig> takePendingMeshSdfEvaluationConfig();
        std::size_t applyMeshSdfEvaluationConfigToResources(MeshSdfEvaluationConfig const & cfg);

        /// Dispatch a structural update via the existing refresh pipeline.
        /// @return true if a compilation was launched, false if one was already running.
        bool dispatchStructuralUpdate();

        /// @brief Same as dispatchStructuralUpdate() but for a caller that already holds the
        /// assembly token, so the refresh pre-pass does not try to re-lock the non-recursive
        /// assembly mutex.
        /// @return true if a compilation was launched, false if one was already running.
        bool dispatchStructuralUpdateWithAssemblyToken(std::optional<AssemblyToken> && assemblyToken);

        void updateMemoryOffsets();

        void saveBackup();

        std::unique_ptr<nodes::GeneratorContext> m_generatorContext;
#if defined(GLADIUS_ENABLE_WEBGPU)
        /// Lazily created WebGPU contour generator used when no OpenCL core exists.
        /// The out-of-line destructor keeps the incomplete type safe here.
        mutable std::unique_ptr<webgpu::WebGPUContourGenerator> m_webGpuContourGenerator;
#endif
        nodes::SharedAssembly m_assembly;
        nodes::SharedAssembly m_flatAssembly;

        mutable std::mutex m_previewTargetMutex;
        PreviewRenderTarget m_previewRenderTarget{};
        std::vector<PreviewRenderTarget> m_previewHiddenTargets{};
        std::vector<PreviewRenderTargetOption> m_previewRenderTargetOptions{};
        nodes::SharedAssembly m_previewAssembly;
        nodes::SharedAssembly m_previewFlatAssembly;
        std::atomic<std::uint64_t> m_previewTargetRevision{0u};

        std::filesystem::path m_modelFileName;
        std::optional<std::filesystem::path> m_currentAssemblyFileName;
        std::string m_agentSessionJson;
        mutable std::mutex m_agentSessionMutex;
        std::shared_ptr<ComputeCore> m_core;
        compute::IBackendRuntime * m_backendRuntime{nullptr};
        std::atomic<std::uint64_t> m_webGpuExportSceneGeneration{std::uint64_t{1} << 63u};
        events::SharedLogger m_logger;
        std::atomic<bool> m_fileChanged{false};
        std::atomic<uint64_t> m_saveVersion{0};
        std::atomic<io::DocumentIdentity> m_documentIdentity{0};
        std::atomic<bool> m_parameterDirty{false};
        std::atomic<bool> m_contoursDirty{false};

        /// Mesh repair configuration applied at 3MF import time.
        mesh_repair::MeshRepairConfig m_meshRepairConfig{};

        /// Mesh SDF evaluation configuration applied to newly imported spatial meshes.
        MeshSdfEvaluationConfig m_meshSdfEvaluationConfig{};

        std::atomic<NanoVdbFailurePolicy> m_nanovdbFailurePolicy{NanoVdbFailurePolicy::Degrade};

        mutable std::mutex m_pendingMeshSdfEvaluationConfigMutex;
        std::optional<MeshSdfEvaluationConfig> m_pendingMeshSdfEvaluationConfig;

        bool m_primitiveDateNeedsUpdate{true};

        BitmapChannels m_channels;

        Lib3MF::PModel m_3mfmodel;

        std::future<void> m_futureModelRefresh;
        std::future<void> m_futureFileLoad;
        std::atomic<bool> m_isLoading{false};
        mutable std::mutex m_loadingErrorMutex;
        std::string m_loadingError;

        nodes::BuildItems m_buildItems;

        // last backup time
        std::chrono::time_point<std::chrono::system_clock> m_lastBackupTime;

        /// Dependency graph for resource removal checks
        std::shared_ptr<gladius::io::ResourceDependencyGraph> m_resourceDependencyGraph;
        mutable std::mutex m_resourceDependencyGraphMutex;

        /// Mutex for protecting m_assembly
        mutable std::mutex m_assemblyMutex;

        /// Backup manager for handling file backups
        BackupManager m_backupManager;

        /// Flag to track if UI mode is active (determines if backups should be created)
        bool m_uiMode = false;

        /// Flag to track if validation needs to be re-run
        std::atomic<bool> m_validationDirty{true};

        /// Issue list containing validation errors and warnings
        nodes::IssueList m_issueList;

        /// Structural edit epoch — monotonically increasing on each structural graph edit.
        StructuralEditEpoch m_structuralEditEpoch{0};

        /// Debouncer controlling when the background structural update is dispatched.
        StructuralEditDebouncer m_structuralDebouncer;

        /// @brief Bounds failure of the last probe, with the epoch it belongs to.
        struct CachedBoundsFailure
        {
            uint64_t epoch{};
            compute::BoundsFailureDiagnostic failure;
        };

        mutable std::mutex m_boundsFailureMutex;
        mutable std::optional<CachedBoundsFailure> m_boundsFailure;
        mutable std::optional<CachedBoundsFailure> m_captureBoundsFailure;

        void rememberBoundsFailure(std::optional<compute::BoundsResult> const & result) const;
        void rememberCaptureBoundsFailure(std::uint64_t generation,
                                          std::optional<compute::BoundsResult> const & result) const;
    };

    using SharedDocument = std::shared_ptr<Document>;

    /**
     * @brief RAII guard that temporarily switches a Document's preview target to Full Document
     *        (clearing any hidden targets) and restores the previous preview state on scope exit.
     */
    class ScopedFullPreviewTarget
    {
      public:
        explicit ScopedFullPreviewTarget(Document * document)
            : m_document(document)
        {
            if (m_document == nullptr)
            {
                return;
            }
            m_previousTarget = m_document->getPreviewRenderTarget();
            m_previousHidden = m_document->getHiddenPreviewTargets();
            if (!m_previousTarget.isFullDocument() || !m_previousHidden.empty())
            {
                m_needsRestore = true;
                m_document->showAllPreviewTargets();
            }
        }

        ScopedFullPreviewTarget(ScopedFullPreviewTarget const &) = delete;
        ScopedFullPreviewTarget & operator=(ScopedFullPreviewTarget const &) = delete;
        ScopedFullPreviewTarget(ScopedFullPreviewTarget &&) = delete;
        ScopedFullPreviewTarget & operator=(ScopedFullPreviewTarget &&) = delete;

        ~ScopedFullPreviewTarget()
        {
            if (m_document == nullptr || !m_needsRestore)
            {
                return;
            }
            if (!m_previousHidden.empty())
            {
                m_document->setHiddenPreviewTargets(m_previousHidden);
            }
            else if (!m_previousTarget.isFullDocument())
            {
                m_document->setPreviewRenderTarget(m_previousTarget);
            }
        }

      private:
        Document * m_document = nullptr;
        PreviewRenderTarget m_previousTarget{};
        std::vector<PreviewRenderTarget> m_previousHidden{};
        bool m_needsRestore = false;
    };
}
