#pragma once

#include "BeamLatticeResource.h"
#include "Mesh.h"
#include "MeshRepair.h"
#include "MeshSdfMethod.h"
#include "PreviewRenderTarget.h"
#include "nodes/Assembly.h"
#include "nodes/Model.h"

#include <filesystem>
#include <set>
#include <unordered_map>
#include <vector>

#include "EventLogger.h"

#include <lib3mf_implicit.hpp>

namespace gladius::io
{
    /**
     * @brief Structure to represent duplicated implicit functions.
     *
     * This structure holds two implicit functions that are considered duplicates:
     * one from the original function list and one from the extended model.
     */
    struct Duplicates
    {
        Lib3MF::PImplicitFunction originalFunction; ///< Function from the original list
        Lib3MF::PImplicitFunction
          duplicateFunction; ///< Duplicated function from the extended model
    };
}

namespace gladius
{
    class Document;
}

namespace gladius::nodes
{
    class Builder;
}

namespace gladius::io
{
    using MeshId = int;

    using MeshResources = std::unordered_map<MeshId, SharedMesh>;

    using Id3mfToNodeMap = std::unordered_map<std::string, gladius::nodes::NodeBase *>;
    using NodeMaps = std::unordered_map<ResourceId, Id3mfToNodeMap>;

    class Importer3mf
    {
      public:
        explicit Importer3mf(events::SharedLogger logger);

        /// Configure mesh-repair operations to apply to every imported triangle
        /// mesh before BVH construction. Defaults to all-disabled (no repair).
        void setMeshRepairConfig(mesh_repair::MeshRepairConfig const & cfg)
        {
            m_meshRepairConfig = cfg;
        }

        /// Configure mesh-SDF evaluation for spatial mesh resources created by this importer.
        void setMeshSdfEvaluationConfig(MeshSdfEvaluationConfig const & cfg)
        {
            m_meshSdfEvaluationConfig = cfg;
        }

        /// Configure the runtime NanoVDB build policy for spatial meshes created by this importer.
        void setNanoVdbBuildPolicy(NanoVdbBuildPolicy const & policy)
        {
            m_nanovdbBuildPolicy = policy;
        }

        void load(std::filesystem::path const & filename, Document & doc);

        void merge(std::filesystem::path const & filename, Document & doc);

        /// Merge a pre-loaded model into the document.
        /// Use this when the source model has already been pruned (e.g. selective import).
        void merge(Lib3MF::PModel const & sourceModel,
                   std::filesystem::path const & sourceFilename,
                   Document & doc);

        [[nodiscard]] Lib3MF::PWrapper get3mfWrapper() const;

        /**
         * @brief Loads all mesh objects from a 3MF model and adds them to the document.
         *
         * @param model The 3MF model to load the mesh objects from.
         * @param doc The document to add the loaded mesh objects to.
         */
        void loadMeshes(Lib3MF::PModel model, Document & doc);

        /**
         * @brief Loads only mesh objects whose 3MF resource IDs are in @p resourceIds.
         *
         * The filter is intended for first-frame reachability loading; pass the
         * closure returned by ResourceDependencyGraph::getAllRequiredResourceIdsForBuildItems().
         */
        void loadMeshes(Lib3MF::PModel model,
                Document & doc,
                std::set<Lib3MF_uint32> const & resourceIds);

        /**
         * @brief Loads all build items from a 3MF model and adds them to the document.
         *
         * @param model The 3MF model to load the build items from.
         * @param doc The document to add the loaded build items to.
         */
        void loadBuildItems(Lib3MF::PModel model, Document & doc);

        /**
         * @brief Enumerates selectable preview render targets from a 3MF model.
         *
         * Returns FullDocument followed by each BuildItem and recursively nested Components.
         * Cyclic component references are guarded against.
         */
        [[nodiscard]] static std::vector<PreviewRenderTargetOption>
        enumeratePreviewRenderTargets(Lib3MF::PModel const & model);

