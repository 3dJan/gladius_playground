#pragma once

#include "EventLogger.h"
#include "VolumetricScaffold.h"

#include <lib3mf_implicit.hpp>

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace gladius::io
{
    /**
     * @brief High-level 3MF scene wiring helpers so UI code never forces users to wire
     *        domain meshes, level sets, volume data, and build items by hand.
     */

    /// @brief Creates a renderable implicit part (bounding-box mesh, level set, and build item).
    [[nodiscard]] VolumetricScaffoldResult addPartFromFunction(
      Lib3MF::PModel const & model,
      Lib3MF::PFunction const & function,
      std::array<float, 3> const & minPoint = {-50.0f, -50.0f, -50.0f},
      std::array<float, 3> const & maxPoint = {50.0f, 50.0f, 50.0f},
      events::SharedLogger const & logger = nullptr,
      std::string const & channel = "shape");

    /// @brief Places a mesh object onto the build plate with an optional translation.
    [[nodiscard]] Lib3MF::PBuildItem addPartFromMesh(
      Lib3MF::PModel const & model,
      Lib3MF::PMeshObject const & meshObject,
      std::array<float, 3> const & translation = {0.0f, 0.0f, 0.0f});

    /// @brief Creates an empty ComponentsObject assembly with the given display name.
    [[nodiscard]] Lib3MF::PComponentsObject addEmptyAssembly(
      Lib3MF::PModel const & model,
      std::string const & name = "Assembly");

    /**
     * @brief Groups the specified build items into a new ComponentsObject assembly.
     *
     * Preserves each item's existing transform as a component transform, removes the
     * original build items, and adds a single build item referencing the new assembly.
     *
     * @return The created ComponentsObject, or nullptr if fewer than one valid build item matched.
     */
    [[nodiscard]] Lib3MF::PComponentsObject groupBuildItemsIntoAssembly(
      Lib3MF::PModel const & model,
      std::vector<std::size_t> const & buildItemIndices,
      std::string const & name = "Assembly");

    /// @brief Returns the build item at @p index, or nullptr if out of range.
    [[nodiscard]] Lib3MF::PBuildItem getBuildItemByIndex(Lib3MF::PModel const & model,
                                                         std::size_t index);

    /// @brief Reads the translation component of a build item's transform.
    [[nodiscard]] std::optional<std::array<float, 3>> getBuildItemPosition(
      Lib3MF::PModel const & model,
      std::size_t buildItemIndex);

    /// @brief Updates only the translation component of a build item's transform.
    bool setBuildItemPosition(Lib3MF::PModel const & model,
                              std::size_t buildItemIndex,
                              std::array<float, 3> const & position);

    /// @brief Duplicates the build item at @p buildItemIndex with an optional offset.
    [[nodiscard]] Lib3MF::PBuildItem duplicateBuildItem(
      Lib3MF::PModel const & model,
      std::size_t buildItemIndex,
      std::array<float, 3> const & offset = {10.0f, 0.0f, 0.0f});

    /// @brief Removes the build item at @p buildItemIndex.
    bool deleteBuildItem(Lib3MF::PModel const & model, std::size_t buildItemIndex);

    /// @brief Ensures the given mesh or level-set object has a VolumeData attached and returns it.
    [[nodiscard]] Lib3MF::PVolumeData ensureVolumeData(Lib3MF::PModel const & model,
                                                       Lib3MF::PObject const & object);

    /// @brief Returns the VolumeData attached to a mesh or level-set object, or nullptr.
    [[nodiscard]] Lib3MF::PVolumeData getObjectVolumeData(Lib3MF::PModel const & model,
                                                          Lib3MF::PObject const & object);

    /// @brief Attaches or replaces the volumetric color function on a mesh or level-set object.
    bool attachColorFunction(Lib3MF::PModel const & model,
                             Lib3MF::PObject const & object,
                             Lib3MF::PFunction const & function,
                             std::string const & channelName = "color");

    /// @brief Removes the volumetric color function from a mesh or level-set object if present.
    bool removeColorFunction(Lib3MF::PModel const & model, Lib3MF::PObject const & object);

    /// @brief Attaches or replaces the volumetric translucency property on a mesh or level-set object.
    bool attachTranslucencyFunction(Lib3MF::PModel const & model,
                                    Lib3MF::PObject const & object,
                                    Lib3MF::PFunction const & function,
                                    std::string const & channelName = "translucency");

    /// @brief Removes the volumetric translucency property from a mesh or level-set object if present.
    bool removeTranslucencyFunction(Lib3MF::PModel const & model, Lib3MF::PObject const & object);

    /// @brief Returns a human-readable display name for a 3MF object resource.
    [[nodiscard]] std::string formatObjectDisplayName(Lib3MF::PObject const & object,
                                                      std::string const & fallback = "Part");
} // namespace gladius::io
