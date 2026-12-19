#include "SceneTreeView.h"

#include "ResourceManager.h"
#include "imgui.h"
#include "imgui_stdlib.h"
#include "io/3mf/ResourceIdUtil.h"
#include "io/3mf/SceneWiringHelpers.h"
#include "io/3mf/VolumeDataTranslucency.h"
#include "nodes/ModelUtils.h"

#include <IconsFontAwesome5.h>
#include <fmt/format.h>

#include <array>
#include <string>
#include <vector>

namespace gladius::ui
{
    namespace
    {
        void logSceneTreeError(SharedDocument const & document, std::string const & message)
        {
            if (document)
            {
                if (auto logger = document->getSharedLogger())
                {
                    logger->addEvent({message, events::Severity::Error});
                }
            }
        }

        struct FunctionChoice
        {
            std::size_t ordinalIndex = 0;
            std::string displayName;
            std::string defaultChannel;
            std::vector<std::string> channels;
            ResourceId modelResourceId = 0;
        };

        enum class FunctionChoiceFilter
        {
            LevelSet,
            Color,
            ScalarProperty
        };

        std::vector<std::string> collectVectorOutputChannelNames(nodes::Model & model)
        {
            std::vector<std::string> names;
            auto * endNode = model.getEndNode();
            if (!endNode)
            {
                return names;
            }
            for (auto const & [name, param] : endNode->parameter())
            {
                if (param.getTypeIndex() == nodes::ParameterTypeIndex::Float3)
                {
                    names.push_back(name);
                }
            }
            std::sort(names.begin(), names.end());
            return names;
        }

        std::string pickPreferredName(std::vector<std::string> const & names,
                                      std::initializer_list<char const *> preferred,
                                      std::string const & fallback)
        {
            if (names.empty())
            {
                return fallback;
            }
            for (char const * candidate : preferred)
            {
                if (std::find(names.begin(), names.end(), candidate) != names.end())
                {
                    return candidate;
                }
            }
            return names.front();
        }

        std::vector<FunctionChoice> collectFunctionChoices(SharedDocument const & document,
                                                           Lib3MF::PModel const & model3mf,
                                                           FunctionChoiceFilter filter)
        {
            std::vector<FunctionChoice> choices;
            if (!document || !model3mf || !document->getAssembly())
            {
                return choices;
            }

            auto iter = model3mf->GetResources();
            std::size_t ordinal = 0;
            while (iter->MoveNext())
            {
                auto res = iter->GetCurrent();
                auto func = std::dynamic_pointer_cast<Lib3MF::CFunction>(res);
                if (!func)
                {
                    continue;
                }
                auto const currentOrdinal = ordinal++;

                auto const resId =
                  io::uniqueResourceIdToResourceId(model3mf, func->GetResourceID());
                auto model = document->getAssembly()->findModel(resId);
                if (!model)
                {
                    continue;
                }

                std::vector<std::string> channels;
                std::string defaultChannel = "shape";
                if (filter == FunctionChoiceFilter::LevelSet)
                {
                    if (!nodes::isQualifiedForLevelset(*model))
                    {
                        continue;
                    }
                    channels = nodes::collectScalarOutputChannelNames(*model);
                    defaultChannel = pickPreferredName(channels, {"shape", "result"}, "shape");
                }
                else if (filter == FunctionChoiceFilter::Color)
                {
                    if (!nodes::isQualifiedForVolumeColor(*model))
                    {
                        continue;
                    }
                    channels = collectVectorOutputChannelNames(*model);
                    defaultChannel = pickPreferredName(channels, {"color"}, "color");
                }
                else
                {
                    if (!nodes::isQualifiedForScalarPropertyChannel(*model))
                    {
                        continue;
                    }
                    channels = nodes::collectScalarOutputChannelNames(*model);
                    defaultChannel =
                      pickPreferredName(channels, {"translucency", "shape", "result"}, "shape");
                }

                std::string name = func->GetDisplayName();
                if (name.empty())
                {
                    name = model->getDisplayName().value_or(
                      fmt::format("Function #{}", func->GetModelResourceID()));
                }

                choices.push_back(FunctionChoice{currentOrdinal,
                                                 std::move(name),
                                                 std::move(defaultChannel),
                                                 std::move(channels),
                                                 func->GetModelResourceID()});
            }
            return choices;
        }

