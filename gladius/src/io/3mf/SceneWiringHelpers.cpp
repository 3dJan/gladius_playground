#include "SceneWiringHelpers.h"

#include "ResourceIdUtil.h"
#include "VolumeDataTranslucency.h"

#include <fmt/format.h>

#include <algorithm>
#include <set>

namespace gladius::io
{
    namespace
    {
        Lib3MF::sTransform makeTranslationTransform(std::array<float, 3> const & translation)
        {
            Lib3MF::sTransform transform{};
            setTransformToIdentity(transform);
            transform.m_Fields[3][0] = translation[0];
            transform.m_Fields[3][1] = translation[1];
            transform.m_Fields[3][2] = translation[2];
            return transform;
        }
    } // namespace

    VolumetricScaffoldResult addPartFromFunction(Lib3MF::PModel const & model,
                                                 Lib3MF::PFunction const & function,
                                                 std::array<float, 3> const & minPoint,
                                                 std::array<float, 3> const & maxPoint,
                                                 events::SharedLogger const & logger,
                                                 std::string const & channel)
    {
        return createVolumetricOutputChain(model, function, minPoint, maxPoint, logger, channel);
    }

    Lib3MF::PBuildItem addPartFromMesh(Lib3MF::PModel const & model,
                                       Lib3MF::PMeshObject const & meshObject,
                                       std::array<float, 3> const & translation)
    {
        if (!model || !meshObject)
        {
            return nullptr;
        }
        auto const transform = makeTranslationTransform(translation);
        return model->AddBuildItem(meshObject.get(), transform);
    }

    Lib3MF::PComponentsObject addEmptyAssembly(Lib3MF::PModel const & model,
                                               std::string const & name)
    {
        if (!model)
        {
            return nullptr;
        }
        auto componentsObject = model->AddComponentsObject();
        componentsObject->SetName(name);
        return componentsObject;
    }

    Lib3MF::PComponentsObject groupBuildItemsIntoAssembly(
      Lib3MF::PModel const & model,
      std::vector<std::size_t> const & buildItemIndices,
      std::string const & name)
    {
        if (!model || buildItemIndices.empty())
        {
            return nullptr;
        }

        std::set<std::size_t> const wanted(buildItemIndices.begin(), buildItemIndices.end());
        std::vector<Lib3MF::PBuildItem> matchedItems;

        auto iter = model->GetBuildItems();
        std::size_t index = 0;
        while (iter->MoveNext())
        {
            if (wanted.count(index) != 0u)
            {
                if (auto item = iter->GetCurrent())
                {
                    matchedItems.push_back(item);
                }
            }
            ++index;
        }

        if (matchedItems.empty())
        {
            return nullptr;
        }

        auto assembly = model->AddComponentsObject();
        assembly->SetName(name);

        for (auto const & item : matchedItems)
        {
            auto objectResource = item->GetObjectResource();
            if (!objectResource)
            {
                continue;
            }
            assembly->AddComponent(objectResource.get(), item->GetObjectTransform());
        }

        if (assembly->GetComponentCount() == 0u)
        {
            model->RemoveResource(assembly.get());
            return nullptr;
        }

        for (auto const & item : matchedItems)
        {
            model->RemoveBuildItem(item.get());
        }

        Lib3MF::sTransform identity{};
        setTransformToIdentity(identity);
        model->AddBuildItem(assembly.get(), identity);
        return assembly;
    }

