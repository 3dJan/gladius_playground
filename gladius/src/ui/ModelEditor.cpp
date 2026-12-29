#include <exception>
#include "CanvasPanController.h"
#include "GamepadActionDispatcher.h"
#include "GamepadState.h"
#include "GamepadVisualFeedback.h"
#include "NodeFocusManager.h"
#include <imgui_internal.h>
#include <imgui_stdlib.h>
#include <imguinodeeditor.h>

#include <algorithm>
#include <cctype>
#include <fmt/format.h>
#include <limits>
#include <map>
#include <set>
#include <system_error>
#include <unordered_map>
#include <unordered_set>

#include "../ExpressionParser.h"
#include "../ExpressionToGraphConverter.h"
#include "../FunctionArgument.h"

#include "../CLMath.h"
#include "../IconFontCppHeaders/IconsFontAwesome5.h"
#include "BeamLatticeView.h"
#include "ComponentsObjectView.h"
#include "Document.h"
#include "FileSystemUtils.h"
#include "MeshResource.h"
#include "ModelEditor.h"
#include "NodeLayoutEngine.h"
#include "NodeView.h"
#include "Port.h"
#include "ResourceView.h"
#include "SignalColors.h"
#include "Style.h"
#include "ValidationUtils.h"
#include "ValidationOverlay.h"
#include "Widgets.h"
#include "OverflowMenuBar.h"
#include "imgui.h"
#include "nodesfwd.h"
#include "nodes/IssueList.h"
#include "nodes/DerivedNodes.h"
#include "nodes/LowerFunctionGradient.h"
#include "ui/LevelSetView.h"
#include "ui/VolumeDataView.h"
#include <nodes/Assembly.h>
#include <nodes/FunctionDeduplicator.h>
#include <nodes/Model.h>
#include "Profiling.h"

namespace gladius::ui
{
    using namespace nodes;

    // Layout and positioning constants
    namespace
    {
        /// Horizontal offset when placing a new node relative to a selected node
        constexpr float kNodePlacementOffsetX = 400.0f;
        /// Default fallback node size when actual size is unavailable
        constexpr ImVec2 kDefaultNodeSize{150.0f, 100.0f};
        /// Width for input text fields in dialogs
        constexpr float kInputTextWidth = 260.0f;
        /// Standard button width in dialogs
        constexpr float kDialogButtonWidth = 120.0f;
        /// Standard dialog child window height for scrollable lists
        constexpr float kDialogListHeight = 150.0f;
        /// Standard dialog child window width
        constexpr float kDialogListWidth = 500.0f;
        /// Filter input width in popups
        constexpr float kFilterInputWidth = 200.0f;

        nodes::NodeTypes & nodeTypePrototypes()
        {
            static nodes::NodeTypes prototypes;
            return prototypes;
        }

        nodes::NodeBase * functionCallPrototype()
        {
            nodes::NodeBase * functionPrototype = nullptr;
            nodes::staticFor(nodeTypePrototypes(),
                             [&functionPrototype](auto, auto & node)
                             {
                                 if (dynamic_cast<nodes::FunctionCall *>(&node) != nullptr)
                                 {
                                     functionPrototype = &node;
                                 }
                             });
            return functionPrototype;
        }

        [[nodiscard]] ImVec4 colorWithAlpha(ImVec4 color, float alpha)
        {
            color.w = alpha;
            return color;
        }

        void pushNodeEditorTheme()
        {
            auto const & style = ImGui::GetStyle();
            float const uiScale = ImGui::GetIO().FontGlobalScale * 2.0f;
            ImVec4 const frameBg = style.Colors[ImGuiCol_FrameBg];
            ImVec4 const border = style.Colors[ImGuiCol_Border];
            ImVec4 const accent = style.Colors[ImGuiCol_TabActive];
            ImVec4 const accentHover = style.Colors[ImGuiCol_TabHovered];
            ImVec4 const accentSoft = style.Colors[ImGuiCol_HeaderHovered];

            ed::PushStyleColor(ed::StyleColor_Bg, colorWithAlpha(frameBg, 1.0f));
            ed::PushStyleColor(ed::StyleColor_Grid, colorWithAlpha(border, 0.18f));
            ed::PushStyleColor(ed::StyleColor_HovNodeBorder, colorWithAlpha(accentHover, 0.95f));
            ed::PushStyleColor(ed::StyleColor_SelNodeBorder, colorWithAlpha(accent, 1.0f));
            ed::PushStyleColor(ed::StyleColor_NodeSelRect, colorWithAlpha(accent, 0.18f));
            ed::PushStyleColor(ed::StyleColor_NodeSelRectBorder, colorWithAlpha(accentHover, 0.55f));
            ed::PushStyleColor(ed::StyleColor_HovLinkBorder, colorWithAlpha(accentHover, 0.95f));
            ed::PushStyleColor(ed::StyleColor_SelLinkBorder, colorWithAlpha(accent, 1.0f));
            ed::PushStyleColor(ed::StyleColor_HighlightLinkBorder, colorWithAlpha(accentSoft, 0.95f));
            ed::PushStyleColor(ed::StyleColor_PinRect, colorWithAlpha(accentHover, 0.18f));
            ed::PushStyleColor(ed::StyleColor_PinRectBorder, colorWithAlpha(accentHover, 0.45f));
            ed::PushStyleColor(ed::StyleColor_Flow, colorWithAlpha(accentHover, 0.95f));
            ed::PushStyleColor(ed::StyleColor_FlowMarker, colorWithAlpha(accent, 1.0f));
            ed::PushStyleColor(ed::StyleColor_GroupBg, colorWithAlpha(frameBg, 0.32f));
            ed::PushStyleColor(ed::StyleColor_GroupBorder, colorWithAlpha(border, 0.45f));

            ed::PushStyleVar(ed::StyleVar_NodeRounding, 20.f * uiScale);
            ed::PushStyleVar(ed::StyleVar_NodeBorderWidth, 5.f * uiScale);
            ed::PushStyleVar(ed::StyleVar_LinkStrength, 90.f * uiScale);
            ed::PushStyleVar(ed::StyleVar_FlowMarkerDistance, 26.f * uiScale);
            ed::PushStyleVar(ed::StyleVar_FlowSpeed, 120.f * uiScale);
            ed::PushStyleVar(ed::StyleVar_GroupRounding, 12.f * uiScale);
            ed::PushStyleVar(ed::StyleVar_GroupBorderWidth, 1.5f * uiScale);
            ed::PushStyleVar(ed::StyleVar_HoveredNodeBorderWidth, 6.f * uiScale);
            ed::PushStyleVar(ed::StyleVar_SelectedNodeBorderWidth, 15.f * uiScale);
        }

        void popNodeEditorTheme()
        {
            ed::PopStyleVar(9);
            ed::PopStyleColor(15);
        }
    } // namespace

    std::vector<ModelEditor::LayoutStrategyDescriptor> ModelEditor::layoutStrategyDescriptors()
    {
        using Descriptor = LayoutStrategyDescriptor;
        using Choice = LayoutStrategyChoice;

        return {Descriptor{Choice::OptimizedLayeredMedian, "OptimizedLayered Median"},
                Descriptor{Choice::BalancedGridCompact, "BalancedGrid Compact"},
                Descriptor{Choice::MedianSweepTightY, "MedianSweep TightY"},
                Descriptor{Choice::LayeredStackClassic, "LayeredStack Classic"},
                Descriptor{Choice::LayeredRowSweep, "LayeredRow Sweep"},
                Descriptor{Choice::ForceRefinedHybrid, "ForceRefined Hybrid"}};
    }

    const char * ModelEditor::layoutStrategyLabel(LayoutStrategyChoice choice)
    {
        switch (choice)
        {
            case LayoutStrategyChoice::Auto:
                return "Auto (tournament)";
            case LayoutStrategyChoice::OptimizedLayeredMedian:
                return "OptimizedLayered Median";
            case LayoutStrategyChoice::BalancedGridCompact:
                return "BalancedGrid Compact";
            case LayoutStrategyChoice::MedianSweepTightY:
                return "MedianSweep TightY";
            case LayoutStrategyChoice::LayeredStackClassic:
                return "LayeredStack Classic";
            case LayoutStrategyChoice::LayeredRowSweep:
                return "LayeredRow Sweep";
            case LayoutStrategyChoice::ForceRefinedHybrid:
                return "ForceRefined Hybrid";
        }

        return "Unknown";
    }

    NodeLayoutEngine::LayoutStrategy
    ModelEditor::makeLayoutStrategy(LayoutStrategyChoice choice)
    {
        switch (choice)
        {
            case LayoutStrategyChoice::OptimizedLayeredMedian:
            {
                return NodeLayoutEngine::LayoutStrategy{"OptimizedLayered Median",
                                                        NodeLayoutEngine::GroupLayoutMode::VerticalStack,
                                                        0.95F,  // nodeDistanceScale
                                                        1.05F,  // layerSpacingScale
                                                        180,    // maxOptimizationIterations
                                                        0.8F,   // convergenceScale
                                                        true,   // enableExtraRelaxation
                                                        2,      // extraRelaxationPasses
                                                        true,   // enableGroupCompaction
                                                        true};  // alignToOrigin
            }
            case LayoutStrategyChoice::BalancedGridCompact:
            {
                return NodeLayoutEngine::LayoutStrategy{"BalancedGrid Compact",
                                                        NodeLayoutEngine::GroupLayoutMode::BalancedGrid,
                                                        1.0F,   // nodeDistanceScale
                                                        0.95F,  // layerSpacingScale
                                                        140,    // maxOptimizationIterations
                                                        0.85F,  // convergenceScale
                                                        true,   // enableExtraRelaxation
                                                        2,      // extraRelaxationPasses
                                                        true,   // enableGroupCompaction
                                                        true};  // alignToOrigin
            }
            case LayoutStrategyChoice::MedianSweepTightY:
            {
                return NodeLayoutEngine::LayoutStrategy{"MedianSweep TightY",
                                                        NodeLayoutEngine::GroupLayoutMode::VerticalStack,
                                                        1.0F,   // nodeDistanceScale
                                                        1.0F,   // layerSpacingScale
                                                        140,    // maxOptimizationIterations
                                                        0.8F,   // convergenceScale
                                                        true,   // enableExtraRelaxation
                                                        3,      // extraRelaxationPasses
                                                        true,   // enableGroupCompaction
                                                        true};  // alignToOrigin
            }
            case LayoutStrategyChoice::LayeredStackClassic:
            {
                NodeLayoutEngine::LayoutStrategy strategy{};
                strategy.name = "LayeredStack Classic";
                return strategy;
            }
            case LayoutStrategyChoice::LayeredRowSweep:
            {
                return NodeLayoutEngine::LayoutStrategy{"LayeredRow Sweep",
                                                        NodeLayoutEngine::GroupLayoutMode::HorizontalRow,
                                                        1.0F,   // nodeDistanceScale
                                                        1.1F,   // layerSpacingScale
                                                        120,    // maxOptimizationIterations
                                                        0.9F,   // convergenceScale
                                                        true,   // enableExtraRelaxation
                                                        1,      // extraRelaxationPasses
                                                        true,   // enableGroupCompaction
                                                        true};  // alignToOrigin
            }
            case LayoutStrategyChoice::ForceRefinedHybrid:
            {
                return NodeLayoutEngine::LayoutStrategy{"ForceRefined Hybrid",
                                                        NodeLayoutEngine::GroupLayoutMode::VerticalStack,
                                                        1.0F,   // nodeDistanceScale
                                                        1.05F,  // layerSpacingScale
                                                        160,    // maxOptimizationIterations
                                                        0.7F,   // convergenceScale
                                                        true,   // enableExtraRelaxation
                                                        3,      // extraRelaxationPasses
                                                        true,   // enableGroupCompaction
                                                        true};  // alignToOrigin
            }
            case LayoutStrategyChoice::Auto:
                break;
        }

        return NodeLayoutEngine::LayoutStrategy{"Unknown"};
    }

    ModelEditor::ModelEditor()
    {
        // Editor contexts are created on-demand per function in getOrCreateEditorContext()
        m_nodeTypeToColor = createNodeTypeToColors();

        // Setup expression dialog callbacks
        m_expressionDialog.setOnApplyCallback(
          [this](std::string const & functionName,
                 std::string const & expression,
                 std::vector<FunctionArgument> const & arguments,
                 FunctionOutput const & output)
          { onCreateFunctionFromExpression(functionName, expression, arguments, output); });

        m_expressionDialog.setOnPreviewCallback(
          [this](std::string const & expression)
          {
              // TODO: Preview the expression (maybe show variable values or graph structure)
              // For now, this is a placeholder
          });

        // Setup validation overlay navigation callback
        m_validationOverlay.setNavigationCallback(
          [this](nodes::NodeId nodeId, nodes::ResourceId modelId)
          { requestNodeFocus(nodeId, modelId); });

        // T060: Setup ResourceView with ModelEditor for undo support in transforms
        m_resourceView.setModelEditor(this);
    }

    ModelEditor::~ModelEditor()
    {
        // Destroy all per-function editor contexts
        for (auto & [id, ctx] : m_editorContexts)
        {
            if (ctx)
            {
                ed::DestroyEditor(ctx);
            }
        }
        m_editorContexts.clear();
    }

    void ModelEditor::resetEditorContext()
    {
        // Destroy all per-function editor contexts
        for (auto & [id, ctx] : m_editorContexts)
        {
            if (ctx)
            {
                ed::DestroyEditor(ctx);
            }
        }
        m_editorContexts.clear();
        m_visitedFunctions.clear();
    }

    ed::EditorContext * ModelEditor::getOrCreateEditorContext(nodes::ResourceId functionId)
    {
        auto it = m_editorContexts.find(functionId);
        if (it != m_editorContexts.end())
        {
            return it->second;
        }
        auto * ctx = ed::CreateEditor();
        m_editorContexts[functionId] = ctx;
        return ctx;
    }
    
    ed::EditorContext * ModelEditor::getCurrentEditorContext()
    {
        if (!m_currentModel)
        {
            return nullptr;
        }
        return getOrCreateEditorContext(m_currentModel->getResourceId());
    }

    void ModelEditor::outline()
    {
        ImGui::Begin("Outline", nullptr, ImGuiWindowFlags_MenuBar);

        if (!m_doc || !m_currentModel || !m_assembly)
        {
            ImGui::End();
            return;
        }

        if (ImGui::BeginMenuBar())
        {
            if (ImGui::BeginMenu(reinterpret_cast<const char *>(ICON_FA_BARS)))
            {
                if (ImGui::MenuItem(
                      reinterpret_cast<const char *>(ICON_FA_TRASH " Delete unused resources")))
                {
                    m_unusedResources = m_doc->findUnusedResources();

                    if (!m_unusedResources.empty())
                    {
                        m_showDeleteUnusedResourcesConfirmation = true;
                    }
                    else if (auto logger = m_doc->getSharedLogger())
                    {
                        logger->addEvent(
                          {"No unused resources found in the model", events::Severity::Info});
                    }
                }
                if (ImGui::MenuItem(reinterpret_cast<const char *>(
                      ICON_FA_COPY " Remove duplicate functions")))
                {
                    // Store state for undo support (T043)
                    m_history.storeState(*m_assembly, "Remove duplicate functions");

                    auto result = FunctionDeduplicator::deduplicate(*m_assembly);
                    if (auto logger = m_doc->getSharedLogger())
                    {
                        if (result.removedCount > 0)
                        {
                            logger->addEvent(
                              {fmt::format(
                                 "Removed {} duplicate function(s), updated {} reference(s)",
                                 result.removedCount,
                                 result.updatedReferences),
                               events::Severity::Info});
                            markModelAsModified();
                        }
                        else
                        {
                            logger->addEvent(
                              {"No duplicate functions found", events::Severity::Info});
                        }
                    }
                }
                if (ImGui::MenuItem(
                      reinterpret_cast<const char *>(ICON_FA_FOLDER_OPEN " Show Library Browser"),
                      nullptr,
                      m_libraryBrowser.isVisible()))
                {
                    toggleLibraryVisibility();
                }
                ImGui::EndMenu();
            }
            ImGui::EndMenuBar();
        }

        if (m_sceneTreeView.render(m_doc))
        {
            markModelAsModified();
        }

        ImGuiTreeNodeFlags const baseFlags = ImGuiTreeNodeFlags_OpenOnArrow |
                                             ImGuiTreeNodeFlags_OpenOnDoubleClick |
                                             ImGuiTreeNodeFlags_SpanAvailWidth;

        ImGui::BeginGroup();
        if (ImGui::TreeNodeEx("Functions", baseFlags | ImGuiTreeNodeFlags_DefaultOpen))
        {
            functionOutline();
            ImGui::TreePop();
        }
        ImGui::EndGroup();
        frameOverlay(ImVec4(0.0f, 0.5f, 1.0f, 0.1f),
                     "Functions\n\n"
                     "These are the building blocks for creating implicit surfaces.\n"
                     "Think of them as tools that let you combine basic shapes like\n"
                     "spheres and cubes into more complex models.\n\n"
                     "You can reference functions in a Level Set to define a geometry\n"
                     "or in a Volume data to define the inner properties of your model.\n");

        if (m_outline.render())
        {
            markModelAsModified();
        }

        meshResourceOutline();

        ImGui::BeginGroup();
        if (ImGui::TreeNodeEx("Advanced (3MF)", baseFlags))
        {
            ImGui::BeginGroup();
            if (ImGui::TreeNodeEx("ComponentsObjects", baseFlags))
            {
                ComponentsObjectView componentsObjectView;
                if (componentsObjectView.render(m_doc))
                {
                    markModelAsModified();
                }
                ImGui::TreePop();
            }
            ImGui::EndGroup();
            frameOverlay(ImVec4(0.0f, 0.8f, 0.8f, 0.1f),
                         "Components Objects\n\n"
                         "Design elements that form your model's structure and features.\n"
                         "Use components to reuse repetitive features and to\n"
                         "composite complex parts.\n");

            ImGui::BeginGroup();
            if (ImGui::TreeNodeEx("VolumeData", baseFlags))
            {
                VolumeDataView volumeDataView;
                if (volumeDataView.render(m_doc))
                {
                    markModelAsModified();
                }
                ImGui::TreePop();
            }
            ImGui::EndGroup();
            frameOverlay(
              ImVec4(1.0f, 0.0f, 1.0f, 0.1f),
              "Volume Data\n\n"
              "Define spatially varying properties inside your 3D models.\n"
              "Volume data lets you specify how material properties change throughout\n"
              "the interior of an object, not just on its surface.\n\n"
              "Common uses:\n"
              " Gradual color transitions and material blending\n"
              " Variable density or infill structures\n"
              " Physical properties like elasticity or conductivity\n"
              " Temperature or stress distribution for simulation\n\n"
              "Apply volume data to meshes or level sets using functions with \"pos\" input\n"
              "and appropriate scalar (custom property) or vector (color) outputs for your desired "
              "property.");

            ImGui::BeginGroup();
            if (ImGui::TreeNodeEx("LevelSet", baseFlags))
            {
                LevelSetView levelSetView;
                if (levelSetView.render(m_doc))
                {
                    markModelAsModified();
                }
                ImGui::TreePop();
            }
            ImGui::EndGroup();
            frameOverlay(
              ImVec4(1.0f, 1.0f, 0.0f, 0.1f),
              "Level Sets\n\n"
              "Define your 3D shape using mathematical boundaries instead of triangles.\n"
              "Level sets are perfect for creating smooth, organic shapes and\n"
              "allow for easier mixing between different shapes.\n\n"
              "For a level set you need a function with a \"pos\" vector as input and a scalar "
              "output.\n");

            ImGui::BeginGroup();
            if (ImGui::TreeNodeEx("Beam Lattices", baseFlags))
            {
                if (m_beamLatticeView.render(m_doc))
                {
                    markModelAsModified();
                }
                ImGui::TreePop();
            }
            ImGui::EndGroup();
            frameOverlay(ImVec4(0.8f, 0.4f, 1.0f, 0.1f),
                         "Beam Lattices\n\n"
                         "Complex structural geometries made of interconnected beams and nodes.\n"
                         "Beam lattices are ideal for lightweight structures, supports,\n"
                         "and metamaterials with specific mechanical properties.\n\n"
                         "Import beam lattices from 3MF files with embedded beam lattice data,\n"
                         "or create them programmatically using beam and ball primitive data.\n");

            m_resourceView.renderImageStacks(m_doc);

            ImGui::TreePop();
        }
        ImGui::EndGroup();
        frameOverlay(
          ImVec4(0.5f, 0.5f, 0.5f, 0.1f),
          "Outline\n\n"
          "Explore resources and functions that make up the 3MF document.\n"
          "Use these sections to inspect meshes, volume data, level sets, beam lattices,\n"
          "and procedural functions available in the current model.");

        ImGui::End();
    }

