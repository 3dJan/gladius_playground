#include "NodeView.h"

#include "Assembly.h"
#include "ExportState.h"
#include "FileChooser.h"
#include "InputList.h"
#include "LinkColors.h"
#include "ModelEditor.h"
#include "Parameter.h"
#include "NumericWidgets.h"
#include "Style.h"
#include "SignalColors.h"
#include "Widgets.h"
#include "nodes/DerivedNodes.h"
#include "nodes/LowerFunctionGradient.h"
#include "nodes/LowerNormalizeDistanceField.h"
#include "nodesfwd.h"

#include "imguinodeeditor.h"
#include <IconFontCppHeaders/IconsFontAwesome5.h>

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <exception>
#include <filesystem>
#include <fmt/format.h>
#include <set>
#include <unordered_map>

namespace ed = ax::NodeEditor;

namespace gladius::ui
{
    using namespace nodes;

    namespace
    {
        bool drawDisplayModeTabs(bool & showAsColor)
        {
            auto drawModeButton = [](char const * label, bool selected)
            {
                ImVec4 const frameBg = ImGui::GetStyleColorVec4(ImGuiCol_FrameBg);
                ImVec4 const textCol = ImGui::GetStyleColorVec4(ImGuiCol_Text);
                ImVec4 const dimText = ImVec4(textCol.x, textCol.y, textCol.z, 0.45f);

                if (selected)
                {
                    // Subtle highlighted state: slightly lighter frame
                    ImVec4 active = ImVec4(
                      std::min(frameBg.x + 0.15f, 1.f),
                      std::min(frameBg.y + 0.15f, 1.f),
                      std::min(frameBg.z + 0.15f, 1.f),
                      frameBg.w);
                    ImGui::PushStyleColor(ImGuiCol_Button, active);
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, active);
                    ImGui::PushStyleColor(ImGuiCol_ButtonActive, active);
                    ImGui::PushStyleColor(ImGuiCol_Text, textCol);
                }
                else
                {
                    // Dim inactive state: transparent background
                    ImVec4 inactive = ImVec4(frameBg.x, frameBg.y, frameBg.z, 0.0f);
                    ImGui::PushStyleColor(ImGuiCol_Button, inactive);
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered,
                                          ImVec4(frameBg.x + 0.08f, frameBg.y + 0.08f,
                                                 frameBg.z + 0.08f, 0.6f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonActive, inactive);
                    ImGui::PushStyleColor(ImGuiCol_Text, dimText);
                }

                ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.f);
                bool const pressed = ImGui::Button(label);
                ImGui::PopStyleVar();
                ImGui::PopStyleColor(4);

                return pressed;
            };

            bool modeChanged = false;

            if (drawModeButton("XYZ", !showAsColor))
            {
                showAsColor = false;
                modeChanged = true;
            }

            ImGui::SameLine(0, 2.f);

            if (drawModeButton("RGB", showAsColor))
            {
                showAsColor = true;
                modeChanged = true;
            }