        /**
         * @brief Builds a preview-only assembly model for the specified render target.
         *
         * Leaves @p doc's canonical assembly untouched while reusing its loaded resources
         * and function models. World transforms along the build-item/component path are
         * composed and inverted once at each leaf object.
         *
         * @return true if the target was resolved and populated into @p previewModel.
         */
        bool buildPreviewAssembly(Lib3MF::PModel model,
                                  Document & doc,
                                  PreviewRenderTarget const & target,
                                  nodes::Model & previewModel,
                                  std::vector<PreviewRenderTarget> const & hiddenTargets = {});

        /**
         * @brief Loads all implicit functions from a 3MF model and adds them to the document.
         *
         * @param model The 3MF model to load the implicit functions from.
         * @param doc The document to add the loaded implicit functions to.
         */
        void loadImplicitFunctions(Lib3MF::PModel model, Document & doc);

        /**
         * @brief Loads all implicit functions from a 3MF model and adds them to the document,
         * except for those identified as duplicates.
         *
         * This function is similar to loadImplicitFunctions, but it skips loading any functions
         * that are included in the duplicates list. This is useful for avoiding the creation
         * of duplicate functions when merging 3MF models.
         *
         * @param model The 3MF model to load the implicit functions from.
         * @param doc The document to add the loaded implicit functions to.
         * @param duplicates Vector of Duplicates structs containing functions to be skipped.
         */
        void loadImplicitFunctionsFiltered(Lib3MF::PModel model,
                                           Document & doc,
                                           std::vector<Duplicates> const & duplicates);

        /**
         * @brief Loads all component objects from a 3MF model and adds them to the document.
         *
         * @param model The 3MF model to load the component objects from.
         * @param doc The document to add the loaded component objects to.
         */

        void loadComponentObjects(Lib3MF::PModel model, Document & doc);

        /**
         * @brief Replaces references to duplicated functions in an implicit function graph.
         *
         * This method iterates through all implicit functions in the model. For each function,
         * it identifies nodes of type ConstResourceID that reference a duplicated function,
         * and replaces those references with the original function.
         *
         * @param duplicates Vector of Duplicates structs containing pairs of original and duplicate
         * functions
         * @param model The 3MF model containing functions that may reference duplicate functions
         */
        void replaceDuplicatedFunctionReferences(std::vector<Duplicates> const & duplicates,
                                                 Lib3MF::PModel const & model) const;

        /**
         * @brief Merges a source model into the document's 3MF model, de-duplicating functions.
         *
         * @param sourceModel The model to merge from.
         * @param sourceFilename Source file name, used for logging only.
         * @param doc The target document.
         * @return The resource IDs of the merged implicit functions that were de-duplicated
         * (their references were redirected to the pre-existing originals), ordered like the
         * duplicate functions found in the source model.
         */
        std::vector<Lib3MF_uint32>
        mergeModelWithDeduplication(Lib3MF::PModel const & sourceModel,
                                    std::filesystem::path const & sourceFilename,
                                    Document & doc);

        /**
         * @brief Loads all implicit functions of a source model that are not loaded yet.
         *
         * Functions that are already loaded are skipped, and functions removed from the source
         * model by de-duplication are ignored.
         *
         * @param sourceModel The model whose implicit functions should be loaded.
         * @param doc The target document.
         */
        void refreshImplicitFunctions(Lib3MF::PModel const & sourceModel,
                                      std::set<Lib3MF_uint32> const & skipResourceIds,
                                      Document & doc);

      private:
        friend std::vector<Lib3MF_uint32>
        mergeModelWithDeduplication(Lib3MF::PModel const &, std::filesystem::path const &,
                                    Document &);

        void logWarnings(std::filesystem::path const & filename, Lib3MF::PReader reader);

        nodes::Port * resolveInput(nodes::Model & model, Lib3MF::PImplicitPort & input);

        /**
         * @brief Loads a mesh object from a 3MF model and adds it to the document.
         *
         * @param model The 3MF model to load the mesh obj  ect from.
         * @param meshObject The mesh object to load.
         * @param doc The document to add the loaded mesh object to.
         */
        void
        loadMeshIfNecessary(Lib3MF::PModel model, Lib3MF::PMeshObject meshObject, Document & doc);