    void ModelEditor::meshResourceOutline()
    {
        m_resourceView.renderMeshResources(m_doc);
    }

    void ModelEditor::functionOutline()
    {
        ImGuiTreeNodeFlags const baseFlags = ImGuiTreeNodeFlags_OpenOnArrow |
                                             ImGuiTreeNodeFlags_OpenOnDoubleClick |
                                             ImGuiTreeNodeFlags_SpanAvailWidth;

        ImGui::Indent();

        if (ImGui::Button(reinterpret_cast<const char *>(ICON_FA_PLUS "\tAdd function")))
        {
            ImGui::OpenPopup("Add Function");
            m_showAddModel = true;
        }

        ImGui::Unindent();

        for (auto & model : m_assembly->getFunctions())
        {
            if (!model.second)
            {
                continue;
            }

            auto const isAssembly =
              model.second->getResourceId() == m_assembly->assemblyModel()->getResourceId();

            // if (isAssembly)
            // {
            //     continue;
            // }

            auto & modelName = model.first;
            auto uid = &modelName;
            ImGui::PushID(uid);

            bool const isModelSelected =
              m_currentModel->getResourceId() == model.second->getResourceId();

            if (m_outlineNodeColorLines)
            {
                int i = 0;
                for (auto & node : *model.second)
                {
                    auto & nodeRef = *node.second;
                    auto const colorIter = m_nodeTypeToColor.find(typeid(nodeRef));
                    if (colorIter != std::end(m_nodeTypeToColor))
                    {
                        auto const color = colorIter->second;

                        auto * window = ImGui::GetCurrentWindow();
                        auto const start = ImVec2(i * 2.f, ImGui::GetCursorScreenPos().y);
                        auto const end =
                          ImVec2(start.x + 2.f, start.y + ImGui::GetTextLineHeightWithSpacing());
                        window->DrawList->AddRectFilled(start, end, ImColor(color));
                    }
                    ++i;
                }
            }

            auto modelDisplayName = model.second->getDisplayName();

            std::string const asssemblyLabel = fmt::format("internal graph from builditems");
            std::string const nodeLabel = (isAssembly)
                                            ? asssemblyLabel
                                            : fmt::format("{} #{}",
                                                          modelDisplayName.value_or("function"),
                                                          model.second->getResourceId());
            std::string editableName = nodeLabel;

            if (!model.second->isValid())
            {
                ImGui::PushStyleColor(ImGuiCol_Text, colorError());
            }

            ImGui::BeginGroup();

            bool nodeOpen =
              ImGui::TreeNodeEx("",
                                baseFlags | (isModelSelected ? ImGuiTreeNodeFlags_Selected : 0),
                                "%s",
                                nodeLabel.c_str());

            if (!model.second->isValid())
            {
                ImGui::PopStyleColor();
            }

            if (ImGui::IsItemClicked())
            {
                readBackNodePositions();
                // Use history-aware navigation
                navigateToFunction(model.second->getResourceId());
                m_nodePositionsNeedUpdate = true;
            }

            if (nodeOpen)
            {
                for (auto & [nodeId, node] : *model.second)
                {
                    auto & nodeRef = *node;
                    auto const colorIter = m_nodeTypeToColor.find(typeid(nodeRef));
                    if (colorIter != std::end(m_nodeTypeToColor))
                    {
                        auto const color = colorIter->second;

                        auto * window = ImGui::GetCurrentWindow();
                        auto const start = ImVec2(ImGui::GetCursorScreenPos().x + 10.f,
                                                  ImGui::GetCursorScreenPos().y);
                        auto const end =
                          ImVec2(start.x + 5.f, start.y + ImGui::GetTextLineHeightWithSpacing());
                        window->DrawList->AddRectFilled(start, end, ImColor(color));
                    }

                    ImGuiTreeNodeFlags nodeFlags = baseFlags | ImGuiTreeNodeFlags_Leaf;
                    if (isNodeSelected(nodeId) && isModelSelected)
                    {
                        nodeFlags |= ImGuiTreeNodeFlags_Selected;
                    }

                    bool const isLeafOpen =
                      ImGui::TreeNodeEx(node->getDisplayName().c_str(), nodeFlags);
                    if (ImGui::IsItemClicked())
                    {
                        navigateToFunction(model.second->getResourceId());
                        m_nodePositionsNeedUpdate = true;
                        ed::SelectNode(nodeId);
                        ed::NavigateToSelection(true);
                    }
                    if (isLeafOpen)
                    {
                        ImGui::TreePop();
                    }
                }

                if (!isAssembly && !model.second->isManaged())
                {
                                        bool const deleteClicked = ImGui::Button("Delete");
                                        bool const deleteHovered = ImGui::IsItemHovered();
                                        if (deleteClicked || deleteHovered)
                    {
                                                auto safeResult = m_doc->isItSafeToDeleteResource(
                                                    ResourceKey(model.second->getResourceId()));
                                                if (deleteClicked && safeResult.canBeRemoved)
                        {
                            m_doc->deleteFunction(model.second->getResourceId());
                            m_currentModel = m_assembly->assemblyModel();
                            m_dirty = true;
                            ImGui::TreePop();
                            ImGui::PopID();
                            break; // Map was modified, iterator is invalidated
                        }

                        // Display dependency details only while the delete button is hovered.
                        if (!safeResult.canBeRemoved && deleteHovered)
                        {
                            ImGui::BeginTooltip();
                            ImGui::TextColored(
                              colorWarn(), "Cannot delete, the function is referenced by another item:");
                            for (auto const & depRes : safeResult.dependentResources)
                            {
                                ImGui::BulletText("Resource ID: %u", depRes->GetModelResourceID());
                            }
                            for (auto const & depItem : safeResult.dependentBuildItems)
                            {
                                ImGui::BulletText("Build item: %u", depItem->GetObjectResourceID());
                            }
                            ImGui::EndTooltip();
                        }
                    }

                    ImGui::SameLine();
                }

                // Allow renaming for all non-assembly functions (including managed ones)
                if (!isAssembly)
                {
                    if (ImGui::Button("Rename"))
                    {
                        m_outlineRenaming = true;
                        ImGui::SetKeyboardFocusHere();
                        ImGui::OpenPopup("Rename");
                        m_newModelName = model.second->getDisplayName().value_or("New function");
                    }

                    if (ImGui::BeginPopup("Rename"))
                    {
                        ImGui::InputText("New Name", &m_newModelName);
                        if (ImGui::Button("Confirm"))
                        {
                            model.second->setDisplayName(m_newModelName);
                            m_outlineRenaming = false;
                            ImGui::CloseCurrentPopup();
                        }
                        ImGui::SameLine();
                        if (ImGui::Button("Cancel"))
                        {
                            m_outlineRenaming = false;
                            ImGui::CloseCurrentPopup();
                        }
                        ImGui::EndPopup();
                    }
                }

                ImGui::TreePop();
            }

            ImGui::EndGroup();
            frameOverlay(ImVec4(1.0f, 1.0f, 1.0f, isModelSelected ? 0.2f : 0.1f));

            ImGui::PopID();
        }
    }

    void ModelEditor::newModelDialog()
    {
        if (m_showAddModel)
        {
            ImVec2 const center(ImGui::GetIO().DisplaySize.x * 0.5f,
                                ImGui::GetIO().DisplaySize.y * 0.5f);
            ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
            ImGui::OpenPopup("Add Function");
            if (ImGui::BeginPopupModal(
                  "Add Function", &m_showAddModel, ImGuiWindowFlags_AlwaysAutoResize))
            {
                ImGui::Text("Create a new function");
                ImGui::Separator();

                // Function name input
                ImGui::InputText("Function name", &m_newModelName);

                // Check for duplicate name
                bool nameExists = false;
                for (auto & [id, model] : m_assembly->getFunctions())
                {
                    if (model && model->getDisplayName().has_value() &&
                        model->getDisplayName().value() == m_newModelName)
                    {
                        nameExists = true;
                        break;
                    }
                }
                if (nameExists)
                {
                    ImGui::Spacing();
                    ImGui::TextColored(colorWarn(),
                                       "Warning: This name is already used for another function.");
                }

                // Function type selection
                static const char * functionTypes[] = {"Empty function",
                                                       "Copy existing function",
                                                       "Levelset template",
                                                       "Wrap existing function"};
                int functionType = static_cast<int>(m_selectedFunctionType);
                ImGui::Combo(
                  "Function type", &functionType, functionTypes, IM_ARRAYSIZE(functionTypes));
                m_selectedFunctionType = static_cast<FunctionType>(functionType);

                // If copy or wrap, show list of available functions
                int availableFunctionCount = 0;
                std::vector<nodes::Model *> availableFunctions;
                std::vector<std::string> availableFunctionNames;
                if (m_selectedFunctionType == FunctionType::CopyExisting ||
                    m_selectedFunctionType == FunctionType::WrapExisting)
                {
                    for (auto & [id, model] : m_assembly->getFunctions())
                    {
                        if (!model || model->isManaged() || model == m_currentModel)
                            continue;
                        availableFunctions.push_back(model.get());
                        availableFunctionNames.push_back(
                          model->getDisplayName().value_or("function"));
                    }
                    availableFunctionCount = static_cast<int>(availableFunctions.size());
                    if (availableFunctionCount == 0)
                    {
                        ImGui::TextColored(colorWarn(), "No user functions available to copy.");
                    }
                    else
                    {
                        if (m_selectedSourceFunctionIndex >= availableFunctionCount)
                            m_selectedSourceFunctionIndex = 0;
                        std::vector<const char *> cstrNames;
                        for (auto & s : availableFunctionNames)
                            cstrNames.push_back(s.c_str());
                        ImGui::Combo("Source function",
                                     &m_selectedSourceFunctionIndex,
                                     cstrNames.data(),
                                     availableFunctionCount);
                    }
                }

                bool canCreate = !m_newModelName.empty() &&
                                 ((m_selectedFunctionType != FunctionType::CopyExisting &&
                                   m_selectedFunctionType != FunctionType::WrapExisting) ||
                                  availableFunctionCount > 0);

                if (canCreate && ImGui::Button("Create", ImVec2(kDialogButtonWidth, 0)))
                {
                    nodes::Model * newModel = nullptr;
                    switch (m_selectedFunctionType)
                    {
                    case FunctionType::Empty:
                    default:
                        newModel = &m_doc->createNewFunction();
                        break;
                    case FunctionType::CopyExisting:
                        if (availableFunctionCount > 0)
                            newModel = &m_doc->copyFunction(
                              *availableFunctions[m_selectedSourceFunctionIndex], m_newModelName);
                        break;
                    case FunctionType::WrapExisting:
                        if (availableFunctionCount > 0)
                            newModel = &m_doc->wrapExistingFunction(
                              *availableFunctions[m_selectedSourceFunctionIndex], m_newModelName);
                        break;
                    case FunctionType::LevelsetTemplate:
                        newModel = &m_doc->createLevelsetFunction(m_newModelName);
                        break;
                    }
                    if (newModel)
                    {
                        newModel->setDisplayName(m_newModelName);
                        // Refresh assembly reference from document - it may have been replaced
                        setAssembly(m_doc->getAssembly());
                        m_currentModel = m_assembly->findModel(newModel->getResourceId());
                        switchModel();
                        m_showAddModel = false;
                        m_visible = true; // Ensure ModelEditor remains visible after creating function
                        ImGui::CloseCurrentPopup();
                    }
                }
                ImGui::SetItemDefaultFocus();
                ImGui::SameLine();
                if (ImGui::Button("Cancel", ImVec2(kDialogButtonWidth, 0)))
                {
                    ImGui::CloseCurrentPopup();
                    m_showAddModel = false;
                }
                ImGui::EndPopup();
            }
        }
    }

    bool ModelEditor::isNodeSelected(nodes::NodeId nodeId)
    {
        // Query selection state from the node editor
        return ed::IsNodeSelected(ed::NodeId(static_cast<uint64_t>(nodeId)));
    }

    void ModelEditor::onCreateNode()
    {
        // Block node creation during export
        if (m_exportState != nullptr && m_exportState->isExportInProgress())
        {
            return;
        }
        
        // Re-introduce the node-editor creation block so the node-editor can
        // query new-node/link gestures. The implementation was unintentionally
        // removed in a refactor — this restores the behavior that opens the
        // "Create Node" popup on right-click in the editor background and
        // ensures pin-based new-node queries are handled.
        if (ed::BeginCreate())
        {
            // QueryNewLink returns (startId, endId). The imgui-node-editor
            // library normalises pin order so that startId is the Output pin
            // and endId is the Input pin, regardless of which direction the
            // user dragged. We resolve direction from the model to stay
            // robust against any future library changes.
            ed::PinId startPinId{0};
            ed::PinId endPinId{0};
            if (ed::QueryNewLink(&startPinId, &endPinId))
            {
                if (m_currentModel)
                {
                    // Determine which of the two pins is the source for drag
                    // state tracking: prefer whichever pin is already known.
                    ed::PinId const dragPinId = startPinId ? startPinId : endPinId;

                    if (dragPinId)
                    {
                        auto const dragId = static_cast<int64_t>(dragPinId.Get());
                        if (!m_linkDragState.isDragging || m_linkDragState.sourcePortId != dragId)
                        {
                            // Look the ID up in both registries to decide direction.
                            if (auto * port = m_currentModel->getPort(
                                  static_cast<nodes::PortId>(dragId));
                                port != nullptr)
                            {
                                m_linkDragState.beginDrag(dragId,
                                                          port->getTypeIndex(),
                                                          true);
                                m_linkDragState.computeCompatibility(*m_currentModel);
                            }
                            else
                            {
                                if (auto * param = m_currentModel->getParameter(
                                      static_cast<nodes::ParameterId>(dragId));
                                    param != nullptr)
                                {
                                    m_linkDragState.beginDrag(dragId,
                                                              param->getTypeIndex(),
                                                              false);
                                    m_linkDragState.computeCompatibility(*m_currentModel);
                                }
                            }
                        }
                    }

                    if (startPinId && endPinId)
                    {
                        if (startPinId == endPinId)
                        {
                            ed::RejectNewItem(ImVec4(1.f, 0.2f, 0.2f, 1.f), 2.0f);
                        }
                        else
                        {
                            // Resolve which pin is the output port and which is
                            // the input parameter by looking both up in the model.
                            auto const idA = static_cast<int64_t>(startPinId.Get());
                            auto const idB = static_cast<int64_t>(endPinId.Get());

                            nodes::PortId outputId{0};
                            nodes::ParameterId inputId{0};

                            if (m_currentModel->getPort(static_cast<nodes::PortId>(idA)) != nullptr)
                            {
                                outputId = static_cast<nodes::PortId>(idA);
                                inputId = static_cast<nodes::ParameterId>(idB);
                            }
                            else
                            {
                                outputId = static_cast<nodes::PortId>(idB);
                                inputId = static_cast<nodes::ParameterId>(idA);
                            }

                            if (ed::AcceptNewItem())
                            {
                                createUndoRestorePoint("Add link");
                                if (m_currentModel->addLink(outputId, inputId))
                                {
                                    markModelAsModified();
                                    m_linkDragState.reset();
                                }
                                else
                                {
                                    ed::RejectNewItem(ImVec4(1.f, 0.2f, 0.2f, 1.f), 2.0f);
                                }
                            }
                        }
                    }
                }
            }

            // Delegate pin-based "create node while dragging from a pin"
            // to the dedicated helper that opens the Create Node popup when
            // appropriate.
            onQueryNewNode();
        }
        else
        {
            // Link drag ended or was cancelled — reset state
            if (m_linkDragState.isDragging)
            {
                m_linkDragState.reset();
            }
        }
        ed::EndCreate();

        // Handle background (canvas) context menu. This is what allows the
        // user to right-click on empty space in the node editor and choose
        // a node to create.
        if (ed::ShowBackgroundContextMenu())
        {
            // Suspend editor input to safely query ImGui mouse position,
            // then resume editor interaction.
            ed::Suspend();
            auto const currentMousePos = ImGui::GetMousePos();
            ed::Resume();

            auto const modelAtOpen = m_currentModel;
            showPopupMenu(
              [this, modelAtOpen, currentMousePos]()
              {
                  if (!modelAtOpen || m_currentModel != modelAtOpen)
                  {
                      m_showCreateNodePopUp = false;
                      closePopupMenu();
                      return;
                  }
                  createNodePopup(-1, currentMousePos);
              });
            m_showCreateNodePopUp = true;
            ImGui::OpenPopup("Create Node");
        }
    }