    Lib3MF::PBuildItem getBuildItemByIndex(Lib3MF::PModel const & model, std::size_t targetIndex)
    {
        if (!model)
        {
            return nullptr;
        }
        auto iter = model->GetBuildItems();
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

    std::optional<std::array<float, 3>> getBuildItemPosition(Lib3MF::PModel const & model,
                                                             std::size_t buildItemIndex)
    {
        auto item = getBuildItemByIndex(model, buildItemIndex);
        if (!item)
        {
            return std::nullopt;
        }
        auto const transform = item->GetObjectTransform();
        return std::array<float, 3>{transform.m_Fields[3][0],
                                    transform.m_Fields[3][1],
                                    transform.m_Fields[3][2]};
    }

    bool setBuildItemPosition(Lib3MF::PModel const & model,
                              std::size_t buildItemIndex,
                              std::array<float, 3> const & position)
    {
        auto item = getBuildItemByIndex(model, buildItemIndex);
        if (!item)
        {
            return false;
        }
        auto transform = item->GetObjectTransform();
        transform.m_Fields[3][0] = position[0];
        transform.m_Fields[3][1] = position[1];
        transform.m_Fields[3][2] = position[2];
        item->SetObjectTransform(transform);
        return true;
    }

    Lib3MF::PBuildItem duplicateBuildItem(Lib3MF::PModel const & model,
                                          std::size_t buildItemIndex,
                                          std::array<float, 3> const & offset)
    {
        auto item = getBuildItemByIndex(model, buildItemIndex);
        if (!item)
        {
            return nullptr;
        }
        auto objectResource = item->GetObjectResource();
        if (!objectResource)
        {
            return nullptr;
        }
        auto transform = item->GetObjectTransform();
        transform.m_Fields[3][0] += offset[0];
        transform.m_Fields[3][1] += offset[1];
        transform.m_Fields[3][2] += offset[2];
        return model->AddBuildItem(objectResource.get(), transform);
    }

    bool deleteBuildItem(Lib3MF::PModel const & model, std::size_t buildItemIndex)
    {
        auto item = getBuildItemByIndex(model, buildItemIndex);
        if (!item)
        {
            return false;
        }
        model->RemoveBuildItem(item.get());
        return true;
    }

    Lib3MF::PVolumeData getObjectVolumeData(Lib3MF::PModel const & model,
                                            Lib3MF::PObject const & object)
    {
        if (!model || !object)
        {
            return nullptr;
        }
        try
        {
            if (object->IsMeshObject())
            {
                auto mesh = model->GetMeshObjectByID(object->GetUniqueResourceID());
                return mesh ? mesh->GetVolumeData() : nullptr;
            }
            if (object->IsLevelSetObject())
            {
                auto levelSet = model->GetLevelSetByID(object->GetUniqueResourceID());
                return levelSet ? levelSet->GetVolumeData() : nullptr;
            }
        }
        catch (...)
        {
            return nullptr;
        }
        return nullptr;
    }

    Lib3MF::PVolumeData ensureVolumeData(Lib3MF::PModel const & model,
                                         Lib3MF::PObject const & object)
    {
        if (!model || !object)
        {
            return nullptr;
        }
        if (auto existing = getObjectVolumeData(model, object))
        {
            return existing;
        }

        if (object->IsMeshObject())
        {
            auto mesh = model->GetMeshObjectByID(object->GetUniqueResourceID());
            if (!mesh)
            {
                return nullptr;
            }
            auto volumeData = model->AddVolumeData();
            mesh->SetVolumeData(volumeData);
            return volumeData;
        }

        if (object->IsLevelSetObject())
        {
            auto levelSet = model->GetLevelSetByID(object->GetUniqueResourceID());
            if (!levelSet)
            {
                return nullptr;
            }
            auto volumeData = model->AddVolumeData();
            levelSet->SetVolumeData(volumeData);
            return volumeData;
        }

        return nullptr;
    }

    bool attachColorFunction(Lib3MF::PModel const & model,
                             Lib3MF::PObject const & object,
                             Lib3MF::PFunction const & function,
                             std::string const & channelName)
    {
        if (!model || !object || !function)
        {
            return false;
        }
        auto volumeData = ensureVolumeData(model, object);
        if (!volumeData)
        {
            return false;
        }
        Lib3MF::sTransform identity{};
        setTransformToIdentity(identity);
        auto color = volumeData->CreateNewColor(function);
        if (!color)
        {
            return false;
        }
        color->SetTransform(identity);
        color->SetChannelName(channelName);
        return true;
    }

    bool removeColorFunction(Lib3MF::PModel const & model, Lib3MF::PObject const & object)
    {
        auto volumeData = getObjectVolumeData(model, object);
        if (!volumeData)
        {
            return false;
        }
        try
        {
            if (volumeData->GetColor())
            {
                volumeData->RemoveColor();
                return true;
            }
        }
        catch (...)
        {
            return false;
        }
        return false;
    }

    bool attachTranslucencyFunction(Lib3MF::PModel const & model,
                                    Lib3MF::PObject const & object,
                                    Lib3MF::PFunction const & function,
                                    std::string const & channelName)
    {
        if (!model || !object || !function)
        {
            return false;
        }
        auto volumeData = ensureVolumeData(model, object);
        if (!volumeData)
        {
            return false;
        }
        (void) removeTranslucencyProperty(volumeData);
        return addTranslucencyProperty(volumeData, function, channelName) != nullptr;
    }

    bool removeTranslucencyFunction(Lib3MF::PModel const & model, Lib3MF::PObject const & object)
    {
        auto volumeData = getObjectVolumeData(model, object);
        if (!volumeData)
        {
            return false;
        }
        return removeTranslucencyProperty(volumeData);
    }

    std::string formatObjectDisplayName(Lib3MF::PObject const & object,
                                        std::string const & fallback)
    {
        if (!object)
        {
            return fallback;
        }
        auto const name = object->GetName();
        if (!name.empty())
        {
            return name;
        }
        auto const partNumber = object->GetPartNumber();
        if (!partNumber.empty())
        {
            return partNumber;
        }
        if (object->IsComponentsObject())
        {
            return fmt::format("Assembly #{}", object->GetModelResourceID());
        }
        if (object->IsLevelSetObject())
        {
            return fmt::format("Implicit Part #{}", object->GetModelResourceID());
        }
        if (object->IsMeshObject())
        {
            return fmt::format("Mesh Part #{}", object->GetModelResourceID());
        }
        return fmt::format("{} #{}", fallback, object->GetModelResourceID());
    }
} // namespace gladius::io
