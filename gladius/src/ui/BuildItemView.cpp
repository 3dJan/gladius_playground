#include "BuildItemView.h"

#include "Document.h"
#include "MeshResource.h"
#include "ResourceManager.h"
#include "Widgets.h"
#include "imgui.h"
#include <imgui_stdlib.h>
#include <io/3mf/ResourceIdUtil.h>
#include <nodes/ModelUtils.h>

namespace gladius::ui
{
    namespace
    {
        void logViewError(SharedDocument const & document, std::string const & message)
        {
            if (document)
            {
                if (auto logger = document->getSharedLogger())
                {
                    logger->addEvent({message, events::Severity::Error});
                }
            }
        }

        bool transformsEqual(Lib3MF::sTransform const & lhs, Lib3MF::sTransform const & rhs)
        {
            for (int row = 0; row < 4; ++row)
            {
                for (int col = 0; col < 3; ++col)
                {
                    if (lhs.m_Fields[row][col] != rhs.m_Fields[row][col])
                    {
                        return false;
                    }
                }
            }
            return true;
        }

        std::optional<std::size_t> findBuildItemIndex(Lib3MF::PModel const & model3mf,
                                                      Lib3MF::PBuildItem const & target)
        {
            if (!model3mf || !target)
            {
                return std::nullopt;
            }
            auto const targetObjId = target->GetObjectResourceID();
            auto const targetPartNumber = target->GetPartNumber();
            auto const targetTransform = target->GetObjectTransform();
            auto iter = model3mf->GetBuildItems();
            std::size_t index = 0;
            while (iter->MoveNext())
            {
                auto current = iter->GetCurrent();
                if (current && current->GetObjectResourceID() == targetObjId &&
                    current->GetPartNumber() == targetPartNumber &&
                    transformsEqual(current->GetObjectTransform(), targetTransform))
                {
                    return index;
                }
                ++index;
            }
            return std::nullopt;
        }

        Lib3MF::PBuildItem getBuildItemByIndex(Lib3MF::PModel const & model3mf,
                                               std::size_t targetIndex)
        {
            if (!model3mf)
            {
                return nullptr;
            }
            auto iter = model3mf->GetBuildItems();
            std::size_t index = 0;
            while (iter->MoveNext())
            {
                if (index == targetIndex)
                {
                    return iter->GetCurrent();
                }
                ++index;
            }
            return nullptr;
        }

        Lib3MF::PObject findDefaultBuildItemObject(SharedDocument const & document,
                                                   Lib3MF::PModel const & model3mf)
        {
            auto const & resourceManager = document->getGeneratorContext().resourceManager;
            Lib3MF::PObject nonMeshFallback;
            Lib3MF::PObject unloadedMeshFallback;
            auto resourceIterator = model3mf->GetResources();
            while (resourceIterator->MoveNext())
            {
                auto resource = resourceIterator->GetCurrent();
                if (auto meshObject = std::dynamic_pointer_cast<Lib3MF::CMeshObject>(resource);
                    meshObject && meshObject->GetType() == Lib3MF::eObjectType::Model)
                {
                    ResourceKey const meshKey{static_cast<uint32_t>(meshObject->GetModelResourceID()),
                                              ResourceType::Mesh};
                    if (resourceManager.hasResource(meshKey))
                    {
                        return std::static_pointer_cast<Lib3MF::CObject>(meshObject);
                    }
                    if (!unloadedMeshFallback)
                    {
                        unloadedMeshFallback = std::static_pointer_cast<Lib3MF::CObject>(meshObject);
                    }
                    continue;
                }
                if (!nonMeshFallback)
                {
                    if (auto object = std::dynamic_pointer_cast<Lib3MF::CObject>(resource);
                        object && object->GetType() == Lib3MF::eObjectType::Model)
                    {
                        nonMeshFallback = object;
                    }
                }
            }
            return nonMeshFallback ? nonMeshFallback : unloadedMeshFallback;
        }

        Lib3MF::PObject findObjectByResourceId(Lib3MF::PModel const & model3mf,
                                               Lib3MF_uint32 resourceId)
        {
            auto resourceIterator = model3mf->GetResources();
            while (resourceIterator->MoveNext())
            {
                auto resource = resourceIterator->GetCurrent();
                if (auto object = std::dynamic_pointer_cast<Lib3MF::CObject>(resource);
                    object && object->GetResourceID() == resourceId)
                {
                    return object;
                }
            }
            return nullptr;
        }