    void ModelEditor::onDeleteNode()
    {
        // Block node deletion during export
        if (m_exportState != nullptr && m_exportState->isExportInProgress())
        {
            return;
        }
        
        if (ed::BeginDelete())
        {
            ed::NodeId deletedNodeId = 0;
            while (ed::QueryDeletedNode(&deletedNodeId))
            {
                if (ed::AcceptDeletedItem())
                {
                    m_currentModel->remove(static_cast<nodes::NodeId>(deletedNodeId.Get()));
                    markModelAsModified();
                }
            }
        }
        ed::EndDelete();
    }

    void ModelEditor::switchModel()
    {
        // Mark the editor to re-apply node positions and refresh view on next frame
        m_nodePositionsNeedUpdate = true;
        m_pendingCenterViewFrames = 0;
        m_pendingCenterViewRequest = false;
        m_dirty = true;
        // Defer selection clearing until an editor is active to avoid calling NodeEditor APIs out
        // of context
        m_pendingClearSelection = true;

        // Schedule an initial auto-layout for models that have no meaningful positions yet,
        // but only once per function to preserve user edits. Unlike the previous frame-count
        // heuristic, the actual execution is gated on measured node sizes being stable.
        if (m_currentModel)
        {
            m_pendingInitialAutoLayout = m_currentModel->needsAutoLayout();
        }
        else
        {
            m_pendingInitialAutoLayout = false;
        }

        m_initialAutoLayoutStableFrames = 0;
        m_initialAutoLayoutWaitFrames = 0;
        m_initialAutoLayoutSizeSnapshot.clear();
    }

    void ModelEditor::onQueryNewNode()
    {
        ed::PinId pinId{0};
        if (ed::QueryNewNode(&pinId))
        {
            if (ed::AcceptNewItem())
            {
                auto const portId = static_cast<nodes::PortId>(pinId.Get());
                auto const currentMousePos = ImGui::GetMousePos();
                auto const modelAtOpen = m_currentModel;
                showPopupMenu(
                  [this, modelAtOpen, portId, currentMousePos]()
                  {
                      if (!modelAtOpen || m_currentModel != modelAtOpen)
                      {
                          m_showCreateNodePopUp = false;
                          closePopupMenu();
                          return;
                      }
                      createNodePopup(portId, currentMousePos);
                  });
                m_showCreateNodePopUp = true;
                ImGui::OpenPopup("Create Node");
            }
        }
    }