        Lib3MF::PComponent resolveComponentByTarget(Lib3MF::PModel const & model3mf,
                                                    PreviewRenderTarget const & target)
        {
            if (!model3mf || target.kind != PreviewRenderTarget::Kind::Component ||
                target.componentPath.empty())
            {
                return nullptr;
            }
            auto buildItem = io::getBuildItemByIndex(model3mf, target.buildItemIndex);
            if (!buildItem)
            {
                return nullptr;
            }
            auto currentObj = buildItem->GetObjectResource();
            Lib3MF::PComponent lastComponent;
            for (std::size_t step : target.componentPath)
            {
                if (!currentObj || !currentObj->IsComponentsObject())
                {
                    return nullptr;
                }
                auto compObj = model3mf->GetComponentsObjectByID(currentObj->GetUniqueResourceID());
                if (!compObj || step >= compObj->GetComponentCount())
                {
                    return nullptr;
                }
                lastComponent = compObj->GetComponent(static_cast<Lib3MF_uint32>(step));
                if (!lastComponent)
                {
                    return nullptr;
                }
                currentObj = lastComponent->GetObjectResource();
            }
            return lastComponent;
        }

        Lib3MF::PFunction getFunctionByOrdinal(Lib3MF::PModel const & model3mf,
                                               std::size_t targetOrdinal)
        {
            if (!model3mf)
            {
                return nullptr;
            }
            auto iter = model3mf->GetResources();
            std::size_t ordinal = 0;
            while (iter->MoveNext())
            {
                auto res = iter->GetCurrent();
                auto func = std::dynamic_pointer_cast<Lib3MF::CFunction>(res);
                if (!func)
                {
                    continue;
                }
                if (ordinal == targetOrdinal)
                {
                    return func;
                }
                ++ordinal;
            }
            return nullptr;
        }

        std::vector<std::pair<std::size_t, std::string>>
        collectLoadedMeshChoices(SharedDocument const & document, Lib3MF::PModel const & model3mf)
        {
            std::vector<std::pair<std::size_t, std::string>> choices;
            if (!document || !model3mf)
            {
                return choices;
            }
            auto const & resMan = document->getGeneratorContext().resourceManager;
            auto iter = model3mf->GetResources();
            std::size_t ordinal = 0;
            while (iter->MoveNext())
            {
                auto res = iter->GetCurrent();
                auto mesh = std::dynamic_pointer_cast<Lib3MF::CMeshObject>(res);
                if (!mesh)
                {
                    continue;
                }
                auto const currentOrdinal = ordinal++;
                ResourceKey const key{static_cast<uint32_t>(mesh->GetModelResourceID()),
                                      ResourceType::Mesh};
                if (!resMan.hasResource(key))
                {
                    continue;
                }
                choices.emplace_back(
                  currentOrdinal, io::formatObjectDisplayName(mesh, "Mesh"));
            }
            return choices;
        }

        Lib3MF::PMeshObject getMeshByOrdinal(Lib3MF::PModel const & model3mf,
                                             std::size_t targetOrdinal)
        {
            if (!model3mf)
            {
                return nullptr;
            }
            auto iter = model3mf->GetResources();
            std::size_t ordinal = 0;
            while (iter->MoveNext())
            {
                auto res = iter->GetCurrent();
                auto mesh = std::dynamic_pointer_cast<Lib3MF::CMeshObject>(res);
                if (!mesh)
                {
                    continue;
                }
                if (ordinal == targetOrdinal)
                {
                    return mesh;
                }
                ++ordinal;
            }
            return nullptr;
        }
    } // namespace

    bool SceneTreeView::render(SharedDocument document)
    {
        if (!document || !document->get3mfModel())
        {
            return false;
        }

        bool modified = false;
        ImGui::PushID("SceneTreeView");

        ImGuiTreeNodeFlags const sectionFlags =
          ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_OpenOnDoubleClick |
          ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_DefaultOpen;

        if (ImGui::TreeNodeEx("Parts & Assemblies", sectionFlags))
        {
            modified |= renderToolbar(document);
            modified |= renderTreeRows(document);
            if (m_selectedTarget.has_value())
            {
                modified |= renderInspector(document);
            }
            ImGui::TreePop();
        }

        ImGui::PopID();
        return modified;
    }

