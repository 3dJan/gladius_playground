#include "ComponentsObjectView.h"

#include "Document.h"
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
        void logComponentsViewError(SharedDocument const & document, std::string const & message)
        {
            if (document)
            {
                if (auto logger = document->getSharedLogger())
                {
                    logger->addEvent({message, events::Severity::Error});
                }
            }
        }

        Lib3MF::PComponentsObject getComponentsObjectByIndex(Lib3MF::PModel const & model3mf,
                                                             std::size_t targetIndex)
        {
            if (!model3mf)
            {
                return nullptr;
            }
            auto iter = model3mf->GetResources();
            std::size_t index = 0;
            while (iter->MoveNext())
            {
                auto resource = iter->GetCurrent();
                auto componentsObject =
                  std::dynamic_pointer_cast<Lib3MF::CComponentsObject>(resource);
                if (!componentsObject)
                {
                    continue;
                }
                if (index == targetIndex)
                {
                    return componentsObject;
                }
                ++index;
            }
            return nullptr;
        }

        struct ComponentLocation
        {
            std::size_t ownerComponentsObjectIndex = 0;
            Lib3MF_uint32 componentIndex = 0;
        };

        bool componentTransformsEqual(Lib3MF::sTransform const & lhs,
                                      Lib3MF::sTransform const & rhs)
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

        std::optional<ComponentLocation> findComponentLocation(Lib3MF::PModel const & model3mf,
                                                               Lib3MF::PComponent const & target)
        {
            if (!model3mf || !target)
            {
                return std::nullopt;
            }
            auto const targetObjId = target->GetObjectResourceID();
            auto const targetTransform = target->GetTransform();
            auto iter = model3mf->GetResources();
            std::size_t ownerIndex = 0;
            while (iter->MoveNext())
            {
                auto resource = iter->GetCurrent();
                auto componentsObject =
                  std::dynamic_pointer_cast<Lib3MF::CComponentsObject>(resource);
                if (!componentsObject)
                {
                    continue;
                }
                auto const count = componentsObject->GetComponentCount();
                for (Lib3MF_uint32 i = 0; i < count; ++i)
                {
                    auto current = componentsObject->GetComponent(i);
                    if (current && current->GetObjectResourceID() == targetObjId &&
                        componentTransformsEqual(current->GetTransform(), targetTransform))
                    {
                        return ComponentLocation{ownerIndex, i};
                    }
                }
                ++ownerIndex;
            }
            return std::nullopt;
        }

        Lib3MF::PComponent getComponentAt(Lib3MF::PModel const & model3mf,
                                          ComponentLocation const & location)
        {
            auto owner = getComponentsObjectByIndex(model3mf, location.ownerComponentsObjectIndex);
            if (!owner || location.componentIndex >= owner->GetComponentCount())
            {
                return nullptr;
            }
            return owner->GetComponent(location.componentIndex);
        }

        Lib3MF::PObject findDefaultComponentObject(SharedDocument const & document,
                                                   Lib3MF::PModel const & model3mf,
                                                   Lib3MF_uint32 excludeResourceId)
        {
            auto const & resourceManager = document->getGeneratorContext().resourceManager;
            Lib3MF::PObject nonMeshFallback;
            Lib3MF::PObject unloadedMeshFallback;
            auto iter = model3mf->GetResources();
            while (iter->MoveNext())
            {
                auto resource = iter->GetCurrent();
                auto object = std::dynamic_pointer_cast<Lib3MF::CObject>(resource);
                if (!object || object->GetResourceID() == excludeResourceId)
                {
                    continue;
                }
                if (auto meshObject = std::dynamic_pointer_cast<Lib3MF::CMeshObject>(resource);
                    meshObject && meshObject->GetType() == Lib3MF::eObjectType::Model)
                {
                    ResourceKey const meshKey{static_cast<uint32_t>(meshObject->GetModelResourceID()),
                                              ResourceType::Mesh};
                    if (resourceManager.hasResource(meshKey))
                    {
                        return object;
                    }
                    if (!unloadedMeshFallback)
                    {
                        unloadedMeshFallback = object;
                    }
                    continue;
                }
                if (!nonMeshFallback && object->GetType() == Lib3MF::eObjectType::Model)
                {
                    nonMeshFallback = object;
                }
            }
            return nonMeshFallback ? nonMeshFallback : unloadedMeshFallback;
        }

        std::string getComponentsObjectName(const Lib3MF::PComponentsObject & componentsObject)
        {
            try
            {
                std::string name = componentsObject->GetName();
                if (!name.empty())
                {
                    return fmt::format(
                      "{} (ComponentsObject #{})", name, componentsObject->GetResourceID());
                }
                return fmt::format("ComponentsObject #{}", componentsObject->GetResourceID());
            }
            catch (...)
            {
                // Handle errors gracefully
                return fmt::format("ComponentsObject (unknown)");
            }
        }

        std::string getComponentName(const Lib3MF::PComponent & component, int index)
        {
            try
            {
                auto object = component->GetObjectResource();
                if (object)
                {
                    std::string objectName = object->GetName();
                    if (!objectName.empty())
                    {
                        return fmt::format(
                          "Component {} - {} (#{}) ", index, objectName, object->GetResourceID());
                    }
                    return fmt::format("Component {} - Object #{}", index, object->GetResourceID());
                }
                return fmt::format("Component {} (unknown)", index);
            }
            catch (...)
            {
                return fmt::format("Component {} (error)", index);
            }
        }

        bool renderComponentProperties(const Lib3MF::PComponent & component,
                                       std::size_t ownerComponentsObjectIndex,
                                       Lib3MF_uint32 componentIndex,
                                       SharedDocument document,
                                       Lib3MF::PModel model3mf,
                                       int index)
        {
            bool propertiesChanged = false;

            if (ImGui::BeginTable(
                  "ComponentProperties", 2, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg))
            {
                ImGui::TableNextColumn();
                ImGui::TextUnformatted("Object:");
                ImGui::TableNextColumn();
                propertiesChanged |=
                  ComponentsObjectView::renderObjectDropdown(document, model3mf, component);

                // Add Part Number field
                ImGui::TableNextColumn();
                ImGui::TextUnformatted("Part Number:");
                ImGui::TableNextColumn();
                ImGui::PushID(index);
                try
                {
                    auto objectResource = component->GetObjectResource();
                    if (objectResource)
                    {
                        std::string partNumber = objectResource->GetPartNumber();
                        if (ImGui::InputText(
                              "##ComponentPartNumber", &partNumber, ImGuiInputTextFlags_None))
                        {
                            try
                            {
                                document->update3mfModel();
                                auto liveModel = document->get3mfModel();
                                if (auto liveComponent = getComponentAt(
                                      liveModel,
                                      ComponentLocation{ownerComponentsObjectIndex, componentIndex}))
                                {
                                    if (auto liveObject = liveComponent->GetObjectResource())
                                    {
                                        liveObject->SetPartNumber(partNumber);
                                        document->markFileAsChanged();
                                    }
                                }
                            }
                            catch (std::exception const & e)
                            {
                                logComponentsViewError(
                                  document,
                                  fmt::format("Failed to update component part number: {}",
                                              e.what()));
                            }
                        }
                    }
                }
                catch (std::exception const & e)
                {
                    logComponentsViewError(
                      document, fmt::format("Failed to read component part number: {}", e.what()));
                    ImGui::TextUnformatted("(Error retrieving part number)");
                }
                ImGui::PopID();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted("Transform:");
                ImGui::TableNextColumn();
                propertiesChanged |=
                  ComponentsObjectView::renderTransformControls(document, model3mf, component);

                ImGui::EndTable();
            }

            return propertiesChanged;
        }
    }

    bool ComponentsObjectView::render(SharedDocument document) const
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
        // Add "Add Components Object" button
        if (ImGui::Button("Add Components Object"))
        {
            try
            {
                document->update3mfModel();
                model3mf = document->get3mfModel();
                if (model3mf)
                {
                    auto componentsObject = model3mf->AddComponentsObject();

                    // Set a default name if needed
                    componentsObject->SetName("New Components Object");

                    document->markFileAsChanged();
                    document->updateDocumentFrom3mfModel();
                    propertiesChanged = true;
                }
            }
            catch (std::exception const & e)
            {
                logComponentsViewError(
                  document, fmt::format("Failed to add components object: {}", e.what()));
            }
        }
        ImGui::Unindent();

        ImGuiTreeNodeFlags const baseFlags = ImGuiTreeNodeFlags_OpenOnArrow |
                                             ImGuiTreeNodeFlags_OpenOnDoubleClick |
                                             ImGuiTreeNodeFlags_SpanAvailWidth;

        // Re-fetch live model in case "Add Components Object" replaced m_3mfmodel above.
        model3mf = document->get3mfModel();
        if (!model3mf)
        {
            return propertiesChanged;
        }

        // Iterate through all resources to find ComponentsObjects
        try
        {
            auto resourceIterator = model3mf->GetResources();
            std::size_t componentsObjectIndex = 0;
            while (resourceIterator->MoveNext())
            {
                auto resource = resourceIterator->GetCurrent();
                auto componentsObject =
                  std::dynamic_pointer_cast<Lib3MF::CComponentsObject>(resource);
                if (!componentsObject)
                {
                    continue;
                }

                auto const currentComponentsObjectIndex = componentsObjectIndex++;
                std::string componentsObjectName = getComponentsObjectName(componentsObject);
                bool modelReplaced = false;

                ImGui::PushID(static_cast<int>(currentComponentsObjectIndex));
                ImGui::BeginGroup();
                if (ImGui::TreeNodeEx(componentsObjectName.c_str(), baseFlags))
                {
                    // Delete button
                    if (ImGui::Button("Delete"))
                    {
                        try
                        {
                            document->update3mfModel();
                            auto liveModel = document->get3mfModel();
                            auto liveComponentsObject =
                              getComponentsObjectByIndex(liveModel, currentComponentsObjectIndex);
                            if (liveModel && liveComponentsObject)
                            {
                                auto const liveComponentsObjectId =
                                  liveComponentsObject->GetResourceID();
                                bool canDelete = true;
                                auto buildItemIterator = liveModel->GetBuildItems();
                                while (buildItemIterator->MoveNext())
                                {
                                    auto buildItem = buildItemIterator->GetCurrent();
                                    auto objectResource = buildItem->GetObjectResource();
                                    if (objectResource &&
                                        objectResource->GetResourceID() == liveComponentsObjectId)
                                    {
                                        canDelete = false;
                                        break;
                                    }
                                }
                                if (canDelete)
                                {
                                    liveModel->RemoveResource(liveComponentsObject.get());
                                    document->markFileAsChanged();
                                    document->updateDocumentFrom3mfModel();
                                    propertiesChanged = true;
                                }
                                else
                                {
                                    logComponentsViewError(
                                      document,
                                      fmt::format(
                                        "Cannot delete ComponentsObject #{}: still referenced by a "
                                        "build item.",
                                        liveComponentsObjectId));
                                }
                            }
                            modelReplaced = true;
                        }
                        catch (std::exception const & e)
                        {
                            logComponentsViewError(
                              document,
                              fmt::format("Failed to delete components object: {}", e.what()));
                        }
                    }

                    if (!modelReplaced)
                    {
                        // Part number
                        try
                        {
                            std::string partNumber = componentsObject->GetPartNumber();
                            ImGui::Text("Part Number:");
                            ImGui::SameLine();
                            if (ImGui::InputText(
                                  "##PartNumber", &partNumber, ImGuiInputTextFlags_None))
                            {
                                try
                                {
                                    document->update3mfModel();
                                    auto liveModel = document->get3mfModel();
                                    if (auto liveComponentsObject = getComponentsObjectByIndex(
                                          liveModel, currentComponentsObjectIndex))
                                    {
                                        liveComponentsObject->SetPartNumber(partNumber);
                                        document->markFileAsChanged();
                                    }
                                    modelReplaced = true;
                                }
                                catch (std::exception const & e)
                                {
                                    logComponentsViewError(
                                      document,
                                      fmt::format("Failed to update part number: {}", e.what()));
                                }
                            }
                        }
                        catch (std::exception const & e)
                        {
                            logComponentsViewError(
                              document, fmt::format("Failed to read part number: {}", e.what()));
                        }
                    }

                    if (!modelReplaced)
                    {
                        // Add a new component button
                        if (ImGui::Button("Add Component"))
                        {
                            try
                            {
                                document->update3mfModel();
                                auto liveModel = document->get3mfModel();
                                auto liveComponentsObject = getComponentsObjectByIndex(
                                  liveModel, currentComponentsObjectIndex);
                                if (liveModel && liveComponentsObject)
                                {
                                    Lib3MF::PObject defaultObject = findDefaultComponentObject(
                                      document, liveModel, liveComponentsObject->GetResourceID());
                                    if (defaultObject)
                                    {
                                        Lib3MF::sTransform transform = {};
                                        io::setTransformToIdentity(transform);

                                        liveComponentsObject->AddComponent(defaultObject.get(),
                                                                           transform);

                                        document->markFileAsChanged();
                                        document->updateDocumentFrom3mfModel();
                                        propertiesChanged = true;
                                    }
                                    else
                                    {
                                        logComponentsViewError(
                                          document,
                                          "No object available to add as a component.");
                                    }
                                }
                                modelReplaced = true;
                            }
                            catch (std::exception const & e)
                            {
                                logComponentsViewError(
                                  document, fmt::format("Failed to add component: {}", e.what()));
                            }
                        }
                    }

                    if (!modelReplaced)
                    {
                        // List all components
                        try
                        {
                            Lib3MF_uint32 componentCount = componentsObject->GetComponentCount();
                            for (Lib3MF_uint32 i = 0; i < componentCount; i++)
                            {
                                auto component = componentsObject->GetComponent(i);

                                std::string componentName =
                                  getComponentName(component, static_cast<int>(i));

                                ImGui::PushID(fmt::format("Component_{}", i).c_str());

                                if (ImGui::TreeNodeEx(componentName.c_str(), baseFlags))
                                {
                                    bool currentPropertiesChanged =
                                      renderComponentProperties(component,
                                                                currentComponentsObjectIndex,
                                                                i,
                                                                document,
                                                                model3mf,
                                                                static_cast<int>(i));
                                    propertiesChanged =
                                      propertiesChanged || currentPropertiesChanged;

                                    ImGui::TreePop();
                                }

                                ImGui::PopID();
                            }
                        }
                        catch (std::exception const & e)
                        {
                            logComponentsViewError(
                              document, fmt::format("Failed to render components: {}", e.what()));
                        }
                    }

                    ImGui::TreePop();
                }
                ImGui::EndGroup();
                ImGui::PopID();
                frameOverlay(ImVec4(1.0f, 0.8f, 0.8f, 0.2f),
                             "Components\n\n"
                             "Components are reusable parts that make up your 3D models.\n"
                             "They can be combined to create complex objects and assemblies.");

                if (modelReplaced)
                {
                    break;
                }
            }
        }
        catch (std::exception const & e)
        {
            logComponentsViewError(
              document, fmt::format("Failed to render components objects: {}", e.what()));
        }

        return propertiesChanged;
    }

    bool ComponentsObjectView::renderObjectDropdown(SharedDocument document,
                                                    Lib3MF::PModel model3mf,
                                                    Lib3MF::PComponent component)
    {
        bool propertiesChanged = false;

        ImGui::PushID("ObjectDropdown");

        Lib3MF::PObject currentObject;
        try
        {
            currentObject = component->GetObjectResource();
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
                if (!object)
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
                        document->update3mfModel();

                        // Get current transform
                        Lib3MF::sTransform transform = component->GetTransform();

                        // Create a new component with the selected object and same transform
                        // (There's no direct way to change a component's object reference)
                        // This would need to remove the old component and add a new one
                        // which is complex without direct library support

                        document->markFileAsChanged();
                        document->updateDocumentFrom3mfModel();
                        propertiesChanged = true;
                    }
                    catch (...)
                    {
                        // Handle errors silently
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

    bool ComponentsObjectView::renderTransformControls(SharedDocument document,
                                                       Lib3MF::PModel model3mf,
                                                       Lib3MF::PComponent component)
    {
        bool propertiesChanged = false;

        ImGui::PushID("TransformControls");

        try
        {
            Lib3MF::sTransform transform = component->GetTransform();

            // Create a 4x3 matrix UI for editing
            if (ImGui::BeginTable("TransformMatrix", 3, ImGuiTableFlags_Borders))
            {
                for (int i = 0; i < 4; i++)
                {
                    ImGui::TableNextRow();
                    for (int j = 0; j < 3; j++)
                    {
                        ImGui::TableNextColumn();
                        float value = transform.m_Fields[i][j];
                        ImGui::PushID(i * 4 + j);
                        if (ImGui::InputFloat("##", &value, 0.0f, 0.0f, "%.3f"))
                        {
                            auto const location = findComponentLocation(model3mf, component);
                            document->update3mfModel();
                            auto liveModel = document->get3mfModel();
                            if (liveModel && location.has_value())
                            {
                                if (auto liveComponent = getComponentAt(liveModel, *location))
                                {
                                    transform.m_Fields[i][j] = value;
                                    liveComponent->SetTransform(transform);
                                    document->markFileAsChanged();
                                    document->updateDocumentFrom3mfModel();
                                    propertiesChanged = true;
                                }
                            }
                        }
                        ImGui::PopID();
                    }
                }
                ImGui::EndTable();
            }

            // Add buttons for common transformations
            if (ImGui::Button("Reset to Identity"))
            {
                try
                {
                    auto const location = findComponentLocation(model3mf, component);
                    document->update3mfModel();
                    auto liveModel = document->get3mfModel();
                    if (liveModel && location.has_value())
                    {
                        if (auto liveComponent = getComponentAt(liveModel, *location))
                        {
                            io::setTransformToIdentity(transform);
                            liveComponent->SetTransform(transform);
                            document->markFileAsChanged();
                            document->updateDocumentFrom3mfModel();
                            propertiesChanged = true;
                        }
                    }
                }
                catch (std::exception const & e)
                {
                    logComponentsViewError(
                      document, fmt::format("Failed to reset component transform: {}", e.what()));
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