    void ModelEditor::createNodePopup(nodes::PortId srcPortId, ImVec2 mousePos)
    {
        if (m_showCreateNodePopUp)
        {
            ImGui::OpenPopup("Create Node");
            m_showCreateNodePopUp = false;
            // Clear filter text when opening popup
            m_nodeFilterText.clear();
        }

        if (m_currentModel == nullptr)
        {
            throw std::runtime_error("ModelEditor: No model selected");
        }

        auto & nodeTypes = nodeTypePrototypes();
        auto const * sourcePort = m_currentModel->getPort(srcPortId);
        bool const showOnlyLinkableNodes = sourcePort != nullptr;

        if (ImGui::BeginPopup("Create Node"))
        {
            // Add filter text box at the top of the popup
            ImGui::TextUnformatted(ICON_FA_SEARCH);
            ImGui::SameLine();
            ImGui::PushItemWidth(200.0f * m_uiScale);

            // Auto-focus on the filter input when popup opens
            bool isFirstFrame = ImGui::IsWindowAppearing();

            // Check if any key is pressed and focus the filter input
            bool needsFocus = isFirstFrame;
            auto & io = ImGui::GetIO();
            bool isAnyKeyTyped = io.InputQueueCharacters.Size > 0;

            // Check if backspace is pressed (Backspace isn't in InputQueueCharacters)
            bool isBackspacePressed = ImGui::IsKeyDown(ImGuiKey_Backspace);

            // Check if a key was pressed and the filter input doesn't already have focus
            if ((isAnyKeyTyped || isBackspacePressed) && !ImGui::IsItemActive())
            {
                needsFocus = true;

                // If any character was typed, update the filter text with it
                if (!isFirstFrame)
                {
                    if (isBackspacePressed)
                    {
                        // Clear filter text on backspace
                        m_nodeFilterText.clear();
                    }
                    else
                    {
                        // Set filter text to the first typed character
                        for (int i = 0; i < io.InputQueueCharacters.Size; i++)
                        {
                            char c = (char) io.InputQueueCharacters[i];
                            if (c >= 32)
                            { // Ignore control characters
                                m_nodeFilterText = c;
                                break; // Only use the first typed character
                            }
                        }
                    }
                }
            }

            if (needsFocus)
            {
                ImGui::SetKeyboardFocusHere();
            }

            if (ImGui::InputText(
                  "##NodeFilter", &m_nodeFilterText, ImGuiInputTextFlags_AutoSelectAll))
            {
                // Filter text changed
            }
            ImGui::PopItemWidth();
            ImGui::Separator();

            // Keep the unconnected generic actions separate from source-compatible choices.
            if (!showOnlyLinkableNodes)
            {
                functionToolBox(mousePos);
                meshResourceToolBox(mousePos);
                beamLatticeResourceToolBox(mousePos);
            }

            if (showOnlyLinkableNodes)
            {
                if (renderCompatibleCreateNodeChoices(*m_currentModel,
                                                      srcPortId,
                                                      ed::ScreenToCanvas(mousePos),
                                                      m_nodeFilterText,
                                                      false))
                {
                    ImGui::CloseCurrentPopup();
                    closePopupMenu();
                }
            }
            else
            {
                for (auto & [cat, catName] : nodes::CategoryNames)
                {
                    if (cat == nodes::Category::Internal)
                    {
                        continue;
                    }
                    auto const category = cat;
                    auto const styleIter = NodeColors.find(category);
                    if (styleIter != std::end(NodeColors))
                    {
                        auto const style = styleIter->second;

                        ImGui::PushStyleColor(ImGuiCol_Button, ImU32(style.color));
                        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImU32(style.activeColor));
                        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImU32(style.hoveredColor));
                        ImGui::PushStyleColor(ImGuiCol_Header, ImU32(style.color));
                        ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImU32(style.activeColor));
                        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImU32(style.hoveredColor));
                        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, 1.f, 1.f, 1.f));
                    }

                    staticFor(
                      nodeTypes,
                      [&](auto, auto & node)
                      {
                          pushNodeColor(node);
                          // Check if node matches filter
                          std::string nodeName = node.name();
                          bool matchesFilter = matchesNodeFilter(nodeName);

                          if (matchesFilter && node.getCategory() == category)
                          {
                              float const touchPadding =
                                std::max(8.f, ImGui::GetFontSize() * 0.45f);
                              ImGui::PushStyleVar(
                                ImGuiStyleVar_FramePadding, ImVec2(touchPadding, touchPadding));
                              bool const selected = ImGui::Button(nodeName.c_str());
                              ImGui::PopStyleVar();
                              if (selected)
                              {
                                  createUndoRestorePoint("Create node");
                                  auto createdNode = m_currentModel->create(node);
                                  auto posOnCanvas = ed::ScreenToCanvas(mousePos);
                                  ed::SetNodePosition(createdNode->getId(), posOnCanvas);

                                  requestNodeFocus(createdNode->getId());
                                  markModelAsModified();
                                  closePopupMenu();
                              }
                          }
                          popNodeColor(node);
                      });

                    if (styleIter != std::end(NodeColors))
                    {
                        ImGui::PopStyleColor(7);
                    }
                }
            }
            ImGui::EndPopup();
        }
    }

    bool ModelEditor::renderCreateNodeSubmenu(nodes::SharedModel const & expectedModel,
                                              nodes::PortId sourcePortId)
    {
        if (!expectedModel || expectedModel != m_currentModel || !m_assembly)
        {
            return false;
        }

        auto const * sourcePort = expectedModel->getPort(sourcePortId);
        if (sourcePort == nullptr || !expectedModel->getNode(sourcePort->getParentId()).has_value())
        {
            return false;
        }

        ImGui::TextUnformatted(ICON_FA_SEARCH);
        ImGui::SameLine();
        ImGui::PushItemWidth(kFilterInputWidth * m_uiScale);
        if (ImGui::IsWindowAppearing())
        {
            ImGui::SetKeyboardFocusHere();
        }
        ImGui::InputText("##OutputCreateNodeFilter",
                         &m_createNodeSubmenuFilterText,
                         ImGuiInputTextFlags_AutoSelectAll);
        ImGui::PopItemWidth();
        ImGui::Separator();

        auto position = ed::GetNodePosition(sourcePort->getParentId());
        position.x += kNodePlacementOffsetX;
        return renderCompatibleCreateNodeChoices(
          *expectedModel, sourcePortId, position, m_createNodeSubmenuFilterText, true);
    }

    void ModelEditor::resetCreateNodeSubmenuFilter()
    {
        m_createNodeSubmenuFilterText.clear();
    }

    bool ModelEditor::renderCompatibleCreateNodeChoices(nodes::Model & model,
                                                        nodes::PortId sourcePortId,
                                                        ImVec2 canvasPosition,
                                                        std::string const & filter,
                                                        bool useCategorySubmenus)
    {
        auto const * sourcePort = model.getPort(sourcePortId);
        if (sourcePort == nullptr || !m_assembly)
        {
            return false;
        }

        auto const choices = collectCompatibleCreateNodeChoices(
          model, *sourcePort, *m_assembly, nodeTypePrototypes());
        auto const matchesFilter = [this, &filter](CreateNodeChoice const & choice)
        { return matchesNodeFilter(choice.label, filter); };
        auto const visibleChoiceCount = std::count_if(choices.begin(), choices.end(), matchesFilter);
        if (visibleChoiceCount == 0)
        {
            ImGui::TextUnformatted("No compatible nodes or functions");
            return false;
        }

        auto renderChoice = [this, &model, sourcePortId, canvasPosition, &matchesFilter](
                              CreateNodeChoice const & choice,
                              char const * section)
        {
            if (!matchesFilter(choice))
            {
                return false;
            }

            auto * styleNode = choice.prototype != nullptr ? choice.prototype : functionCallPrototype();
            auto choiceItemId = choice.id.kind == CreateNodeChoiceKind::Function
                                  ? std::to_string(choice.id.functionId)
                                  : choice.id.kind == CreateNodeChoiceKind::LibraryFunction
                                      ? choice.id.libraryAsset + "::" + choice.id.functionName
                                      : choice.id.nodeTypeName;
            if (choice.id.semantic != CreateNodeChoiceSemantic::None)
            {
                choiceItemId += "::" +
                                std::to_string(static_cast<int>(choice.id.semantic));
            }
            ImGui::PushID(section);
            ImGui::PushID(choiceItemId.c_str());
            ImGui::PushID(choice.id.inputName.c_str());

            bool categoryStylePushed = false;
            if (choice.id.semantic != CreateNodeChoiceSemantic::None ||
                choice.id.kind == CreateNodeChoiceKind::LibraryFunction)
            {
                auto const categoryStyle = NodeColors.find(choice.category);
                if (categoryStyle != std::end(NodeColors))
                {
                    auto const style = categoryStyle->second;
                    ImGui::PushStyleColor(ImGuiCol_Button, ImU32(style.color));
                    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImU32(style.activeColor));
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImU32(style.hoveredColor));
                    ImGui::PushStyleColor(ImGuiCol_Header, ImU32(style.color));
                    ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImU32(style.activeColor));
                    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImU32(style.hoveredColor));
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, 1.f, 1.f, 1.f));
                    categoryStylePushed = true;
                }
            }
            else if (styleNode != nullptr)
            {
                pushNodeColor(*styleNode);
            }

            float const touchPadding = std::max(8.f, ImGui::GetFontSize() * 0.45f);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(touchPadding, touchPadding));
            bool const selected = ImGui::Button(choice.label.c_str());
            ImGui::PopStyleVar();
            if (categoryStylePushed)
            {
                ImGui::PopStyleColor(7);
            }
            else if (styleNode != nullptr &&
                     choice.id.semantic == CreateNodeChoiceSemantic::None &&
                     choice.id.kind != CreateNodeChoiceKind::LibraryFunction)
            {
                popNodeColor(*styleNode);
            }
            ImGui::PopID();
            ImGui::PopID();
            ImGui::PopID();

            return selected && createNodeFromChoice(model, sourcePortId, choice, canvasPosition);
        };

        auto const recentIds = m_createNodeChoiceHistory.getRecent(sourcePort->getTypeIndex());
        bool const hasVisibleRecent = std::any_of(
          recentIds.begin(),
          recentIds.end(),
          [&choices, &matchesFilter](CreateNodeChoiceId const & id)
          {
              return std::any_of(choices.begin(),
                                 choices.end(),
                                 [&id, &matchesFilter](CreateNodeChoice const & choice)
                                 { return choice.id == id && matchesFilter(choice); });
          });

        if (hasVisibleRecent)
        {
            ImGui::TextUnformatted("Recently used");
            ImGui::PushID("recent-create-node-choices");
            for (auto const & id : recentIds)
            {
                auto const choiceIter = std::find_if(
                  choices.begin(), choices.end(), [&id](CreateNodeChoice const & choice)
                  { return choice.id == id; });
                if (choiceIter != choices.end() && renderChoice(*choiceIter, "recent"))
                {
                    ImGui::PopID();
                    return true;
                }
            }
            ImGui::PopID();
            ImGui::Separator();
        }

        bool const hasVisibleFunction = std::any_of(
          choices.begin(), choices.end(), [&matchesFilter](CreateNodeChoice const & choice)
          { return choice.id.kind == CreateNodeChoiceKind::Function && matchesFilter(choice); });

        if (useCategorySubmenus)
        {
            for (auto const & [category, categoryName] : nodes::CategoryNames)
            {
                if (category == nodes::Category::Internal)
                {
                    continue;
                }

                bool const hasCategoryChoices = std::any_of(
                  choices.begin(), choices.end(), [&matchesFilter, category](CreateNodeChoice const & choice)
                  {
                      return choice.id.kind != CreateNodeChoiceKind::Function &&
                             choice.category == category && matchesFilter(choice);
                  });
                if (!hasCategoryChoices || !ImGui::BeginMenu(categoryName.c_str()))
                {
                    continue;
                }

                bool handled = false;
                for (auto const & choice : choices)
                {
                    if (choice.id.kind != CreateNodeChoiceKind::Function &&
                        choice.category == category && renderChoice(choice, "node-choice"))
                    {
                        handled = true;
                        break;
                    }
                }
                ImGui::EndMenu();
                if (handled)
                {
                    return true;
                }
            }

            if (hasVisibleFunction && ImGui::BeginMenu("Functions"))
            {
                bool handled = false;
                for (auto const & choice : choices)
                {
                    if (choice.id.kind == CreateNodeChoiceKind::Function &&
                        renderChoice(choice, "function-choice"))
                    {
                        handled = true;
                        break;
                    }
                }
                ImGui::EndMenu();
                if (handled)
                {
                    return true;
                }
            }
            return false;
        }

        bool drewSection = hasVisibleRecent;
        for (auto const & [category, categoryName] : nodes::CategoryNames)
        {
            if (category == nodes::Category::Internal)
            {
                continue;
            }

            bool const hasCategoryChoices = std::any_of(
              choices.begin(), choices.end(), [&matchesFilter, category](CreateNodeChoice const & choice)
              {
                                    return choice.id.kind != CreateNodeChoiceKind::Function &&
                         choice.category == category && matchesFilter(choice);
              });
            if (!hasCategoryChoices)
            {
                continue;
            }

            if (drewSection)
            {
                ImGui::Separator();
            }
            ImGui::TextUnformatted(categoryName.c_str());
            for (auto const & choice : choices)
            {
                if (choice.id.kind != CreateNodeChoiceKind::Function &&
                    choice.category == category && renderChoice(choice, "node-choice"))
                {
                    return true;
                }
            }
            drewSection = true;
        }

        if (hasVisibleFunction)
        {
            if (drewSection)
            {
                ImGui::Separator();
            }
            ImGui::TextUnformatted("Functions");
            for (auto const & choice : choices)
            {
                if (choice.id.kind == CreateNodeChoiceKind::Function &&
                    renderChoice(choice, "function-choice"))
                {
                    return true;
                }
            }
        }
        return false;
    }

    bool ModelEditor::createDifferenceFromChoice(nodes::Model & model,
                                                 nodes::PortId sourcePortId,
                                                 CreateNodeChoice const & choice,
                                                 ImVec2 canvasPosition)
    {
        if (!m_doc || !m_currentModel || m_currentModel.get() != &model || !m_assembly ||
            choice.id.semantic != CreateNodeChoiceSemantic::Difference ||
            choice.id.libraryAsset != "csg/subtraction.3mf" ||
            choice.id.functionName != "subtraction" ||
            (choice.id.inputName != "shapeA" && choice.id.inputName != "shapeB"))
        {
            return false;
        }

        auto const * sourcePort = model.getPort(sourcePortId);
        if (sourcePort == nullptr ||
            sourcePort->getTypeIndex() != nodes::ParameterTypeIndex::Float)
        {
            return false;
        }

        auto const sourceType = sourcePort->getTypeIndex();
        auto const sourceModelId = model.getResourceId();
        auto const assemblyBeforeCreate = *m_assembly;
        std::set<nodes::ResourceId> originalFunctionIds;
        for (auto const & functionEntry : m_assembly->getFunctions())
        {
            originalFunctionIds.insert(functionEntry.first);
        }

        auto removeNewlyImportedFunctions = [this, &originalFunctionIds, sourceModelId]
        {
            refreshAssembly();
            if (!m_assembly)
            {
                return;
            }

            std::vector<nodes::ResourceId> importedFunctionIds;
            for (auto const & functionEntry : m_assembly->getFunctions())
            {
                if (originalFunctionIds.count(functionEntry.first) == 0)
                {
                    importedFunctionIds.push_back(functionEntry.first);
                }
            }
            for (auto const functionId : importedFunctionIds)
            {
                m_assembly->deleteModel(functionId);
            }
            m_currentModel = m_assembly->findModel(sourceModelId);
        };

        nodes::FunctionMatch differenceMatch;
        for (auto const & [functionId, functionModel] : m_assembly->getFunctions())
        {
            if (functionId != 0 && functionModel &&
                isSdfDifferenceLibraryFunction(*functionModel))
            {
                differenceMatch.id = functionId;
                differenceMatch.model = functionModel;
                break;
            }
        }

        if (!differenceMatch.model)
        {
            auto libraryPath = getUserLibraryDir() / choice.id.libraryAsset;
            std::error_code pathError;
            bool hasLibraryAsset = std::filesystem::is_regular_file(libraryPath, pathError);
            if (!hasLibraryAsset)
            {
                pathError.clear();
                auto const shippedPath = getShippedLibraryDir() / choice.id.libraryAsset;
                hasLibraryAsset = std::filesystem::is_regular_file(shippedPath, pathError);
                if (hasLibraryAsset)
                {
                    libraryPath = shippedPath;
                }
            }

            if (!hasLibraryAsset)
            {
                if (auto logger = m_doc->getSharedLogger())
                {
                    logger->addEvent(
                      {fmt::format("SDF Difference library asset not found: {}", libraryPath.string()),
                       events::Severity::Error});
                }
                return false;
            }

            try
            {
                differenceMatch = m_doc->mergeAndResolve(libraryPath, choice.id.functionName);
            }
            catch (std::exception const & error)
            {
                removeNewlyImportedFunctions();
                if (auto logger = m_doc->getSharedLogger())
                {
                    logger->addEvent(
                      {fmt::format("SDF Difference import failed: {}", error.what()),
                       events::Severity::Error});
                }
                return false;
            }

            refreshAssembly();
            if (m_assembly && differenceMatch.id != 0)
            {
                differenceMatch.model = m_assembly->findModel(differenceMatch.id);
            }
            if (differenceMatch.id == 0 || !differenceMatch.model ||
                !isSdfDifferenceLibraryFunction(*differenceMatch.model))
            {
                removeNewlyImportedFunctions();
                if (auto logger = m_doc->getSharedLogger())
                {
                    logger->addEvent(
                      {"SDF Difference import did not provide the expected subtraction function",
                       events::Severity::Error});
                }
                return false;
            }
        }

        if (!m_assembly)
        {
            removeNewlyImportedFunctions();
            return false;
        }

        auto currentModel = m_assembly->findModel(sourceModelId);
        if (!currentModel)
        {
            removeNewlyImportedFunctions();
            return false;
        }
        auto const * currentSourcePort = currentModel->getPort(sourcePortId);
        if (currentSourcePort == nullptr ||
            currentSourcePort->getTypeIndex() != nodes::ParameterTypeIndex::Float)
        {
            removeNewlyImportedFunctions();
            return false;
        }
        m_currentModel = currentModel;

        auto * createdNode = currentModel->createFunctionCallNode(differenceMatch.id,
                                                                  *differenceMatch.model);
        if (createdNode == nullptr)
        {
            removeNewlyImportedFunctions();
            return false;
        }

        auto const targetIter = createdNode->parameter().find(choice.id.inputName);
        if (targetIter == createdNode->parameter().end() ||
            targetIter->second.getTypeIndex() != sourceType)
        {
            currentModel->remove(createdNode->getId());
            removeNewlyImportedFunctions();
            return false;
        }

        ed::SetNodePosition(createdNode->getId(), canvasPosition);
        if (!currentModel->addLink(sourcePortId, targetIter->second.getId(), false))
        {
            currentModel->remove(createdNode->getId());
            removeNewlyImportedFunctions();
            return false;
        }

        createUndoRestorePoint("Create Difference", assemblyBeforeCreate);
        m_createNodeChoiceHistory.record(sourceType, choice.id);
        requestNodeFocus(createdNode->getId());
        markModelAsModified();
        closePopupMenu();
        return true;
    }

    bool ModelEditor::createNodeFromChoice(nodes::Model & model,
                                           nodes::PortId sourcePortId,
                                           CreateNodeChoice const & choice,
                                           ImVec2 canvasPosition)
    {
        if (!m_currentModel || m_currentModel.get() != &model || !m_assembly)
        {
            return false;
        }

        auto const * sourcePort = model.getPort(sourcePortId);
        if (sourcePort == nullptr)
        {
            return false;
        }
        std::type_index const sourceType = sourcePort->getTypeIndex();

        if (choice.id.kind == CreateNodeChoiceKind::LibraryFunction)
        {
            return createDifferenceFromChoice(model, sourcePortId, choice, canvasPosition);
        }

        nodes::NodeBase * prototype = choice.prototype;
        nodes::SharedModel functionModel;
        if (choice.id.kind == CreateNodeChoiceKind::NodePrototype)
        {
            if (prototype == nullptr || prototype->name() != choice.id.nodeTypeName)
            {
                return false;
            }

            auto const inputIter = prototype->parameter().find(choice.id.inputName);
            if (inputIter == prototype->parameter().end() || !inputIter->second.isVisible() ||
                inputIter->second.isInternal() ||
                !prototype->canAcceptInputType(choice.id.inputName, sourceType))
            {
                return false;
            }
        }
        else
        {
            functionModel = m_assembly->findModel(choice.id.functionId);
            if (!functionModel || functionModel.get() == &model ||
                choice.id.functionId == model.getResourceId())
            {
                return false;
            }

            auto * beginNode = functionModel->getBeginNode();
            if (beginNode == nullptr || functionModel->getEndNode() == nullptr)
            {
                return false;
            }
            auto const inputIter = beginNode->outputs().find(choice.id.inputName);
            if (inputIter == beginNode->outputs().end() || !inputIter->second.isVisible() ||
                inputIter->second.getTypeIndex() != sourceType)
            {
                return false;
            }
        }

        auto const assemblyBeforeCreate = *m_assembly;
        nodes::NodeBase * createdNode = nullptr;
        if (choice.id.kind == CreateNodeChoiceKind::NodePrototype)
        {
            nodes::staticFor(nodeTypePrototypes(),
                             [&model, &choice, &createdNode](auto, auto & nodePrototype)
                             {
                                 if (createdNode == nullptr &&
                                     nodePrototype.name() == choice.id.nodeTypeName)
                                 {
                                     createdNode = model.create(nodePrototype);
                                 }
                             });
        }
        else
        {
            createdNode = model.createFunctionCallNode(choice.id.functionId, *functionModel);
        }
        if (createdNode == nullptr)
        {
            return true;
        }

        auto const targetIter = createdNode->parameter().find(choice.id.inputName);
        if (targetIter == createdNode->parameter().end())
        {
            model.remove(createdNode->getId());
            closePopupMenu();
            return true;
        }

        ed::SetNodePosition(createdNode->getId(), canvasPosition);
        if (!model.addLink(sourcePortId, targetIter->second.getId(), false))
        {
            model.remove(createdNode->getId());
            closePopupMenu();
            return true;
        }

        createUndoRestorePoint("Create node", assemblyBeforeCreate);
        m_createNodeChoiceHistory.record(sourceType, choice.id);
        requestNodeFocus(createdNode->getId());
        markModelAsModified();
        closePopupMenu();
        return true;
    }

    void ModelEditor::invalidateEverything()
    {
        markModelAsModified();
        m_parameterDirty = true;
        m_dirty = true;
        m_nodePositionsNeedUpdate = true;
    }

    auto ModelEditor::showAndEdit() -> bool
    {
        m_uiScale = ImGui::GetIO().FontGlobalScale * 2.0f;

        // Detect if the document replaced its assembly (e.g. file load, MCP operation)
        // and re-sync before rendering the frame.
        refreshAssembly();

        if (!m_currentModel || !m_assembly)
        {
            return false;
        }

        bool parameterChanged = false;

        outline();
        newModelDialog();
        showDeleteUnusedResourcesDialog();
        try
        {

            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0., 0.));
            if (ImGui::Begin("Model Editor", &m_visible, ImGuiWindowFlags_MenuBar))
            {
                SetCurrentEditor(getCurrentEditorContext());

                if (ImGui::BeginMenuBar())
                {
                    OverflowMenuBar overflow;
                    overflow.begin("ModelEditorBar");

                    // Function extraction refactoring
                    overflow.item(ICON_FA_CODE_BRANCH "\tExtract Function",
                                  [&]
                                  {
                                      auto selection = selectedNodes(getCurrentEditorContext());
                                      bool canExtract = !selection.empty();
                                      if (!canExtract)
                                      {
                                          ImGui::PushStyleColor(ImGuiCol_Text,
                                                                ImVec4(0.5f, 0.5f, 0.5f, 0.5f));
                                          ImGui::MenuItem(reinterpret_cast<const char *>(
                                            ICON_FA_CODE_BRANCH "\tExtract Function"));
                                          ImGui::PopStyleColor();
                                      }
                                      else
                                      {
                                          if (ImGui::MenuItem(reinterpret_cast<const char *>(
                                                ICON_FA_CODE_BRANCH "\tExtract Function")))
                                          {
                                              m_showExtractDialog = true;
                                              m_extractFunctionName = "ExtractedFunction";
                                          }
                                      }
                                  });

                    overflow.item("Autolayout",
                                  [&]
                                  {
                                      if (ImGui::MenuItem("Autolayout"))
                                      {
                                          autoLayout();
                                      }
                                  });

                    overflow.item(ICON_FA_COMPRESS_ARROWS_ALT "\tCenter View",
                                  [&]
                                  {
                                      if (ImGui::MenuItem(reinterpret_cast<const char *>(
                                            ICON_FA_COMPRESS_ARROWS_ALT "\tCenter View")))
                                      {
                                          ed::NavigateToContent();
                                      }
                                  });

                    // Block Undo/Redo/Copy/Paste during export
                    bool const exportLocked = m_exportState && m_exportState->isExportInProgress();

                    overflow.item(ICON_FA_UNDO "\tUndo",
                                  [&]
                                  {
                                      if (exportLocked)
                                      {
                                          ImGui::BeginDisabled();
                                      }
                                      m_stateApplyingUndo = false;
                                      if (m_history.canUnDo())
                                      {
                                          if (ImGui::MenuItem(reinterpret_cast<const char *>(
                                                ICON_FA_UNDO "\tUndo")))
                                          {
                                              undo();
                                          }
                                      }
                                      else
                                      {
                                          ImGui::PushStyleColor(ImGuiCol_Text,
                                                                ImVec4(0.5f, 0.5f, 0.5f, 0.5f));
                                          ImGui::MenuItem(reinterpret_cast<const char *>(
                                            ICON_FA_UNDO "\tUndo"));
                                          ImGui::PopStyleColor();
                                      }
                                      if (exportLocked)
                                      {
                                          ImGui::EndDisabled();
                                      }
                                  });

                    overflow.item(ICON_FA_REDO "\tRedo",
                                  [&]
                                  {
                                      if (exportLocked)
                                      {
                                          ImGui::BeginDisabled();
                                      }
                                      if (m_history.canReDo())
                                      {
                                          if (ImGui::MenuItem(reinterpret_cast<const char *>(
                                                ICON_FA_REDO "\tRedo")))
                                          {
                                              redo();
                                          }
                                      }
                                      else
                                      {
                                          ImGui::PushStyleColor(ImGuiCol_Text,
                                                                ImVec4(0.5f, 0.5f, 0.5f, 0.5f));
                                          ImGui::MenuItem(reinterpret_cast<const char *>(
                                            ICON_FA_REDO "\tRedo"));
                                          ImGui::PopStyleColor();
                                      }
                                      if (exportLocked)
                                      {
                                          ImGui::EndDisabled();
                                      }
                                  });

                    overflow.item(ICON_FA_COPY "\tCopy",
                                  [&]
                                  {
                                      if (exportLocked)
                                      {
                                          ImGui::BeginDisabled();
                                      }
                                      auto selectionForCopy =
                                        selectedNodes(getCurrentEditorContext());
                                      if (selectionForCopy.empty())
                                      {
                                          ImGui::PushStyleColor(ImGuiCol_Text,
                                                                ImVec4(0.5f, 0.5f, 0.5f, 0.5f));
                                          ImGui::MenuItem(reinterpret_cast<const char *>(
                                            ICON_FA_COPY "\tCopy"));
                                          ImGui::PopStyleColor();
                                      }
                                      else
                                      {
                                          if (ImGui::MenuItem(reinterpret_cast<const char *>(
                                                ICON_FA_COPY "\tCopy")))
                                          {
                                              copySelectionToClipboard();
                                          }
                                      }
                                      if (exportLocked)
                                      {
                                          ImGui::EndDisabled();
                                      }
                                  });

                    overflow.item(ICON_FA_PASTE "\tPaste",
                                  [&]
                                  {
                                      if (exportLocked)
                                      {
                                          ImGui::BeginDisabled();
                                      }
                                      if (!hasClipboard())
                                      {
                                          ImGui::PushStyleColor(ImGuiCol_Text,
                                                                ImVec4(0.5f, 0.5f, 0.5f, 0.5f));
                                          ImGui::MenuItem(reinterpret_cast<const char *>(
                                            ICON_FA_PASTE "\tPaste"));
                                          ImGui::PopStyleColor();
                                      }
                                      else
                                      {
                                          if (ImGui::MenuItem(reinterpret_cast<const char *>(
                                                ICON_FA_PASTE "\tPaste")))
                                          {
                                              m_pendingPasteRequest = true;
                                          }
                                      }
                                      if (exportLocked)
                                      {
                                          ImGui::EndDisabled();
                                      }
                                  });

                    overflow.item(ICON_FA_ROBOT "\tCompile automatically",
                                  [&]
                                  {
                                      toggleButton(
                                        {reinterpret_cast<const char *>(
                                          ICON_FA_ROBOT "\tCompile automatically")},
                                        &m_autoCompile);

                                      if (!m_autoCompile)
                                      {
                                          if (ImGui::MenuItem(reinterpret_cast<const char *>(
                                                ICON_FA_HAMMER "\tCompile")))
                                          {
                                              m_isManualCompileRequested = true;
                                          }
                                      }

                                      if (ImGui::IsItemHovered())
                                      {
                                          ImGui::BeginTooltip();
                                          ImGui::TextUnformatted("Compile the model");
                                          ImGui::Separator();
                                          ImGui::TextUnformatted(
                                            "If this option is enabled, the model will be compiled "
                                            "automatically "
                                            "when it is modified.\n"
                                            "If this option is disabled, you have to compile the "
                                            "model manually.");
                                          ImGui::EndTooltip();
                                      }
                                  });

#if defined(GLADIUS_ENABLE_OPENCL)
                    overflow.item(ICON_FA_BOXES "\tAuto update bounding box",
                                  [&]
                                  {
                                      auto core = m_doc->getCore();
                                      if (!core)
                                      {
                                          return;
                                      }
                                      bool autoUpdateBoundingBox =
                                        core->isAutoUpdateBoundingBoxEnabled();
                                      toggleButton(
                                        {reinterpret_cast<const char *>(
                                          ICON_FA_BOXES "\tAuto update bounding box")},
                                        &autoUpdateBoundingBox);
                                      if (ImGui::IsItemHovered())
                                      {
                                          ImGui::BeginTooltip();
                                          ImGui::TextUnformatted("Auto update bounding box");
                                          ImGui::Separator();
                                          ImGui::TextUnformatted(
                                            "If enabled, the bounding box will be updated "
                                            "automatically when the "
                                            "model is modified.\n"
                                            "Deactivate this option to speed up the preview of "
                                            "parameter changes.");
                                          ImGui::EndTooltip();
                                      }
                                      core->setAutoUpdateBoundingBox(autoUpdateBoundingBox);

                                      if (!autoUpdateBoundingBox)
                                      {
                                          if (ImGui::MenuItem("Update bounding box"))
                                          {
                                              core->resetBoundingBox();
                                              core->updateBBox();
                                              invalidateEverything();
                                          }
                                      }
                                  });
#endif

                    overflow.item(ICON_FA_DATABASE "\tResource Nodes",
                                  [&]
                                  {
                                      bool showResourceNodes =
                                        m_nodeViewVisitor.areResourceNodesVisible();
                                      toggleButton(
                                        {reinterpret_cast<const char *>(
                                          ICON_FA_DATABASE "\tResource Nodes")},
                                        &showResourceNodes);
                                      m_nodeViewVisitor.setResourceNodesVisible(showResourceNodes);
                                  });

                    overflow.item(ICON_FA_TAGS "\tAdd to Group",
                                  [&]
                                  {
                                      auto selection = selectedNodes(getCurrentEditorContext());
                                      if (!selection.empty())
                                      {
                                          if (ImGui::MenuItem(reinterpret_cast<const char *>(
                                                ICON_FA_TAGS "\tAdd to Group")))
                                          {
                                              m_showGroupAssignmentDialog = true;
                                          }

                                          if (ImGui::IsItemHovered())
                                          {
                                              ImGui::BeginTooltip();
                                              ImGui::TextUnformatted(
                                                "Assign selected nodes to a group/tag");
                                              ImGui::Separator();
                                              ImGui::TextUnformatted(
                                                fmt::format("Selected nodes: {}", selection.size())
                                                  .c_str());
                                              ImGui::EndTooltip();
                                          }
                                      }
                                      else
                                      {
                                          ImGui::PushStyleColor(ImGuiCol_Text,
                                                                ImVec4(0.5f, 0.5f, 0.5f, 0.5f));
                                          ImGui::MenuItem(reinterpret_cast<const char *>(
                                            ICON_FA_TAGS "\tAdd to Group"));
                                          ImGui::PopStyleColor();

                                          if (ImGui::IsItemHovered())
                                          {
                                              ImGui::BeginTooltip();
                                              ImGui::TextUnformatted(
                                                "Select nodes to assign them to a group");
                                              ImGui::EndTooltip();
                                          }
                                      }
                                  });

                    overflow.end();

                    // Non-rendering logic that must always execute
                    if (m_pendingCenterViewRequest)
                    {
                        if (m_pendingCenterViewFrames > 0)
                        {
                            --m_pendingCenterViewFrames;
                        }
                        else
                        {
                            ed::NavigateToContent();
                            m_pendingCenterViewRequest = false;
                        }
                    }

#if defined(GLADIUS_ENABLE_OPENCL)
                    {
                        auto core = m_doc->getCore();
                        if (core)
                        {
                            bool optimized = core->getCodeGenerator() == CodeGenerator::Code;
                            auto optimizedNewState = optimized;

                            if (optimizedNewState != optimized)
                            {
                                core->setCodeGenerator((optimizedNewState)
                                                         ? CodeGenerator::Code
                                                         : CodeGenerator::CommandStream);
                                invalidateEverything();
                            }
                        }
                    }
#endif

                    ImGui::EndMenuBar();
                }

                // VALIDATION ISSUES OVERLAY (collapsible)
                // Validate on demand - only when graph has changed (dirty flag).
                // Skip validation while structural edits are pending — the graph is
                // about to be recompiled so validation results would be immediately stale.
                if (m_doc != nullptr)
                {
                    // Reading and validating the assembly must be serialised against
                    // concurrent graph mutations from worker threads.
                    auto validationToken = m_doc->waitForAssemblyToken();
                    if (!m_doc->hasStructuralEditPending())
                    {
                        ZoneScopedN("ValidateAssemblyIfDirty");
                        m_doc->validateAssemblyIfDirty(nodes::ValidationContext::Interactive);
                    }
                    m_validationOverlay.render(m_doc->getIssueList());
                }

                m_nodeViewVisitor.clearConnectionPreview();
                auto popupMenuFunction = m_popupMenuFunction;
                popupMenuFunction();

                // Tab bar: always show Graph + Code; show Properties only for Image3D
                auto previousTabMode = m_currentTabMode;
                ImGuiTabItemFlags codeTabFlags = ImGuiTabItemFlags_None;
                if (m_forceCodeTab)
                {
                    codeTabFlags = ImGuiTabItemFlags_SetSelected;
                    m_forceCodeTab = false;
                }
                if (ImGui::BeginTabBar("FunctionTabs"))
                {
                    if (ImGui::BeginTabItem("Graph"))
                    {
                        m_currentTabMode = TabMode::Graph;
                        ImGui::EndTabItem();
                    }
                    if (ImGui::BeginTabItem("Code", nullptr, codeTabFlags))
                    {
                        m_currentTabMode = TabMode::Code;
                        ImGui::EndTabItem();
                    }
                    if (isFunctionFromImage3D())
                    {
                        if (ImGui::BeginTabItem("Properties"))
                        {
                            m_currentTabMode = TabMode::Properties;
                            ImGui::EndTabItem();
                        }
                    }
                    ImGui::EndTabBar();
                }

                // Warn about unsaved code changes when switching away from Code tab
                if (previousTabMode == TabMode::Code && m_currentTabMode != TabMode::Code &&
                    m_codeView.hasUnsavedChanges())
                {
                    ImGui::OpenPopup("Unsaved Code Changes");
                }
                if (ImGui::BeginPopupModal("Unsaved Code Changes", nullptr,
                                           ImGuiWindowFlags_AlwaysAutoResize))
                {
                    ImGui::Text("You have unsaved changes in the Code editor.");
                    ImGui::Text("Discard changes and switch tabs?");
                    ImGui::Separator();
                    if (ImGui::Button("Discard", ImVec2(120, 0)))
                    {
                        m_codeView.discardChanges();
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Stay in Code", ImVec2(120, 0)))
                    {
                        m_currentTabMode = TabMode::Code;
                        m_forceCodeTab = true;
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::EndPopup();
                }

                // Render Properties panel if in Properties tab
                if (m_currentTabMode == TabMode::Properties)
                {
                    m_functionFromImage3DView.setFunction(m_currentModel.get(),
                                                         m_assembly.get());
                    m_functionFromImage3DView.setModelEditor(this);
                    if (m_functionFromImage3DView.render())
                    {
                        parameterChanged = true;
                    }
                }
                else if (m_currentTabMode == TabMode::Code)
                {
                    m_codeView.setFunction(m_currentModel->getResourceId(),
                                           m_currentModel.get(),
                                           m_assembly.get());
                    if (m_codeView.render())
                    {
                        parameterChanged = true;
                        m_nodeViewVisitor.clearColumnWidths();
                    }
                }
                else
                {
                    m_nodeViewVisitor.setSurfaceProbe(m_coordinateProbe.render(m_doc, m_viewportProbe));
                    // Normal graph view
                    auto * currentCtx = getCurrentEditorContext();
                    ed::SetCurrentEditor(currentCtx);
                    pushNodeEditorTheme();

                    // Capture the top-left corner of the editor area before
                    // ed::Begin() claims the region, so we can place the
                    // function-name overlay at a fixed screen position later.
                    ImVec2 const editorOrigin = ImGui::GetCursorScreenPos();

                    ed::Begin("Model Editor");

                    // The node graph may be mutated concurrently by the refresh worker, MCP
                    // requests or importers. Traverse and mutate it only while holding the
                    // document's assembly token. handleLibraryDrop() is deliberately excluded:
                    // it calls Document helpers that acquire the same token themselves.
                    {
                        auto assemblyToken = m_doc->waitForAssemblyToken();
                        // Process any pending async STL imports (must run inside ed context).
                        processPendingStlImports();

                        // Clear selection now that the editor context is active
                        if (m_pendingClearSelection)
                        {
                            ed::ClearSelection();
                            m_pendingClearSelection = false;
                        }

                        // Handle any deferred paste request once editor is active
                        if (m_pendingPasteRequest)
                        {
                            m_pendingPasteRequest = false;
                            pasteClipboardAtMouse();
                        }

                        m_nodeViewVisitor.setAssembly(m_assembly);
                        m_nodeViewVisitor.setModelEditor(this);
                        m_nodeViewVisitor.setExportState(m_exportState);
                        if (m_currentModel)
                        {
                            ZoneScopedN("VisitNodes");
                            m_currentModel->visitNodes(m_nodeViewVisitor);
                            m_nodeViewVisitor.renderConnectionPreview();

                            // Update node groups after nodes are rendered and positioned
                            m_nodeViewVisitor.updateNodeGroups();
                        }

                        onCreateNode();
                        onDeleteNode();

                        // Keyboard copy/paste when editor is focused
                        // Block copy/paste during export to prevent model modifications
                        bool const exportLocked = m_exportState && m_exportState->isExportInProgress();
                        if (!exportLocked &&
                            ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows))
                        {
                            ImGuiIO & io = ImGui::GetIO();
                            if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_C, false))
                            {
                                copySelectionToClipboard();
                            }
                            if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_V, false))
                            {
                                m_pendingPasteRequest = true;
                            }
                        }

                        // Handle group dragging via header/border areas - must be called before
                        // rendering
                        m_nodeViewVisitor.handleGroupDragging();

                        // Render node group last, to prioritize node interaction
                        m_nodeViewVisitor.renderNodeGroups();

                        // Allow quick navigation with mouse back/forward buttons when editor is
                        // hovered
                        if (isHovered())
                        {
                            // Prefer key-based detection for mouse X buttons using ImGuiKey_*
                            // constants
                            if (ImGui::IsKeyPressed(ImGuiKey_MouseX1, false))
                            {
                                goBack();
                            }
                            if (ImGui::IsKeyPressed(ImGuiKey_MouseX2, false))
                            {
                                goForward();
                            }
                        }

                        // Check for group double-clicks and handle them AFTER rendering (so bounds
                        // are updated)
                        std::string doubleClickedGroup = m_nodeViewVisitor.checkForGroupClick();
                        if (!doubleClickedGroup.empty())
                        {
                            m_nodeViewVisitor.handleGroupClick(doubleClickedGroup);
                        }
                    }

                    // Handle drag-and-drop from the library browser
                    handleLibraryDrop();

                    // Function navigation reads the graph, so it needs the token as well.
                    {
                        auto assemblyToken = m_doc->waitForAssemblyToken();
                        ed::NodeId hoveredNodeId = ed::GetHoveredNode();
                        if (hoveredNodeId && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                        {
                            auto nodeId = static_cast<nodes::NodeId>(hoveredNodeId.Get());
                            auto nodeOpt = m_currentModel->getNode(nodeId);
                            if (nodeOpt)
                            {
                                nodes::NodeBase * node = *nodeOpt;
                                nodes::ResourceId functionId = 0;
                                if (auto * fc = dynamic_cast<nodes::FunctionCall *>(node))
                                {
                                    functionId = fc->getFunctionId();
                                }
                                else if (auto * fg = dynamic_cast<nodes::FunctionGradient *>(node))
                                {
                                    fg->resolveFunctionId();
                                    functionId = fg->getFunctionId();
                                }

                                if (functionId != 0)
                                {
                                    // Pass nodeId as sourceNode - when user navigates back,
                                    // the view will center on this FunctionCall/FunctionGradient node
                                    navigateToFunction(functionId, nodeId);
                                }
                            }
                        }
                    }
                    ed::End();
                    popNodeEditorTheme();

                    // ── Gamepad overlays ────────────────────────────────────
                    m_gamepadHintBar.render();
                    m_gamepadVisualFeedback.renderContextIndicator(
                        GamepadState::instance().isAnyConnected());

                    // ── Function name overlay (fixed top-left corner) ────
                    if (m_currentModel)
                    {
                        auto displayName = m_currentModel->getDisplayName();
                        if (displayName.has_value() && !displayName->empty())
                        {
                            ImFont * font = ImGui::GetFont();
                            float const fontSize = font->FontSize * 0.8f * m_uiScale;

                            ImVec2 const padding = {12.f, 8.f};
                            ImVec2 const textPos = {editorOrigin.x + padding.x,
                                                    editorOrigin.y + padding.y};

                            ImVec2 const textSize =
                              font->CalcTextSizeA(fontSize, FLT_MAX, 0.f, displayName->c_str());

                            // Semi-transparent background pill
                            ImVec2 const bgMin = {textPos.x - 6.f, textPos.y - 4.f};
                            ImVec2 const bgMax = {textPos.x + textSize.x + 6.f,
                                                  textPos.y + textSize.y + 4.f};

                            ImDrawList * drawList = ImGui::GetWindowDrawList();
                            drawList->AddRectFilled(
                              bgMin, bgMax, IM_COL32(30, 30, 30, 180), 8.f);

                            // Text with slight transparency
                            drawList->AddText(
                              font, fontSize, textPos, IM_COL32(255, 255, 255, 200),
                              displayName->c_str());
                        }
                    }
                } // end else (Graph view)

                m_nodeViewVisitor.drawNumericInputOverlay();

                // Export overlay is now rendered at MainWindow level to block entire UI

                // Read per-frame flags before clearing them. clearPerFrameFlags() is called
                // unconditionally BEFORE storeState() so that if storeState() throws, the
                // flags are already cleared and won't re-trigger the same exception every
                // subsequent frame (which would flood the ImGui log and cause a segfault).
                                bool const nodeViewNumericInputChanged =
                                    m_nodeViewVisitor.hasNumericInputEditChangedThisFrame();
                                bool const nodeViewParamChanged = m_nodeViewVisitor.haveParameterChanged();
                m_modelWasModified |= m_nodeViewVisitor.hasModelChanged();
                m_nodeViewVisitor.clearPerFrameFlags();

                if (nodeViewParamChanged)
                {
                    // updateTypes() and storeState() read/write the node graph.
                    auto assemblyToken = m_doc->waitForAssemblyToken();
                    m_dirty = true;
                    parameterChanged = true;
                    m_currentModel->setLogger(m_doc->getSharedLogger());
                    m_currentModel->updateTypes();
                    if (!m_stateApplyingUndo && !nodeViewNumericInputChanged)
                    {
                        // Pass *m_assembly directly — storeState() takes by const&
                        // and copies into the undo stack only when the state differs.
                        // Numeric overlay edits are committed separately when the user applies.
                        m_history.storeState(*m_assembly, "Parameter changed");
                    }
                }

                if (m_currentTabMode == TabMode::Graph)
                {
                    updateInitialAutoLayoutReadiness();

                    if (m_nodePositionsNeedUpdate)
                    {
                        applyNodePositions();
                    }
                    else if (!m_pendingInitialAutoLayout)
                    {
                        // Do not read back positions while auto-layout is pending —
                        // the editor context may contain default-placed garbage that
                        // would corrupt the model and prevent auto-layout recovery.
                        readBackNodePositions();
                    }
                }
            }

            ImGui::End();
            ImGui::PopStyleVar();
        }
        catch (std::exception const & e)
        {
            // Ensure ImGui window state is properly terminated even when an exception
            // is thrown inside the Begin/End block, otherwise ImGui becomes corrupt.
            ImGui::End();
            ImGui::PopStyleVar();

            if (m_doc && m_doc->getSharedLogger())
            {
                m_doc->getSharedLogger()->addEvent(
                    {fmt::format("Model editor error: {}", e.what()), events::Severity::Error});
            }
        }

        // Extract Function dialog
        if (m_showExtractDialog)
        {
            ImVec2 const center(ImGui::GetIO().DisplaySize.x * 0.5f,
                                ImGui::GetIO().DisplaySize.y * 0.5f);
            ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
            ImGui::OpenPopup("Extract Function");
            if (ImGui::BeginPopupModal(
                  "Extract Function", &m_showExtractDialog, ImGuiWindowFlags_AlwaysAutoResize))
            {
                ImGui::Text("Create a new function from the selected nodes.");
                ImGui::Separator();
                ImGui::InputText("Function name", &m_extractFunctionName);

                // Gather selection ids and compute name proposals on first open
                if (!m_extractDialogInitialized)
                {
                    m_extractDialogInitialized = true;
                    m_extractInputNames.clear();
                    m_extractOutputNames.clear();

                    auto selectionIds = selectedNodes(getCurrentEditorContext());
                    std::set<nodes::NodeId> selection;
                    for (auto const & nid : selectionIds)
                        selection.insert(static_cast<nodes::NodeId>(nid.Get()));
                    if (m_currentModel && !selection.empty())
                    {
                        auto props =
                          nodes::FunctionExtractor::proposeNames(*m_currentModel, selection);
                        for (auto const & e : props.inputs)
                            m_extractInputNames.push_back({e.uniqueKey, e.defaultName, e.type});
                        for (auto const & e : props.outputs)
                            m_extractOutputNames.push_back({e.uniqueKey, e.defaultName, e.type});
                    }
                }

                // Compute validation for current names using validation utilities
                std::vector<std::string> inputNames;
                std::vector<std::string> outputNames;
                for (auto const & e : m_extractInputNames)
                    inputNames.push_back(e.name);
                for (auto const & e : m_extractOutputNames)
                    outputNames.push_back(e.name);

                std::vector<bool> inputValid;
                std::vector<bool> outputValid;
                bool const inputsValid = validation::validateUniqueNames(inputNames, inputValid);
                bool const outputsValid = validation::validateUniqueNames(outputNames, outputValid);
                bool const allNamesValid = inputsValid && outputsValid;

                // Editable list of argument names
                if (!m_extractInputNames.empty())
                {
                    ImGui::Separator();
                    ImGui::Text("Inputs (arguments):");
                    ImGui::BeginChild("##extract_inputs", ImVec2(500, 150), true);
                    for (size_t i = 0; i < m_extractInputNames.size(); ++i)
                    {
                        ImGui::PushID(static_cast<int>(i));
                        ImGui::Text("%s", m_extractInputNames[i].key.c_str());
                        ImGui::SameLine();
                        ImGui::PushItemWidth(260.0f * m_uiScale);
                        ImGui::InputText("##argname", &m_extractInputNames[i].name);
                        if (!inputValid[i])
                        {
                            ImGui::SameLine();
                            ImGui::TextColored(colorError(), "invalid");
                        }
                        ImGui::PopItemWidth();
                        ImGui::PopID();
                    }
                    ImGui::EndChild();
                }

                // Editable list of output names
                if (!m_extractOutputNames.empty())
                {
                    ImGui::Separator();
                    ImGui::Text("Outputs:");
                    ImGui::BeginChild("##extract_outputs", ImVec2(500, 150), true);
                    for (size_t i = 0; i < m_extractOutputNames.size(); ++i)
                    {
                        ImGui::PushID(static_cast<int>(10000 + i));
                        ImGui::Text("%s", m_extractOutputNames[i].key.c_str());
                        ImGui::SameLine();
                        ImGui::PushItemWidth(260.0f * m_uiScale);
                        ImGui::InputText("##outname", &m_extractOutputNames[i].name);
                        ImGui::PopItemWidth();
                        ImGui::PopID();
                    }
                    ImGui::EndChild();
                }
                bool valid = !m_extractFunctionName.empty();
                if (!valid)
                {
                    ImGui::TextColored(colorWarn(), "Please enter a function name.");
                }
                if (valid && ImGui::Button("Extract", ImVec2(120, 0)))
                {
                    // Build override maps from edited names
                    std::unordered_map<std::string, std::string> inputOverrides;
                    std::unordered_map<std::string, std::string> outputOverrides;
                    for (auto const & e : m_extractInputNames)
                        inputOverrides[e.key] = e.name;
                    for (auto const & e : m_extractOutputNames)
                        outputOverrides[e.key] = e.name;

                    // Perform extraction with overrides
                    if (m_doc && m_currentModel)
                    {
                        auto selectionIds = selectedNodes(getCurrentEditorContext());
                        std::set<nodes::NodeId> selection;
                        for (auto const & nid : selectionIds)
                            selection.insert(static_cast<nodes::NodeId>(nid.Get()));
                        nodes::Model & newModel = m_doc->createNewFunction();
                        newModel.setDisplayName(m_extractFunctionName);
                        createUndoRestorePoint("Extract Function");
                        nodes::FunctionExtractor::Result result;
                        bool ok = nodes::FunctionExtractor::extractInto(*m_currentModel,
                                                                        newModel,
                                                                        selection,
                                                                        inputOverrides,
                                                                        outputOverrides,
                                                                        result);
                        if (!ok)
                        {
                            // rollback
                            m_doc->deleteFunction(newModel.getResourceId());
                        }
                        else
                        {
                            if (result.functionCall)
                            {
                                result.functionCall->setFunctionId(newModel.getResourceId());
                                result.functionCall->updateInputsAndOutputs(newModel);
                                m_currentModel->registerInputs(*result.functionCall);
                                m_currentModel->registerOutputs(*result.functionCall);
                                // Place the node near selection center
                                ImVec2 minP{std::numeric_limits<float>::max(),
                                            std::numeric_limits<float>::max()};
                                ImVec2 maxP{-std::numeric_limits<float>::max(),
                                            -std::numeric_limits<float>::max()};
                                for (auto sid : selection)
                                {
                                    auto opt = m_currentModel->getNode(sid);
                                    if (!opt.has_value())
                                        continue;
                                    auto p = opt.value()->screenPos();
                                    minP.x = std::min(minP.x, p.x);
                                    minP.y = std::min(minP.y, p.y);
                                    maxP.x = std::max(maxP.x, p.x);
                                    maxP.y = std::max(maxP.y, p.y);
                                }
                                ImVec2 center{(minP.x + maxP.x) * 0.5f, (minP.y + maxP.y) * 0.5f};
                                ed::SetNodePosition(result.functionCall->getId(), center);
                                requestNodeFocus(result.functionCall->getId());
                            }

                            // updateInputsAndOutputs() and updateTypes() are deferred to
                            // the background refreshWorker(). The node editor will show
                            // stale types briefly until compilation finishes.

                            m_currentModel->setLogger(m_doc->getSharedLogger());
                            markModelAsModified();
                            switchModel();
                            m_nodePositionsNeedUpdate = true;
                        }
                    }
                    m_showExtractDialog = false;
                    m_extractDialogInitialized = false;
                    m_extractInputNames.clear();
                    m_extractOutputNames.clear();
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel", ImVec2(120, 0)))
                {
                    m_showExtractDialog = false;
                    m_extractDialogInitialized = false;
                    m_extractInputNames.clear();
                    m_extractOutputNames.clear();
                    ImGui::CloseCurrentPopup();
                }
                ImGui::EndPopup();
            }
        }

        m_parameterDirty = parameterChanged;
        return m_parameterDirty;
    }

    void ModelEditor::triggerNodePositionUpdate()
    {
        m_nodePositionsNeedUpdate = true;
    }

    void ModelEditor::showPopupMenu(PopupMenuFunction popupMenuFunction)
    {
        m_popupMenuFunction = std::move(popupMenuFunction);
    }

    void ModelEditor::closePopupMenu()
    {
        m_popupMenuFunction = noOp;
    }

    auto ModelEditor::currentModel() const -> nodes::SharedModel
    {
        return m_currentModel;
    }

    void ModelEditor::setDocument(std::shared_ptr<Document> document)
    {
        if (!document)
        {
            return;
        }
        if (m_doc != document)
        {
            m_coordinateProbe.reset();
            m_viewportProbe.reset();
        }
        m_doc = std::move(document);
        setAssembly(m_doc->getAssembly());

        if (m_doc)
        {
            m_libraryBrowser.setLogger(m_doc->getSharedLogger());
        }

        m_outline.setDocument(m_doc);
    }

    void ModelEditor::setExportState(ExportState * state)
    {
        m_exportState = state;
        m_resourceView.setExportState(state);
        m_beamLatticeView.setExportState(state);
    }