        std::string getBuildItemName(const Lib3MF::PBuildItem & buildItem)
        {
            try
            {
                // Get object resource
                auto object = buildItem->GetObjectResource();
                if (object)
                {
                    // Try to get part name
                    std::string partName = object->GetName();
                    std::string partNumber = buildItem->GetPartNumber();
                    if (!partName.empty())
                    {
                        return fmt::format(
                          "{} (BuildItem #{})", partName, buildItem->GetObjectResourceID());
                    }
                }
                return fmt::format("BuildItem #{}", buildItem->GetObjectResourceID());
            }
            catch (...)
            {
                // Handle errors gracefully
                return fmt::format("BuildItem (unknown)");
            }
        }

        bool renderBuildItemProperties(const Lib3MF::PBuildItem & buildItem,
                                       std::size_t buildItemIndex,
                                       SharedDocument document,
                                       Lib3MF::PModel model3mf)
        {
            bool propertiesChanged = false;

            if (ImGui::BeginTable(
                  "BuildItemProperties", 2, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg))
            {
                ImGui::TableNextColumn();
                ImGui::TextUnformatted("Object:");
                ImGui::TableNextColumn();
                propertiesChanged |=
                  BuildItemView::renderObjectDropdown(document, model3mf, buildItem);

                ImGui::TableNextColumn();
                ImGui::TextUnformatted("Transform:");
                ImGui::TableNextColumn();
                propertiesChanged |=
                  BuildItemView::renderTransformControls(document, model3mf, buildItem);

                // Part number
                ImGui::TableNextColumn();
                ImGui::TextUnformatted("Part Number:");
                ImGui::TableNextColumn();
                try
                {
                    auto object = buildItem->GetObjectResource();
                    if (object)
                    {
                        std::string partNumber = buildItem->GetPartNumber();
                        if (ImGui::InputText("##PartNumber", &partNumber, ImGuiInputTextFlags_None))
                        {
                            try
                            {
                                document->update3mfModel();
                                auto liveModel = document->get3mfModel();
                                if (auto liveBuildItem =
                                      getBuildItemByIndex(liveModel, buildItemIndex))
                                {
                                    liveBuildItem->SetPartNumber(partNumber);
                                    document->markFileAsChanged();
                                }
                            }
                            catch (std::exception const & e)
                            {
                                logViewError(
                                  document,
                                  fmt::format("Failed to update build item part number: {}",
                                              e.what()));
                            }
                        }
                    }
                }
                catch (std::exception const & e)
                {
                    logViewError(
                      document, fmt::format("Failed to read build item part number: {}", e.what()));
                }

                ImGui::EndTable();
            }

            return propertiesChanged;
        }
    }