        /**
         * @brief Loads a beam lattice from a mesh object if present and adds it to the document.
         *
         * @param model The 3MF model containing the mesh object.
         * @param meshObject The mesh object that may contain a beam lattice.
         * @param doc The document to add the loaded beam lattice to.
         */
        void loadBeamLatticeIfNecessary(Lib3MF::PModel model,
                                        Lib3MF::PMeshObject meshObject,
                                        Document & doc);

        void addMeshObject(Lib3MF::PModel model,
                           ResourceKey const & key,
                           Lib3MF::PMeshObject meshObject,
                           nodes::Matrix4x4 const & trafo,
                           Document & doc);

        void addBeamLatticeObject(Lib3MF::PModel model,
                                  ResourceKey const & key,
                                  Lib3MF::PMeshObject meshObject,
                                  nodes::Matrix4x4 const & trafo,
                                  Document & doc);

        void addVolumeData(Lib3MF::PVolumeData & volume,
                           Lib3MF::PModel & model,
                           gladius::Document & doc,
                           gladius::nodes::Builder & builder,
                           gladius::nodes::Port & coordinateSystemPort);

        /**
         * @brief Wire the volume data color function into the assembly, if present.
         *
         * @return true if a color function was resolved and wired into the assembly
         */
        bool applyColorProperty(Lib3MF::PVolumeData & volume,
                                Lib3MF::PModel & model,
                                gladius::Document & doc,
                                gladius::nodes::Builder & builder,
                                gladius::nodes::Port & coordinateSystemPort);

        /**
         * @brief Wire the translucency property of a volume data into the assembly, if present.
         *
         * The translucency channel is stored as a generic 3MF volumetric property named
         * "translucency", because lib3mf cannot serialize the dedicated <v:translucency>
         * element yet. The referenced function's scalar output selected by the property's
         * channel name is connected to the assembly's translucency output.
         *
         * @return true if a translucency property was resolved and wired into the assembly
         */
        bool applyTranslucencyProperty(Lib3MF::PVolumeData & volume,
                                       Lib3MF::PModel & model,
                                       gladius::Document & doc,
                                       gladius::nodes::Builder & builder,
                                       gladius::nodes::Port & coordinateSystemPort);

        /**
         * @brief Resolve the implicit function referenced by a function reference.
         *
         * @param reference The 3MF function reference (color or property)
         * @param model The 3MF model holding the referenced function resource
         * @param doc The document whose assembly holds the matching function model
         * @param functionDescription Used to phrase the error when resolution fails
         * @return the function model, or nullptr when the reference cannot be resolved
         */
        [[nodiscard]] nodes::Model *
          resolveFunctionModel(Lib3MF::PFunctionReference const & reference,
                               Lib3MF::PModel & model,
                               gladius::Document & doc,
                               std::string_view functionDescription) const;

        void logImportError(std::string const & message) const;

        void logImportWarning(std::string const & message) const;

        void addLevelSetObject(Lib3MF::PModel model,
                               ResourceKey const & key,
                               Lib3MF::PLevelSet levelSetObject,
                               nodes::Matrix4x4 const & trafo,
                               Document & doc);

        void addBooleanObject(Lib3MF::PModel model,
                      Lib3MF::PBooleanObject booleanObject,
                      nodes::Matrix4x4 const & trafo,
                      Document & doc);

        nodes::Port & buildBooleanSdf(Lib3MF::PModel const & model,
                           Lib3MF::PBooleanObject const & booleanObject,
                           nodes::Port & coordinateSystemPort,
                           nodes::Model & target,
                           Document & doc);

        nodes::Port & buildObjectSdf(Lib3MF::PModel const & model,
                          Lib3MF::PObject const & object,
                          nodes::Port & coordinateSystemPort,
                          nodes::Model & target,
                          Document & doc);

        nodes::Port & createLevelSetSdfNode(Lib3MF::PModel const & model,
                              Lib3MF::PLevelSet const & levelSet,
                              nodes::Port & coordinateSystemPort,
                              nodes::Model & target,
                              Document & doc);

        static nodes::Port & createMeshSdfNode(ResourceKey const & key,
                                 nodes::Port & coordinateSystemPort,
                                 nodes::Model & target);