#if defined(GLADIUS_UI_BACKEND_WEBGPU)
    void ModelEditor::setWebGPUContext(
      std::shared_ptr<webgpu::WebGPUComputeContext> context)
    {
        m_libraryBrowser.setWebGPUContext(std::move(context));
    }
#endif

    void ModelEditor::setAssembly(nodes::SharedAssembly assembly)
    {
        if (!assembly)
        {
            return;
        }

        if (m_assembly != assembly)
        {
            m_createNodeChoiceHistory.clear();
        }

        // Clear all editor contexts for new document - each function will get a fresh context
        for (auto & [id, ctx] : m_editorContexts)
        {
            if (ctx)
            {
                ed::DestroyEditor(ctx);
            }
        }
        m_editorContexts.clear();
        m_visitedFunctions.clear();

        m_assembly = std::move(assembly);
        m_currentModel = m_assembly->assemblyModel();

        // Try to show the function referenced by the first build item's levelset.
        // The assembly model contains FunctionCall nodes whose functionId points to the
        // user-defined functions used by each build item.
        auto const & assemblyModel = m_assembly->assemblyModel();
        nodes::SharedModel initialModel;
        if (assemblyModel)
        {
            for (auto const & [nodeId, node] : *assemblyModel)
            {
                if (auto const * fc = dynamic_cast<nodes::FunctionCall const *>(node.get()))
                {
                    auto const funcId = fc->getFunctionId();
                    if (funcId != 0)
                    {
                        initialModel = m_assembly->findModel(funcId);
                    }
                    if (initialModel)
                    {
                        break;
                    }
                }
            }
        }

        if (initialModel)
        {
            m_currentModel = initialModel;
        }
        else if (m_assembly->getFunctions().size() > 1)
        {
            // Fallback: pick the first function that is not the assembly model
            for (auto & [id, model] : m_assembly->getFunctions())
            {
                if (model->getResourceId() != assemblyModel->getResourceId())
                {
                    m_currentModel = model;
                    break;
                }
            }
        }

        m_nodePositionsNeedUpdate = true;
        m_history = History();
        switchModel();
        // Initialize navigation history with the current model
        m_navHistory.reset(m_currentModel ? m_currentModel->getResourceId() : 0u);
    }

    bool ModelEditor::matchesNodeFilter(const std::string & text) const
    {
        return matchesNodeFilter(text, m_nodeFilterText);
    }

    bool ModelEditor::matchesNodeFilter(const std::string & text, const std::string & filter) const
    {
        if (filter.empty())
        {
            return true; // No filter active, match everything
        }

        // Case-insensitive comparison
        std::string lowerText = text;
        std::string lowerFilter = filter;
        std::transform(lowerText.begin(),
                       lowerText.end(),
                       lowerText.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        std::transform(lowerFilter.begin(),
                       lowerFilter.end(),
                       lowerFilter.begin(),
                       [](unsigned char c) { return std::tolower(c); });

        return lowerText.find(lowerFilter) != std::string::npos;
    }

    void ModelEditor::handleLibraryDrop()
    {
        if (!m_currentModel || !m_doc)
        {
            return;
        }

        // Only accept the drop when the node-editor canvas is hovered.
        auto const * payload = ImGui::GetDragDropPayload();
        if (!payload || !payload->IsDataType(LIBRARY_DND_TYPE))
        {
            return;
        }

        // The payload is a pointer to the ThumbnailInfo in the library browser.
        // We only proceed on mouse-release (drop).
        if (!ImGui::IsMouseReleased(ImGuiMouseButton_Left))
        {
            return;
        }

        auto const * const * ppFileInfo =
          static_cast<ThreemfThumbnailExtractor::ThumbnailInfo const * const *>(payload->Data);
        if (!ppFileInfo || !*ppFileInfo)
        {
            return;
        }

        auto const & fileInfo = **ppFileInfo;

        // Determine which function display name to look for after merge.
        std::string targetFunctionName;
        if (fileInfo.hasLibraryMetadata && !fileInfo.libraryFunctionNames.empty())
        {
            // NOTE: Only the first tagged function gets a FunctionCall node.
            // Additional tagged functions are imported but must be referenced manually.
            targetFunctionName = fileInfo.libraryFunctionNames.front();
        }

        // Extract example constants from the library file before pruning modifies it.
        std::vector<io::ExampleConstantValue> exampleConstants;
        if (!targetFunctionName.empty())
        {
            exampleConstants =
              io::extractExampleConstants(fileInfo.filePath, targetFunctionName);
        }

        // Refresh the assembly pointer — the document may have replaced it
        // since we last captured it (e.g. during file load).
        refreshAssembly();

        // Merge the library file and resolve the best matching function.
        nodes::FunctionMatch match;
        try
        {
            match = m_doc->mergeAndResolve(fileInfo.filePath, targetFunctionName);
        }
        catch (std::exception const & e)
        {
            if (m_doc->getSharedLogger())
            {
                m_doc->getSharedLogger()->addEvent(
                  {fmt::format("Library drop failed: {}", e.what()),
                   events::Severity::Error});
            }
            return;
        }

        // Re-fetch the assembly — merge may have replaced the shared_ptr.
        refreshAssembly();

        if (match.id == 0 || !match.model)
        {
            return;
        }

        createFunctionCallNodeAtCursor(match.id, match.model, exampleConstants);
    }

    void ModelEditor::createFunctionCallNodeAtCursor(
      nodes::ResourceId functionId,
      nodes::SharedModel const & sourceModel,
      std::vector<io::ExampleConstantValue> const & exampleConstants)
    {
        createUndoRestorePoint("Import library function");

        // Suspend the node editor to correctly query the mouse position
        // in screen space (same pattern as the right-click popup).
        ed::Suspend();
        auto const mouseScreen = ImGui::GetMousePos();
        ed::Resume();

        auto const posOnCanvas = ed::ScreenToCanvas(mouseScreen);

        auto * createdNode = m_currentModel->createFunctionCallNode(functionId, *sourceModel);
        ed::SetNodePosition(createdNode->getId(), posOnCanvas);

        // Create pre-wired constant nodes for any argument that has an example value.
        if (!exampleConstants.empty())
        {
            auto const & arguments = createdNode->getArguments();
            constexpr float kConstantOffsetX = -250.0f;
            constexpr float kConstantSpacingY = 80.0f;

            int constantIndex = 0;
            for (auto const & argument : arguments)
            {
                auto const & argName = argument.first;
                auto const & argParam = argument.second;
                auto it = std::find_if(
                  exampleConstants.begin(),
                  exampleConstants.end(),
                  [&argName](io::ExampleConstantValue const & cv)
                  { return cv.parameterName == argName; });

                if (it == exampleConstants.end())
                {
                    continue;
                }

                ImVec2 const constPos{posOnCanvas.x + kConstantOffsetX,
                                      posOnCanvas.y + constantIndex * kConstantSpacingY};

                if (it->kind == io::ExampleConstantValue::Kind::Scalar)
                {
                    auto * constNode = m_currentModel->create<ConstantScalar>();
                    constNode->parameter().at(FieldNames::Value).setValue(it->scalarValue);
                    constNode->setDisplayName(NodeName(argName));
                    ed::SetNodePosition(constNode->getId(), constPos);
                    m_currentModel->addLink(constNode->getValueOutputPort().getId(),
                                            argParam->getId());
                }
                else if (it->kind == io::ExampleConstantValue::Kind::Vector)
                {
                    auto * constNode = m_currentModel->create<ConstantVector>();
                    constNode->parameter().at(FieldNames::X).setValue(it->vectorValue.x);
                    constNode->parameter().at(FieldNames::Y).setValue(it->vectorValue.y);
                    constNode->parameter().at(FieldNames::Z).setValue(it->vectorValue.z);
                    constNode->setDisplayName(NodeName(argName));
                    ed::SetNodePosition(constNode->getId(), constPos);
                    m_currentModel->addLink(constNode->getVectorOutputPort().getId(),
                                            argParam->getId());
                }
                else if (it->kind == io::ExampleConstantValue::Kind::Matrix)
                {
                    auto * constNode = m_currentModel->create<ConstantMatrix>();
                    auto const & mat = it->matrixValue;
                    constNode->parameter().at(FieldNames::M00).setValue(mat[0][0]);
                    constNode->parameter().at(FieldNames::M01).setValue(mat[0][1]);
                    constNode->parameter().at(FieldNames::M02).setValue(mat[0][2]);
                    constNode->parameter().at(FieldNames::M03).setValue(mat[0][3]);
                    constNode->parameter().at(FieldNames::M10).setValue(mat[1][0]);
                    constNode->parameter().at(FieldNames::M11).setValue(mat[1][1]);
                    constNode->parameter().at(FieldNames::M12).setValue(mat[1][2]);
                    constNode->parameter().at(FieldNames::M13).setValue(mat[1][3]);
                    constNode->parameter().at(FieldNames::M20).setValue(mat[2][0]);
                    constNode->parameter().at(FieldNames::M21).setValue(mat[2][1]);
                    constNode->parameter().at(FieldNames::M22).setValue(mat[2][2]);
                    constNode->parameter().at(FieldNames::M23).setValue(mat[2][3]);
                    constNode->parameter().at(FieldNames::M30).setValue(mat[3][0]);
                    constNode->parameter().at(FieldNames::M31).setValue(mat[3][1]);
                    constNode->parameter().at(FieldNames::M32).setValue(mat[3][2]);
                    constNode->parameter().at(FieldNames::M33).setValue(mat[3][3]);
                    constNode->setDisplayName(NodeName(argName));
                    ed::SetNodePosition(constNode->getId(), constPos);
                    m_currentModel->addLink(constNode->getMatrixOutputPort().getId(),
                                            argParam->getId());
                }

                ++constantIndex;
            }
        }

        requestNodeFocus(createdNode->getId());
        markModelAsModified();
    }

    void ModelEditor::importStlDrop(std::filesystem::path const & path, ImVec2 screenPos)
    {
#if !defined(GLADIUS_ENABLE_OPENCL) || !defined(GLADIUS_ENABLE_OPENVDB)
        (void) path;
        (void) screenPos;
        if (m_doc)
        {
            if (auto logger = m_doc->getSharedLogger())
            {
                logger->addEvent({"STL import is unavailable for the selected backend",
                                  events::Severity::Warning});
            }
        }
        return;
#else
        if (!m_doc || !m_currentModel)
        {
            return;
        }

        std::string const displayName = path.filename().string();

        // Check for an already-loaded mesh with the same display name (dedup by filename).
        // Node creation still happens on the next editor frame because it must run while the
        // node editor context is active.

        auto & resourceManager = m_doc->getResourceManager();
        for (auto const & [key, res] : resourceManager.getResourceMap())
        {
            auto const * mesh = dynamic_cast<MeshResource const *>(res.get());
            if (mesh && key.getDisplayName() == displayName)
            {
                PendingStlImport pending;
                pending.existingResourceKey = key;
                pending.displayName = displayName;
                pending.dropScreenPos = screenPos;
                m_pendingStlImports.push_back(std::move(pending));
                return;
            }
        }

        // Launch background STL load (file I/O only — document mutation stays on main thread).
        PendingStlImport pending;
        pending.geometryFuture = std::async(
          std::launch::async,
          [path]() -> vdb::TriangleMesh
          {
              vdb::VdbImporter reader;
              reader.loadStl(path);
              return reader.getMesh();
          });
        pending.displayName   = displayName;
        pending.dropScreenPos = screenPos;
        m_pendingStlImports.push_back(std::move(pending));
#endif
    }

    void ModelEditor::processPendingStlImports()
    {
#if !defined(GLADIUS_ENABLE_OPENCL) || !defined(GLADIUS_ENABLE_OPENVDB)
        m_pendingStlImports.clear();
        return;
#else
        if (m_pendingStlImports.empty() || !m_doc || !m_currentModel)
        {
            return;
        }

        auto & resourceManager = m_doc->getResourceManager();

        for (auto it = m_pendingStlImports.begin(); it != m_pendingStlImports.end();)
        {
            auto & pending = *it;
            ImVec2 const canvasPos = ed::ScreenToCanvas(pending.dropScreenPos);

            if (pending.existingResourceKey)
            {
                createMeshSdfNodesAtCanvasPos(*pending.existingResourceKey, canvasPos);
                it = m_pendingStlImports.erase(it);
                continue;
            }

            if (!pending.geometryFuture.valid())
            {
                it = m_pendingStlImports.erase(it);
                continue;
            }

            if (pending.geometryFuture.wait_for(std::chrono::milliseconds(0)) !=
                std::future_status::ready)
            {
                ++it;
                continue;
            }

            vdb::TriangleMesh mesh;
            try
            {
                mesh = pending.geometryFuture.get();
            }
            catch (std::exception const & e)
            {
                if (auto logger = m_doc->getSharedLogger())
                {
                    logger->addEvent(
                      {fmt::format("STL import failed for {}: {}", pending.displayName, e.what()),
                       events::Severity::Error});
                }
                it = m_pendingStlImports.erase(it);
                continue;
            }

            std::string const & displayName = pending.displayName;

            // Try to find an existing mesh resource with the same display name.
            std::optional<ResourceKey> existingKey;
            for (auto const & [key, res] : resourceManager.getResourceMap())
            {
                if (dynamic_cast<MeshResource const *>(res.get()) &&
                    key.getDisplayName() == displayName)
                {
                    existingKey = key;
                    break;
                }
            }

            if (existingKey)
            {
                createMeshSdfNodesAtCanvasPos(*existingKey, canvasPos);
            }
            else if (!mesh.vertices.empty())
            {
                auto key = m_doc->addMeshResource(std::move(mesh), displayName);
                createMeshSdfNodesAtCanvasPos(key, canvasPos);
            }
            else
            {
                // Empty mesh and no existing resource — load must have failed; log and skip.
                if (m_doc->getSharedLogger())
                {
                    m_doc->getSharedLogger()->addEvent(
                      {fmt::format("STL import failed or produced empty mesh: {}", displayName),
                       events::Severity::Error});
                }
            }

            it = m_pendingStlImports.erase(it);
        }
#endif
    }

    void ModelEditor::createMeshSdfNodesAtCanvasPos(ResourceKey const & key, ImVec2 canvasPos)
    {
        createUndoRestorePoint("Import STL as signed distance mesh");

        auto createdNode = m_currentModel->create<nodes::Resource>();
        createdNode->setResourceId(key.getResourceId().value());
        ed::SetNodePosition(createdNode->getId(), canvasPos);

        auto signedDistanceToMesh = m_currentModel->create<nodes::SignedDistanceToMesh>();
        ImVec2 const posWithOffset = ImVec2(canvasPos.x + 400.f, canvasPos.y);
        m_currentModel->addLink(createdNode->getOutputValue().getId(),
                                signedDistanceToMesh->parameter().at("mesh").getId());
        signedDistanceToMesh->setDisplayName("SD to " + key.getDisplayName());
        ed::SetNodePosition(signedDistanceToMesh->getId(), posWithOffset);

        requestNodeFocus(signedDistanceToMesh->getId());
        markModelAsModified();
    }

    void ModelEditor::functionToolBox(ImVec2 mousePos)
    {
        auto functions = m_assembly->getFunctions();
        for (auto & [id, model] : functions)
        {
            // Skip null models and current model (can't call self)
            if (!model || model == m_currentModel)
            {
                continue;
            }

            // Get the display name
            std::string displayName = model->getDisplayName().value_or("function");

            // Check if it matches the filter
            if (!matchesNodeFilter(displayName))
            {
                continue; // Skip this item if it doesn't match the filter
            }

            if (ImGui::Button(displayName.c_str()))
            {
                createUndoRestorePoint("Create node");
                auto posOnCanvas = ed::ScreenToCanvas(mousePos);

                auto * createdNode = m_currentModel->createFunctionCallNode(id, *model);
                ed::SetNodePosition(createdNode->getId(), posOnCanvas);

                // Request focus on the newly created node for keyboard-driven workflow
                requestNodeFocus(createdNode->getId());

                markModelAsModified();
            }
        }
    }

    void ModelEditor::meshResourceToolBox(ImVec2 mousePos)
    {
        auto & resourceManager = m_doc->getResourceManager();

        auto const & resources = resourceManager.getResourceMap();

        for (auto const & [key, res] : resources)
        {
            auto const * mesh = dynamic_cast<MeshResource const *>(res.get());
            if (!mesh)
            {
                continue;
            }

            // Get the display name
            std::string displayName = key.getDisplayName();

            // Check if it matches the filter
            if (!matchesNodeFilter(displayName))
            {
                continue; // Skip this item if it doesn't match the filter
            }

            if (ImGui::Button(displayName.c_str()))
            {
                auto posOnCanvas = ed::ScreenToCanvas(mousePos);
                createMeshSdfNodesAtCanvasPos(key, posOnCanvas);
            }
        }
    }

    void ModelEditor::beamLatticeResourceToolBox(ImVec2 mousePos)
    {
        // Similar to meshResourceToolBox: for each BeamLatticeResource create a quick action
        // button that spawns a Resource node plus a SignedDistanceToBeamLattice node already
        // linked to it. This streamlines inserting signed distance queries for beam lattices.
        if (!m_doc)
        {
            return;
        }

        auto & resourceManager = m_doc->getResourceManager();
        auto const & resources = resourceManager.getResourceMap();

        for (auto const & [key, res] : resources)
        {
            auto const * beamLattice =
              dynamic_cast<gladius::BeamLatticeResource const *>(res.get());
            if (!beamLattice)
            {
                continue;
            }

            // Display name for the resource
            std::string displayName = key.getDisplayName();

            if (!matchesNodeFilter(displayName))
            {
                continue; // Skip if it doesn't match filter
            }

            if (ImGui::Button(displayName.c_str()))
            {
                createUndoRestorePoint("Create beam lattice SD node");
                auto posOnCanvas = ed::ScreenToCanvas(mousePos);

                // Create the resource node first (same pattern as meshes)
                auto createdResourceNode = m_currentModel->create<nodes::Resource>();
                createdResourceNode->setResourceId(key.getResourceId().value());
                ed::SetNodePosition(createdResourceNode->getId(), posOnCanvas);

                // Create the signed distance to beam lattice node and connect
                auto signedDistanceNode =
                  m_currentModel->create<nodes::SignedDistanceToBeamLattice>();
                ImVec2 const offsetPos = ImVec2(posOnCanvas.x + 400, posOnCanvas.y);
                m_currentModel->addLink(createdResourceNode->getOutputValue().getId(),
                                        signedDistanceNode->parameter().at("beamLattice").getId());

                signedDistanceNode->setDisplayName("SD to " + key.getDisplayName());
                ed::SetNodePosition(signedDistanceNode->getId(), offsetPos);

                // Focus the distance node as primary interaction target
                requestNodeFocus(signedDistanceNode->getId());

                markModelAsModified();
            }
        }
    }

    void ModelEditor::undo()
    {
        if (!m_history.canUnDo())
        {
            return;
        }

        auto applyState = [this]()
        {
            std::optional<ResourceId> modelId;
            if (currentModel())
            {
                modelId = currentModel()->getResourceId();
            }
            m_stateApplyingUndo = true;
            m_history.undo(m_assembly.get());
            if (modelId.has_value())
            {
                m_currentModel = m_assembly->findModel(modelId.value());
            }
            switchModel();
            invalidateEverything();
        };

        // Restoring a history state replaces the whole graph, so it must be
        // serialised against concurrent mutations from worker threads.
        if (m_doc)
        {
            auto assemblyToken = m_doc->waitForAssemblyToken();
            applyState();
        }
        else
        {
            applyState();
        }
    }

    void ModelEditor::redo()
    {
        if (!m_history.canReDo())
        {
            return;
        }

        auto applyState = [this]()
        {
            std::optional<ResourceId> modelId;
            if (currentModel())
            {
                modelId = currentModel()->getResourceId();
            }
            m_stateApplyingUndo = true;
            m_history.redo(m_assembly.get());
            if (modelId.has_value())
            {
                m_currentModel = m_assembly->findModel(modelId.value());
            }
            switchModel();
            invalidateEverything();
        };

        // Restoring a history state replaces the whole graph, so it must be
        // serialised against concurrent mutations from worker threads.
        if (m_doc)
        {
            auto assemblyToken = m_doc->waitForAssemblyToken();
            applyState();
        }
        else
        {
            applyState();
        }
    }

    void ModelEditor::pushNodeColor(nodes::NodeBase & node)
    {
        auto const colorIter = m_nodeTypeToColor.find(typeid(node));
        if (colorIter != std::end(m_nodeTypeToColor))
        {
            ImVec4 const color = colorIter->second;
            ImVec4 const colorDark =
              ImVec4(color.x * 0.6f, color.y * 0.6f, color.z * 0.6f, color.w);
            ImVec4 const colorHovered =
              ImVec4(color.x * 0.8f, color.y * 0.8f, color.z * 0.8f, color.w);
            ImGui::PushStyleColor(ImGuiCol_Button, colorDark);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, color);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, colorHovered);

            ImGui::PushStyleColor(ImGuiCol_Header, colorDark);
            ImGui::PushStyleColor(ImGuiCol_HeaderActive, color);
            ImGui::PushStyleColor(ImGuiCol_HeaderHovered, colorHovered);
        }
    }

    void ModelEditor::popNodeColor(nodes::NodeBase & node)
    {
        auto const colorIter = m_nodeTypeToColor.find(typeid(node));
        if (colorIter != std::end(m_nodeTypeToColor))
        {
            ImGui::PopStyleColor(6);
        }
    }

    auto ModelEditor::modelWasModified() const -> bool
    {
        return m_modelWasModified;
    }

    bool ModelEditor::isCompileRequested() const
    {
        if (m_isManualCompileRequested)
        {
            return true;
        }

        if (!m_autoCompile)
        {
            return false;
        }
        return m_modelWasModified;
    }

    void ModelEditor::markModelAsModified()
    {
        // if (!m_autoCompile)
        // {
        //     return;
        // }

        m_modelWasModified = true;
        invalidatePrimitiveData();
    }

    void ModelEditor::markModelAsUpToDate()
    {
        m_modelWasModified = false;
        m_isManualCompileRequested = false;
    }

    void ModelEditor::readBackNodePositions()
    {
        if (!currentModel())
        {
            return;
        }
        for (auto & node : *currentModel())
        {
            if (!node.second)
            {
                continue;
            }
            auto const screenPos = ed::GetNodePosition(node.second->getId());
            node.second->screenPos().x = screenPos.x;
            node.second->screenPos().y = screenPos.y;
        }
        m_nodePositionsNeedUpdate = false;
    }

    void ModelEditor::autoLayout()
    {
        if (currentModel() == nullptr)
        {
            return;
        }

        createUndoRestorePoint("Autolayout");

        // Use the dedicated layout engine for all layout operations
        gladius::ui::NodeLayoutEngine layoutEngine;
        gladius::ui::NodeLayoutEngine::LayoutConfig config;
        config.nodeDistance = m_nodeDistance;
        // Use a proportional layer spacing; strategies can scale further.
        config.layerSpacing = std::max(m_nodeDistance * 2.0f, m_nodeDistance);
        config.groupPadding = m_nodeDistance * 0.5f;

        layoutEngine.setNodeSizeProvider([](nodes::NodeId nodeId) {
            auto * editorContext = ed::GetCurrentEditor();
            if (editorContext == nullptr)
            {
                return kDefaultNodeSize;
            }

            auto size = ed::GetNodeSize(nodeId);
            if (size.x <= 0.0f || size.y <= 0.0f)
            {
                return kDefaultNodeSize;
            }

            return size;
        });

        layoutEngine.setNodePositionWriter([](nodes::NodeId nodeId, ImVec2 const & position) {
            auto * editorContext = ed::GetCurrentEditor();
            if (editorContext == nullptr)
            {
                return;
            }

            ed::SetNodePosition(nodeId, position);
        });

        std::vector<NodeLayoutEngine::LayoutStrategy> strategies;

        if (m_selectedLayoutStrategy == LayoutStrategyChoice::Auto)
        {
            auto const descriptors = layoutStrategyDescriptors();
            strategies.reserve(descriptors.size());
            for (auto const & descriptor : descriptors)
            {
                strategies.emplace_back(makeLayoutStrategy(descriptor.choice));
            }
        }
        else
        {
            strategies.emplace_back(makeLayoutStrategy(m_selectedLayoutStrategy));
        }

        if (strategies.empty())
        {
            return;
        }

        layoutEngine.setStrategies(std::move(strategies));

        layoutEngine.performAutoLayout(*currentModel(), config);

        m_nodePositionsNeedUpdate = true;
    }

    void ModelEditor::applyNodePositions()
    {
        if (currentModel() == nullptr)
        {
            return;
        }
        if (!m_nodePositionsNeedUpdate)
        {
            return;
        }

        m_nodePositionsNeedUpdate = false;

        // Check if this is the first visit to this function
        auto const funcId = m_currentModel->getResourceId();
        bool const isFirstVisit = m_visitedFunctions.find(funcId) == m_visitedFunctions.end();
        bool const finalizeFirstVisit = !m_pendingInitialAutoLayout;

        // Only set node positions on first visit - subsequent visits preserve the editor's internal state
        if (isFirstVisit)
        {
            // Ensure the correct editor context is active — navigation triggered
            // mid-frame (e.g. double-click, back/forward) may leave the previous
            // function's context set.
            auto * ctx = getOrCreateEditorContext(funcId);
            ed::SetCurrentEditor(ctx);

            for (auto & node : *currentModel())
            {
                auto const targetPos = node.second->screenPos();
                ed::SetNodePosition(node.first, {targetPos.x, targetPos.y});
            }

            if (finalizeFirstVisit)
            {
                // Schedule first-visit centering through the same path as the
                // manual toolbar action, with a small deterministic frame delay.
                m_pendingCenterViewRequest = true;
                m_pendingCenterViewFrames = 2;
                m_visitedFunctions.insert(funcId);
            }
        }
    }

    bool ModelEditor::updateInitialAutoLayoutReadiness()
    {
        if (!m_pendingInitialAutoLayout || !m_currentModel)
        {
            return false;
        }

        ++m_initialAutoLayoutWaitFrames;

        // Safety net: after enough frames, force auto-layout even if sizes
        // have not fully converged.  This prevents the layout from never
        // running (e.g. when sizes oscillate or GetNodeSize keeps returning 0).
        constexpr int MAX_WAIT_FRAMES = 15;
        bool const forceLayout = m_initialAutoLayoutWaitFrames >= MAX_WAIT_FRAMES;

        if (!forceLayout)
        {
            auto * editorContext = ed::GetCurrentEditor();
            if (editorContext == nullptr)
            {
                return false;
            }

            if (!m_nodeViewVisitor.columnWidthsAreInitialized())
            {
                return false;
            }

            std::unordered_map<nodes::NodeId, ImVec2> currentSnapshot;
            currentSnapshot.reserve(m_currentModel->getSize());

            for (auto & [nodeId, node] : *m_currentModel)
            {
                if (!node)
                {
                    continue;
                }

                ImVec2 const size = ed::GetNodeSize(nodeId);
                if (size.x <= 0.0f || size.y <= 0.0f)
                {
                    m_initialAutoLayoutStableFrames = 0;
                    return false;
                }

                currentSnapshot.emplace(nodeId, size);
            }

            if (currentSnapshot.empty())
            {
                return false;
            }

            auto const snapshotsMatch = [&]()
            {
                if (currentSnapshot.size() != m_initialAutoLayoutSizeSnapshot.size())
                {
                    return false;
                }

                constexpr float SIZE_EPSILON = 0.5f;
                for (auto const & [nodeId, size] : currentSnapshot)
                {
                    auto const previous = m_initialAutoLayoutSizeSnapshot.find(nodeId);
                    if (previous == m_initialAutoLayoutSizeSnapshot.end())
                    {
                        return false;
                    }

                    if (std::abs(size.x - previous->second.x) > SIZE_EPSILON ||
                        std::abs(size.y - previous->second.y) > SIZE_EPSILON)
                    {
                        return false;
                    }
                }

                return true;
            }();

            if (!snapshotsMatch)
            {
                m_initialAutoLayoutSizeSnapshot = std::move(currentSnapshot);
                m_initialAutoLayoutStableFrames = 0;
                return false;
            }

            m_initialAutoLayoutSizeSnapshot = std::move(currentSnapshot);
            ++m_initialAutoLayoutStableFrames;

            constexpr int REQUIRED_STABLE_FRAMES = 2;
            if (m_initialAutoLayoutStableFrames < REQUIRED_STABLE_FRAMES)
            {
                return false;
            }
        }

        // --- Ready: run the initial auto-layout ---
        m_pendingInitialAutoLayout = false;
        m_initialAutoLayoutStableFrames = 0;
        m_initialAutoLayoutWaitFrames = 0;
        m_initialAutoLayoutSizeSnapshot.clear();

        autoLayout();

        // Schedule the first-visit center-view directly so it does not
        // depend on the indirect applyNodePositions() path.
        m_pendingCenterViewRequest = true;
        m_pendingCenterViewFrames = 2;
        if (m_currentModel)
        {
            m_visitedFunctions.insert(m_currentModel->getResourceId());
        }

        return true;
    }

    void ModelEditor::placeTransformation(nodes::NodeBase & createdNode,
                                          std::vector<ed::NodeId> & selection) const
    {
        if (currentModel() == nullptr)
        {
            return;
        }
        auto selectedNode =
          currentModel()->getNode(static_cast<nodes::NodeId>(selection.back().Get()));
        if (selectedNode)
        {
            auto const screenPos = selectedNode.value()->screenPos();
            createdNode.screenPos().x = screenPos.x - kNodePlacementOffsetX;
            createdNode.screenPos().y = screenPos.y;
        }
        auto const csOutPut = createdNode.getOutputs()[nodes::FieldNames::Pos];
        auto & csInPut = createdNode.parameter()[nodes::FieldNames::Pos];
        for (auto const nodeId : selection)
        {
            (void) nodeId; // only for suppressing warnings about unused nodeId
            auto selNode =
              currentModel()->getNode(static_cast<nodes::NodeId>(selection.back().Get()));
            if (selNode)
            {
                auto csIter = selNode.value()->parameter().find(nodes::FieldNames::Pos);
                if (csIter != std::end(selNode.value()->parameter()))
                {
                    if (csIter->second.getSource().has_value())
                    {
                        currentModel()->addLink(csIter->second.getSource().value().portId,
                                                csInPut.getId());
                    }
                    currentModel()->addLink(csOutPut.getId(), csIter->second.getId());
                }
            }
        }
    }

    void ModelEditor::placeBoolOp(nodes::NodeBase & createdNode,
                                  std::vector<ed::NodeId> & selection) const
    {
        if (currentModel() == nullptr)
        {
            return;
        }
        if (selection.size() != 2)
        {
            defaultPlacement(createdNode, selection);
            return;
        }

        auto selectedNode =
          currentModel()->getNode(static_cast<nodes::NodeId>(selection.back().Get()));
        if (selectedNode)
        {
            auto const screenPos = selectedNode.value()->screenPos();
            createdNode.screenPos().x = screenPos.x + kNodePlacementOffsetX;
            createdNode.screenPos().y = screenPos.y;
        }
        auto const shapeOutPut = createdNode.getOutputs().at(FieldNames::Shape);
        std::array<nodes::ParameterId, 2> shapeInputs{
          createdNode.parameter()[FieldNames::A].getId(),
          createdNode.parameter()[FieldNames::B].getId()};

        for (auto i = 0; i < 2; i++)
        {
            auto selNode = currentModel()->getNode(static_cast<nodes::NodeId>(selection[i].Get()));
            if (selNode)
            {
                auto shapeIter = selNode.value()->getOutputs().find(FieldNames::Shape);
                if (shapeIter != std::end(selNode.value()->getOutputs()))
                {
                    currentModel()->addLink(shapeIter->second.getId(), shapeInputs[i]);
                }
            }
        }
    }

    void ModelEditor::defaultPlacement(nodes::NodeBase & createdNode,
                                       std::vector<ed::NodeId> & selection) const
    {
        if (currentModel() == nullptr)
        {
            return;
        }
        auto selectedNode =
          currentModel()->getNode(static_cast<nodes::NodeId>(selection.back().Get()));
        if (selectedNode)
        {
            auto const screenPos = selectedNode.value()->screenPos();
            createdNode.screenPos().x = screenPos.x + kNodePlacementOffsetX;
            createdNode.screenPos().y = screenPos.y;
        }
    }

    void ModelEditor::placeNode(nodes::NodeBase & createdNode)
    {
        auto selection = selectedNodes(getCurrentEditorContext());
        auto const category = createdNode.getCategory();
        if (!selection.empty())
        {
            switch (category)
            {
            case nodes::Category::Transformation:
                placeTransformation(createdNode, selection);
                break;
            case nodes::Category::BoolOperation:
                placeBoolOp(createdNode, selection);
                break;
            case nodes::Category::Internal:
            case nodes::Category::Primitive:
            case nodes::Category::Alteration:

            case nodes::Category::Lattice:
            case nodes::Category::Misc:
            default:
                defaultPlacement(createdNode, selection);
            }
        }
        m_nodePositionsNeedUpdate = true;
    }

    void ModelEditor::setVisibility(bool visible)
    {
        m_visible = visible;
    }

    auto ModelEditor::isVisible() const -> bool
    {
        return m_visible;
    }

    void ModelEditor::createUndoRestorePoint(std::string const & description)
    {
        if (m_stateApplyingUndo)
        {
            return;
        }
        m_history.storeState(*m_assembly, description);
    }

    void ModelEditor::createUndoRestorePoint(std::string const & description,
                                            nodes::Assembly const & assembly)
    {
        if (m_stateApplyingUndo)
        {
            return;
        }
        m_history.storeState(assembly, description);
    }

    void ModelEditor::resetUndo()
    {
        m_history = History();
    }

    auto ModelEditor::primitveDataNeedsUpdate() const -> bool
    {
        return m_primitiveDataDirty;
    }

    void ModelEditor::invalidatePrimitiveData()
    {
        m_primitiveDataDirty = true;
    }

    void ModelEditor::markPrimitiveDataAsUpToDate()
    {
        m_primitiveDataDirty = false;
    }

    auto selectedNodes(ed::EditorContext * const editorContext) -> std::vector<ed::NodeId>
    {
        if (editorContext == nullptr)
        {
            return {};
        }
        SetCurrentEditor(editorContext);

        auto const numSelectedItems = ed::GetSelectedObjectCount();
        std::vector<ed::NodeId> selectedNodeIds(numSelectedItems);
        GetSelectedNodes(selectedNodeIds.data(), static_cast<int>(numSelectedItems));
        return selectedNodeIds;
    }

    void ModelEditor::showDeleteUnusedResourcesDialog()
    {
        if (!m_showDeleteUnusedResourcesConfirmation)
        {
            return;
        }

        ImVec2 const center(ImGui::GetIO().DisplaySize.x * 0.5f,
                            ImGui::GetIO().DisplaySize.y * 0.5f);
        ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

        if (!ImGui::IsPopupOpen("Delete Unused Resources"))
        {
            ImGui::OpenPopup("Delete Unused Resources");
        }

        if (ImGui::BeginPopupModal("Delete Unused Resources",
                                   &m_showDeleteUnusedResourcesConfirmation,
                                   ImGuiWindowFlags_AlwaysAutoResize))
        {
            if (m_unusedResources.empty())
            {
                ImGui::TextUnformatted("No unused resources found in the model.");
            }
            else
            {
                ImGui::Text("The following %zu unused resources will be deleted:",
                            m_unusedResources.size());
                ImGui::Separator();

                ImGui::BeginChild("ResourceList", ImVec2(400, 300), true);

                for (auto const & resource : m_unusedResources)
                {
                    try
                    {
                        Lib3MF_uint32 modelResourceId = resource->GetModelResourceID();
                        ResourceKey key{modelResourceId};
                        std::string resourceName = key.getDisplayName();

                        // Try to determine the resource type
                        std::string resourceType = "Unknown";
                        try
                        {
                            if (std::dynamic_pointer_cast<Lib3MF::CFunction>(resource))
                                resourceType = "Function";
                            else if (std::dynamic_pointer_cast<Lib3MF::CMeshObject>(resource))
                                resourceType = "Mesh";
                            else if (std::dynamic_pointer_cast<Lib3MF::CComponentsObject>(resource))
                                resourceType = "Components";
                            else if (std::dynamic_pointer_cast<Lib3MF::CLevelSet>(resource))
                                resourceType = "Level Set";
                        }
                        catch (const std::exception &)
                        {
                            // Fallback to unknown type
                        }

                        ImGui::Text("%s #%u (%s)",
                                    resourceName.c_str(),
                                    modelResourceId,
                                    resourceType.c_str());
                    }
                    catch (const std::exception & e)
                    {
                        ImGui::Text("Error getting resource info: %s", e.what());
                    }
                }

                ImGui::EndChild();
                ImGui::Separator();

                ImGui::Text("Are you sure you want to delete these resources?");
                ImGui::Text("This action cannot be undone.");
                ImGui::Separator();

                if (ImGui::Button("Delete", ImVec2(120, 0)))
                {
                    m_doc->removeUnusedResources();
                    markModelAsModified();
                    m_showDeleteUnusedResourcesConfirmation = false;
                    ImGui::CloseCurrentPopup();
                }

                ImGui::SameLine();

                if (ImGui::Button("Cancel", ImVec2(120, 0)))
                {
                    m_unusedResources.clear();
                    m_showDeleteUnusedResourcesConfirmation = false;
                    ImGui::CloseCurrentPopup();
                }
            }

            ImGui::EndPopup();
        }
    }
    void ModelEditor::setLibraryRootDirectory(const std::filesystem::path & directory)
    {
        m_libraryBrowser.setRootDirectory(directory);
    }

    void ModelEditor::toggleLibraryVisibility()
    {
        m_libraryBrowser.setVisibility(!m_libraryBrowser.isVisible());
    }

    void ModelEditor::setLibraryVisibility(bool visible)
    {
        m_libraryBrowser.setVisibility(visible);
    }

    bool ModelEditor::isLibraryVisible() const
    {
        return m_libraryBrowser.isVisible();
    }

    void ModelEditor::refreshLibraryDirectories()
    {
        m_libraryBrowser.refreshDirectories();
    }

    void ModelEditor::renderLibraryBrowser()
    {
        m_libraryBrowser.render(m_doc);
    }

    void ModelEditor::requestManualCompile()
    {
        m_isManualCompileRequested = true;
    }

    void ModelEditor::autoLayoutNodes(float distance)
    {
        autoLayout();
    }

    void ModelEditor::showCreateNodePopup()
    {
        // Get current mouse position and show the create node popup
        ImVec2 currentMousePos = ImGui::GetMousePos();
        showPopupMenu([&, currentMousePos]() { createNodePopup(-1, currentMousePos); });
        m_showCreateNodePopUp = true;
        ImGui::OpenPopup("Create Node");
    }

    void ModelEditor::showExpressionDialog()
    {
        m_expressionDialog.show();
    }

    void ModelEditor::extractSelectedNodesToFunction(const std::string & functionName)
    {
        if (!m_doc || !m_currentModel)
        {
            return;
        }

        auto selectionIds = selectedNodes(getCurrentEditorContext());
        if (selectionIds.empty())
        {
            return;
        }

        std::set<nodes::NodeId> selection;
        for (auto const & nid : selectionIds)
        {
            selection.insert(static_cast<nodes::NodeId>(nid.Get()));
        }

        // Create new function via Document to ensure 3MF resource exists
        nodes::Model & newModel = m_doc->createNewFunction();
        newModel.setDisplayName(functionName);

        createUndoRestorePoint("Extract Function");

        nodes::FunctionExtractor::Result result;
        bool ok =
          nodes::FunctionExtractor::extractInto(*m_currentModel, newModel, selection, result);
        if (!ok)
        {
            // Rollback by removing the created empty function
            m_doc->deleteFunction(newModel.getResourceId());
            return;
        }

        // Find the FunctionCall we just created and assign the function id
        nodes::FunctionCall * fc = result.functionCall;
        if (fc)
        {
            fc->setFunctionId(newModel.getResourceId());
            fc->updateInputsAndOutputs(newModel);
            m_currentModel->registerInputs(*fc);
            m_currentModel->registerOutputs(*fc);
            if (auto dn = newModel.getDisplayName(); dn.has_value())
            {
                fc->setDisplayName(dn.value());
            }
            // Place the node near selection center
            ImVec2 minP{std::numeric_limits<float>::max(), std::numeric_limits<float>::max()};
            ImVec2 maxP{-std::numeric_limits<float>::max(), -std::numeric_limits<float>::max()};
            for (auto sid : selection)
            {
                auto opt = m_currentModel->getNode(sid);
                if (!opt.has_value())
                    continue;
                auto p = opt.value()->screenPos();
                minP.x = std::min(minP.x, p.x);
                minP.y = std::min(minP.y, p.y);
                maxP.x = std::max(maxP.x, p.x);
                maxP.y = std::max(maxP.y, p.y);
            }
            ImVec2 center{(minP.x + maxP.x) * 0.5f, (minP.y + maxP.y) * 0.5f};
            ed::SetNodePosition(fc->getId(), ImVec2(center.x, center.y));
            requestNodeFocus(fc->getId());
        }

        // updateInputsAndOutputs() and updateTypes() are deferred to the
        // background refreshWorker(). Stale types are acceptable until
        // the compilation finishes.

        // Track state and UI
        m_currentModel->setLogger(m_doc->getSharedLogger());
        markModelAsModified();
        switchModel();
        m_nodePositionsNeedUpdate = true;
    }

    void
    ModelEditor::onCreateFunctionFromExpression(std::string const & functionName,
                                                std::string const & expression,
                                                std::vector<FunctionArgument> const & arguments,
                                                FunctionOutput const & output)
    {
        if (!m_doc || !m_assembly || functionName.empty() || expression.empty())
        {
            return;
        }

        try
        {
            // Create a new function model
            nodes::Model & newModel = m_doc->createNewFunction();
            newModel.setDisplayName(functionName);

            // Create a parser instance
            ExpressionParser parser;

            // Convert expression to node graph
            nodes::NodeId resultNodeId = ExpressionToGraphConverter::convertExpressionToGraph(
              expression, newModel, parser, arguments, output);

            if (resultNodeId != 0)
            {
                // Successfully created the graph - switch to the new function
                m_currentModel = m_assembly->findModel(newModel.getResourceId());
                switchModel();
                markModelAsModified();

                // Close the dialog
                m_expressionDialog.hide();
            }
            else
            {
                // Failed to convert expression - remove the created function
                m_doc->deleteFunction(newModel.getResourceId());

                if (auto logger = m_doc->getSharedLogger())
                {
                    logger->addEvent(
                        {fmt::format("Failed to convert expression to graph: {}", expression),
                         events::Severity::Error});
                }
            }
        }
        catch (std::exception const & ex)
        {
            if (m_doc && m_doc->getSharedLogger())
            {
                m_doc->getSharedLogger()->addEvent(
                    {fmt::format("Error creating function from expression: {}", ex.what()),
                     events::Severity::Error});
            }
        }
    }

    bool ModelEditor::switchToFunction(nodes::ResourceId functionId)
    {
        if (!m_assembly)
        {
            return false;
        }

        auto functionModel = m_assembly->findModel(functionId);
        if (!functionModel)
        {
            return false;
        }

        m_currentModel = functionModel;
        switchModel();
        return true;
    }

    bool ModelEditor::navigateToFunction(nodes::ResourceId functionId, nodes::NodeId sourceNodeId)
    {
        if (!m_assembly)
        {
            return false;
        }

        auto target = m_assembly->findModel(functionId);
        if (!target)
        {
            return false;
        }

        // Record navigation in history (returns false if no-op)
        // sourceNodeId is stored as the anchor for the current function - when returning,
        // the view will center on this node (the FunctionCall/FunctionGradient that was clicked)
        nodes::ResourceId const currentId = m_currentModel ? m_currentModel->getResourceId() : 0u;
        if (!m_navHistory.recordNavigation(currentId, functionId, sourceNodeId))
        {
            return true; // No-op navigation, already at target
        }

        return switchToFunction(functionId);
    }

    bool ModelEditor::canGoBack() const
    {
        return m_navHistory.canGoBack();
    }

    bool ModelEditor::canGoForward() const
    {
        return m_navHistory.canGoForward();
    }

    bool ModelEditor::goBack()
    {
        m_navHistory.setInHistoryNavigation(true);
        auto const entry = m_navHistory.goBack();
        bool const ok = (entry.functionId != 0u) && switchToFunction(entry.functionId);
        m_navHistory.setInHistoryNavigation(false);
        
        // Request centering on anchor node (the node user clicked to leave this function)
        // This will be processed in the next render frame inside ed::Begin()/End() context
        if (ok && entry.anchorNode != 0)
        {
            requestNodeFocus(entry.anchorNode);
        }
        return ok;
    }

    bool ModelEditor::goForward()
    {
        m_navHistory.setInHistoryNavigation(true);
        auto const entry = m_navHistory.goForward();
        bool const ok = (entry.functionId != 0u) && switchToFunction(entry.functionId);
        m_navHistory.setInHistoryNavigation(false);
        
        // Request centering on anchor node
        // This will be processed in the next render frame inside ed::Begin()/End() context
        if (ok && entry.anchorNode != 0)
        {
            requestNodeFocus(entry.anchorNode);
        }
        return ok;
    }

    bool ModelEditor::isHovered() const
    {
        // Check if any of the editor windows are hovered
        return ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow) && isVisible();
    }

    bool ModelEditor::isFunctionFromImage3D() const
    {
        if (!m_currentModel)
        {
            return false;
        }

        // Check if the model contains an ImageSampler node
        for (auto const & [id, node] : *m_currentModel)
        {
            if (dynamic_cast<nodes::ImageSampler *>(node.get()))
            {
                return true;
            }
        }
        return false;
    }

    void ModelEditor::refreshAssembly()
    {
        if (!m_doc)
        {
            return;
        }

        auto newAssembly = m_doc->getAssembly();
        if (newAssembly == m_assembly)
        {
            return; // Same object — nothing to update.
        }

        // The document replaced its assembly (e.g. on file load).
        // Re-map m_currentModel to the equivalent model in the new assembly.
        auto const oldResourceId =
            m_currentModel ? m_currentModel->getResourceId() : nodes::ResourceId{0};

        m_createNodeChoiceHistory.clear();
        m_assembly = std::move(newAssembly);

        if (m_assembly && oldResourceId != 0)
        {
            m_currentModel = m_assembly->findModel(oldResourceId);
        }
        if (!m_currentModel && m_assembly)
        {
            m_currentModel = m_assembly->assemblyModel();
        }
    }

    void ModelEditor::requestNodeFocus(nodes::NodeId nodeId)
    {
        m_nodeToFocus = nodeId;
        m_shouldFocusNode = true;
    }

    void ModelEditor::requestNodeFocus(nodes::NodeId nodeId, nodes::ResourceId modelId)
    {
        // Switch to the function containing the node first
        if (modelId != 0 && m_currentModel && m_currentModel->getResourceId() != modelId)
        {
            switchToFunction(modelId);
        }
        // Call immediately like outline does - commands are queued by node editor for next frame
        ed::SelectNode(ed::NodeId(static_cast<uint64_t>(nodeId)));
        ed::NavigateToSelection(true);
    }

    bool ModelEditor::shouldFocusNode(nodes::NodeId nodeId) const
    {
        return m_shouldFocusNode && m_nodeToFocus == nodeId;
    }

    void ModelEditor::clearNodeFocus()
    {
        m_shouldFocusNode = false;
        m_nodeToFocus = 0;
    }

    bool ModelEditor::hasClipboard() const
    {
        return m_clipboard.hasContent();
    }

    void ModelEditor::copySelectionToClipboard()
    {
        if (!m_currentModel)
        {
            return;
        }

        auto selection = selectedNodes(getCurrentEditorContext());
        if (selection.empty())
        {
            return;
        }

        std::set<nodes::NodeId> selectedIds;
        for (auto const & n : selection)
        {
            selectedIds.insert(static_cast<nodes::NodeId>(n.Get()));
        }

        m_clipboard.copyNodes(*m_currentModel, selectedIds);
    }

    void ModelEditor::pasteClipboardAtMouse()
    {
        if (!m_currentModel || !m_clipboard.hasContent())
        {
            return;
        }

        // Make sure we only use NodeEditor API when an editor is active
        ImVec2 mouse = ImGui::GetMousePos();
        ImVec2 rawCanvas = ed::ScreenToCanvas(mouse);
        ImVec2 canvas = m_clipboard.getAdjustedPastePosition(rawCanvas);

        createUndoRestorePoint("Paste node(s)");

        auto pastedMap = m_clipboard.pasteNodes(*m_currentModel, canvas);

        // Set node positions in the editor and select them
        ed::ClearSelection();
        for (auto const & [_, node] : pastedMap)
        {
            (void) _;
            ed::SetNodePosition(node->getId(),
                                ImVec2(node->screenPos().x, node->screenPos().y));
            ed::SelectNode(node->getId(), true);
        }
        ed::NavigateToSelection(true);

        markModelAsModified();

        // Track last paste canvas position for offset nudging
        m_clipboard.updatePastePosition(canvas);
    }

    void ModelEditor::processGamepadInput()
    {
        // Update gamepad state from ImGui
        GamepadState::instance().update();

        // Wire visual feedback into dispatcher on first use
        m_gamepadDispatcher.setVisualFeedback(m_gamepadVisualFeedback);

        bool const gpConnected = GamepadState::instance().isAnyConnected();

        // On-connect toast: detect the connection transition
        if (gpConnected && !m_gamepadWasConnected)
        {
            m_gamepadVisualFeedback.showToast("Gamepad connected! Press Start for quick reference.", 4.0f);
        }
        m_gamepadWasConnected = gpConnected;

        // Early exit if no gamepad is connected
        if (!gpConnected)
        {
            return;
        }

        // Dispatch actions through the dispatcher (this handles navigation, selection, etc.)
        m_gamepadDispatcher.update(GamepadState::instance(), GamepadActionMap::instance(), *this);

        // Update toast timers
        if (m_gamepadVisualFeedback.isActive())
        {
            ImGuiIO & io = ImGui::GetIO();
            m_gamepadVisualFeedback.update(static_cast<float>(io.DeltaTime));
        }
    }

    std::vector<ed::NodeId> ModelEditor::getSelectedNodes()
    {
        ed::EditorContext * const editorContext = getCurrentEditorContext();
        return selectedNodes(editorContext);
    }

    void ModelEditor::requestGamepadQuickReference()
    {
        m_gamepadQuickRefRequested = true;
    }

    bool ModelEditor::consumeGamepadQuickRefRequest()
    {
        bool const req = m_gamepadQuickRefRequested;
        m_gamepadQuickRefRequested = false;
        return req;
    }

} // namespace gladius::ui