    bool BuildItemView::render(SharedDocument document) const
    {
        if (!document)
        {
            return false;
        }

        auto model3mf = document->get3mfModel();
        if (!model3mf)
        {
            return false;
        }

        bool propertiesChanged = false;

        ImGui::Indent();
        // Add "Add Build Item" button
        if (ImGui::Button("Add Build Item"))
        {
            try
            {
                document->update3mfModel();
                model3mf = document->get3mfModel();
                if (model3mf)
                {
                    Lib3MF::sTransform transform{};
                    io::setTransformToIdentity(transform);

                    Lib3MF::PObject targetObject = findDefaultBuildItemObject(document, model3mf);
                    if (!targetObject)
                    {
                        auto minimalObject = model3mf->AddMeshObject();
                        targetObject = std::static_pointer_cast<Lib3MF::CObject>(minimalObject);
                    }

                    model3mf->AddBuildItem(targetObject, transform);
                    document->markFileAsChanged();
                    document->updateDocumentFrom3mfModel();
                    propertiesChanged = true;
                }
            }
            catch (std::exception const & e)
            {
                logViewError(document, fmt::format("Failed to add build item: {}", e.what()));
            }
        }

        ImGui::Unindent();

        ImGuiTreeNodeFlags const baseFlags = ImGuiTreeNodeFlags_OpenOnArrow |
                                             ImGuiTreeNodeFlags_OpenOnDoubleClick |
                                             ImGuiTreeNodeFlags_SpanAvailWidth;

        // Re-fetch live model in case "Add Build Item" replaced m_3mfmodel above.
        model3mf = document->get3mfModel();
        if (!model3mf)
        {
            return propertiesChanged;
        }

        // Iterate through build items
        try
        {
            auto buildItemIterator = model3mf->GetBuildItems();
            std::size_t buildItemIndex = 0;
            while (buildItemIterator->MoveNext())
            {
                auto buildItem = buildItemIterator->GetCurrent();
                if (!buildItem)
                {
                    ++buildItemIndex;
                    continue;
                }

                std::string buildItemName = getBuildItemName(buildItem);
                ImGui::PushID(static_cast<int>(buildItemIndex));

                ImGui::BeginGroup();
                if (ImGui::TreeNodeEx(buildItemName.c_str(), baseFlags))
                {
                    // Delete button
                    if (ImGui::Button("Delete"))
                    {
                        try
                        {
                            document->update3mfModel();
                            auto liveModel = document->get3mfModel();
                            if (auto liveBuildItem =
                                  getBuildItemByIndex(liveModel, buildItemIndex))
                            {
                                liveModel->RemoveBuildItem(liveBuildItem);
                                document->markFileAsChanged();
                                document->updateDocumentFrom3mfModel();
                                propertiesChanged = true;
                            }
                            ImGui::TreePop();
                            ImGui::EndGroup();
                            ImGui::PopID();
                            frameOverlay(
                              ImVec4(1.0f, 1.0f, 1.0f, 0.2f),
                              "Build Item Properties\n\n"
                              "Each build item can be positioned, rotated, and scaled.\n"
                              "Changes here affect how your model appears in the final print.");
                            break; // Iterator is invalidated after removal/model replacement
                        }
                        catch (std::exception const & e)
                        {
                            logViewError(document,
                                         fmt::format("Failed to delete build item: {}", e.what()));
                        }
                    }

                    bool currentPropertiesChanged =
                      renderBuildItemProperties(buildItem, buildItemIndex, document, model3mf);
                    propertiesChanged = propertiesChanged || currentPropertiesChanged;
                    ImGui::TreePop();
                }
                ImGui::EndGroup();
                ImGui::PopID();
                frameOverlay(ImVec4(1.0f, 1.0f, 1.0f, 0.2f),
                             "Build Item\n\n"
                             "Items in this section represent objects that will be printed.\n"
                             "Each one has a position, rotation, and references a 3D model.");
                ++buildItemIndex;
            }
        }
        catch (std::exception const & e)
        {
            logViewError(document, fmt::format("Failed to render build items: {}", e.what()));
        }

        return propertiesChanged;
    }

    bool BuildItemView::renderObjectDropdown(SharedDocument document,
                                             Lib3MF::PModel model3mf,
                                             Lib3MF::PBuildItem buildItem)
    {
        bool propertiesChanged = false;

        ImGui::PushID("ObjectDropdown");

        Lib3MF::PObject currentObject;
        try
        {
            currentObject = buildItem->GetObjectResource();
        }
        catch (...)
        {
            // Handle errors silently
        }

        std::string currentObjectName =
          currentObject ? fmt::format("Object #{}", currentObject->GetResourceID())
                        : "Please select";

        if (ImGui::BeginCombo("", currentObjectName.c_str()))
        {
            auto resourceIterator = model3mf->GetResources();
            while (resourceIterator->MoveNext())
            {
                auto resource = resourceIterator->GetCurrent();
                Lib3MF::PObject object = std::dynamic_pointer_cast<Lib3MF::CObject>(resource);
                if (!object || object->GetType() != Lib3MF::eObjectType::Model)
                {
                    continue;
                }

                std::string objectName = object->GetName();
                std::string displayName =
                  objectName.empty() ? fmt::format("Object #{}", object->GetResourceID())
                                     : fmt::format("{} (#{})", objectName, object->GetResourceID());

                bool isSelected =
                  (currentObject && currentObject->GetResourceID() == object->GetResourceID());
                if (ImGui::Selectable(displayName.c_str(), isSelected))
                {
                    try
                    {
                        auto const selectedObjectId = object->GetResourceID();
                        auto const buildItemIndex = findBuildItemIndex(model3mf, buildItem);

                        Lib3MF::sTransform transform{};
                        try
                        {
                            transform = buildItem->GetObjectTransform();
                        }
                        catch (...)
                        {
                            io::setTransformToIdentity(transform);
                        }

                        document->update3mfModel();
                        auto liveModel = document->get3mfModel();
                        auto liveObject =
                          liveModel ? findObjectByResourceId(liveModel, selectedObjectId) : nullptr;
                        auto liveBuildItem =
                          (liveModel && buildItemIndex.has_value())
                            ? getBuildItemByIndex(liveModel, *buildItemIndex)
                            : nullptr;
                        if (liveModel && liveObject && liveBuildItem)
                        {
                            liveModel->RemoveBuildItem(liveBuildItem);
                            liveModel->AddBuildItem(liveObject, transform);

                            document->markFileAsChanged();
                            document->updateDocumentFrom3mfModel();
                            propertiesChanged = true;
                        }
                    }
                    catch (std::exception const & e)
                    {
                        logViewError(
                          document, fmt::format("Failed to change build item object: {}", e.what()));
                    }
                }

                if (isSelected)
                {
                    ImGui::SetItemDefaultFocus();
                }
            }

            ImGui::EndCombo();
        }

        ImGui::PopID();

        return propertiesChanged;
    }