    bool SceneTreeView::renderToolbar(SharedDocument const & document)
    {
        bool modified = false;

        if (ImGui::Button(reinterpret_cast<char const *>(ICON_FA_PLUS " Add Part")))
        {
            ImGui::OpenPopup("AddPartPopup");
        }
        modified |= renderAddPartPopup(document);

        if (m_multiSelectedBuildItems.size() >= 2)
        {
            ImGui::SameLine();
            if (ImGui::Button(reinterpret_cast<char const *>(ICON_FA_OBJECT_GROUP " Group")))
            {
                try
                {
                    std::vector<std::size_t> indices(m_multiSelectedBuildItems.begin(),
                                                     m_multiSelectedBuildItems.end());
                    document->update3mfModel();
                    auto liveModel = document->get3mfModel();
                    if (auto assembly = io::groupBuildItemsIntoAssembly(liveModel, indices))
                    {
                        (void) assembly;
                        m_multiSelectedBuildItems.clear();
                        m_selectedTarget.reset();
                        document->markFileAsChanged();
                        document->updateDocumentFrom3mfModel();
                        modified = true;
                    }
                }
                catch (std::exception const & e)
                {
                    logSceneTreeError(document,
                                      fmt::format("Failed to group parts: {}", e.what()));
                }
            }
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("Group selected parts into a reusable Assembly");
            }
        }