            return modeChanged;
        }
    }

    std::string typeToString(std::type_index typeIndex)
    {
        static std::vector<std::pair<std::string, std::type_index>> const types = {
          {"Scalar", std::type_index(typeid(float))},
          {"Vector", std::type_index(typeid(nodes::float3))},
          {"matrix4x4", std::type_index(typeid(nodes::Matrix4x4))},
          {"resourceId", std::type_index(typeid(uint32_t))},
        };

        auto const it =
          std::find_if(types.begin(),
                       types.end(),
                       [&typeIndex](auto const & pair) { return pair.second == typeIndex; });

        if (it == types.end())
        {
            return "any";
        }

        return it->first;
    }

    NodeView::NodeView()
    {
        m_nodeTypeToColor = createNodeTypeToColors();
    }

    void NodeView::visit(NodeBase & baseNode)
    {
        show(baseNode);
    }

    void NodeView::visit(Begin & beginNode)
    {
        ed::PushStyleVar(ed::StyleVar_NodeBorderWidth, ed::GetStyle().NodeBorderWidth * 2.f);
        header(beginNode);

        float const pinButtonSize = ImGui::GetFontSize() * 1.5f;
        float const pinColumnWidth = pinRailWidth(pinButtonSize,
                                                  ImGui::GetStyle().CellPadding.x,
                                                  ImGui::GetIO().FontGlobalScale);

        if (ImGui::BeginTable("beginNodeTable",
                              4,
                              ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoHostExtendX,
                              ImVec2(0.f, 0.f)))
        {
            ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthFixed, 120.f * m_uiScale);
            ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, 60.f * m_uiScale);
            ImGui::TableSetupColumn("Actions", ImGuiTableColumnFlags_WidthFixed, 30.f * m_uiScale);
            ImGui::TableSetupColumn("Pin", ImGuiTableColumnFlags_WidthFixed, pinColumnWidth);

            auto outputs = beginNode.getOutputs();
            std::optional<std::string> paramToRemove;
            std::optional<std::pair<std::string, std::string>> paramToRename;

            std::vector<std::pair<std::string, nodes::Port *>> sortedOutputs;
            for (auto & out : outputs)
            {
                sortedOutputs.push_back({out.first, &out.second});
            }
            std::sort(sortedOutputs.begin(), sortedOutputs.end(),
                      [](auto const & a, auto const & b)
                      { return a.second->getSortIndex() < b.second->getSortIndex(); });

            for (auto & outputPair : sortedOutputs)
            {
                auto outputName = outputPair.first;
                auto & output = *outputPair.second;

                ImGui::TableNextRow(ImGuiTableRowFlags_None,
                                    pinMinimumRowHeight(ImGui::GetIO().FontGlobalScale));
                ImGui::TableNextColumn();

                ImGui::PushID(outputName.c_str());
                std::string currentName = outputName;

                ImGui::SetNextItemWidth(-1);
                if (ImGui::InputText(
                      "##name", &currentName, ImGuiInputTextFlags_EnterReturnsTrue))
                {
                    if (currentName != outputName && !currentName.empty())
                    {
                        paramToRename = {outputName, currentName};
                    }
                }
                if (ImGui::IsItemDeactivatedAfterEdit() && currentName != outputName &&
                    !currentName.empty())
                {
                    paramToRename = {outputName, currentName};
                }

                ImGui::TableNextColumn();
                std::type_index typeIndex = output.getTypeIndex();
                ImGui::TextUnformatted(typeToString(typeIndex).c_str());

                ImGui::TableNextColumn();
                if (ImGui::Button(reinterpret_cast<const char *>(ICON_FA_TRASH)))
                {
                    paramToRemove = outputName;
                }

                ImGui::TableNextColumn();
                                auto const pinGeometry = pinHitboxGeometry(false);
                BeginPin(output.getId(), ed::PinKind::Output);
                auto const beginOutState = pinVisualState(output.getId(), false);
                                drawPinMarker(pinGeometry,
                                                            typeToColor(typeIndex),
                                                            beginOutState,
                                                            isPinHovered(output.getId()));
                ImGui::PushStyleColor(ImGuiCol_Text,
                                      LinkColors::applyPinVisualState(
                                        typeToColor(typeIndex), beginOutState));
                                ImGui::SetCursorScreenPos(pinGeometry.menuButtonPosition);
                                if (ImGui::Button(reinterpret_cast<const char *>(ICON_FA_CARET_RIGHT),
                                                                    ImVec2(pinButtonSize, pinButtonSize)))
                {
                    showOutputLinkAssignmentMenu(output);
                }
                                registerPinHitbox(pinGeometry, false);
                                showPinDragTooltip(output.getId(), outputName, typeIndex, beginOutState);
                ImGui::PopStyleColor();
                ed::EndPin();

                ImGui::PopID();
            }
            ImGui::EndTable();

            if (paramToRemove)
            {
                m_modelEditor->currentModel()->removeArgument(*paramToRemove);
                m_modelEditor->markModelAsModified();
            }
            if (paramToRename)
            {
                m_modelEditor->currentModel()->renameArgument(
                  paramToRename->first, paramToRename->second);
                m_modelEditor->markModelAsModified();
            }
        }

        auto & addArgProps = m_newChannelProperties[beginNode.getId()];
        if (ImGui::Button(addArgProps.expanded
                           ? reinterpret_cast<char const *>(ICON_FA_CARET_DOWN " Add Argument")
                           : reinterpret_cast<char const *>(ICON_FA_CARET_RIGHT " Add Argument")))
        {
            addArgProps.expanded = !addArgProps.expanded;
        }
        if (addArgProps.expanded)
        {
            ImGui::PushID("AddArgument");
            auto & newParameterName = addArgProps.name;
            ImGui::SetNextItemWidth(100.f * m_uiScale);
            ImGui::InputText("name", &newParameterName);
            std::type_index & typeIndex = addArgProps.typeIndex;
            typeControl("type", typeIndex);
            if (ImGui::Button(reinterpret_cast<const char *>(ICON_FA_PLUS)))
            {
                m_modelEditor->currentModel()->addArgument(
                  newParameterName, createVariantTypeFromTypeIndex(typeIndex));
                m_assembly->updateInputsAndOutputs();
                m_parameterChanged = true;
                m_modelChanged = true;
            }
            ImGui::PopID();
        }

        footer(beginNode);
        ed::PopStyleVar(1);
    }

    void NodeView::visit(nodes::End & endNode)
    {
        ed::PushStyleVar(ed::StyleVar_NodeBorderWidth, ed::GetStyle().NodeBorderWidth * 2.f);
        header(endNode);

        float const pinButtonSize = ImGui::GetFontSize() * 1.5f;
        float const pinColumnWidth = pinRailWidth(pinButtonSize,
                              ImGui::GetStyle().CellPadding.x,
                              ImGui::GetIO().FontGlobalScale);
        float const cellPad = ImGui::GetStyle().CellPadding.x;
        float const tableWidth = pinColumnWidth + (120.f + 55.f + 60.f) * m_uiScale +
                     (4 * 2 - 2) * cellPad;

        if (ImGui::BeginTable("endNodeTable",
                              4,
                              ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoPadOuterX,
                              ImVec2(tableWidth, 0.f)))
        {
            ImGui::TableSetupColumn("Pin", ImGuiTableColumnFlags_WidthFixed, pinColumnWidth);
            ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthFixed, 120.f * m_uiScale);
            ImGui::TableSetupColumn("Actions", ImGuiTableColumnFlags_WidthFixed, 55.f * m_uiScale);
            ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, 60.f * m_uiScale);

            std::optional<std::string> paramToRemove;
            std::optional<std::pair<std::string, std::string>> paramToRename;

            for (auto & input : endNode.parameter())
            {
                ImGui::TableNextRow(ImGuiTableRowFlags_None,
                                    pinMinimumRowHeight(ImGui::GetIO().FontGlobalScale));
                ImGui::PushID(input.first.c_str());

                ImGui::TableSetColumnIndex(0); // Pin
                auto const pinGeometry = pinHitboxGeometry(true);
                BeginPin(input.second.getId(), ed::PinKind::Input);
                auto const endInState = pinVisualState(input.second.getId(), true);
                ImVec4 const endInBaseColor = typeToColor(input.second.getTypeIndex());
                drawPinMarker(pinGeometry,
                              endInBaseColor,
                              endInState,
                              isPinHovered(input.second.getId()));
                ImGui::PushStyleColor(ImGuiCol_Text,
                                      LinkColors::applyPinVisualState(endInBaseColor, endInState));
                int const endInBtnColors = pushPinButtonStyle(endInState, endInBaseColor);
                ImGui::SetCursorScreenPos(pinGeometry.menuButtonPosition);
                if (ImGui::Button(reinterpret_cast<const char *>(ICON_FA_CARET_RIGHT),
                                  ImVec2(pinButtonSize, pinButtonSize)))
                {
                    showLinkAssignmentMenu(input);
                }
                registerPinHitbox(pinGeometry, true);
                showPinDragTooltip(input.second.getId(),
                                   input.first,
                                   input.second.getTypeIndex(),
                                   endInState);
                ImGui::PopStyleColor(1 + endInBtnColors);
                ed::EndPin();

                ImGui::TableSetColumnIndex(1); // Name
                std::string currentName = input.first;
                ImGui::SetNextItemWidth(-1);
                if (ImGui::InputText(
                      "##name", &currentName, ImGuiInputTextFlags_EnterReturnsTrue))
                {
                    if (currentName != input.first && !currentName.empty())
                    {
                        paramToRename = {input.first, currentName};
                    }
                }
                if (ImGui::IsItemDeactivatedAfterEdit() && currentName != input.first &&
                    !currentName.empty())
                {
                    paramToRename = {input.first, currentName};
                }

                ImGui::TableSetColumnIndex(2); // Actions
                if (ImGui::Button(reinterpret_cast<const char *>(ICON_FA_TRASH)))
                {
                    paramToRemove = input.first;
                }

                ImGui::TableSetColumnIndex(3); // Type
                std::type_index typeIndex = input.second.getTypeIndex();
                ImGui::TextUnformatted(typeToString(typeIndex).c_str());

                if (input.second.getSource().has_value())
                {
                    ImVec4 const linkColor = (input.second.isValid())
                                               ? typeToColor(input.second.getTypeIndex())
                                               : LinkColors::ColorInvalid;

                    ed::Link(++m_currentLinkId,
                             input.second.getSource().value().portId,
                             input.second.getId(),
                             linkColor);
                }
                ImGui::PopID();
            }
            ImGui::EndTable();

            auto & addOutProps = m_newOutputChannelProperties[endNode.getId()];
            if (ImGui::Button(addOutProps.expanded
                               ? reinterpret_cast<char const *>(ICON_FA_CARET_DOWN " Add Output")
                               : reinterpret_cast<char const *>(ICON_FA_CARET_RIGHT " Add Output")))
            {
                addOutProps.expanded = !addOutProps.expanded;
            }
            if (addOutProps.expanded)
            {
                ImGui::PushID("AddOutput");
                auto & newParameterName = addOutProps.name;

                ImGui::SetNextItemWidth(100.f * m_uiScale);
                ImGui::InputText("name", &newParameterName);
                std::type_index & typeIndex = addOutProps.typeIndex;
                typeControl("type", typeIndex);
                if (ImGui::Button(reinterpret_cast<const char *>(ICON_FA_PLUS)))
                {
                    if (!newParameterName.empty())
                    {
                        m_modelEditor->currentModel()->addFunctionOutput(
                          newParameterName,
                          nodes::createVariantTypeFromTypeIndex(typeIndex));
                        m_modelEditor->markModelAsModified();
                    }
                }
                ImGui::PopID();
            }

            if (paramToRemove)
            {
                m_modelEditor->currentModel()->removeFunctionOutput(*paramToRemove);
                m_modelEditor->markModelAsModified();
            }
            if (paramToRename)
            {
                m_modelEditor->currentModel()->renameFunctionOutput(
                  paramToRename->first, paramToRename->second);
                m_modelEditor->markModelAsModified();
            }
        }

        footer(endNode);
        ed::PopStyleVar(1);
    }

    void NodeView::visit(nodes::ConstantScalar & constantScalarNode)
    {
        viewInputNode(constantScalarNode);
    }

    void NodeView::visit(nodes::ConstantVector & constantVectorNode)
    {
        viewConstantVector(constantVectorNode);
    }

    void NodeView::visit(nodes::ConstantMatrix & constantMatrixNode)
    {
        viewInputNode(constantMatrixNode);
    }

    void NodeView::visit(nodes::Transformation & transformationNode)
    {
        //      eviewInputNode(transformationNode);
        show(transformationNode);
    }

    void NodeView::visit(nodes::Resource & resourceNode)
    {
        if (m_resoureIdNodesVisible)
        {
            viewInputNode(resourceNode);
        }
    }

    void NodeView::setModelEditor(ModelEditor * editor)
    {
        if (m_modelEditor == editor)
        {
            return;
        }
        m_modelEditor = editor;
        reset();
    }

    void NodeView::setExportState(ExportState * state)
    {
        m_exportState = state;
    }

    bool NodeView::haveParameterChanged() const
    {
        return m_parameterChanged;
    }

    bool NodeView::hasNumericInputEditChangedThisFrame() const
    {
        return m_numericInputEditChangedThisFrame;
    }

    bool NodeView::hasModelChanged() const
    {
        return m_modelChanged;
    }

    void NodeView::clearPerFrameFlags()
    {
        m_parameterChanged = false;
        m_numericInputEditChangedThisFrame = false;
        if (m_modelChanged)
        {
            m_nodeGroupsDirty = true;
        }
        m_modelChanged = false;
        m_currentLinkId = 0;
        clearConnectionPreview();
    }

    void NodeView::clearConnectionPreview()
    {
        m_connectionPreview.reset();
    }

    void NodeView::clearNumericInputTransaction()
    {
        m_numericInputTarget.reset();
        m_numericInputInitialAssembly.reset();
        m_numericInputInitialValue = 0.f;
        m_numericInputInitialParameterModifiable = true;
    }

    void NodeView::setConnectionPreview(nodes::PortId sourcePortId,
                                        nodes::ParameterId targetParameterId)
    {
        if (sourcePortId == 0 || targetParameterId == 0)
        {
            clearConnectionPreview();
            return;
        }

        m_connectionPreview = ConnectionPreview{sourcePortId, targetParameterId};
    }

    void NodeView::renderConnectionPreview()
    {
        if (!m_currentModel || !m_connectionPreview.has_value())
        {
            return;
        }

        auto const * sourcePort = m_currentModel->getPort(m_connectionPreview->sourcePortId);
        auto const * targetParameter =
          m_currentModel->getParameter(m_connectionPreview->targetParameterId);
        if (sourcePort == nullptr || targetParameter == nullptr)
        {
            clearConnectionPreview();
            return;
        }

        ImVec4 const previewColor = LinkColors::highlighted(typeToColor(sourcePort->getTypeIndex()));
        ed::Link(++m_currentLinkId,
                 sourcePort->getId(),
                 targetParameter->getId(),
                 previewColor,
                 2.5f);
    }

    void NodeView::setAssembly(nodes::SharedAssembly assembly)
    {
        // Same shared_ptr instance — assembly object unchanged, skip full reset.
        if (m_assembly == assembly)
        {
            if (m_modelEditor)
            {
                setCurrentModel(m_modelEditor->currentModel());
            }
            return;
        }

        m_assembly = std::move(assembly);
        if (m_modelEditor)
        {
            setCurrentModel(m_modelEditor->currentModel());
        }
        reset();
    }

    void NodeView::reset()
    {
        m_numericInputOverlay.close();
        clearNumericInputTransaction();
        m_numericInputEditChangedThisFrame = false;
        m_currentLinkId = 0;
        clearConnectionPreview();
        m_parameterChanged = false;
        m_modelChanged = false;
        m_nodeGroupsDirty = true;
        m_previousNodePositions.clear(); // Clear position tracking when resetting
    }

    void NodeView::setCurrentModel(SharedModel model)
    {
        if (m_currentModel == model)
        {
            return;
        }

        // Keep width cache when the underlying function is the same but the
        // shared_ptr instance changed (e.g. assembly refresh/remap).
        if (m_currentModel && model &&
            m_currentModel->getResourceId() == model->getResourceId())
        {
            m_numericInputOverlay.close();
            clearNumericInputTransaction();
            m_numericInputEditChangedThisFrame = false;
            m_currentModel = std::move(model);
            return;
        }

        m_numericInputOverlay.close();
        clearNumericInputTransaction();
        m_numericInputEditChangedThisFrame = false;
        m_currentModel = std::move(model);
        reset();
        m_columnWidths.clear();
        m_previousNodePositions.clear(); // Clear position tracking when switching models
    }

    void NodeView::setResourceNodesVisible(bool visible)
    {
        m_resoureIdNodesVisible = visible;
    }

    bool NodeView::areResourceNodesVisible() const
    {
        return m_resoureIdNodesVisible;
    }

    void NodeView::show(NodeBase & baseNode)
    {
        header(baseNode);
        content(baseNode);
        footer(baseNode);
    }

    void NodeView::header(NodeBase & baseNode)
    {
        m_uiScale = ImGui::GetIO().FontGlobalScale * 2.0f;

        const auto colorIter = m_nodeTypeToColor.find(typeid(baseNode));
        m_popStyle = false;
        bool const picked = m_currentModel && std::ranges::any_of(
          m_pickHighlights, [this, &baseNode](nodes::PickContribution const & item)
          { return item.model == m_currentModel->getResourceId() && item.node == baseNode.getId(); });
        if (picked || colorIter != std::end(m_nodeTypeToColor))
        {
            auto const color = picked ? ImVec4{1.f, 0.72f, 0.24f, 1.f} : colorIter->second;
            ed::PushStyleColor(ed::StyleColor_NodeBorder, color);
            ed::PushStyleColor(ed::StyleColor_NodeBg,
                               ImColor(color.x * 0.18f, color.y * 0.18f, color.z * 0.18f, 0.92f));
            m_popStyle = true;
        }

        ed::SetNodeZPosition(baseNode.getId(), 1.f);
        ed::BeginNode(baseNode.getId());
        ImGui::PushID(baseNode.getId());

        ImGui::PushItemWidth(150 * m_uiScale);
        std::string displayName = baseNode.getDisplayName();
        if (ImGui::InputText("", &displayName))
        {
            if (displayName.empty())
            {
                baseNode.setDisplayName(baseNode.name());
            }
            else
            {
                baseNode.setDisplayName(displayName);
            }
            m_parameterChanged = true;
        }

        // ImGui::TextUnformatted(fmt::format(" (Order: {})", baseNode.getOrder()).c_str());

        ImGui::PopItemWidth();

        ImGui::Indent(20.f * m_uiScale);
        ImGui::SetWindowFontScale(0.8f);
        ImGui::TextUnformatted(baseNode.name().c_str());
        if (m_surfaceProbe && m_currentModel && ImGui::IsItemHovered())
        {
            std::size_t shown = 0;
            std::size_t remaining = 0;
            for (auto const & port : m_surfaceProbe->ports)
            {
                if (port.model != m_currentModel->getResourceId() || port.node != baseNode.getId())
                {
                    continue;
                }
                if (shown == 16)
                {
                    ++remaining;
                    continue;
                }
                if (shown == 0)
                {
                    ImGui::BeginTooltip();
                    ImGui::TextUnformatted("Surface probe");
                }
                ++shown;
                std::string instance = "root";
                for (auto const call : port.callStack)
                {
                    instance += '/' + std::to_string(call);
                }
                ImGui::Text("%s %s [%s]", port.isInput ? "Input" : "Output",
                            port.name.c_str(), instance.c_str());
                for (std::size_t i = 0; i < port.value.size(); ++i)
                {
                    if (std::isfinite(port.sensitivity[i]))
                    {
                        ImGui::Text("  %.6g   sensitivity %.6g", port.value[i], port.sensitivity[i]);
                    }
                    else
                    {
                        ImGui::Text("  %.6g   sensitivity unavailable", port.value[i]);
                    }
                }
            }
            if (shown != 0)
            {
                if (remaining != 0)
                {
                    ImGui::Text("%zu more ports", remaining);
                }
                ImGui::EndTooltip();
            }
        }
        ImGui::SetWindowFontScale(1.f);
        ImGui::Unindent(20.f * m_uiScale);
    }

    void NodeView::content(NodeBase & baseNode)
    {
        showInputAndOutputs(baseNode);

        if (auto * functionGradientNode = dynamic_cast<nodes::FunctionGradient *>(&baseNode))
        {
            functionGradientControls(*functionGradientNode);
        }

        if (auto * normalizeNode = dynamic_cast<nodes::NormalizeDistanceField *>(&baseNode))
        {
            normalizeDistanceFieldControls(*normalizeNode);
        }

        if (auto * functionCallNode = dynamic_cast<nodes::FunctionCall *>(&baseNode))
        {
            functionCallControls(*functionCallNode);
        }

        if (baseNode.parameterChangeInvalidatesPayload() && m_parameterChanged)
        {
            m_modelEditor->invalidatePrimitiveData();
        }
    }

    void NodeView::normalizeDistanceFieldControls(nodes::NormalizeDistanceField & node)
    {
        ImGui::Spacing();
        ImGui::TextUnformatted("Normalize Distance Field");

        auto const errorColor = colorError();
        auto const warningColor = colorWarn();

        bool canConfigure = true;
        if (!m_assembly)
        {
            ImGui::TextColored(errorColor,
                               "Assembly not available – cannot resolve function outputs.");
            canConfigure = false;
        }

        nodes::SharedModel referencedModel;
        if (canConfigure)
        {
            node.resolveFunctionId();
            auto const functionId = node.getFunctionId();
            if (functionId == 0)
            {
                ImGui::TextColored(warningColor, "Select a function to normalize.");
                canConfigure = false;
            }
            else
            {
                referencedModel = m_assembly->findModel(functionId);
                if (!referencedModel)
                {
                    ImGui::TextColored(errorColor,
                                       "Referenced function not found in the assembly.");
                    canConfigure = false;
                }
            }
        }

        if (canConfigure && referencedModel)
        {
            auto const & functionOutputs = referencedModel->getOutputs();
            std::vector<std::string> scalarOutputs;
            scalarOutputs.reserve(functionOutputs.size());
            for (auto const & [name, parameter] : functionOutputs)
            {
                if (parameter.getTypeIndex() == ParameterTypeIndex::Float)
                {
                    scalarOutputs.push_back(name);
                }
            }

            std::vector<std::string> vectorInputs;
            vectorInputs.reserve(node.parameter().size());
            for (auto const & [name, parameter] : node.constParameter())
            {
                if (!parameter.isArgument())
                {
                    continue;
                }
                if (parameter.getTypeIndex() == ParameterTypeIndex::Float3)
                {
                    vectorInputs.push_back(name);
                }
            }

            std::string selectedScalar = node.getSelectedScalarOutput();
            std::string scalarPreview =
              selectedScalar.empty() ? "Select scalar output" : selectedScalar;
            bool const hasScalarOutputs = !scalarOutputs.empty();

            if (!hasScalarOutputs)
            {
                scalarPreview = "No scalar outputs available";
                ImGui::BeginDisabled();
            }

            if (ImGui::Button(scalarPreview.c_str()))
            {
                m_showContextMenu = true;
                auto popupName = fmt::format("NDF_ScalarOutput_{}", node.getId());
                auto scalarOutputsCopy = scalarOutputs;
                auto selectedScalarCopy = selectedScalar;
                auto * nodePtr = &node;
                m_modelEditor->showPopupMenu(
                  [this, popupName, scalarOutputsCopy, selectedScalarCopy, nodePtr]()
                  {
                      if (m_showContextMenu)
                      {
                          ImGui::OpenPopup(popupName.c_str());
                          m_showContextMenu = false;
                      }

                      if (ImGui::BeginPopup(popupName.c_str()))
                      {
                          bool const isNoneSelected = selectedScalarCopy.empty();
                          if (ImGui::Selectable("None", isNoneSelected))
                          {
                              if (!isNoneSelected)
                              {
                                  nodePtr->setSelectedScalarOutput("");
                                  m_parameterChanged = true;
                                  m_modelChanged = true;
                                  if (m_modelEditor)
                                  {
                                      m_modelEditor->markModelAsModified();
                                  }
                              }
                          }

                          for (auto const & option : scalarOutputsCopy)
                          {
                              bool const isSelected = (option == selectedScalarCopy);
                              if (ImGui::Selectable(option.c_str(), isSelected))
                              {
                                  nodePtr->setSelectedScalarOutput(option);
                                  m_parameterChanged = true;
                                  m_modelChanged = true;
                                  if (m_modelEditor)
                                  {
                                      m_modelEditor->markModelAsModified();
                                  }
                              }
                              if (isSelected)
                              {
                                  ImGui::SetItemDefaultFocus();
                              }
                          }
                          ImGui::EndPopup();
                      }
                  });
            }

            if (!hasScalarOutputs)
            {
                ImGui::EndDisabled();
                ImGui::TextColored(warningColor,
                                   "The referenced function exposes no scalar outputs.");
            }
            else if (!selectedScalar.empty() &&
                     std::find(scalarOutputs.begin(), scalarOutputs.end(), selectedScalar) ==
                       scalarOutputs.end())
            {
                ImGui::TextColored(warningColor,
                                   "Previously selected scalar output is no longer available.");
            }

            std::string selectedVector = node.getSelectedVectorInput();
            std::string vectorPreview =
              selectedVector.empty() ? "Select vector input" : selectedVector;
            bool const hasVectorInputs = !vectorInputs.empty();

            if (!hasVectorInputs)
            {
                vectorPreview = "No vector inputs available";
                ImGui::BeginDisabled();
            }

            if (ImGui::Button(vectorPreview.c_str()))
            {
                m_showContextMenu = true;
                auto popupName = fmt::format("NDF_VectorInput_{}", node.getId());
                auto vectorInputsCopy = vectorInputs;
                auto selectedVectorCopy = selectedVector;
                auto * nodePtr = &node;
                m_modelEditor->showPopupMenu(
                  [this, popupName, vectorInputsCopy, selectedVectorCopy, nodePtr]()
                  {
                      if (m_showContextMenu)
                      {
                          ImGui::OpenPopup(popupName.c_str());
                          m_showContextMenu = false;
                      }

                      if (ImGui::BeginPopup(popupName.c_str()))
                      {
                          bool const isNoneSelected = selectedVectorCopy.empty();
                          if (ImGui::Selectable("None", isNoneSelected))
                          {
                              if (!isNoneSelected)
                              {
                                  nodePtr->setSelectedVectorInput("");
                                  m_parameterChanged = true;
                                  m_modelChanged = true;
                                  if (m_modelEditor)
                                  {
                                      m_modelEditor->markModelAsModified();
                                  }
                              }
                          }

                          for (auto const & option : vectorInputsCopy)
                          {
                              bool const isSelected = (option == selectedVectorCopy);
                              if (ImGui::Selectable(option.c_str(), isSelected))
                              {
                                  nodePtr->setSelectedVectorInput(option);
                                  m_parameterChanged = true;
                                  m_modelChanged = true;
                                  if (m_modelEditor)
                                  {
                                      m_modelEditor->markModelAsModified();
                                  }
                              }
                              if (isSelected)
                              {
                                  ImGui::SetItemDefaultFocus();
                              }
                          }
                          ImGui::EndPopup();
                      }
                  });
            }

            if (!hasVectorInputs)
            {
                ImGui::EndDisabled();
                ImGui::TextColored(warningColor,
                                   "The mirrored arguments provide no vector inputs.");
            }
            else if (!selectedVector.empty() &&
                     std::find(vectorInputs.begin(), vectorInputs.end(), selectedVector) ==
                       vectorInputs.end())
            {
                ImGui::TextColored(warningColor,
                                   "Previously selected vector input is no longer available.");
            }

            if (auto it = node.parameter().find(FieldNames::StepSize); it != node.parameter().end())
            {
                auto & stepVar = it->second.Value();
                if (auto pStep = std::get_if<float>(&stepVar))
                {
                    ImGui::SetNextItemWidth(150.f * m_uiScale);
                    if (ImGui::DragFloat("Step Size", pStep, 0.001f, 0.0f, 1000.0f, "%.6f"))
                    {
                        if (*pStep < 0.0f)
                        {
                            *pStep = 0.0f;
                        }
                        if (!it->second.isModifiable())
                        {
                            it->second.setModifiable(true);
                        }
                        m_parameterChanged = true;
                        if (m_modelEditor)
                        {
                            m_modelEditor->markModelAsModified();
                        }
                    }
                }
            }

            if (!node.hasValidConfiguration())
            {
                ImGui::TextColored(
                  warningColor,
                  "Select both a scalar output and a vector input to enable normalization.");
            }
            else
            {
                ImGui::TextColored(ImVec4(0.6f, 0.8f, 1.f, 1.f),
                                   "Distance values will be divided by the gradient magnitude.");
            }
        }

        bool const canLower = canConfigure && node.hasValidConfiguration();

        ImGui::Spacing();
        ImGui::BeginDisabled(!canLower);
        if (ImGui::Button("Lower Normalize Distance"))
        {
            if (!m_assembly)
            {
                m_lowerNormalizeMessage = "Assembly not available.";
                m_lowerNormalizeMessageIsError = true;
            }
            else
            {
                try
                {
                    std::vector<std::string> errorMessages;
                    nodes::LowerNormalizeDistanceField lowering{
                      *m_assembly,
                      {},
                      [&](std::string const & message) { errorMessages.push_back(message); }};
                    lowering.run();
                    m_assembly->updateInputsAndOutputs();

                    if (lowering.hadErrors())
                    {
                        if (!errorMessages.empty())
                        {
                            m_lowerNormalizeMessage = errorMessages.back();
                        }
                        else
                        {
                            m_lowerNormalizeMessage = "Lowering reported errors.";
                        }
                        m_lowerNormalizeMessageIsError = true;
                    }
                    else
                    {
                        m_lowerNormalizeMessage = "Normalize distance nodes lowered.";
                        m_lowerNormalizeMessageIsError = false;
                    }

                    m_parameterChanged = true;
                    m_modelChanged = true;
                    if (m_modelEditor)
                    {
                        m_modelEditor->markModelAsModified();
                        m_modelEditor->invalidatePrimitiveData();
                    }
                }
                catch (std::exception const & e)
                {
                    m_lowerNormalizeMessage = e.what();
                    m_lowerNormalizeMessageIsError = true;
                }
            }
        }
        ImGui::EndDisabled();

        if (!m_lowerNormalizeMessage.empty())
        {
            auto const color = m_lowerNormalizeMessageIsError ? colorError() : colorInfo();
            ImGui::TextColored(color, "%s", m_lowerNormalizeMessage.c_str());
        }
    }

    void NodeView::functionGradientControls(nodes::FunctionGradient & node)
    {
        ImGui::Spacing();
        ImGui::TextUnformatted("Gradient Configuration");

        if (m_assembly == nullptr)
        {
            ImGui::TextColored(colorError(),
                               "Assembly not available – cannot resolve function outputs.");
            return;
        }

        node.resolveFunctionId();
        auto const functionId = node.getFunctionId();
        if (functionId == 0)
        {
            ImGui::TextColored(colorWarn(), "Select a function to compute its gradient.");
            return;
        }

        auto referencedModel = m_assembly->findModel(functionId);
        if (!referencedModel)
        {
            ImGui::TextColored(colorError(), "Referenced function not found in the assembly.");
            return;
        }

        auto const & functionOutputs = referencedModel->getOutputs();
        std::vector<std::string> scalarOutputs;
        scalarOutputs.reserve(functionOutputs.size());
        for (auto const & [name, parameter] : functionOutputs)
        {
            if (parameter.getTypeIndex() == ParameterTypeIndex::Float)
            {
                scalarOutputs.push_back(name);
            }
        }

        std::vector<std::string> vectorInputs;
        vectorInputs.reserve(node.parameter().size());
        for (auto const & [name, parameter] : node.constParameter())
        {
            if (!parameter.isArgument())
            {
                continue;
            }
            if (parameter.getTypeIndex() == ParameterTypeIndex::Float3)
            {
                vectorInputs.push_back(name);
            }
        }

        auto const warningColor = colorWarn();

        bool selectionChanged = false;

        std::string selectedScalar = node.getSelectedScalarOutput();
        std::string scalarPreview =
          selectedScalar.empty() ? "Select scalar output" : selectedScalar;
        bool const hasScalarOutputs = !scalarOutputs.empty();

        if (!hasScalarOutputs)
        {
            scalarPreview = "No scalar outputs available";
            ImGui::BeginDisabled();
        }

        // Popup-based selector for scalar output (more reliable in node editor)
        if (ImGui::Button(scalarPreview.c_str()))
        {
            m_showContextMenu = true;
            auto popupName = fmt::format("FG_ScalarOutput_{}", node.getId());
            // Capture copies to avoid dangling references across frames
            auto scalarOutputsCopy = scalarOutputs;   // by-value
            auto selectedScalarCopy = selectedScalar; // by-value
            auto * nodePtr = &node;                   // pointer is stable while node exists
            m_modelEditor->showPopupMenu(
              [this, popupName, scalarOutputsCopy, selectedScalarCopy, nodePtr]()
              {
                  if (m_showContextMenu)
                  {
                      ImGui::OpenPopup(popupName.c_str());
                      m_showContextMenu = false;
                  }

                  if (ImGui::BeginPopup(popupName.c_str()))
                  {
                      bool const isNoneSelected = selectedScalarCopy.empty();
                      if (ImGui::Selectable("None", isNoneSelected))
                      {
                          if (!isNoneSelected)
                          {
                              nodePtr->setSelectedScalarOutput("");
                              m_parameterChanged = true;
                              if (m_modelEditor)
                                  m_modelEditor->markModelAsModified();
                          }
                      }

                      for (auto const & option : scalarOutputsCopy)
                      {
                          bool const isSelected = (option == selectedScalarCopy);
                          if (ImGui::Selectable(option.c_str(), isSelected))
                          {
                              nodePtr->setSelectedScalarOutput(option);
                              m_parameterChanged = true;
                              if (m_modelEditor)
                                  m_modelEditor->markModelAsModified();
                          }
                          if (isSelected)
                          {
                              ImGui::SetItemDefaultFocus();
                          }
                      }
                      ImGui::EndPopup();
                  }
              });
        }

        if (!hasScalarOutputs)
        {
            ImGui::EndDisabled();
            ImGui::TextColored(warningColor, "The referenced function exposes no scalar outputs.");
        }
        else if (!selectedScalar.empty() &&
                 std::find(scalarOutputs.begin(), scalarOutputs.end(), selectedScalar) ==
                   scalarOutputs.end())
        {
            ImGui::TextColored(warningColor,
                               "Previously selected scalar output is no longer available.");
        }

        std::string selectedVector = node.getSelectedVectorInput();
        std::string vectorPreview = selectedVector.empty() ? "Select vector input" : selectedVector;
        bool const hasVectorInputs = !vectorInputs.empty();

        if (!hasVectorInputs)
        {
            vectorPreview = "No vector inputs available";
            ImGui::BeginDisabled();
        }

        // Popup-based selector for vector input
        if (ImGui::Button(vectorPreview.c_str()))
        {
            m_showContextMenu = true;
            auto popupName = fmt::format("FG_VectorInput_{}", node.getId());
            auto vectorInputsCopy = vectorInputs;     // by-value
            auto selectedVectorCopy = selectedVector; // by-value
            auto * nodePtr = &node;                   // pointer is stable while node exists
            m_modelEditor->showPopupMenu(
              [this, popupName, vectorInputsCopy, selectedVectorCopy, nodePtr]()
              {
                  if (m_showContextMenu)
                  {
                      ImGui::OpenPopup(popupName.c_str());
                      m_showContextMenu = false;
                  }

                  if (ImGui::BeginPopup(popupName.c_str()))
                  {
                      bool const isNoneSelected = selectedVectorCopy.empty();
                      if (ImGui::Selectable("None", isNoneSelected))
                      {
                          if (!isNoneSelected)
                          {
                              nodePtr->setSelectedVectorInput("");
                              m_parameterChanged = true;
                              if (m_modelEditor)
                                  m_modelEditor->markModelAsModified();
                          }
                      }

                      for (auto const & option : vectorInputsCopy)
                      {
                          bool const isSelected = (option == selectedVectorCopy);
                          if (ImGui::Selectable(option.c_str(), isSelected))
                          {
                              nodePtr->setSelectedVectorInput(option);
                              m_parameterChanged = true;
                              if (m_modelEditor)
                                  m_modelEditor->markModelAsModified();
                          }
                          if (isSelected)
                          {
                              ImGui::SetItemDefaultFocus();
                          }
                      }
                      ImGui::EndPopup();
                  }
              });
        }

        if (!hasVectorInputs)
        {
            ImGui::EndDisabled();
            ImGui::TextColored(warningColor, "The mirrored arguments provide no vector inputs.");
        }
        else if (!selectedVector.empty() &&
                 std::find(vectorInputs.begin(), vectorInputs.end(), selectedVector) ==
                   vectorInputs.end())
        {
            ImGui::TextColored(warningColor,
                               "Previously selected vector input is no longer available.");
        }

        if (selectionChanged)
        {
            m_parameterChanged = true;
            if (m_modelEditor)
            {
                m_modelEditor->markModelAsModified();
            }
        }

        // Step size control
        if (auto it = node.parameter().find(FieldNames::StepSize); it != node.parameter().end())
        {
            auto & stepVar = it->second.Value();
            if (auto pStep = std::get_if<float>(&stepVar))
            {
                float prev = *pStep;
                ImGui::SetNextItemWidth(150.f * m_uiScale);
                if (ImGui::DragFloat("Step Size", pStep, 0.001f, 0.0f, 1000.0f, "%.6f"))
                {
                    if (*pStep < 0.0f)
                    {
                        *pStep = 0.0f; // keep non-negative; kernel clamps to >= 1e-8
                    }
                    if (!it->second.isModifiable())
                    {
                        it->second.setModifiable(true);
                    }
                    m_parameterChanged = true;
                    if (m_modelEditor)
                    {
                        m_modelEditor->markModelAsModified();
                    }
                }
            }
        }

        if (!node.hasValidConfiguration())
        {
            ImGui::TextColored(
              warningColor,
              "Select both a scalar output and a vector input to enable the gradient.");
        }
        else
        {
            ImGui::TextColored(
              ImVec4(0.6f, 0.8f, 1.f, 1.f),
              "Gradient output is normalized and falls back to zero for near-zero magnitudes.");
        }

        ImGui::Spacing();
        if (ImGui::Button("Lower Function Gradients"))
        {
            if (!m_assembly)
            {
                m_lowerGradientMessage = "Assembly not available.";
                m_lowerGradientMessageIsError = true;
            }
            else
            {
                try
                {
                    std::vector<std::string> errorMessages;
                    nodes::LowerFunctionGradient lowering{*m_assembly,
                                                          {},
                                                          [&](std::string const & message)
                                                          { errorMessages.push_back(message); }};
                    lowering.run();
                    m_assembly->updateInputsAndOutputs();

                    if (lowering.hadErrors())
                    {
                        if (!errorMessages.empty())
                        {
                            m_lowerGradientMessage = errorMessages.back();
                        }
                        else
                        {
                            m_lowerGradientMessage = "Lowering reported errors.";
                        }
                        m_lowerGradientMessageIsError = true;
                    }
                    else
                    {
                        m_lowerGradientMessage = "Function gradients lowered.";
                        m_lowerGradientMessageIsError = false;
                    }

                    m_parameterChanged = true;
                    m_modelChanged = true;
                    if (m_modelEditor)
                    {
                        m_modelEditor->markModelAsModified();
                        m_modelEditor->invalidatePrimitiveData();
                    }
                }
                catch (std::exception const & e)
                {
                    m_lowerGradientMessage = e.what();
                    m_lowerGradientMessageIsError = true;
                }
            }
        }

        if (!m_lowerGradientMessage.empty())
        {
            auto const color = m_lowerGradientMessageIsError ? colorError() : colorInfo();
            ImGui::TextColored(color, "%s", m_lowerGradientMessage.c_str());
        }
    }

    void NodeView::functionCallControls(nodes::FunctionCall & node)
    {
        // Compact icon button that opens a popup menu with actions
        if (ImGui::Button(reinterpret_cast<const char *>(ICON_FA_ELLIPSIS_H)))
        {
            m_showContextMenu = true;
            auto popupName = fmt::format("FunctionCallActions_{}", node.getId());
            // Capture node ID by value - safer than capturing pointer for deferred execution
            auto nodeId = node.getId();
            m_modelEditor->showPopupMenu(
              [this, popupName, nodeId]()
              {
                  if (m_showContextMenu)
                  {
                      ImGui::OpenPopup(popupName.c_str());
                      m_showContextMenu = false;
                  }

                  if (ImGui::BeginPopup(popupName.c_str()))
                  {
                      if (ImGui::Selectable(reinterpret_cast<const char *>(ICON_FA_CHART_LINE
                                                                           " Create Function Gradient")))
                      {
                          // Look up the node by ID when action is executed
                          if (auto * funcNode =
                                dynamic_cast<nodes::FunctionCall *>(findNodeById(nodeId)))
                          {
                              createFunctionGradientFromCall(*funcNode);
                          }
                          m_modelEditor->closePopupMenu();
                      }
                      if (ImGui::IsItemHovered())
                      {
                          ImGui::SetTooltip(
                            "Creates a FunctionGradient node that computes the gradient of this "
                            "function call.");
                      }

                      if (ImGui::Selectable(reinterpret_cast<const char *>(ICON_FA_RULER_COMBINED
                                                                           " Normalize Distance")))
                      {
                          // Look up the node by ID when action is executed
                          if (auto * funcNode =
                                dynamic_cast<nodes::FunctionCall *>(findNodeById(nodeId)))
                          {
                              createNormalizeFromCall(*funcNode);
                          }
                          m_modelEditor->closePopupMenu();
                      }
                      if (ImGui::IsItemHovered())
                      {
                          ImGui::SetTooltip(
                            "Creates a NormalizeDistanceField node that normalizes the distance "
                            "field gradient.");
                      }

                      ImGui::EndPopup();
                  }
              });
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Actions");
        }
    }

    void NodeView::createFunctionGradientFromCall(nodes::FunctionCall & node)
    {
        if (!m_assembly || !m_currentModel)
        {
            return;
        }

        try
        {
            // Create a new FunctionGradient node
            auto * gradientNode = m_currentModel->create<nodes::FunctionGradient>();
            if (!gradientNode)
            {
                return;
            }

            // Configure the gradient node with the same function ID as the call
            gradientNode->setFunctionId(node.getFunctionId());

            // Get the referenced model to update inputs/outputs
            auto referencedModel = m_assembly->findModel(node.getFunctionId());
            if (referencedModel)
            {
                gradientNode->updateInputsAndOutputs(*referencedModel);

                // Collect all float3 inputs for vector input selection
                std::vector<std::string> vectorInputCandidates;
                auto & inputs = referencedModel->getInputs();
                for (auto & [inputName, inputPort] : inputs)
                {
                    if (inputPort.getTypeIndex() == nodes::ParameterTypeIndex::Float3)
                    {
                        vectorInputCandidates.push_back(inputName);
                    }
                }

                // Select vector input: prefer "Pos", otherwise take first available
                if (!vectorInputCandidates.empty())
                {
                    auto posIt = std::find(vectorInputCandidates.begin(),
                                           vectorInputCandidates.end(),
                                           nodes::FieldNames::Pos);
                    if (posIt != vectorInputCandidates.end())
                    {
                        gradientNode->setSelectedVectorInput(*posIt);
                    }
                    else
                    {
                        gradientNode->setSelectedVectorInput(vectorInputCandidates.front());
                    }
                }

                // Collect all float outputs for scalar output selection
                std::vector<std::string> scalarOutputCandidates;
                auto & outputs = referencedModel->getOutputs();
                for (auto & [outputName, outputParam] : outputs)
                {
                    if (outputParam.getTypeIndex() == nodes::ParameterTypeIndex::Float)
                    {
                        scalarOutputCandidates.push_back(outputName);
                    }
                }

                // Select scalar output: prefer "Distance", otherwise take first available
                if (!scalarOutputCandidates.empty())
                {
                    auto distIt = std::find(scalarOutputCandidates.begin(),
                                            scalarOutputCandidates.end(),
                                            nodes::FieldNames::Distance);
                    if (distIt != scalarOutputCandidates.end())
                    {
                        gradientNode->setSelectedScalarOutput(*distIt);
                    }
                    else
                    {
                        gradientNode->setSelectedScalarOutput(scalarOutputCandidates.front());
                    }
                }
            }

            // Create a constant scalar node for step size
            auto * stepSizeConstant = m_currentModel->create<nodes::ConstantScalar>();
            if (stepSizeConstant)
            {
                stepSizeConstant->setDisplayName("gradient_step_size");
                auto & valueParam = stepSizeConstant->parameter()[nodes::FieldNames::Value];
                valueParam.setValue(nodes::VariantType{1e-5f});
                valueParam.setInputSourceRequired(false);
                valueParam.setModifiable(true);

                m_currentModel->registerInputs(*stepSizeConstant);
                m_currentModel->registerOutputs(*stepSizeConstant);
            }

            // Register the new node
            m_currentModel->registerInputs(*gradientNode);
            m_currentModel->registerOutputs(*gradientNode);

            // Copy parameter links from FunctionCall to FunctionGradient
            auto & functionCallParams = node.parameter();
            auto & gradientParams = gradientNode->parameter();

            for (auto & [paramName, gradientParam] : gradientParams)
            {
                // Skip the FunctionId parameter as it's already set
                if (paramName == nodes::FieldNames::FunctionId)
                {
                    continue;
                }

                // Connect StepSize to the constant node we created
                if (paramName == nodes::FieldNames::StepSize && stepSizeConstant)
                {
                    auto & constantOutput =
                      stepSizeConstant->getOutputs().at(nodes::FieldNames::Value);
                    m_currentModel->addLink(constantOutput.getId(), gradientParam.getId());
                    continue;
                }

                // Find corresponding parameter in FunctionCall
                auto callParamIter = functionCallParams.find(paramName);
                if (callParamIter != functionCallParams.end())
                {
                    auto const & callParam = callParamIter->second;

                    // Copy the source link if it exists
                    auto const & source = callParam.getConstSource();
                    if (source.has_value() && source->port)
                    {
                        m_currentModel->addLink(source->port->getId(), gradientParam.getId());
                    }
                    else
                    {
                        // Copy the parameter value if no link exists
                        gradientParam.setValue(callParam.getValue());
                    }
                }
            }

            // Mark outputs as used
            auto & outputs = gradientNode->getOutputs();
            for (auto & [name, port] : outputs)
            {
                port.setIsUsed(true);
            }

            // Notify of changes
            m_parameterChanged = true;
            m_modelChanged = true;
            if (m_modelEditor)
            {
                m_modelEditor->markModelAsModified();
                m_modelEditor->invalidatePrimitiveData();
            }
        }
        catch (std::exception const & e)
        {
            logError(fmt::format("Failed to create FunctionGradient: {}", e.what()));
        }
    }

    void NodeView::createNormalizeFromCall(nodes::FunctionCall & node)
    {
        if (!m_assembly || !m_currentModel)
        {
            return;
        }

        try
        {
            // Create a new NormalizeDistanceField node
            auto * normalizeNode = m_currentModel->create<nodes::NormalizeDistanceField>();
            if (!normalizeNode)
            {
                return;
            }

            // Set the FunctionId from the FunctionCall node
            auto functionId = node.getFunctionId();
            normalizeNode->setFunctionId(functionId);

            // Configure selections: Distance output and Pos input by default
            normalizeNode->setSelectedScalarOutput(nodes::FieldNames::Distance);
            normalizeNode->setSelectedVectorInput(nodes::FieldNames::Pos);

            // Update inputs and outputs to mirror the referenced function
            if (auto referencedModel = m_assembly->findModel(functionId))
            {
                normalizeNode->updateInputsAndOutputs(*referencedModel);
            }

            // Register the new node
            m_currentModel->registerInputs(*normalizeNode);
            m_currentModel->registerOutputs(*normalizeNode);

            // Copy parameter links from FunctionCall to NormalizeDistanceField
            // (mirrored arguments should have matching names)
            auto & functionCallParams = node.parameter();
            auto & normalizeParams = normalizeNode->parameter();

            for (auto & [name, normalizeParam] : normalizeParams)
            {
                if (!normalizeParam.isArgument())
                {
                    continue; // Skip non-argument parameters (FunctionId, StepSize, etc.)
                }

                auto callParamIter = functionCallParams.find(name);
                if (callParamIter != functionCallParams.end())
                {
                    auto const & source = callParamIter->second.getConstSource();
                    if (source.has_value() && source->port)
                    {
                        m_currentModel->addLink(source->port->getId(), normalizeParam.getId());
                    }
                }
            }

            // Create constant node for step size with default
            auto * stepSizeConstant = m_currentModel->create<nodes::ConstantScalar>();
            if (stepSizeConstant)
            {
                stepSizeConstant->setDisplayName("normalize_step_size");
                auto & valueParam = stepSizeConstant->parameter()[nodes::FieldNames::Value];
                valueParam.setValue(nodes::VariantType{1e-3f});
                valueParam.setInputSourceRequired(false);
                valueParam.setModifiable(true);

                m_currentModel->registerInputs(*stepSizeConstant);
                m_currentModel->registerOutputs(*stepSizeConstant);

                auto & constantOutput =
                  stepSizeConstant->getOutputs().at(nodes::FieldNames::Value);
                auto stepParamIter = normalizeParams.find(nodes::FieldNames::StepSize);
                if (stepParamIter != normalizeParams.end())
                {
                    m_currentModel->addLink(constantOutput.getId(),
                                            stepParamIter->second.getId());
                }
            }

            // Mark output as used
            auto & outputs = normalizeNode->getOutputs();
            for (auto & [name, port] : outputs)
            {
                port.setIsUsed(true);
            }

            // Notify of changes
            m_parameterChanged = true;
            m_modelChanged = true;
            if (m_modelEditor)
            {
                m_modelEditor->markModelAsModified();
                m_modelEditor->invalidatePrimitiveData();
            }
        }
        catch (std::exception const & e)
        {
            logError(fmt::format("Failed to create NormalizeDistanceField: {}", e.what()));
        }
    }

    void NodeView::footer(NodeBase & baseNode)
    {
        ed::EndNode();

        if (m_popStyle)
        {
            ed::PopStyleColor(2); // We push 2 colors in header(), so pop 2 here
        }
        ImGui::PopID();

    }

    std::string sourceName(Model & nodes, PortId portId)
    {
        return nodes.getSourceName(portId);
    }

    bool NodeView::viewString(NodeBase const & node,
                              ParameterMap::reference parameter,
                              VariantType & val)
    {
        bool const exportLocked = m_exportState && m_exportState->isExportInProgress();
        if (exportLocked)
        {
            ImGui::BeginDisabled();
        }

        if (const auto name = std::get_if<std::string>(&val))
        {
            const auto previousText = *name;
            val = *name;
            ImGui::SameLine();
            ImGui::PushItemWidth(200 * m_uiScale);

            // Check if this node should receive focus (keyboard-driven workflow)
            bool shouldFocus = m_modelEditor && m_modelEditor->shouldFocusNode(node.getId());
            if (shouldFocus && parameter.first == node.constParameter().begin()->first)
            {
                // Focus on the first input field
                ImGui::SetKeyboardFocusHere();
                m_modelEditor->clearNodeFocus();
            }

            // Check for async file dialog result for this node/parameter
            if (parameter.first == FieldNames::Filename && 
                m_asyncFileDialogNodeId == node.getId() && 
                m_asyncFileDialogParamName == parameter.first)
            {
                if (auto result = m_asyncFileDialog.checkResult())
                {
                    m_asyncFileDialogNodeId = 0;
                    m_asyncFileDialogParamName.clear();
                    if (*result)
                    {
                        const std::filesystem::path filename{result->value()};
                        *name = filename.string();
                        m_modelEditor->invalidatePrimitiveData();
                        m_modelEditor->markModelAsModified();
                        m_parameterChanged = true;
                    }
                }
            }

            bool changed = ImGui::InputText("", name);

            if (parameter.first == FieldNames::Filename)
            {
                ImGui::SameLine();
                const auto baseDir = m_assembly->getFilename().remove_filename();
                bool const dialogActive = m_asyncFileDialog.isActive();
                ImGui::BeginDisabled(dialogActive);
                if (ImGui::Button(reinterpret_cast<const char *>(
                      dialogActive ? ICON_FA_SPINNER : ICON_FA_FOLDER_OPEN)))
                {
                    m_asyncFileDialogNodeId = node.getId();
                    m_asyncFileDialogParamName = parameter.first;
                    m_asyncFileDialog.openFile({{"*.stl"}}, baseDir);
                }
                ImGui::EndDisabled();
                ImGui::SameLine();
                if (ImGui::Button("Make relative"))
                {
                    const std::filesystem::path filename{*name};
                    const auto relativePath = relative(filename, baseDir);
                }
            }

            if (changed && (parameter.first == FieldNames::Filename) && (previousText != *name))
            {
                m_modelEditor->invalidatePrimitiveData();
                m_parameterChanged = true;
            }
            val = *name;
            ImGui::PopItemWidth();
        }

        if (exportLocked)
        {
            ImGui::EndDisabled();
        }
        return false;
    }

    void NodeView::viewFloat(nodes::NodeBase const & node,
                             nodes::ParameterMap::reference parameter,
                             nodes::VariantType & val)
    {
        bool const exportLocked = m_exportState && m_exportState->isExportInProgress();
        if (exportLocked)
        {
            ImGui::BeginDisabled();
        }

        if (const auto pval = std::get_if<float>(&val))
        {
            bool shouldFocus = m_modelEditor && m_modelEditor->shouldFocusNode(node.getId());
            if (shouldFocus && parameter.first == node.constParameter().begin()->first)
            {
                ImGui::SetKeyboardFocusHere();
                m_modelEditor->clearNodeFocus();
            }

            bool const angleInDegrees = parameter.second.getContentType() == ContentType::Angle;
            bool const changed = editFloatWithNumericOverlay(
              node, parameter, parameter.first.c_str(), pval, 0, angleInDegrees);

            bool const modifiable = parameter.second.isModifiable();
            if (changed && !modifiable)
            {
                parameter.second.setModifiable(true);
                m_modelEditor->markModelAsModified();
            }

            m_parameterChanged |= changed;
        }

        if (exportLocked)
        {
            ImGui::EndDisabled();
        }
    }

    void NodeView::viewFloat3(nodes::NodeBase const & node,
                              nodes::ParameterMap::reference parameter,
                              nodes::VariantType & val)
    {
        bool const exportLocked = m_exportState && m_exportState->isExportInProgress();
        if (exportLocked)
        {
            ImGui::BeginDisabled();
        }

        if (const auto pval = std::get_if<float3>(&val))
        {
            bool changed = false;
            nodes::ParameterId const paramId = parameter.second.getId();

            // Determine display mode from persisted preference (default: Vector, or Color for semantic colors)
            bool const isSemanticColor = (parameter.second.getContentType() == ContentType::Color);
            bool showAsColor = isSemanticColor;
            if (m_currentModel)
            {
                auto const stored = m_currentModel->getVectorDisplayMode(paramId);
                if (stored == nodes::VectorDisplayMode::Color)
                {
                    showAsColor = true;
                }
                else if (!isSemanticColor)
                {
                    showAsColor = false;
                }
            }

            drawDisplayModeTabs(showAsColor);

            if (m_currentModel)
            {
                m_currentModel->setVectorDisplayMode(
                  paramId,
                  showAsColor ? nodes::VectorDisplayMode::Color : nodes::VectorDisplayMode::Vector);
            }

            ImGui::PushItemWidth(300 * m_uiScale);

            // Check if this node should receive focus (keyboard-driven workflow)
            bool shouldFocus = m_modelEditor && m_modelEditor->shouldFocusNode(node.getId());
            if (shouldFocus && parameter.first == node.constParameter().begin()->first)
            {
                ImGui::SetKeyboardFocusHere();
                m_modelEditor->clearNodeFocus();
            }

            if (showAsColor)
            {
                // Inline RGB editor (no picker popup — not safe inside node canvas)
                changed = ImGui::ColorEdit3(
                  "",
                  &pval->x,
                  ImGuiColorEditFlags_DisplayRGB | ImGuiColorEditFlags_NoPicker |
                    ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_Float);

                // "Pick…" button opens a full color picker via deferred popup
                ImGui::SameLine();
                auto const pickBtnLabel =
                  fmt::format("{}##pick_{}", reinterpret_cast<char const *>(ICON_FA_EYE_DROPPER), paramId);
                if (ImGui::SmallButton(pickBtnLabel.c_str()))
                {
                    m_showContextMenu = true;
                    auto popupName = fmt::format("ColorPicker_{}", paramId);
                    auto * colorPtr = &pval->x;
                    m_modelEditor->showPopupMenu(
                      [this, popupName, colorPtr]()
                      {
                          if (m_showContextMenu)
                          {
                              ImGui::OpenPopup(popupName.c_str());
                              m_showContextMenu = false;
                          }

                          if (ImGui::BeginPopup(popupName.c_str()))
                          {
                              bool pickerChanged = ImGui::ColorPicker3(
                                "##picker", colorPtr, ImGuiColorEditFlags_Float);
                              if (pickerChanged)
                              {
                                  m_parameterChanged = true;
                              }
                              ImGui::EndPopup();
                          }
                      });
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("Open color picker");
                }
            }
            else
            {
                changed |= editFloatWithNumericOverlay(node, parameter, "x", &pval->x, 0, false);
                changed |= editFloatWithNumericOverlay(node, parameter, "y", &pval->y, 1, false);
                changed |= editFloatWithNumericOverlay(node, parameter, "z", &pval->z, 2, false);
            }

            bool const modifiable = parameter.second.isModifiable();

            if (changed && !modifiable)
            {
                parameter.second.setModifiable(true);
            }

            m_parameterChanged |= changed;

            ImGui::PopItemWidth();
        }

        if (exportLocked)
        {
            ImGui::EndDisabled();
        }
    }

    bool NodeView::editFloatWithNumericOverlay(nodes::NodeBase const & node,
                                               nodes::ParameterMap::reference parameter,
                                               char const * label,
                                               float * value,
                                               int componentIndex,
                                               bool angleInDegrees)
    {
        if (value == nullptr)
        {
            return false;
        }

        float const scale = std::clamp(m_uiScale, 0.75f, 1.5f);
        float const itemSpacing = ImGui::GetStyle().ItemInnerSpacing.x;
        float const labelWidth = ImGui::CalcTextSize(label).x;
        float const minFieldWidth = 100.f * scale;
        float const minButtonWidth = 40.f * scale;
        float const maxButtonWidth = 44.f * scale;
        float const minTotalWidth = labelWidth + minFieldWidth + maxButtonWidth + 2.f * itemSpacing;
        /// Auto-sized node columns need the requested width, not the previous frame's available width.
        float const totalWidth = std::max(ImGui::CalcItemWidth(), minTotalWidth);
        float const buttonWidth = std::min(maxButtonWidth,
                                           std::max(minButtonWidth, (totalWidth - labelWidth) * 0.3f));
        float const spacingBudget = (totalWidth - labelWidth - buttonWidth - minFieldWidth) / 2.f;
        float const rowSpacing = std::min(itemSpacing, std::max(0.f, spacingBudget));
        float const buttonHeight = std::max(40.f * scale, ImGui::GetFrameHeight());
        float const fieldWidth =
          std::max(1.f, totalWidth - labelWidth - buttonWidth - 2.f * rowSpacing);
        std::string const fieldLabel = fmt::format("##numeric_drag_{}_{}_{}",
                                                    parameter.second.getId(),
                                                    componentIndex,
                                                    label);

        bool changed = false;
        ImGui::BeginGroup();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(label);
        ImGui::SameLine(0.f, rowSpacing);
        if (angleInDegrees)
        {
            changed = angleEdit(fieldLabel.c_str(), value, false, fieldWidth);
        }
        else
        {
            ImGui::PushItemWidth(fieldWidth);
            changed = ui::adaptiveDragFloat(
              fieldLabel.c_str(), value, parameter.second.getContentType());
            ImGui::PopItemWidth();
        }

        ImGui::SameLine(0.f, rowSpacing);
        std::string const buttonLabel = fmt::format("123##numeric_input_{}_{}",
                                                     parameter.first,
                                                     componentIndex);
        if (ImGui::Button(buttonLabel.c_str(), ImVec2(buttonWidth, buttonHeight)))
        {
                        clearNumericInputTransaction();
            m_numericInputTarget = ActiveNumericInputTarget{
              node.getId(), parameter.second.getId(), componentIndex, angleInDegrees};
                        m_numericInputInitialValue = *value;
                        m_numericInputInitialParameterModifiable = parameter.second.isModifiable();
                        if (m_assembly)
                        {
                                m_numericInputInitialAssembly.emplace(*m_assembly);
                        }
            float const displayValue = angleInDegrees
                                         ? numeric_input_detail::radiansToDegrees(*value)
                                         : *value;
            m_numericInputOverlay.open(parameter.first,
                                       displayValue,
                                       angleInDegrees,
                                       ImGui::GetItemRectMin(),
                                       m_uiScale);
        }
        if (ImGui::IsItemHovered() && !m_numericInputOverlay.isActive())
        {
            ImGui::SetTooltip("Open numeric input");
        }
        ImGui::EndGroup();

        return changed;
    }

    void NodeView::drawNumericInputOverlay()
    {
        if (!m_numericInputOverlay.isActive())
        {
            clearNumericInputTransaction();
            static_cast<void>(m_numericInputOverlay.draw(false));
            return;
        }
        if (!m_numericInputTarget)
        {
            m_numericInputOverlay.close();
            clearNumericInputTransaction();
            static_cast<void>(m_numericInputOverlay.draw(false));
            return;
        }

        ActiveNumericInputTarget const target = *m_numericInputTarget;
        nodes::ParameterMap::mapped_type * activeParameter = nullptr;
        float * activeValue = nullptr;
        if (auto * node = findNodeById(target.nodeId))
        {
            for (auto & parameterEntry : node->parameter())
            {
                auto & parameter = parameterEntry.second;
                if (parameter.getId() != target.parameterId)
                {
                    continue;
                }

                activeParameter = &parameter;
                auto & value = parameter.Value();
                if (auto * scalarValue = std::get_if<float>(&value))
                {
                    activeValue = scalarValue;
                }
                else if (auto * vectorValue = std::get_if<float3>(&value))
                {
                    switch (target.componentIndex)
                    {
                    case 0:
                        activeValue = &vectorValue->x;
                        break;
                    case 1:
                        activeValue = &vectorValue->y;
                        break;
                    case 2:
                        activeValue = &vectorValue->z;
                        break;
                    default:
                        break;
                    }
                }
                break;
            }
        }

        NumericInputOverlayUpdate const update = m_numericInputOverlay.draw(activeValue != nullptr);
        if (update.value && activeValue && activeParameter)
        {
            bool const cancelling = update.action == NumericInputOverlayAction::Cancel;
            float const value = cancelling
                                  ? m_numericInputInitialValue
                                  : (target.angleInDegrees
                                       ? numeric_input_detail::degreesToRadians(*update.value)
                                       : *update.value);
            if (std::isfinite(value) && *activeValue != value)
            {
                *activeValue = value;
                if (!activeParameter->isModifiable())
                {
                    activeParameter->setModifiable(true);
                }
                m_parameterChanged = true;
                m_numericInputEditChangedThisFrame = true;
            }

            if (cancelling &&
                activeParameter->isModifiable() != m_numericInputInitialParameterModifiable)
            {
                activeParameter->setModifiable(m_numericInputInitialParameterModifiable);
                m_parameterChanged = true;
                m_numericInputEditChangedThisFrame = true;
            }
        }

        if (!m_numericInputOverlay.isActive())
        {
            if (update.action == NumericInputOverlayAction::Apply && activeValue && activeParameter)
            {
                bool const valueChanged = *activeValue != m_numericInputInitialValue;
                bool const modifiableChanged =
                  activeParameter->isModifiable() != m_numericInputInitialParameterModifiable;
                if (valueChanged || modifiableChanged)
                {
                    if (m_modelEditor && m_numericInputInitialAssembly)
                    {
                        m_modelEditor->createUndoRestorePoint("Edit numeric value",
                                                              *m_numericInputInitialAssembly);
                    }
                    if (m_modelEditor && !m_numericInputInitialParameterModifiable &&
                        activeParameter->isModifiable())
                    {
                        m_modelEditor->markModelAsModified();
                    }
                }
            }
            clearNumericInputTransaction();
        }
    }

    void NodeView::viewConstantVector(nodes::ConstantVector & node)
    {
        if (!m_currentModel)
        {
            return;
        }

        header(node);

        auto & params = node.parameter();
        auto itX = params.find(nodes::FieldNames::X);
        auto itY = params.find(nodes::FieldNames::Y);
        auto itZ = params.find(nodes::FieldNames::Z);
        if (itX == params.end() || itY == params.end() || itZ == params.end())
        {
            footer(node);
            return;
        }

        auto * xVal = std::get_if<float>(&itX->second.Value());
        auto * yVal = std::get_if<float>(&itY->second.Value());
        auto * zVal = std::get_if<float>(&itZ->second.Value());
        if (!xVal || !yVal || !zVal)
        {
            footer(node);
            return;
        }

        bool const exportLocked = m_exportState && m_exportState->isExportInProgress();
        if (exportLocked)
        {
            ImGui::BeginDisabled();
        }

        auto & columnWidths = getOrCreateColumnWidths(node.getId());

        // Ensure the parameter column has a DPI-aware minimum width so the
        // swatch + sliders are never clipped, even on the first frame.
        float const minParamWidth = 140.f * m_uiScale;
        columnWidths[0] = std::max(columnWidths[0], minParamWidth);

        ImGui::PushID(node.getId());
        float const cellPad = ImGui::GetStyle().CellPadding.x;
        float const padOH2 = (2 * 2 - 2) * cellPad;
        auto widthOutputs = columnWidths[6] + columnWidths[7] + padOH2;
        if (ImGui::BeginTable("InputAndOutputs",
                              2,
                              ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoPadOuterX,
                              ImVec2(columnWidths[0] + widthOutputs + padOH2, 0)))
        {
            ImGui::TableSetupColumn("Parameter", ImGuiTableColumnFlags_WidthFixed, columnWidths[0]);
            ImGui::TableSetupColumn("Outputs", ImGuiTableColumnFlags_WidthFixed, widthOutputs);

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TableNextColumn();
            outputPins(node);

            ImGui::TableNextRow();
            ImGui::TableNextColumn();

            // Use the node ID for grouped ConstantVector display mode persistence.
            // Parameter IDs may be regenerated when node internals are refreshed,
            // but the grouped UI is conceptually node-scoped.
            nodes::ParameterId const paramId = static_cast<nodes::ParameterId>(node.getId());

            ImGui::PushID(paramId);

            bool showAsColor = false;
            if (m_currentModel)
            {
                auto const stored = m_currentModel->getVectorDisplayMode(paramId);
                showAsColor = (stored == nodes::VectorDisplayMode::Color);
            }

            drawDisplayModeTabs(showAsColor);

            if (m_currentModel)
            {
                m_currentModel->setVectorDisplayMode(
                  paramId,
                  showAsColor ? nodes::VectorDisplayMode::Color : nodes::VectorDisplayMode::Vector);
            }

            float const indent = 20.f * m_uiScale;
            ImGui::Indent(indent);

            bool changed = false;

            if (showAsColor)
            {
                // ── Color swatch (clickable → opens picker) ──────────
                float const swatchSize = 28.f * m_uiScale;
                ImVec4 const col = ImVec4(*xVal, *yVal, *zVal, 1.f);

                // Draw a rounded color button as the preview swatch
                ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.f);
                auto const swatchLabel =
                  fmt::format("##swatch_{}", paramId);
                if (ImGui::ColorButton(swatchLabel.c_str(), col,
                                       ImGuiColorEditFlags_NoBorder |
                                         ImGuiColorEditFlags_NoTooltip,
                                       ImVec2(swatchSize * 4.f, swatchSize)))
                {
                    m_showContextMenu = true;
                    auto popupName = fmt::format("ColorPicker_{}", paramId);
                    float * px = xVal;
                    float * py = yVal;
                    float * pz = zVal;
                    m_modelEditor->showPopupMenu(
                      [this, popupName, px, py, pz]()
                      {
                          if (m_showContextMenu)
                          {
                              ImGui::OpenPopup(popupName.c_str());
                              m_showContextMenu = false;
                          }

                          if (ImGui::BeginPopup(popupName.c_str()))
                          {
                              float vec[3] = {*px, *py, *pz};
                              bool pickerChanged = ImGui::ColorPicker3(
                                "##picker", vec, ImGuiColorEditFlags_Float);
                              if (pickerChanged)
                              {
                                  *px = vec[0];
                                  *py = vec[1];
                                  *pz = vec[2];
                                  m_parameterChanged = true;
                              }
                              ImGui::EndPopup();
                          }
                      });
                }
                ImGui::PopStyleVar();
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("Click to open color picker");
                }

                // Draw a thin outline around the swatch for contrast
                {
                    ImVec2 const rMin = ImGui::GetItemRectMin();
                    ImVec2 const rMax = ImGui::GetItemRectMax();
                    ImGui::GetWindowDrawList()->AddRect(
                      rMin, rMax,
                      IM_COL32(255, 255, 255, 40), 6.f, 0, 1.f);
                }

                // ── Stacked R / G / B sliders ────────────────────────
                float const sliderW = swatchSize * 4.f;
                ImGui::PushItemWidth(sliderW);
                ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 4.f);

                // R
                ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.25f, 0.05f, 0.05f, 0.6f));
                ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4(0.9f, 0.2f, 0.2f, 0.9f));
                changed |= ImGui::DragFloat("R", xVal, 0.005f, 0.f, 1.f, "%.3f");
                ImGui::PopStyleColor(2);

                // G
                ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.05f, 0.25f, 0.05f, 0.6f));
                ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4(0.2f, 0.9f, 0.2f, 0.9f));
                changed |= ImGui::DragFloat("G", yVal, 0.005f, 0.f, 1.f, "%.3f");
                ImGui::PopStyleColor(2);

                // B
                ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.05f, 0.05f, 0.25f, 0.6f));
                ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4(0.2f, 0.2f, 0.9f, 0.9f));
                changed |= ImGui::DragFloat("B", zVal, 0.005f, 0.f, 1.f, "%.3f");
                ImGui::PopStyleColor(2);

                ImGui::PopStyleVar();
                ImGui::PopItemWidth();
            }
            else
            {
                ImGui::PushItemWidth(140 * m_uiScale);
                changed |= editFloatWithNumericOverlay(node, *itX, "x", xVal, 0, false);
                changed |= editFloatWithNumericOverlay(node, *itY, "y", yVal, 0, false);
                changed |= editFloatWithNumericOverlay(node, *itZ, "z", zVal, 0, false);
                ImGui::PopItemWidth();
            }

            if (changed)
            {
                for (auto * it : {&*itX, &*itY, &*itZ})
                {
                    if (!it->second.isModifiable())
                    {
                        it->second.setModifiable(true);
                    }
                }
                m_parameterChanged = true;
            }

            float const desiredW = std::max(std::ceil(ImGui::GetItemRectSize().x), 140.f * m_uiScale);
            columnWidths[0] = std::max(columnWidths[0], desiredW + indent);
            ImGui::Indent(-indent);
            ImGui::PopID(); // paramId

            ImGui::EndTable();
        }
        ImGui::PopID(); // node.getId()

        if (exportLocked)
        {
            ImGui::EndDisabled();
        }

        footer(node);
    }

    void NodeView::viewMatrix(nodes::NodeBase const & node,
                              nodes::ParameterMap::reference parameter,
                              nodes::VariantType & val)
    {
        bool const exportLocked = m_exportState && m_exportState->isExportInProgress();
        if (exportLocked)
        {
            ImGui::BeginDisabled();
        }

        if (const auto pval = std::get_if<Matrix4x4>(&val))
        {
            ImGui::PushItemWidth(300 * m_uiScale);

            // Check if this node should receive focus (keyboard-driven workflow)
            bool shouldFocus = m_modelEditor && m_modelEditor->shouldFocusNode(node.getId());
            if (shouldFocus && parameter.first == node.constParameter().begin()->first)
            {
                // Focus on the first input field
                ImGui::SetKeyboardFocusHere();
                m_modelEditor->clearNodeFocus();
            }

            bool const changed = matrixEdit("", *pval);
            ImGui::PopItemWidth();

            bool const modifiable = parameter.second.isModifiable();

            if (changed && !modifiable)
            {
                parameter.second.setModifiable(true);
                m_modelEditor->markModelAsModified();
            }

            m_parameterChanged |= changed;
        }

        if (exportLocked)
        {
            ImGui::EndDisabled();
        }
    }

    void NodeView::viewResource(nodes::NodeBase & node,
                                nodes::ParameterMap::reference parameter,
                                nodes::VariantType & val)
    {
        bool const exportLocked = m_exportState && m_exportState->isExportInProgress();
        if (exportLocked)
        {
            ImGui::BeginDisabled();
        }

        if (auto * pval = std::get_if<ResourceId>(&val))
        {
            ImGui::SameLine();
            auto resId = static_cast<int>(*pval);

            // Check if this node should receive focus (keyboard-driven workflow)
            bool shouldFocus = m_modelEditor && m_modelEditor->shouldFocusNode(node.getId());
            if (shouldFocus && parameter.first == node.constParameter().begin()->first)
            {
                // Focus on the first input field
                ImGui::SetKeyboardFocusHere();
                m_modelEditor->clearNodeFocus();
            }

            if (ImGui::InputInt("ResourceId", &resId))
            {
                *pval = static_cast<ResourceId>(resId);
                m_parameterChanged = true;
                m_modelEditor->markModelAsModified();
            }

            auto funcitionIter = m_assembly->getFunctions().find(*pval);
            auto functionName = funcitionIter != std::end(m_assembly->getFunctions())
                                  ? funcitionIter->second->getDisplayName().value_or("")
                                  : "";

            // show popup menu with all functions
            if (ImGui::Button(functionName.c_str()))
            {
                m_showContextMenu = true;
                m_modelEditor->showPopupMenu(
                  [&]()
                  {
                      if (m_showContextMenu)
                      {
                          ImGui::OpenPopup("Functions");
                          m_showContextMenu = false;
                      }

                      if (ImGui::BeginPopup("Functions"))
                      {
                          for (auto & [id, model] : m_assembly->getFunctions())
                          {
                              if (ImGui::Button(model->getDisplayName()
                                                  .value_or(fmt::format("# {}", id))
                                                  .c_str()))
                              {
                                  nodes::FunctionCall * functionCallNode =
                                    dynamic_cast<nodes::FunctionCall *>(&node);
                                  if (functionCallNode)
                                  {
                                      functionCallNode->setFunctionId(id);
                                      if (m_assembly)
                                      {
                                          if (auto referencedModel = m_assembly->findModel(id))
                                          {
                                              functionCallNode->updateInputsAndOutputs(
                                                *referencedModel);
                                          }
                                      }
                                      m_parameterChanged = true;
                                      m_modelEditor->markModelAsModified();
                                      m_modelEditor->closePopupMenu();
                                  }
                                  else if (auto * functionGradientNode =
                                             dynamic_cast<nodes::FunctionGradient *>(&node))
                                  {
                                      functionGradientNode->setFunctionId(id);
                                      if (m_assembly)
                                      {
                                          if (auto referencedModel = m_assembly->findModel(id))
                                          {
                                              functionGradientNode->updateInputsAndOutputs(
                                                *referencedModel);
                                          }
                                      }
                                      m_parameterChanged = true;
                                      m_modelEditor->markModelAsModified();
                                      m_modelEditor->closePopupMenu();
                                  }
                              }
                          }
                          ImGui::EndPopup();
                      }
                  });
            }
        }

        if (exportLocked)
        {
            ImGui::EndDisabled();
        }
    }

    void NodeView::viewInt(nodes::NodeBase const & node,
                           nodes::ParameterMap::reference parameter,
                           nodes::VariantType & val)
    {
        bool const exportLocked = m_exportState && m_exportState->isExportInProgress();
        if (exportLocked)
        {
            ImGui::BeginDisabled();
        }

        if (const auto pval = std::get_if<int>(&val))
        {
            ImGui::SameLine();
            ImGui::PushItemWidth(200 * m_uiScale);

            // Check if this node should receive focus (keyboard-driven workflow)
            bool shouldFocus = m_modelEditor && m_modelEditor->shouldFocusNode(node.getId());
            if (shouldFocus && parameter.first == node.constParameter().begin()->first)
            {
                // Focus on the first input field
                ImGui::SetKeyboardFocusHere();
                m_modelEditor->clearNodeFocus();
            }

            bool changed = ImGui::DragInt("", pval);
            ImGui::PopItemWidth();

            bool const modifiable = parameter.second.isModifiable();

            if (changed && !modifiable)
            {
                parameter.second.setModifiable(true);
                m_modelEditor->markModelAsModified();
            }

            m_parameterChanged |= changed;
        }

        if (exportLocked)
        {
            ImGui::EndDisabled();
        }
    }

    bool NodeView::typeControl(std::string const & label, std::type_index & typeIndex)
    {
        static std::vector<std::pair<std::string, std::type_index>> const types = {
          {"Scalar", std::type_index(typeid(float))},
          {"Vector", std::type_index(typeid(nodes::float3))},
          {"matrix4x4", std::type_index(typeid(nodes::Matrix4x4))},
          {"resourceId", std::type_index(typeid(uint32_t))},
        };

        auto const it =
          std::find_if(types.begin(),
                       types.end(),
                       [&typeIndex](auto const & pair) { return pair.second == typeIndex; });

        if (it == types.end())
        {
            return false;
        }

        auto const index = std::distance(types.begin(), it);
        auto const labelId = fmt::format("##{}", label);

        bool changed = false;

        if (ImGui::Button(it->first.c_str()))
        {
            m_showContextMenu = true;
            m_modelEditor->showPopupMenu(
              [&]()
              {
                  if (m_showContextMenu)
                  {
                      ImGui::OpenPopup("Types");
                      m_showContextMenu = false;
                  }

                  if (ImGui::BeginPopup("Types"))
                  {
                      for (int i = 0; i < types.size(); ++i)
                      {
                          bool const isSelected = i == index;
                          if (ImGui::Button(types[i].first.c_str()))
                          {
                              typeIndex = types[i].second;
                              changed = true;
                              m_modelEditor->markModelAsModified();
                          }
                          if (isSelected)
                          {
                              ImGui::SetItemDefaultFocus();
                          }
                      }
                      ImGui::EndPopup();
                  }
              });
        }

        return changed;
    }

    void NodeView::inputControls(NodeBase & node, ParameterMap::reference parameter)
    {
        auto & val = parameter.second.Value();
        if (!parameter.second.isVisible())
        {
            return;
        }

        float const indent = 20.f * m_uiScale;
        ImGui::Indent(indent);

        // Track the desired width: CalcItemWidth gives the pushed ItemWidth
        // which is the true widget width even when the column clips it.
        float desiredW = 0.f;
        float const controlStartX = ImGui::GetCursorScreenPos().x;
        if (parameter.first != FieldNames::Shape)
        {
            if (parameter.second.getTypeIndex() == ParameterTypeIndex::Int)
            {
                viewInt(node, parameter, val);
            }
            if (parameter.second.getTypeIndex() == ParameterTypeIndex::Float)
            {
                viewFloat(node, parameter, val);
            }
            if (parameter.second.getTypeIndex() == ParameterTypeIndex::Float3)
            {
                viewFloat3(node, parameter, val);
            }
            if (parameter.second.getTypeIndex() == ParameterTypeIndex::Matrix4)
            {
                viewMatrix(node, parameter, val);
            }
            if (parameter.second.getTypeIndex() == ParameterTypeIndex::ResourceId)
            {
                viewResource(node, parameter, val);
            }
            // Use the larger of the measured rect and the CalcItemWidth-based width
            float const itemRectW = std::ceil(ImGui::GetItemRectSize().x);
            float const renderedWidth = std::max(0.f, ImGui::GetItemRectMax().x - controlStartX);
            desiredW = std::max({itemRectW, ImGui::CalcItemWidth(), renderedWidth});
        }

        // update column width — add indent so the column is wide enough
        auto & columnWidths = getOrCreateColumnWidths(node.getId());
        columnWidths[0] = std::max(columnWidths[0], desiredW + indent);

        if (m_assembly == nullptr)
        {
            throw std::runtime_error("NodeView: Assembly has to be set");
        }

        if (m_modelEditor == nullptr)
        {
            throw std::runtime_error("NodeView: ModelEditor has to be set");
        }

        if (viewString(node, parameter, val))
        {
            float const w = std::max(std::ceil(ImGui::GetItemRectSize().x), ImGui::CalcItemWidth());
            columnWidths[0] = std::max(columnWidths[0], w + indent);
            return;
        }

        if (const auto resKey = std::get_if<ResourceKey>(&val))
        {
            if (resKey->getResourceId().has_value())
            {
                ImGui::TextUnformatted(resKey->getDisplayName().c_str());
            }
        }
        columnWidths[0] = std::max(columnWidths[0], std::ceil(ImGui::GetItemRectSize().x) + indent);
        ImGui::Indent(-indent);
    }

    void NodeView::showLinkAssignmentMenu(ParameterMap::reference parameter)
    {
        m_showLinkAssignmentMenu = true;
        // Copy the required data so the callback does not hold dangling references across frames
        nodes::ParameterId const targetParamId = parameter.second.getId();
        nodes::NodeId const targetParentId = parameter.second.getParentId();
        std::string const targetNameCopy = parameter.first; // by-value copy
        auto const modelAtOpen = m_modelEditor->currentModel();

        m_modelEditor->showPopupMenu(
          [this, targetParamId, targetParentId, targetNameCopy, modelAtOpen]()
          {
              if (m_showLinkAssignmentMenu)
              {
                  ImGui::OpenPopup("Ports");
                  m_showLinkAssignmentMenu = false;
              }
              const auto model = m_modelEditor->currentModel();
              if (!model || model != modelAtOpen)
              {
                  m_showLinkAssignmentMenu = false;
                  m_modelEditor->closePopupMenu();
                  return;
              }

                            auto const selection = inputMenu(
                                *model,
                                targetParamId,
                                [this](nodes::PortId sourcePortId, nodes::ParameterId targetParameterId)
                                { setConnectionPreview(sourcePortId, targetParameterId); });
              if (!selection.has_value())
              {
                  return;
              }
                            clearConnectionPreview();

              m_modelEditor->createUndoRestorePoint("Connect nodes");
              nodes::PortId sourcePortId = selection->sourcePortId;
              std::optional<nodes::NodeId> createdNodeId;

              if (selection->newConstantType.has_value())
              {
                  auto position = ed::ScreenToCanvas(ImGui::GetMousePos());
                  position.x -= 300.f;
                  auto const parentNode = model->getNode(targetParentId);
                  if (parentNode.has_value() && parentNode.value() != nullptr)
                  {
                      position = ed::GetNodePosition(targetParentId);
                      position.x -= 300.f;
                  }

                  if (*selection->newConstantType == nodes::ParameterTypeIndex::Float)
                  {
                      auto * newNode = model->create<nodes::ConstantScalar>();
                      newNode->setDisplayName(targetNameCopy);
                      sourcePortId = newNode->getValueOutputPort().getId();
                      createdNodeId = newNode->getId();
                  }
                  else if (*selection->newConstantType == nodes::ParameterTypeIndex::Float3)
                  {
                      auto * newNode = model->create<nodes::ConstantVector>();
                      newNode->setDisplayName(targetNameCopy);
                      sourcePortId = newNode->getVectorOutputPort().getId();
                      createdNodeId = newNode->getId();
                  }
                  else if (*selection->newConstantType == nodes::ParameterTypeIndex::Matrix4)
                  {
                      auto * newNode = model->create<nodes::ConstantMatrix>();
                      newNode->setDisplayName(targetNameCopy);
                      sourcePortId = newNode->getMatrixOutputPort().getId();
                      createdNodeId = newNode->getId();
                  }

                  if (createdNodeId.has_value())
                  {
                      ed::SetNodePosition(*createdNodeId, position);
                  }
              }

              if (sourcePortId != 0 && model->addLink(sourcePortId, targetParamId, false))
              {
                  m_modelEditor->markModelAsModified();
              }
              else if (createdNodeId.has_value())
              {
                  model->remove(*createdNodeId);
              }

              m_modelEditor->closePopupMenu();
          });
    }

    void NodeView::showOutputLinkAssignmentMenu(nodes::Port const & port)
    {
        m_showOutputLinkAssignmentMenu = true;
        nodes::PortId const sourcePortId = port.getId();
        auto const modelAtOpen = m_modelEditor->currentModel();

        m_modelEditor->showPopupMenu(
          [this, sourcePortId, modelAtOpen]()
          {
              if (m_showOutputLinkAssignmentMenu)
              {
                  m_modelEditor->resetCreateNodeSubmenuFilter();
                  ImGui::OpenPopup("Destinations");
                  m_showOutputLinkAssignmentMenu = false;
              }

              auto const model = m_modelEditor->currentModel();
              if (!model || model != modelAtOpen)
              {
                  m_showOutputLinkAssignmentMenu = false;
                  m_modelEditor->closePopupMenu();
                  return;
              }

                            auto const targetParameterId = outputMenu(
                                *model,
                                sourcePortId,
                                [this, model, sourcePortId]()
                                { return m_modelEditor->renderCreateNodeSubmenu(model, sourcePortId); },
                                [this](nodes::PortId previewSourcePortId,
                                             nodes::ParameterId previewTargetParameterId)
                                { setConnectionPreview(previewSourcePortId, previewTargetParameterId); });
              if (!targetParameterId.has_value())
              {
                  return;
              }
                            clearConnectionPreview();

              m_modelEditor->createUndoRestorePoint("Connect nodes");
              if (model->addLink(sourcePortId, *targetParameterId, false))
              {
                  m_modelEditor->markModelAsModified();
              }
              m_modelEditor->closePopupMenu();
          });
    }

    void NodeView::showInputAndOutputs(NodeBase & node)
    {
        if (!m_currentModel)
        {
            return;
        }

        auto & columnWidths = getOrCreateColumnWidths(node.getId());
        constexpr float minWidth = 170.f;

        // --- Validate pins and collect visible ports into flat vectors ---
        std::vector<ParameterMap::value_type *> visInputs;
        {
            std::set<ParameterId> used;
            for (auto & param : node.parameter())
            {
                if (param.second.getId() == -1)
                    continue;
                if (used.count(param.second.getId()) != 0)
                    throw std::runtime_error("Duplicate pin id");
                used.insert(param.second.getId());

                if (!param.second.isVisible())
                    continue;
                if (!m_resoureIdNodesVisible &&
                    param.second.getTypeIndex() == ParameterTypeIndex::ResourceId)
                    continue;
                visInputs.push_back(&param);
            }
        }

        std::vector<Ports::value_type *> visOutputs;
        {
            std::set<ParameterId> used;
            for (auto & out : node.getOutputs())
            {
                if (used.count(out.second.getId()) != 0)
                    throw std::runtime_error(
                      fmt::format("Duplicate pin id {}", out.second.getId()).c_str());
                used.insert(out.second.getId());

                if (!out.second.isVisible())
                    continue;
                visOutputs.push_back(&out);
            }
        }

        // --- Bootstrap: use generous widths on the first frame so text
        //     renders unclipped and GetItemRectSize() returns true sizes. ---
        constexpr float BOOT_LABEL = 200.f;
        float const cellPad = ImGui::GetStyle().CellPadding.x;
        float const pinButtonSize = ImGui::GetFontSize() * 1.5f;
        float const pinColumnWidth = pinRailWidth(pinButtonSize,
                                                  cellPad,
                                                  ImGui::GetIO().FontGlobalScale);
        if (columnWidths[1] <= 0.f || columnWidths[2] <= 0.f)
        {
            columnWidths[1] = pinColumnWidth;
            columnWidths[2] = BOOT_LABEL;
        }
        if (columnWidths[6] <= 0.f || columnWidths[7] <= 0.f)
        {
            columnWidths[6] = BOOT_LABEL;
            columnWidths[7] = pinColumnWidth;
        }
        columnWidths[1] = std::max(columnWidths[1], pinColumnWidth);
        columnWidths[7] = std::max(columnWidths[7], pinColumnWidth);

        // --- Compute flat table layout ---
        // NoPadOuterX: outer columns lose one side of CellPadding.
        // Padding overhead = (numCols * 2 - 2) * CellPadding.x
        float const padOverhead = (4 * 2 - 2) * cellPad; // 30 at CellPadding.x=5
        float const rawContentW = columnWidths[1] + columnWidths[2] +
                                  columnWidths[6] + columnWidths[7];
        float const fillSpace = std::max(0.f, minWidth - (rawContentW + padOverhead));
        float const tableWidth = std::max(rawContentW + padOverhead + fillSpace, minWidth);

        if (ImGui::BeginTable("IOPins",
                              4,
                              ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoPadOuterX,
                              ImVec2(tableWidth, 0)))
        {
            ImGui::TableSetupColumn(
              "InPin", ImGuiTableColumnFlags_WidthFixed, columnWidths[1]);
            ImGui::TableSetupColumn(
              "InName", ImGuiTableColumnFlags_WidthFixed, columnWidths[2] + fillSpace);
            ImGui::TableSetupColumn(
              "OutName", ImGuiTableColumnFlags_WidthFixed, columnWidths[6]);
            ImGui::TableSetupColumn(
              "OutPin", ImGuiTableColumnFlags_WidthFixed, columnWidths[7]);

            columnWidths[1] = 0.f;
            columnWidths[2] = 0.f;
            columnWidths[6] = 0.f;
            columnWidths[7] = 0.f;

            auto const rowCount = std::max(visInputs.size(), visOutputs.size());
            for (size_t row = 0; row < rowCount; ++row)
            {
                ImGui::TableNextRow(ImGuiTableRowFlags_None,
                                    pinMinimumRowHeight(ImGui::GetIO().FontGlobalScale));

                // ── Input pin + name (columns 0-1) ──────────────────────
                ImGui::TableNextColumn();
                if (row < visInputs.size())
                {
                    auto & [name, port] = *visInputs[row];
                    bool const inputMissing =
                      !port.getSource().has_value() && port.isInputSourceRequired();

                    ImGui::PushID(port.getId());
                    auto const inPinState = pinVisualState(port.getId(), true);
                    ImGui::PushStyleColor(
                      ImGuiCol_Text,
                      LinkColors::applyPinVisualState(
                        typeToColor(port.getTypeIndex()), inPinState));
                    int const inBtnColors = pushPinButtonStyle(inPinState, typeToColor(port.getTypeIndex()));

                                        auto const pinGeometry = pinHitboxGeometry(true);
                    BeginPin(ed::PinId(port.getId()), ed::PinKind::Input);
                                        drawPinMarker(pinGeometry,
                                                                    typeToColor(port.getTypeIndex()),
                                                                    inPinState,
                                                                    isPinHovered(port.getId()));
                    bool const shouldFocus =
                      m_modelEditor && m_modelEditor->shouldFocusNode(node.getId());
                    if (shouldFocus && name == node.constParameter().begin()->first)
                    {
                        ImGui::SetKeyboardFocusHere();
                        m_modelEditor->clearNodeFocus();
                    }

                    ImGui::SetCursorScreenPos(pinGeometry.menuButtonPosition);
                    if (ImGui::Button(
                          reinterpret_cast<const char *>(ICON_FA_CARET_RIGHT),
                          ImVec2(pinButtonSize, pinButtonSize)))
                    {
                        showLinkAssignmentMenu(*visInputs[row]);
                    }
                    registerPinHitbox(pinGeometry, true);
                    showPinDragTooltip(port.getId(), name, port.getTypeIndex(), inPinState);

                    ed::EndPin();
                    ImGui::PopStyleColor(1 + inBtnColors);
                    columnWidths[1] = std::max(columnWidths[1], pinColumnWidth);

                    ImGui::TableNextColumn(); // InName

                    if (inputMissing)
                    {
                        ImGui::PushStyleColor(ImGuiCol_Text, LinkColors::ColorInvalid);
                    }
                    ImGui::TextUnformatted(name.c_str());
                    columnWidths[2] = std::max(columnWidths[2], std::ceil(ImGui::GetItemRectSize().x));

                    ImGui::SetWindowFontScale(0.5f);
                    if (!inputMissing)
                    {
                        ImGui::TextUnformatted(
                          typeToString(port.getTypeIndex()).c_str());
                    }
                    else
                    {
                        ImGui::TextUnformatted(
                          fmt::format("Add a input of {} type",
                                      typeToString(port.getTypeIndex()))
                            .c_str());
                        ImGui::PopStyleColor();
                    }
                    columnWidths[2] = std::max(columnWidths[2], std::ceil(ImGui::GetItemRectSize().x));
                    ImGui::SetWindowFontScale(1.0f);

                    ImGui::PopID();
                }
                else
                {
                    ImGui::TableNextColumn(); // InName (empty)
                }



                // ── Output name + pin (columns 2/3 - 3/4) ──────────────
                ImGui::TableNextColumn(); // OutName
                if (row < visOutputs.size())
                {
                    auto & [outName, outPort] = *visOutputs[row];

                    ImGui::PushID(outPort.getId());
                    auto const outPinState = pinVisualState(outPort.getId(), false);
                    ImGui::PushStyleColor(
                      ImGuiCol_Text,
                      LinkColors::applyPinVisualState(
                        typeToColor(outPort.getTypeIndex()), outPinState));

                    ImGui::TextUnformatted(outName.c_str());
                    columnWidths[6] = std::max(columnWidths[6], std::ceil(ImGui::GetItemRectSize().x));

                    ImGui::SetWindowFontScale(0.5f);
                    ImGui::TextUnformatted(typeToString(outPort.getTypeIndex()).c_str());
                    ImGui::SetWindowFontScale(1.0f);
                    columnWidths[6] = std::max(columnWidths[6], std::ceil(ImGui::GetItemRectSize().x));

                    ImGui::TableNextColumn(); // OutPin

                    auto const pinGeometry = pinHitboxGeometry(false);
                    BeginPin(ed::PinId(outPort.getId()), ed::PinKind::Output);
                    drawPinMarker(pinGeometry,
                                  typeToColor(outPort.getTypeIndex()),
                                  outPinState,
                                  isPinHovered(outPort.getId()));
                    int const outBtnColors = pushPinButtonStyle(outPinState,
                                                                typeToColor(outPort.getTypeIndex()));
                    ImGui::SetCursorScreenPos(pinGeometry.menuButtonPosition);
                    if (ImGui::Button(reinterpret_cast<const char *>(ICON_FA_CARET_RIGHT),
                                      ImVec2(pinButtonSize, pinButtonSize)))
                    {
                        showOutputLinkAssignmentMenu(outPort);
                    }
                    registerPinHitbox(pinGeometry, false);
                    showPinDragTooltip(outPort.getId(),
                                       outName,
                                       outPort.getTypeIndex(),
                                       outPinState);
                    ed::EndPin();
                    ImGui::PopStyleColor(outBtnColors);

                    columnWidths[7] = std::max(columnWidths[7], pinColumnWidth);
                    ImGui::PopStyleColor();
                    ImGui::PopID();
                }
                else
                {
                    ImGui::TableNextColumn(); // OutPin (empty)
                }

                // ── Register links for input ports ──────────────────────
                if (row < visInputs.size())
                {
                    auto & [name, port] = *visInputs[row];
                    if (port.getSource().has_value())
                    {
                        ImVec4 const linkColor = port.isValid()
                                                   ? typeToColor(port.getTypeIndex())
                                                   : LinkColors::ColorInvalid;
                        ed::Link(++m_currentLinkId,
                                 port.getSource().value().portId,
                                 port.getId(),
                                 linkColor);
                    }
                }
            }
        }
        ImGui::EndTable();
    }

    void NodeView::outputPins(nodes::NodeBase & node)
    {
        std::set<ParameterId> usedPins;

        auto & columnWidths = getOrCreateColumnWidths(node.getId());
        float const pinButtonSize = ImGui::GetFontSize() * 1.5f;

        // Bootstrap: generous widths so text renders unclipped on the
        // measuring pass. Actual sizes converge on the next frame.
        if (columnWidths[6] <= 0.f || columnWidths[7] <= 0.f)
        {
            columnWidths[6] = 200.f;
            columnWidths[7] = pinRailWidth(pinButtonSize,
                                           ImGui::GetStyle().CellPadding.x,
                                           ImGui::GetIO().FontGlobalScale);
        }
        columnWidths[7] = std::max(columnWidths[7],
                                   pinRailWidth(pinButtonSize,
                                                ImGui::GetStyle().CellPadding.x,
                                                ImGui::GetIO().FontGlobalScale));

        float const cellPad = ImGui::GetStyle().CellPadding.x;
        float const padOH2  = (2 * 2 - 2) * cellPad; // 2-col NoPadOuterX overhead
        if (ImGui::BeginTable("outputs",
                              2,
                              ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoPadOuterX,
                              ImVec2(columnWidths[6] + columnWidths[7] + padOH2, 0)))
        {
            ImGui::TableSetupColumn(
              "OutputName", ImGuiTableColumnFlags_WidthFixed, columnWidths[6]);
            ImGui::TableSetupColumn("OutputPin", ImGuiTableColumnFlags_WidthFixed, columnWidths[7]);

            columnWidths[6] = 0.f;
            columnWidths[7] = 0.f;
            for (auto & output : node.getOutputs())
            {
                // check if output.second.getId() is already used as a pin
                if (usedPins.find(output.second.getId()) != std::end(usedPins))
                {
                    throw std::runtime_error(
                      fmt::format("Duplicate pin id {}", output.second.getId()).c_str());
                }
                usedPins.insert(output.second.getId());

                if (!output.second.isVisible())
                {
                    continue;
                }

                ImGui::TableNextRow(ImGuiTableRowFlags_None,
                                    pinMinimumRowHeight(ImGui::GetIO().FontGlobalScale));
                ImGui::TableNextColumn();

                ImGui::PushID(output.second.getId()); // required for reusing the same labels
                                                      // (that are used as unique ids in ImgUI)
                {
                    auto const outState = pinVisualState(output.second.getId(), false);
                    ImGui::PushStyleColor(ImGuiCol_Text,
                                          LinkColors::applyPinVisualState(
                                            typeToColor(output.second.getTypeIndex()),
                                            outState));
                    ImGui::TextUnformatted((output.first).c_str());
                    columnWidths[6] = std::max(columnWidths[6], std::ceil(ImGui::GetItemRectSize().x));

                    // Add a label below the button with the type name

                    ImGui::SetWindowFontScale(0.5f);

                    ImGui::TextUnformatted(typeToString(output.second.getTypeIndex()).c_str());
                    ImGui::SetWindowFontScale(1.0f);
                    columnWidths[6] = std::max(columnWidths[6], std::ceil(ImGui::GetItemRectSize().x));

                    ImGui::TableNextColumn();

                    const ed::PinId pinId = output.second.getId();
                    auto const pinGeometry = pinHitboxGeometry(false);
                    BeginPin(pinId, ed::PinKind::Output);
                    drawPinMarker(pinGeometry,
                                  typeToColor(output.second.getTypeIndex()),
                                  outState,
                                  isPinHovered(output.second.getId()));
                    int const outBtnColors = pushPinButtonStyle(outState,
                                                                typeToColor(output.second.getTypeIndex()));
                    ImGui::SetCursorScreenPos(pinGeometry.menuButtonPosition);
                    if (ImGui::Button(reinterpret_cast<const char *>(ICON_FA_CARET_RIGHT),
                                      ImVec2(pinButtonSize, pinButtonSize)))
                    {
                        showOutputLinkAssignmentMenu(output.second);
                    }
                    registerPinHitbox(pinGeometry, false);
                    showPinDragTooltip(output.second.getId(),
                                       output.first,
                                       output.second.getTypeIndex(),
                                       outState);

                    ed::EndPin();
                    ImGui::PopStyleColor(outBtnColors);

                    columnWidths[7] = std::max(columnWidths[7],
                                               pinRailWidth(pinButtonSize,
                                                            ImGui::GetStyle().CellPadding.x,
                                                            ImGui::GetIO().FontGlobalScale));
                    ImGui::PopStyleColor();
                }
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }

    void NodeView::viewInputNode(nodes::NodeBase & node)
    {
        if (!m_currentModel)
        {
            return;
        }
        header(node);

        auto & columnWidths = getOrCreateColumnWidths(node.getId());

        ImGui::PushID(node.getId());
        float const cellPad = ImGui::GetStyle().CellPadding.x;
        float const padOH2  = (2 * 2 - 2) * cellPad; // 2-col NoPadOuterX overhead
        auto widthOutputs = columnWidths[6] + columnWidths[7] + padOH2;
        if (ImGui::BeginTable("InputAndOutputs",
                              2,
                              ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoPadOuterX,
                              ImVec2(columnWidths[0] + widthOutputs + padOH2, 0)))
        {
            ImGui::TableSetupColumn("Parameter", ImGuiTableColumnFlags_WidthFixed, columnWidths[0]);
            ImGui::TableSetupColumn("Outputs", ImGuiTableColumnFlags_WidthFixed, widthOutputs);

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TableNextColumn();
            outputPins(node);
            columnWidths[0] = 0.f;
            for (auto & parameter : node.parameter())
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                inputControls(node, parameter);
            }
        }
        ImGui::EndTable();
        ImGui::PopID();
        footer(node);
    }

    ImVec4 NodeView::typeToColor(std::type_index tyepIndex) const
    {
        ImVec4 color = {1.f, 1.f, 1.f, 1.f};
        if (tyepIndex == ParameterTypeIndex::Float)
        {
            color = LinkColors::ColorFloat;
        }
        else if (tyepIndex == ParameterTypeIndex::Float3)
        {
            color = LinkColors::ColorFloat3;
        }
        else if (tyepIndex == ParameterTypeIndex::Matrix4)
        {
            color = LinkColors::ColorMatrix;
        }
        else if (tyepIndex == ParameterTypeIndex::ResourceId)
        {
            color = LinkColors::ColorResource;
        }
        else if (tyepIndex == ParameterTypeIndex::String)
        {
            color = LinkColors::ColorString;
        }
        else if (tyepIndex == ParameterTypeIndex::Int)
        {
            color = LinkColors::ColorInt;
        }
        return color;
    }

    PinVisualState NodeView::pinVisualState(nodes::PortId pinId, bool isInput) const
    {
        if (m_connectionPreview.has_value())
        {
            bool const isPreviewEndpoint =
              (isInput && m_connectionPreview->targetParameterId == pinId) ||
              (!isInput && m_connectionPreview->sourcePortId == pinId);
            if (isPreviewEndpoint)
            {
                return PinVisualState::Highlighted;
            }
        }

        if (!m_modelEditor)
        {
            return PinVisualState::Normal;
        }

        auto const & dragState = m_modelEditor->linkDragState();
        if (!dragState.isDragging || !dragState.hasComputedCompatibility())
        {
            return PinVisualState::Normal;
        }

        if (dragState.sourcePortId == pinId)
        {
            return PinVisualState::Normal;
        }

        bool const isOppositeDirection = (dragState.sourceIsOutput == isInput);
        if (isOppositeDirection)
        {
            if (dragState.isCompatible(static_cast<int64_t>(pinId)))
            {
                return PinVisualState::Highlighted;
            }
            return PinVisualState::Dimmed;
        }

        return PinVisualState::Dimmed;
    }

    ImVec4 NodeView::pinColorForDragState(nodes::PortId pinId,
                                          bool isInput,
                                          std::type_index typeIndex) const
    {
        ImVec4 color = typeToColor(typeIndex);
        return LinkColors::applyPinVisualState(color, pinVisualState(pinId, isInput));
    }

    int NodeView::pushPinButtonStyle(PinVisualState state, ImVec4 baseColor) const
    {
        if (state == PinVisualState::Highlighted)
        {
            ImVec4 const bg = {baseColor.x * 0.3f, baseColor.y * 0.3f, baseColor.z * 0.3f, 0.6f};
            ImVec4 const hover = {baseColor.x * 0.4f, baseColor.y * 0.4f, baseColor.z * 0.4f, 0.8f};
            ImGui::PushStyleColor(ImGuiCol_Button, bg);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hover);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, hover);
            return 3;
        }
        if (state == PinVisualState::Dimmed)
        {
            ImVec4 constexpr dim = {0.15f, 0.15f, 0.15f, 0.15f};
            ImGui::PushStyleColor(ImGuiCol_Button, dim);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, dim);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, dim);
            return 3;
        }
        return 0;
    }

    PinHitboxGeometry NodeView::pinHitboxGeometry(bool isInput) const
    {
        float const menuButtonSize = ImGui::GetFontSize() * 1.5f;
        return makePinHitboxGeometry(ImGui::GetCursorScreenPos(),
                                     ImGui::GetContentRegionAvail().x,
                                     menuButtonSize,
                                     ImGui::GetIO().FontGlobalScale,
                                     isInput);
    }

    void NodeView::drawPinMarker(PinHitboxGeometry const & geometry,
                                 ImVec4 color,
                                 PinVisualState state,
                                 bool isHovered) const
    {
        float const scale = geometry.markerRadius / PIN_MARKER_RADIUS;
        ImVec4 markerColor = LinkColors::applyPinVisualState(color, state);
        if (isHovered && state == PinVisualState::Normal)
        {
            markerColor = LinkColors::highlighted(markerColor);
        }

        ImVec4 haloColor = markerColor;
        float const haloAlpha = state == PinVisualState::Dimmed
                                  ? 0.06f
                                  : (isHovered ? 0.42f
                                               : (state == PinVisualState::Highlighted ? 0.28f : 0.16f));
        haloColor.w *= haloAlpha;

        ImDrawList * drawList = ImGui::GetWindowDrawList();
        drawList->AddCircleFilled(geometry.markerCenter,
                                  geometry.markerRadius + 5.f * scale,
                                  ImGui::GetColorU32(haloColor),
                                  24);

        ImVec4 const backingColor = {0.055f, 0.065f, 0.08f, 0.96f};
        drawList->AddCircleFilled(geometry.markerCenter,
                                  geometry.markerRadius + 1.25f * scale,
                                  ImGui::GetColorU32(backingColor),
                                  24);
        drawList->AddCircle(geometry.markerCenter,
                            geometry.markerRadius + 1.25f * scale,
                            ImGui::GetColorU32(markerColor),
                            24,
                            1.5f * scale);
        drawList->AddCircleFilled(geometry.markerCenter,
                                  std::max(1.f, geometry.markerRadius - 1.25f * scale),
                                  ImGui::GetColorU32(markerColor),
                                  24);
    }

    void NodeView::registerPinHitbox(PinHitboxGeometry const & geometry, bool isInput) const
    {
        ed::PinRect(geometry.hitRectMin, geometry.hitRectMax);
        ed::PinPivotRect(geometry.pivotRectMin, geometry.pivotRectMax);
        ed::PinPivotAlignment(isInput ? ImVec2(0.0f, 0.5f) : ImVec2(1.0f, 0.5f));
    }

    bool NodeView::isPinHovered(nodes::PortId pinId) const
    {
        return ed::GetHoveredPin() == ed::PinId(pinId);
    }

    void NodeView::showPinDragTooltip(nodes::PortId pinId,
                                      std::string const & name,
                                      std::type_index typeIndex,
                                      PinVisualState state) const
    {
        if (state != PinVisualState::Highlighted)
        {
            return;
        }
        if (!isPinHovered(pinId))
        {
            return;
        }
        ImGui::BeginTooltip();
        ImGui::PushStyleColor(ImGuiCol_Text, typeToColor(typeIndex));
        ImGui::Text("%s (%s)", name.c_str(), typeToString(typeIndex).c_str());
        ImGui::PopStyleColor();
        ImGui::EndTooltip();
    }

    ColumnWidths & NodeView::getOrCreateColumnWidths(nodes::NodeId nodeId)
    {
        auto it = m_columnWidths.find(nodeId);
        if (it == std::end(m_columnWidths))
        {
            it = m_columnWidths.insert({nodeId, ColumnWidths{0, 0, 0, 0, 0, 0, 0, 0}}).first;
        }
        return it->second;
    }

    void NodeView::logError(const std::string & message)
    {
        if (m_modelEditor && m_modelEditor->getDocument())
        {
            m_modelEditor->getDocument()->getSharedLogger()->addEvent(
              {message, events::Severity::Error});
        }
        else
        {
            std::cerr << message << std::endl;
        }
    }

    bool NodeView::columnWidthsAreInitialized() const
    {
        return !m_columnWidths.empty();
    }

    void NodeView::clearColumnWidths()
    {
        m_columnWidths.clear();
    }

    nodes::NodeBase * NodeView::findNodeById(nodes::NodeId nodeId) const
    {
        if (!m_currentModel)
        {
            return nullptr;
        }

        // Create a finder class that searches for a node with specific ID
        class NodeFinder : public nodes::Visitor
        {
          public:
            explicit NodeFinder(nodes::NodeId targetId)
                : m_targetId(targetId)
                , m_foundNode(nullptr)
            {
            }

            void visit(nodes::NodeBase & node) override
            {
                if (node.getId() == m_targetId)
                {
                    m_foundNode = &node;
                }
            }

            // Implement all the visit methods from the base visitor class
            void visit(nodes::Begin & node) override
            {
                visit(static_cast<nodes::NodeBase &>(node));
            }
            void visit(nodes::End & node) override
            {
                visit(static_cast<nodes::NodeBase &>(node));
            }
            void visit(nodes::ConstantScalar & node) override
            {
                visit(static_cast<nodes::NodeBase &>(node));
            }
            void visit(nodes::ConstantVector & node) override
            {
                visit(static_cast<nodes::NodeBase &>(node));
            }
            void visit(nodes::ConstantMatrix & node) override
            {
                visit(static_cast<nodes::NodeBase &>(node));
            }
            void visit(nodes::Transformation & node) override
            {
                visit(static_cast<nodes::NodeBase &>(node));
            }
            void visit(nodes::Resource & node) override
            {
                visit(static_cast<nodes::NodeBase &>(node));
            }

            nodes::NodeBase * getFoundNode() const
            {
                return m_foundNode;
            }

          private:
            nodes::NodeId m_targetId;
            nodes::NodeBase * m_foundNode;
        };

        NodeFinder finder(nodeId);
        m_currentModel->visitNodes(finder);
        return finder.getFoundNode();
    }

    void NodeView::updateNodeGroups()
    {
        if (!m_currentModel)
        {
            m_nodeGroups.clear();
            m_nodeGroupsDirty = false;
            return;
        }

        if (!m_nodeGroupsDirty)
        {
            return;
        }
        m_nodeGroupsDirty = false;

        // Clear existing groups
        m_nodeGroups.clear();

        // Collect all nodes with tags
        class TagCollector : public nodes::Visitor
        {
          public:
            std::unordered_map<std::string, std::vector<nodes::NodeId>> tagToNodes;

            void visit(nodes::NodeBase & node) override
            {
                std::string const tag = node.getTag();
                if (!tag.empty())
                {
                    tagToNodes[tag].push_back(node.getId());
                }
            }
        };

        TagCollector collector;
        m_currentModel->visitNodes(collector);

        // Create groups for each tag
        for (auto const & [tag, nodeIds] : collector.tagToNodes)
        {
            if (nodeIds.size() > 1) // Only create groups with multiple nodes
            {
                NodeGroup group;
                group.tag = tag;
                group.nodes = nodeIds;
                group.color = generateGroupColor(tag);
                group.minBound = ImVec2(0, 0);
                group.maxBound = ImVec2(500, 500);

                m_nodeGroups[tag] = std::move(group);
            }
        }
    }

    void NodeView::renderNodeGroups()
    {
        if (m_nodeGroups.empty())
        {
            return;
        }

        // Calculate bounds for all groups
        for (auto & [tag, group] : m_nodeGroups)
        {
            calculateGroupBounds(group);
        }

        // Get mouse position for hover effects (screen space)
        ImVec2 const mousePos = ImGui::GetMousePos();

        // Draw group overlays directly on the window draw list (no node-editor nodes).
        // All group rects are in canvas space; convert to screen space for drawing.
        ImDrawList * drawList = ImGui::GetWindowDrawList();

        for (auto const & [tag, group] : m_nodeGroups)
        {
            // Calculate group rectangle with padding (canvas space)
            ImVec2 canvasMin, canvasMax;
            if (!calculateGroupRect(group, canvasMin, canvasMax))
            {
                continue; // Skip groups with no valid nodes
            }

            // Convert to screen space for drawing
            ImVec2 const screenMin = ed::CanvasToScreen(canvasMin);
            ImVec2 const screenMax = ed::CanvasToScreen(canvasMax);
            ImVec2 const groupSize = ImVec2(screenMax.x - screenMin.x, screenMax.y - screenMin.y);

            // Calculate tag dimensions for positioning
            ImVec2 const tagSize = ImGui::CalcTextSize(tag.c_str());
            constexpr float TAG_PADDING = 20.0f;
            constexpr float HEADER_HEIGHT = 50.0f;
            constexpr float BORDER_WIDTH = 10.0f;

            // Determine if this group's header is hovered for visual feedback (screen space)
            bool const isHeaderHovered =
              (mousePos.y >= screenMin.y && mousePos.y <= screenMin.y + HEADER_HEIGHT &&
               mousePos.x >= screenMin.x && mousePos.x <= screenMax.x);

            // Draw background rectangle with group color (semi-transparent)
            ImVec4 const bgColor = ImVec4(group.color.x, group.color.y, group.color.z, 0.4f);
            ImU32 const bgColorU32 = ImGui::ColorConvertFloat4ToU32(bgColor);
            drawList->AddRectFilled(screenMin, screenMax, bgColorU32, 8.0f);

            // Draw draggable header area with visual feedback
            ImVec4 headerColor =
              isHeaderHovered
                ? ImVec4(group.color.x + 0.2f, group.color.y + 0.2f, group.color.z + 0.2f, 0.8f)
                : ImVec4(group.color.x, group.color.y, group.color.z, 0.6f);
            ImU32 const headerColorU32 = ImGui::ColorConvertFloat4ToU32(headerColor);

            drawList->AddRectFilled(
              screenMin,
              ImVec2(screenMax.x, screenMin.y + HEADER_HEIGHT),
              headerColorU32,
              8.0f,
              ImDrawFlags_RoundCornersTop);

            // Draw draggable border areas with visual feedback
            if (isHeaderHovered)
            {
                ImU32 const borderHighlight = ImGui::ColorConvertFloat4ToU32(
                  ImVec4(group.color.x + 0.3f, group.color.y + 0.3f, group.color.z + 0.3f, 0.7f));

                // Left border
                drawList->AddRectFilled(
                  ImVec2(screenMin.x, screenMin.y + HEADER_HEIGHT),
                  ImVec2(screenMin.x + BORDER_WIDTH, screenMax.y),
                  borderHighlight,
                  0.0f);

                // Right border
                drawList->AddRectFilled(
                  ImVec2(screenMax.x - BORDER_WIDTH, screenMin.y + HEADER_HEIGHT),
                  ImVec2(screenMax.x, screenMax.y),
                  borderHighlight,
                  0.0f);

                // Bottom border
                drawList->AddRectFilled(
                  ImVec2(screenMin.x + BORDER_WIDTH, screenMax.y - BORDER_WIDTH),
                  ImVec2(screenMax.x - BORDER_WIDTH, screenMax.y),
                  borderHighlight,
                  8.0f,
                  ImDrawFlags_RoundCornersBottom);
            }

            // Draw drag handle icon in header
            if (isHeaderHovered)
            {
                ImVec2 const handlePos =
                  ImVec2(screenMax.x - 30.0f, screenMin.y + 15.0f);
                ImU32 const handleColor = IM_COL32(255, 255, 255, 200);

                // Draw simple grip lines
                for (int i = 0; i < 3; ++i)
                {
                    float const y = handlePos.y + i * 6.0f;
                    drawList->AddLine(
                      ImVec2(handlePos.x, y), ImVec2(handlePos.x + 16.0f, y), handleColor, 2.0f);
                }
            }

            // Draw tag label
            ImVec2 const tagScreenPos =
              ImVec2(screenMin.x + TAG_PADDING, screenMin.y + TAG_PADDING);
            ImVec4 const tagBgColor = ImVec4(group.color.x, group.color.y, group.color.z, 0.8f);
            ImU32 const tagBgColorU32 = ImGui::ColorConvertFloat4ToU32(tagBgColor);

            ImVec2 const tagBgMin = ImVec2(tagScreenPos.x - 4.0f, tagScreenPos.y - 2.0f);
            ImVec2 const tagBgMax =
              ImVec2(tagScreenPos.x + tagSize.x + 4.0f, tagScreenPos.y + tagSize.y + 2.0f);
            drawList->AddRectFilled(tagBgMin, tagBgMax, tagBgColorU32, 4.0f);
            drawList->AddText(tagScreenPos, IM_COL32(255, 255, 255, 255), tag.c_str());
        }
    }

    bool NodeView::hasGroup(std::string const & tag) const
    {
        return m_nodeGroups.find(tag) != m_nodeGroups.end();
    }

    bool NodeView::replaceGroupTag(const std::string & oldTag, const std::string & newTag)
    {
        if (!m_currentModel || oldTag.empty() || newTag.empty() || oldTag == newTag)
        {
            return false;
        }

        // Check if the old tag exists
        auto groupIt = m_nodeGroups.find(oldTag);
        if (groupIt == m_nodeGroups.end())
        {
            return false;
        }

        // Update all nodes in the group with the new tag
        for (nodes::NodeId nodeId : groupIt->second.nodes)
        {
            if (auto * node = findNodeById(nodeId))
            {
                node->setTag(newTag);
            }
        }

        // Update the group data structure
        NodeGroup updatedGroup = std::move(groupIt->second);
        updatedGroup.tag = newTag;
        m_nodeGroups.erase(groupIt);
        m_nodeGroups[newTag] = std::move(updatedGroup);

        // Mark model as modified
        if (m_modelEditor)
        {
            m_modelEditor->markModelAsModified();
        }

        m_parameterChanged = true;
        m_modelChanged = true;

        return true;
    }

    void NodeView::calculateGroupBounds(NodeGroup & group)
    {
        if (group.nodes.empty())
        {
            // Set default bounds for empty groups
            group.minBound = ImVec2(0, 0);
            group.maxBound = ImVec2(200, 100);
            return;
        }

        // Use helper function to calculate bounds
        ImVec2 groupMin, groupMax;
        if (calculateGroupRect(group, groupMin, groupMax))
        {
            // Extract the actual node bounds (without padding/header)
            constexpr float PADDING = 20.0f;
            constexpr float HEADER_HEIGHT = 50.0f;
            group.minBound = ImVec2(groupMin.x + PADDING, groupMin.y + PADDING + HEADER_HEIGHT);
            group.maxBound = ImVec2(groupMax.x - PADDING, groupMax.y - PADDING);
        }
        else
        {
            // Set default bounds if no valid nodes found
            group.minBound = ImVec2(0, 0);
            group.maxBound = ImVec2(200, 100);
        }
    }

    ImVec4 NodeView::generateGroupColor(std::string const & tag) const
    {
        // Generate a color based on the hash of the tag for consistency
        std::size_t const hash = std::hash<std::string>{}(tag);

        // Use the hash to generate RGB values
        float const hue = static_cast<float>(hash % 360) / 360.0f;
        float const saturation = 0.7f;
        float const value = 0.8f;

        // Convert HSV to RGB
        auto const hsvToRgb = [](float h, float s, float v) -> ImVec4
        {
            float r, g, b;
            int const i = static_cast<int>(h * 6.0f);
            float const f = h * 6.0f - static_cast<float>(i);
            float const p = v * (1.0f - s);
            float const q = v * (1.0f - f * s);
            float const t = v * (1.0f - (1.0f - f) * s);

            switch (i % 6)
            {
            case 0:
                r = v, g = t, b = p;
                break;
            case 1:
                r = q, g = v, b = p;
                break;
            case 2:
                r = p, g = v, b = t;
                break;
            case 3:
                r = p, g = q, b = v;
                break;
            case 4:
                r = t, g = p, b = v;
                break;
            case 5:
                r = v, g = p, b = q;
                break;
            default:
                r = g = b = 0.0f;
                break;
            }

            return ImVec4(r, g, b, 1.0f);
        };

        return hsvToRgb(hue, saturation, value);
    }

    void NodeView::setUiScale(float scale)
    {
        m_uiScale = scale;
    }

    float NodeView::getUiScale() const
    {
        return m_uiScale;
    }

    const std::unordered_map<std::string, NodeGroup> & NodeView::getNodeGroups() const
    {
        return m_nodeGroups;
    }

    std::vector<nodes::NodeId> NodeView::getNodesInSameGroup(nodes::NodeId nodeId) const
    {
        if (!m_currentModel)
        {
            return {};
        }

        // Find the node to get its tag
        nodes::NodeBase * node = findNodeById(nodeId);
        if (!node)
        {
            return {};
        }

        std::string const nodeTag = node->getTag();
        if (nodeTag.empty())
        {
            return {}; // Node is not in a group
        }

        // Find the group and return all nodes in it
        auto groupIt = m_nodeGroups.find(nodeTag);
        if (groupIt != m_nodeGroups.end())
        {
            return groupIt->second.nodes;
        }

        return {};
    }

    void NodeView::handleGroupDragging()
    {
        if (m_nodeGroups.empty())
        {
            return;
        }

        ImVec2 const mousePos = ImGui::GetMousePos();

        // Check for starting a drag operation
        if (!m_isDraggingGroup && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
        {
            std::string const groupUnderMouse = getGroupUnderMouseHeader(mousePos);
            if (!groupUnderMouse.empty())
            {
                m_isDraggingGroup = true;
                m_draggingGroup = groupUnderMouse;
                m_groupDragStartPos = mousePos;
            }
        }

        // Handle active dragging
        if (m_isDraggingGroup && ImGui::IsMouseDragging(ImGuiMouseButton_Left))
        {
            auto groupIt = m_nodeGroups.find(m_draggingGroup);
            if (groupIt != m_nodeGroups.end())
            {
                ImVec2 const currentMousePos = ImGui::GetMousePos();
                ImVec2 const frameDelta = ImVec2(currentMousePos.x - m_groupDragStartPos.x,
                                                 currentMousePos.y - m_groupDragStartPos.y);

                // Apply delta to all nodes in the group
                m_skipGroupMovement = true;
                for (nodes::NodeId const nodeId : groupIt->second.nodes)
                {
                    ImVec2 const currentPos = ed::GetNodePosition(nodeId);
                    ed::SetNodePosition(
                      nodeId, ImVec2(currentPos.x + frameDelta.x, currentPos.y + frameDelta.y));
                }
                m_skipGroupMovement = false;
                m_groupDragStartPos = currentMousePos;
            }
        }

        // End dragging
        if (m_isDraggingGroup && ImGui::IsMouseReleased(ImGuiMouseButton_Left))
        {
            m_isDraggingGroup = false;
            m_draggingGroup.clear();
        }
    }

    // Helper function to calculate group bounds
    bool
    NodeView::calculateGroupRect(const NodeGroup & group, ImVec2 & minOut, ImVec2 & maxOut) const
    {
        if (group.nodes.empty())
            return false;

        ImVec2 minBound = ImVec2(FLT_MAX, FLT_MAX);
        ImVec2 maxBound = ImVec2(-FLT_MAX, -FLT_MAX);
        bool hasValidNodes = false;

        for (nodes::NodeId const nodeId : group.nodes)
        {
            ImVec2 const nodePos = ed::GetNodePosition(nodeId);
            ImVec2 const nodeSize = ed::GetNodeSize(nodeId);

            if (nodeSize.x <= 0.0f || nodeSize.y <= 0.0f)
                continue;

            hasValidNodes = true;
            minBound.x = std::min(minBound.x, nodePos.x);
            minBound.y = std::min(minBound.y, nodePos.y);
            maxBound.x = std::max(maxBound.x, nodePos.x + nodeSize.x);
            maxBound.y = std::max(maxBound.y, nodePos.y + nodeSize.y);
        }

        if (!hasValidNodes || minBound.x >= maxBound.x || minBound.y >= maxBound.y)
            return false;

        constexpr float PADDING = 20.0f;
        constexpr float HEADER_HEIGHT = 50.0f;

        minOut = ImVec2(minBound.x - PADDING, minBound.y - PADDING - HEADER_HEIGHT);
        maxOut = ImVec2(maxBound.x + PADDING, maxBound.y + PADDING);

        return true;
    }

    std::string NodeView::getGroupUnderMouseHeader(const ImVec2 & mousePos) const
    {
        constexpr float HEADER_HEIGHT = 50.0f;
        constexpr float BORDER_WIDTH = 10.0f;

        for (const auto & [tag, group] : m_nodeGroups)
        {
            ImVec2 canvasMin, canvasMax;
            if (!calculateGroupRect(group, canvasMin, canvasMax))
                continue;

            // Convert canvas-space group rect to screen space for mouse comparison
            ImVec2 const groupMin = ed::CanvasToScreen(canvasMin);
            ImVec2 const groupMax = ed::CanvasToScreen(canvasMax);

            // Check header (top area)
            if (mousePos.y >= groupMin.y && mousePos.y <= groupMin.y + HEADER_HEIGHT &&
                mousePos.x >= groupMin.x && mousePos.x <= groupMax.x)
            {
                return tag;
            }

            // Check borders (left, right, bottom)
            bool inLeftBorder =
              (mousePos.x >= groupMin.x && mousePos.x <= groupMin.x + BORDER_WIDTH &&
               mousePos.y >= groupMin.y + HEADER_HEIGHT && mousePos.y <= groupMax.y);

            bool inRightBorder =
              (mousePos.x >= groupMax.x - BORDER_WIDTH && mousePos.x <= groupMax.x &&
               mousePos.y >= groupMin.y + HEADER_HEIGHT && mousePos.y <= groupMax.y);

            bool inBottomBorder =
              (mousePos.y >= groupMax.y - BORDER_WIDTH && mousePos.y <= groupMax.y &&
               mousePos.x >= groupMin.x + BORDER_WIDTH && mousePos.x <= groupMax.x - BORDER_WIDTH);

            if (inLeftBorder || inRightBorder || inBottomBorder)
            {
                return tag;
            }
        }

        return "";
    }

    bool NodeView::isMouseOverGroupInterior(const ImVec2 & mousePos) const
    {
        constexpr float HEADER_HEIGHT = 50.0f;
        constexpr float BORDER_WIDTH = 10.0f;

        for (const auto & [tag, group] : m_nodeGroups)
        {
            ImVec2 canvasMin, canvasMax;
            if (!calculateGroupRect(group, canvasMin, canvasMax))
                continue;

            // Convert to screen space for mouse comparison
            ImVec2 const groupMin = ed::CanvasToScreen(canvasMin);
            ImVec2 const groupMax = ed::CanvasToScreen(canvasMax);

            // Check interior (excluding header and borders)
            ImVec2 interiorMin(groupMin.x + BORDER_WIDTH, groupMin.y + HEADER_HEIGHT);
            ImVec2 interiorMax(groupMax.x - BORDER_WIDTH, groupMax.y - BORDER_WIDTH);

            if (mousePos.x >= interiorMin.x && mousePos.x <= interiorMax.x &&
                mousePos.y >= interiorMin.y && mousePos.y <= interiorMax.y)
            {
                return true;
            }
        }

        return false;
    }

    std::string NodeView::checkForGroupClick() const
    {
        if (!ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
        {
            return "";
        }

        ImVec2 const mousePos = ImGui::GetMousePos();

        // Check if mouse is over any group (convert canvas to screen space)
        for (const auto & [tag, group] : m_nodeGroups)
        {
            ImVec2 canvasMin, canvasMax;
            if (!calculateGroupRect(group, canvasMin, canvasMax))
                continue;

            ImVec2 const groupMin = ed::CanvasToScreen(canvasMin);
            ImVec2 const groupMax = ed::CanvasToScreen(canvasMax);

            // Check if mouse is within group bounds
            if (mousePos.x >= groupMin.x && mousePos.x <= groupMax.x && mousePos.y >= groupMin.y &&
                mousePos.y <= groupMax.y)
            {
                return tag;
            }
        }

        return "";
    }

    void NodeView::handleGroupClick(const std::string & groupTag)
    {
        if (groupTag.empty() || !m_currentModel)
        {
            return;
        }

        auto groupIt = m_nodeGroups.find(groupTag);
        if (groupIt == m_nodeGroups.end())
        {
            return;
        }

        // Clear current selection
        ed::ClearSelection();

        // Select all nodes in the group
        for (nodes::NodeId nodeId : groupIt->second.nodes)
        {
            ed::SelectNode(nodeId, true);
        }
    }

} // namespace gladius::ui