    bool BuildItemView::renderTransformControls(SharedDocument document,
                                                Lib3MF::PModel model3mf,
                                                Lib3MF::PBuildItem buildItem)
    {
        bool propertiesChanged = false;

        ImGui::PushID("TransformControls");

        try
        {
            Lib3MF::sTransform transform = buildItem->GetObjectTransform();

            // Create a 4x3 matrix UI for editing
            if (ImGui::BeginTable("TransformMatrix", 3, ImGuiTableFlags_Borders))
            {
                for (int i = 0; i < 4; i++)
                {
                    ImGui::TableNextRow();
                    for (int j = 0; j < 3; j++)
                    {
                        ImGui::TableNextColumn();

                        char label[32];
                        snprintf(label, sizeof(label), "##M%d%d", i, j);

                        float value = transform.m_Fields[i][j];
                        if (ImGui::InputFloat(label, &value, 0.0f, 0.0f, "%.3f"))
                        {
                            try
                            {
                                auto const buildItemIndex = findBuildItemIndex(model3mf, buildItem);
                                document->update3mfModel();
                                auto liveModel = document->get3mfModel();
                                if (liveModel && buildItemIndex.has_value())
                                {
                                    if (auto liveBuildItem =
                                          getBuildItemByIndex(liveModel, *buildItemIndex))
                                    {
                                        transform.m_Fields[i][j] = value;
                                        liveBuildItem->SetObjectTransform(transform);
                                        document->markFileAsChanged();
                                        document->updateDocumentFrom3mfModel();
                                        propertiesChanged = true;
                                    }
                                }
                            }
                            catch (std::exception const & e)
                            {
                                logViewError(
                                  document,
                                  fmt::format("Failed to update build item transform: {}",
                                              e.what()));
                            }
                        }
                    }
                }
                ImGui::EndTable();
            }

            // Add buttons for common transformations
            if (ImGui::Button("Reset to Identity"))
            {
                try
                {
                    auto const buildItemIndex = findBuildItemIndex(model3mf, buildItem);
                    document->update3mfModel();
                    auto liveModel = document->get3mfModel();
                    if (liveModel && buildItemIndex.has_value())
                    {
                        if (auto liveBuildItem = getBuildItemByIndex(liveModel, *buildItemIndex))
                        {
                            io::setTransformToIdentity(transform);
                            liveBuildItem->SetObjectTransform(transform);
                            document->markFileAsChanged();
                            document->updateDocumentFrom3mfModel();
                            propertiesChanged = true;
                        }
                    }
                }
                catch (std::exception const & e)
                {
                    logViewError(
                      document,
                      fmt::format("Failed to reset build item transform: {}", e.what()));
                }
            }
        }
        catch (...)
        {
            ImGui::TextUnformatted("Error: Unable to access transform");
        }

        ImGui::PopID();

        return propertiesChanged;
    }
}