        static nodes::Port & combineSdf(nodes::Model & target,
                             nodes::Port & lhs,
                             nodes::Port & rhs,
                             Lib3MF::eBooleanOperation operation);

        void loadImageStacks(std::filesystem::path const & filename,
                             Lib3MF::PModel model,
                             Document & doc);

        void createObject(Lib3MF::CObject & objectRes,
                          Lib3MF::PModel & model,
                          gladius::ResourceKey & key,
                          const gladius::nodes::Matrix4x4 & trafo,
                          gladius::Document & doc);

        void processImplicitFunction(Document & doc, Lib3MF::CImplicitFunction * func);

        void processFunctionFromImage3d(Document & doc, Lib3MF::CFunctionFromImage3D * func);

        /**
         * @brief Collects all function resource IDs from a 3MF model.
         *
         * This function iterates through all resources in the model and identifies
         * those that are either implicit functions or functions from 3D images.
         *
         * @param model The 3MF model to collect function resource IDs from.
         * @return A set containing the resource IDs of all functions in the model.
         */
        std::set<Lib3MF_uint32> collectFunctionResourceIds(Lib3MF::PModel const & model) const;

        /**
         * @brief Collects all implicit functions from a 3MF model.
         *
         * This function iterates through all resources in the model and collects
         * all implicit functions (excluding functions from 3D images).
         *
         * @param model The 3MF model to collect implicit functions from.
         * @return A vector containing shared pointers to the implicit functions in the model.
         */
        std::vector<Lib3MF::PImplicitFunction>
        collectImplicitFunctions(Lib3MF::PModel const & model) const;

        /**
         * @brief Finds duplicated implicit functions between original functions and an extended
         * model.
         *
         * This function compares each original function with functions in the extended model
         * to identify duplicates using the FunctionComparator.
         *
         * @param originalFunctions Vector of implicit functions to check for duplicates
         * @param extendedModel The extended model to search in for duplicates
         * @return Vector of Duplicates structs containing the IDs of duplicated functions
         */
        std::vector<Duplicates>
        findDuplicatedFunctions(std::vector<Lib3MF::PImplicitFunction> const & originalFunctions,
                                Lib3MF::PModel const & extendedModel) const;

        void connectOutputs(gladius::nodes::Model & model,
                            gladius::nodes::NodeBase & endNode,
                            Lib3MF::CImplicitFunction & func);

        void connectNode(Lib3MF::CImplicitNode & node3mf,
                         Lib3MF::CImplicitFunction & func,
                         nodes::Model & model);

        BoundingBox computeBoundingBox(Lib3MF::PMeshObject mesh);

        /// @brief Collects mesh resource IDs that are used exclusively as bounding boxes in level
        ///        sets (meshbboxonly=true) and not also referenced as actual geometry.
        /// @return Set of model resource IDs that should be skipped during mesh loading.
        std::set<Lib3MF_uint32> collectBboxOnlyMeshIds(Lib3MF::PModel const & model) const;

        [[nodiscard]] nodes::Model & targetAssemblyModel(Document & doc) const;

        void collectBooleanReferencedMeshIds(Lib3MF::PModel const & model,
                                             Lib3MF::PBooleanObject const & booleanObject,
                                             std::set<Lib3MF_uint32> & meshIds,
                                             std::set<Lib3MF_uint32> & visitedBooleanIds) const;

        Lib3MF::PWrapper m_wrapper{};

        MeshResources m_meshObjects;

        events::SharedLogger m_eventLogger;

        NodeMaps m_nodeMaps;

        nodes::Model * m_targetAssemblyModel = nullptr;

        mesh_repair::MeshRepairConfig m_meshRepairConfig{};
        MeshSdfEvaluationConfig m_meshSdfEvaluationConfig{};
        NanoVdbBuildPolicy m_nanovdbBuildPolicy{};
    };

    void loadFrom3mfFile(std::filesystem::path filename, Document & doc);
    void mergeFrom3mfFile(std::filesystem::path filename, Document & doc);

    /// Merge a pre-loaded (potentially pruned) model into the document.
    void mergeModelInto3mfDoc(Lib3MF::PModel const & sourceModel,
                              std::filesystem::path const & sourceFilename,
                              Document & doc);


}
