#pragma once

#include "Document.h"
#include "ExportState.h"
#include "FileDialogService.h"
#include "ImageStackView.h"
#include "ResourceKey.h"

#include <unordered_map>

namespace gladius::ui
{
    class ModelEditor;

    /// @brief Identifies async file dialog operations in ResourceView
    enum class ResourceViewDialogOp
    {
        None,
        ImportImageStack,
        AddMesh
    };

    class ResourceView
    {
      public:
        /// @brief Render all resource sections (mesh resources followed by image stacks).
        void render(SharedDocument document);

        /// @brief Render the mesh resources section.
        void renderMeshResources(SharedDocument document);

        /// @brief Render the image stacks section.
        void renderImageStacks(SharedDocument document);

        /// @brief Set the export state for blocking UI modifications during export
        void setExportState(ExportState * state)
        {
            m_exportState = state;
        }

        /// @brief Set the model editor for undo support in transforms (T060)
        void setModelEditor(ModelEditor * editor)
        {
            m_modelEditor = editor;
        }

      private:
        void addMesh(SharedDocument document);
        void processAsyncFileDialog(SharedDocument document);

        /**
         * @brief Renders a dropdown for selecting a VolumeData resource for a mesh
         *
         * @param document The document containing the resources
         * @param model3mf The 3MF model containing the resources
         * @param mesh The mesh object to associate with a VolumeData resource
         *
         * @return true if the VolumeData association was modified
         */
        bool renderVolumeDataDropdown(SharedDocument document,
                                      Lib3MF::PModel model3mf,
                                      std::shared_ptr<Lib3MF::CMeshObject> mesh) const;

        // Dialog state for custom box creation
        bool m_showCustomBoxDialog = false;
        float m_boxWidth = 400.0f;
        float m_boxHeight = 400.0f;
        float m_boxDepth = 400.0f;
        float m_boxStartX = 0.0f;
        float m_boxStartY = 0.0f;
        float m_boxStartZ = 0.0f;

        // Dialog state for STL to beam lattice import
        bool m_showStlToBeamLatticeDialog = false;
        std::string m_beamLatticeStlFilename;
        float m_beamDiameter = 1.0f;

        // Dialog state for FunctionFromImage3D creation
        bool m_showCreateFunctionDialog = false;
        std::string m_newFunctionName;
        std::optional<ResourceId> m_pendingImageStackId;

        // Async file dialog
        AsyncFileDialog m_asyncFileDialog;
        ResourceViewDialogOp m_asyncDialogOp{ResourceViewDialogOp::None};

        // Export state for blocking UI modifications
        ExportState * m_exportState{nullptr};

        // Model editor for undo support (T060)
        ModelEditor * m_modelEditor{nullptr};

        // ImageStackView instances per resource
        std::unordered_map<ResourceKey, ImageStackView> m_imageStackViews;
    };
}