        auto const activeTarget = document->getPreviewRenderTarget();
        if (!activeTarget.isFullDocument() || document->hasHiddenPreviewTargets())
        {
            ImGui::SameLine();
            if (ImGui::SmallButton(reinterpret_cast<char const *>(ICON_FA_EYE " Show All")))
            {
                document->showAllPreviewTargets();
                if (m_previewTargetChangedCallback)
                {
                    m_previewTargetChangedCallback();
                }
            }
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("Show all parts and assemblies in Preview");
            }
        }

        return modified;
    }

    bool SceneTreeView::renderAddPartPopup(SharedDocument const & document)
    {
        bool modified = false;
        if (!ImGui::BeginPopup("AddPartPopup"))
        {
            return false;
        }

        auto model3mf = document->get3mfModel();
        if (ImGui::BeginMenu("From Function..."))
        {
            auto const choices =
              collectFunctionChoices(document, model3mf, FunctionChoiceFilter::LevelSet);
            if (choices.empty())
            {
                ImGui::TextDisabled("No functions with only 'pos' input and scalar output");
            }
            for (auto const & choice : choices)
            {
                auto addFromChannel = [&](std::string const & channelName)
                {
                    try
                    {
                        document->update3mfModel();
                        auto liveModel = document->get3mfModel();
                        if (auto liveFunc = getFunctionByOrdinal(liveModel, choice.ordinalIndex))
                        {
                            auto const result = io::addPartFromFunction(
                              liveModel,
                              liveFunc,
                              {-50.0f, -50.0f, -50.0f},
                              {50.0f, 50.0f, 50.0f},
                              document->getSharedLogger(),
                              channelName);
                            if (result.success)
                            {
                                document->markFileAsChanged();
                                document->updateDocumentFrom3mfModel();
                                modified = true;
                            }
                            else
                            {
                                logSceneTreeError(
                                  document,
                                  fmt::format("Failed to add part from function: {}", result.error));
                            }
                        }
                    }
                    catch (std::exception const & e)
                    {
                        logSceneTreeError(
                          document,
                          fmt::format("Failed to add part from function: {}", e.what()));
                    }
                };

                if (choice.channels.size() <= 1)
                {
                    std::string const label = fmt::format(
                      "{} ({})##func_{}", choice.displayName, choice.defaultChannel, choice.ordinalIndex);
                    if (ImGui::MenuItem(label.c_str()))
                    {
                        addFromChannel(choice.defaultChannel);
                    }
                }
                else
                {
                    std::string const menuLabel =
                      fmt::format("{}##func_menu_{}", choice.displayName, choice.ordinalIndex);
                    if (ImGui::BeginMenu(menuLabel.c_str()))
                    {
                        for (auto const & channelName : choice.channels)
                        {
                            if (ImGui::MenuItem(channelName.c_str()))
                            {
                                addFromChannel(channelName);
                            }
                        }
                        ImGui::EndMenu();
                    }
                }
            }
            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("From Mesh..."))
        {
            auto const meshes = collectLoadedMeshChoices(document, model3mf);
            if (meshes.empty())
            {
                ImGui::TextDisabled("No loaded meshes available");
            }
            for (auto const & [ordinal, label] : meshes)
            {
                std::string const itemLabel = fmt::format("{}##mesh_{}", label, ordinal);
                if (ImGui::MenuItem(itemLabel.c_str()))
                {
                    try
                    {
                        document->update3mfModel();
                        auto liveModel = document->get3mfModel();
                        if (auto liveMesh = getMeshByOrdinal(liveModel, ordinal))
                        {
                            if (io::addPartFromMesh(liveModel, liveMesh))
                            {
                                document->markFileAsChanged();
                                document->updateDocumentFrom3mfModel();
                                modified = true;
                            }
                        }
                    }
                    catch (std::exception const & e)
                    {
                        logSceneTreeError(
                          document, fmt::format("Failed to add mesh part: {}", e.what()));
                    }
                }
            }
            ImGui::EndMenu();
        }

        ImGui::Separator();
        if (ImGui::MenuItem("Empty Assembly"))
        {
            try
            {
                document->update3mfModel();
                auto liveModel = document->get3mfModel();
                if (auto assembly = io::addEmptyAssembly(liveModel, "New Assembly"))
                {
                    Lib3MF::sTransform identity{};
                    io::setTransformToIdentity(identity);
                    liveModel->AddBuildItem(assembly.get(), identity);
                    document->markFileAsChanged();
                    document->updateDocumentFrom3mfModel();
                    modified = true;
                }
            }
            catch (std::exception const & e)
            {
                logSceneTreeError(
                  document, fmt::format("Failed to add empty assembly: {}", e.what()));
            }
        }

        ImGui::EndPopup();
        return modified;
    }

    bool SceneTreeView::renderTreeRows(SharedDocument const & document)
    {
        auto const options = document->getPreviewRenderTargetOptions();

        if (options.size() <= 1)
        {
            ImGui::TextDisabled("No parts placed yet. Click '+ Add Part' to begin.");
            return false;
        }

        bool modified = false;
        for (std::size_t i = 1; i < options.size(); ++i)
        {
            auto const & option = options[i];
            ImGui::PushID(static_cast<int>(i));

            bool const isHidden = document->isPreviewTargetHidden(option.target);
            char const * eyeIcon =
              reinterpret_cast<char const *>(isHidden ? ICON_FA_EYE_SLASH : ICON_FA_EYE);
            if (ImGui::SmallButton(eyeIcon))
            {
                document->setPreviewTargetHidden(option.target, !isHidden);
                if (m_previewTargetChangedCallback)
                {
                    m_previewTargetChangedCallback();
                }
            }
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip(isHidden ? "Show this item in Preview"
                                           : "Hide this item in Preview");
            }

            ImGui::SameLine();
            if (option.depth > 0)
            {
                ImGui::Indent(static_cast<float>(option.depth) * 14.0f);
            }

            bool const isSelected =
              m_selectedTarget.has_value() && m_selectedTarget->matchesSelection(option.target);
            bool const isMultiSelected =
              option.target.kind == PreviewRenderTarget::Kind::BuildItem &&
              m_multiSelectedBuildItems.count(option.target.buildItemIndex) != 0u;

            char const * typeIcon =
              reinterpret_cast<char const *>(option.isLeaf ? ICON_FA_CUBE : ICON_FA_LAYER_GROUP);
            std::string const rowLabel = fmt::format("{} {}", typeIcon, option.label);

            if (isHidden)
            {
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 0.45f);
            }
            if (ImGui::Selectable(rowLabel.c_str(), isSelected || isMultiSelected))
            {
                if (ImGui::GetIO().KeyCtrl &&
                    option.target.kind == PreviewRenderTarget::Kind::BuildItem)
                {
                    auto const idx = option.target.buildItemIndex;
                    if (m_multiSelectedBuildItems.count(idx) != 0u)
                    {
                        m_multiSelectedBuildItems.erase(idx);
                    }
                    else
                    {
                        m_multiSelectedBuildItems.insert(idx);
                    }
                }
                else
                {
                    m_multiSelectedBuildItems.clear();
                    if (option.target.kind == PreviewRenderTarget::Kind::BuildItem)
                    {
                        m_multiSelectedBuildItems.insert(option.target.buildItemIndex);
                    }
                    m_selectedTarget = option.target;
                }
            }
            if (isHidden)
            {
                ImGui::PopStyleVar();
            }

            if (ImGui::BeginPopupContextItem("SceneRowContext"))
            {
                if (ImGui::MenuItem(isHidden ? "Show in Preview" : "Hide in Preview"))
                {
                    document->setPreviewTargetHidden(option.target, !isHidden);
                    if (m_previewTargetChangedCallback)
                    {
                        m_previewTargetChangedCallback();
                    }
                }
                if (ImGui::MenuItem("Solo in Preview"))
                {
                    document->setPreviewRenderTarget(option.target);
                    if (m_previewTargetChangedCallback)
                    {
                        m_previewTargetChangedCallback();
                    }
                }
                if (option.target.kind == PreviewRenderTarget::Kind::BuildItem)
                {
                    ImGui::Separator();
                    if (ImGui::MenuItem("Duplicate"))
                    {
                        document->update3mfModel();
                        auto liveModel = document->get3mfModel();
                        if (io::duplicateBuildItem(liveModel, option.target.buildItemIndex))
                        {
                            document->markFileAsChanged();
                            document->updateDocumentFrom3mfModel();
                            modified = true;
                        }
                    }
                    if (ImGui::MenuItem("Delete"))
                    {
                        document->update3mfModel();
                        auto liveModel = document->get3mfModel();
                        if (io::deleteBuildItem(liveModel, option.target.buildItemIndex))
                        {
                            m_selectedTarget.reset();
                            m_multiSelectedBuildItems.clear();
                            document->markFileAsChanged();
                            document->updateDocumentFrom3mfModel();
                            modified = true;
                        }
                    }
                }
                ImGui::EndPopup();
            }

            if (option.depth > 0)
            {
                ImGui::Unindent(static_cast<float>(option.depth) * 14.0f);
            }
            ImGui::PopID();
        }

        return modified;
    }

    bool SceneTreeView::renderInspector(SharedDocument const & document)
    {
        if (!m_selectedTarget.has_value())
        {
            return false;
        }

        auto model3mf = document->get3mfModel();
        if (!model3mf)
        {
            return false;
        }

        bool modified = false;
        ImGui::Separator();
        ImGui::TextUnformatted("Inspector");

        if (m_selectedTarget->kind == PreviewRenderTarget::Kind::Component)
        {
            auto const targetCopy = *m_selectedTarget;
            auto component = resolveComponentByTarget(model3mf, targetCopy);
            if (!component)
            {
                m_selectedTarget.reset();
                return false;
            }
            auto childObj = component->GetObjectResource();
            if (ImGui::BeginTable("ComponentInspectorTable",
                                  2,
                                  ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg))
            {
                ImGui::TableSetupColumn("Property", ImGuiTableColumnFlags_WidthFixed, 92.0f);
                ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch);

                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted("Component");
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(io::formatObjectDisplayName(childObj, "Component").c_str());

                auto transform = component->GetTransform();
                std::array<float, 3> pos{transform.m_Fields[3][0],
                                         transform.m_Fields[3][1],
                                         transform.m_Fields[3][2]};
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted("Position");
                ImGui::TableNextColumn();
                ImGui::SetNextItemWidth(-FLT_MIN);
                if (ImGui::DragFloat3("##CompPos", pos.data(), 0.5f, -10000.0f, 10000.0f, "%.2f"))
                {
                    try
                    {
                        document->update3mfModel();
                        auto liveModel = document->get3mfModel();
                        if (auto liveComp = resolveComponentByTarget(liveModel, targetCopy))
                        {
                            auto liveTransform = liveComp->GetTransform();
                            liveTransform.m_Fields[3][0] = pos[0];
                            liveTransform.m_Fields[3][1] = pos[1];
                            liveTransform.m_Fields[3][2] = pos[2];
                            liveComp->SetTransform(liveTransform);
                            document->markFileAsChanged();
                            document->updateDocumentFrom3mfModel();
                            modified = true;
                        }
                    }
                    catch (std::exception const & e)
                    {
                        logSceneTreeError(
                          document, fmt::format("Failed to move component: {}", e.what()));
                    }
                }

                ImGui::EndTable();
            }
            return modified;
        }

        if (m_selectedTarget->kind != PreviewRenderTarget::Kind::BuildItem)
        {
            return false;
        }

        auto const buildItemIndex = m_selectedTarget->buildItemIndex;
        auto buildItem = io::getBuildItemByIndex(model3mf, buildItemIndex);
        if (!buildItem)
        {
            m_selectedTarget.reset();
            return false;
        }

        auto objectRes = buildItem->GetObjectResource();
        if (!objectRes)
        {
            return false;
        }

        if (ImGui::BeginTable(
              "PartInspectorTable", 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg))
        {
            ImGui::TableSetupColumn("Property", ImGuiTableColumnFlags_WidthFixed, 92.0f);
            ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch);

            // Name
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted("Name");
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-FLT_MIN);
            std::string name = objectRes->GetName();
            if (ImGui::InputText("##PartName", &name, ImGuiInputTextFlags_EnterReturnsTrue))
            {
                try
                {
                    document->update3mfModel();
                    auto liveModel = document->get3mfModel();
                    if (auto liveItem = io::getBuildItemByIndex(liveModel, buildItemIndex))
                    {
                        if (auto liveObj = liveItem->GetObjectResource())
                        {
                            liveObj->SetName(name);
                            document->markFileAsChanged();
                            document->updateDocumentFrom3mfModel();
                            modified = true;
                        }
                    }
                }
                catch (std::exception const & e)
                {
                    logSceneTreeError(document, fmt::format("Failed to rename part: {}", e.what()));
                }
            }

            // Position (X, Y, Z)
            if (auto posOpt = io::getBuildItemPosition(model3mf, buildItemIndex))
            {
                std::array<float, 3> pos = *posOpt;
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted("Position");
                ImGui::TableNextColumn();
                ImGui::SetNextItemWidth(-FLT_MIN);
                if (ImGui::DragFloat3("##PartPos", pos.data(), 0.5f, -10000.0f, 10000.0f, "%.2f"))
                {
                    try
                    {
                        document->update3mfModel();
                        auto liveModel = document->get3mfModel();
                        if (io::setBuildItemPosition(liveModel, buildItemIndex, pos))
                        {
                            document->markFileAsChanged();
                            document->updateDocumentFrom3mfModel();
                            modified = true;
                        }
                    }
                    catch (std::exception const & e)
                    {
                        logSceneTreeError(document,
                                          fmt::format("Failed to move part: {}", e.what()));
                    }
                }
            }

            // LevelSet Shape Function & Output Channel
            if (objectRes->IsLevelSetObject())
            {
                auto levelSet = model3mf->GetLevelSetByID(objectRes->GetUniqueResourceID());
                if (levelSet)
                {
                    auto const shapeChoices =
                      collectFunctionChoices(document, model3mf, FunctionChoiceFilter::LevelSet);
                    auto currentFunc = levelSet->GetFunction();
                    std::string currentFuncName =
                      currentFunc ? currentFunc->GetDisplayName() : "None";
                    if (currentFunc && currentFuncName.empty())
                    {
                        currentFuncName =
                          fmt::format("Function #{}", currentFunc->GetModelResourceID());
                    }

                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted("Shape");
                    ImGui::TableNextColumn();
                    ImGui::SetNextItemWidth(-FLT_MIN);
                    if (ImGui::BeginCombo("##ShapeFunc", currentFuncName.c_str()))
                    {
                        for (auto const & choice : shapeChoices)
                        {
                            bool const isCurrent =
                              currentFunc &&
                              currentFunc->GetModelResourceID() == choice.modelResourceId;
                            std::string const label =
                              fmt::format("{}##shape_{}", choice.displayName, choice.ordinalIndex);
                            if (ImGui::Selectable(label.c_str(), isCurrent))
                            {
                                document->update3mfModel();
                                auto liveModel = document->get3mfModel();
                                if (auto liveItem =
                                      io::getBuildItemByIndex(liveModel, buildItemIndex))
                                {
                                    auto liveObj = liveItem->GetObjectResource();
                                    if (liveObj && liveObj->IsLevelSetObject())
                                    {
                                        auto liveLs =
                                          liveModel->GetLevelSetByID(liveObj->GetUniqueResourceID());
                                        auto liveFn =
                                          getFunctionByOrdinal(liveModel, choice.ordinalIndex);
                                        if (liveLs && liveFn)
                                        {
                                            liveLs->SetFunction(liveFn);
                                            liveLs->SetChannelName(choice.defaultChannel);
                                            document->markFileAsChanged();
                                            document->updateDocumentFrom3mfModel();
                                            modified = true;
                                        }
                                    }
                                }
                            }
                        }
                        ImGui::EndCombo();
                    }

                    std::string currentChannel = levelSet->GetChannelName();
                    std::vector<std::string> availableChannels;
                    for (auto const & choice : shapeChoices)
                    {
                        if (currentFunc &&
                            currentFunc->GetModelResourceID() == choice.modelResourceId)
                        {
                            availableChannels = choice.channels;
                            break;
                        }
                    }

                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted("Channel");
                    ImGui::TableNextColumn();
                    ImGui::SetNextItemWidth(-FLT_MIN);
                    if (ImGui::BeginCombo("##ShapeChannel", currentChannel.c_str()))
                    {
                        for (auto const & ch : availableChannels)
                        {
                            if (ImGui::Selectable(ch.c_str(), ch == currentChannel))
                            {
                                document->update3mfModel();
                                auto liveModel = document->get3mfModel();
                                if (auto liveItem =
                                      io::getBuildItemByIndex(liveModel, buildItemIndex))
                                {
                                    auto liveObj = liveItem->GetObjectResource();
                                    if (liveObj && liveObj->IsLevelSetObject())
                                    {
                                        if (auto liveLs = liveModel->GetLevelSetByID(
                                              liveObj->GetUniqueResourceID()))
                                        {
                                            liveLs->SetChannelName(ch);
                                            document->markFileAsChanged();
                                            document->updateDocumentFrom3mfModel();
                                            modified = true;
                                        }
                                    }
                                }
                            }
                        }
                        ImGui::EndCombo();
                    }
                }
            }

            // Color & Translucency (for mesh / level-set parts)
            if (objectRes->IsMeshObject() || objectRes->IsLevelSetObject())
            {
                auto const colorChoices =
                  collectFunctionChoices(document, model3mf, FunctionChoiceFilter::Color);
                auto volumeData = io::getObjectVolumeData(model3mf, objectRes);
                std::string currentColor = "None";
                if (volumeData)
                {
                    try
                    {
                        if (auto color = volumeData->GetColor())
                        {
                            auto const funcId = color->GetFunctionResourceID();
                            if (auto fn = io::findFunctionResource(model3mf, funcId))
                            {
                                currentColor = fn->GetDisplayName();
                            }
                            if (currentColor.empty() || currentColor == "None")
                            {
                                currentColor = fmt::format("Function #{}", funcId);
                            }
                            auto const ch = color->GetChannelName();
                            if (!ch.empty())
                            {
                                currentColor += "." + ch;
                            }
                        }
                    }
                    catch (...)
                    {
                    }
                }

                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted("Color");
                ImGui::TableNextColumn();
                ImGui::SetNextItemWidth(-FLT_MIN);
                if (ImGui::BeginCombo("##PartColor", currentColor.c_str()))
                {
                    if (ImGui::Selectable("None", currentColor == "None"))
                    {
                        document->update3mfModel();
                        auto liveModel = document->get3mfModel();
                        if (auto liveItem = io::getBuildItemByIndex(liveModel, buildItemIndex))
                        {
                            if (io::removeColorFunction(liveModel, liveItem->GetObjectResource()))
                            {
                                document->markFileAsChanged();
                                document->updateDocumentFrom3mfModel();
                                modified = true;
                            }
                        }
                    }
                    for (auto const & choice : colorChoices)
                    {
                        for (auto const & ch : choice.channels)
                        {
                            std::string const display =
                              choice.channels.size() > 1
                                ? fmt::format("{}.{}", choice.displayName, ch)
                                : choice.displayName;
                            std::string const label =
                              fmt::format("{}##color_{}_{}", display, choice.ordinalIndex, ch);
                            if (ImGui::Selectable(label.c_str(), false))
                            {
                                document->update3mfModel();
                                auto liveModel = document->get3mfModel();
                                if (auto liveItem =
                                      io::getBuildItemByIndex(liveModel, buildItemIndex))
                                {
                                    if (auto liveFunc =
                                          getFunctionByOrdinal(liveModel, choice.ordinalIndex))
                                    {
                                        if (io::attachColorFunction(liveModel,
                                                                    liveItem->GetObjectResource(),
                                                                    liveFunc,
                                                                    ch))
                                        {
                                            document->markFileAsChanged();
                                            document->updateDocumentFrom3mfModel();
                                            modified = true;
                                        }
                                    }
                                }
                            }
                        }
                    }
                    ImGui::EndCombo();
                }

                auto const scalarChoices =
                  collectFunctionChoices(document, model3mf, FunctionChoiceFilter::ScalarProperty);
                std::string currentTranslucency = "None";
                if (volumeData)
                {
                    if (auto prop = io::findTranslucencyProperty(volumeData))
                    {
                        try
                        {
                            auto const funcId = prop->GetFunctionResourceID();
                            if (auto fn = io::findFunctionResource(model3mf, funcId))
                            {
                                currentTranslucency = fn->GetDisplayName();
                            }
                            if (currentTranslucency.empty() || currentTranslucency == "None")
                            {
                                currentTranslucency = fmt::format("Function #{}", funcId);
                            }
                            auto const ch = prop->GetChannelName();
                            if (!ch.empty())
                            {
                                currentTranslucency += "." + ch;
                            }
                        }
                        catch (...)
                        {
                        }
                    }
                }

                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted("Translucency");
                ImGui::TableNextColumn();
                ImGui::SetNextItemWidth(-FLT_MIN);
                if (ImGui::BeginCombo("##PartTrans", currentTranslucency.c_str()))
                {
                    if (ImGui::Selectable("None", currentTranslucency == "None"))
                    {
                        document->update3mfModel();
                        auto liveModel = document->get3mfModel();
                        if (auto liveItem = io::getBuildItemByIndex(liveModel, buildItemIndex))
                        {
                            if (io::removeTranslucencyFunction(liveModel,
                                                               liveItem->GetObjectResource()))
                            {
                                document->markFileAsChanged();
                                document->updateDocumentFrom3mfModel();
                                modified = true;
                            }
                        }
                    }
                    for (auto const & choice : scalarChoices)
                    {
                        for (auto const & ch : choice.channels)
                        {
                            std::string const display =
                              choice.channels.size() > 1
                                ? fmt::format("{}.{}", choice.displayName, ch)
                                : choice.displayName;
                            std::string const label =
                              fmt::format("{}##trans_{}_{}", display, choice.ordinalIndex, ch);
                            if (ImGui::Selectable(label.c_str(), false))
                            {
                                document->update3mfModel();
                                auto liveModel = document->get3mfModel();
                                if (auto liveItem =
                                      io::getBuildItemByIndex(liveModel, buildItemIndex))
                                {
                                    if (auto liveFunc =
                                          getFunctionByOrdinal(liveModel, choice.ordinalIndex))
                                    {
                                        if (io::attachTranslucencyFunction(
                                              liveModel,
                                              liveItem->GetObjectResource(),
                                              liveFunc,
                                              ch))
                                        {
                                            document->markFileAsChanged();
                                            document->updateDocumentFrom3mfModel();
                                            modified = true;
                                        }
                                    }
                                }
                            }
                        }
                    }
                    ImGui::EndCombo();
                }
            }

            ImGui::EndTable();
        }

        // Duplicate / Delete
        if (ImGui::Button(reinterpret_cast<char const *>(ICON_FA_COPY " Duplicate")))
        {
            document->update3mfModel();
            auto liveModel = document->get3mfModel();
            if (io::duplicateBuildItem(liveModel, buildItemIndex))
            {
                document->markFileAsChanged();
                document->updateDocumentFrom3mfModel();
                modified = true;
            }
        }
        ImGui::SameLine();
        if (ImGui::Button(reinterpret_cast<char const *>(ICON_FA_TRASH " Delete")))
        {
            document->update3mfModel();
            auto liveModel = document->get3mfModel();
            if (io::deleteBuildItem(liveModel, buildItemIndex))
            {
                m_selectedTarget.reset();
                m_multiSelectedBuildItems.clear();
                document->markFileAsChanged();
                document->updateDocumentFrom3mfModel();
                modified = true;
            }
        }

        return modified;
    }
} // namespace gladius::ui
