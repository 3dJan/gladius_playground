/**
 * @file RenderingTool.cpp
 * @brief Implementation of RenderingTool for rendering operations
 */

#include "RenderingTool.h"
#include "RenderingToolSettings.h"
#include "../../Application.h"
#include "../../Document.h"
#include "compute/AmbientOcclusionConfig.h"
#include "compute/FieldConfig.h"
#include "compute/PlaneIntersection.h"
#include "compute/ViewportFraming.h"
#include "compute/RenderContracts.h"
#include "compute/RayMarchConfig.h"
#include "compute/ShadowConfig.h"
#include "compute/TranslucencyConfig.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include "../../ui/OrbitalCamera.h"

namespace gladius
{
    namespace mcp::tools
    {
        namespace
        {
            using Vector3 = std::array<float, 3>;

            [[nodiscard]] Vector3 readVector3(nlohmann::json const & value,
                                              char const * const fieldName)
            {
                if (!value.is_array() || value.size() != 3u)
                {
                    throw std::invalid_argument(std::string{fieldName} +
                                                " must be an array of 3 numbers");
                }

                Vector3 result{};
                for (std::size_t index = 0; index < result.size(); ++index)
                {
                    if (!value[index].is_number())
                    {
                        throw std::invalid_argument(std::string{fieldName} +
                                                    " must contain only numbers");
                    }
                    result[index] = value[index].get<float>();
                    if (!std::isfinite(result[index]))
                    {
                        throw std::invalid_argument(std::string{fieldName} +
                                                    " must contain finite values");
                    }
                }
                return result;
            }

            [[nodiscard]] Vector3 subtract(Vector3 const & lhs, Vector3 const & rhs)
            {
                return {lhs[0] - rhs[0], lhs[1] - rhs[1], lhs[2] - rhs[2]};
            }

            [[nodiscard]] Vector3 cross(Vector3 const & lhs, Vector3 const & rhs)
            {
                return {lhs[1] * rhs[2] - lhs[2] * rhs[1],
                        lhs[2] * rhs[0] - lhs[0] * rhs[2],
                        lhs[0] * rhs[1] - lhs[1] * rhs[0]};
            }

            [[nodiscard]] Vector3 normalized(Vector3 value, char const * const fieldName)
            {
                auto const length = std::sqrt(value[0] * value[0] + value[1] * value[1] +
                                              value[2] * value[2]);
                if (!std::isfinite(length) || length <= 1.0e-6f)
                {
                    throw std::invalid_argument(std::string{fieldName} + " must be non-zero");
                }
                for (auto & component : value)
                {
                    component /= length;
                }
                return value;
            }

            [[nodiscard]] compute::RenderCamera parseRenderCamera(
              nlohmann::json const & cameraSettings)
            {
                if (!cameraSettings.contains("eye_position") ||
                    !cameraSettings.contains("target_position"))
                {
                    throw std::invalid_argument(
                      "Camera settings must contain 'eye_position' and 'target_position'");
                }

                auto const eye = readVector3(cameraSettings.at("eye_position"), "eye_position");
                auto const target =
                  readVector3(cameraSettings.at("target_position"), "target_position");
                auto forward = normalized(subtract(target, eye), "Camera direction");
                auto up = cameraSettings.contains("up_vector")
                            ? normalized(readVector3(cameraSettings.at("up_vector"), "up_vector"),
                                         "up_vector")
                            : Vector3{0.0f, 0.0f, 1.0f};
                auto right = cross(forward, up);
                auto const rightLength = std::sqrt(right[0] * right[0] + right[1] * right[1] +
                                                   right[2] * right[2]);
                if (rightLength <= 1.0e-6f)
                {
                    up = std::abs(forward[2]) > 0.99f ? Vector3{0.0f, 1.0f, 0.0f}
                                                     : Vector3{0.0f, 0.0f, 1.0f};
                    right = cross(forward, up);
                }
                right = normalized(right, "Camera right direction");
                up = normalized(cross(right, forward), "Camera up direction");
                std::string const projStr = cameraSettings.value("projection", std::string{"perspective"});
                compute::ProjectionMode projection = compute::ProjectionMode::Perspective;
                if (projStr == "orthographic")
                {
                    projection = compute::ProjectionMode::Orthographic;
                }
                else if (projStr != "perspective")
                {
                    throw std::invalid_argument(
                      "projection must be 'perspective' or 'orthographic'");
                }
                return {.eyePosition = eye,
                        .forwardDirection = forward,
                        .rightDirection = right,
                        .upDirection = up,
                        .projection = projection};
            }

            /**
             * @brief Read the translucency knobs of a render request.
             *
             * "translucency" switches the front-to-back integrator on; the remaining keys tune how
             * the interior optical depth is integrated. Out-of-range values are clamped instead of
             * rejected, mirroring the UI sliders. Returns no value when the caller asked for nothing
             * translucency-related, so backends keep their own current settings.
             */
            [[nodiscard]] std::optional<compute::RenderSettingsSnapshot>
              parseTranslucencySettings(nlohmann::json const & renderSettings)
            {
                static constexpr char const * const keys[] = {"translucency",
                                                              "translucency_reference_thickness_mm",
                                                              "translucency_interior_step_mm",
                                                              "translucency_max_surfaces",
                                                              "translucency_transmittance_floor",
                                                              "translucency_max_interior_steps"};
                bool anyPresent = false;
                for (auto const * const key : keys)
                {
                    anyPresent = anyPresent || renderSettings.contains(key);
                }
                if (!anyPresent)
                {
                    return std::nullopt;
                }

                compute::RenderSettingsSnapshot settings{};
                compute::TranslucencyConfig config = compute::readTranslucency(settings);
                config.enabled = renderSettings.value("translucency", false);
                config.referenceThicknessMm = renderSettings.value(
                  "translucency_reference_thickness_mm", config.referenceThicknessMm);
                config.interiorStepSizeMm =
                  renderSettings.value("translucency_interior_step_mm", config.interiorStepSizeMm);
                config.maxSurfaces =
                  renderSettings.value("translucency_max_surfaces", config.maxSurfaces);
                config.transmittanceFloor =
                  renderSettings.value("translucency_transmittance_floor", config.transmittanceFloor);
                config.maxInteriorSteps =
                  renderSettings.value("translucency_max_interior_steps", config.maxInteriorSteps);
                compute::applyTranslucency(settings, config);
                return settings;
            }

            /**
             * @brief Read the ray-march budget keys of a render request.
             *
             * Out-of-range step counts are clamped into the range the marchers tolerate, mirroring
             * the UI sliders. Returns no value when the caller asked for nothing ray-march related,
             * so backends keep their own budgets.
             */
            [[nodiscard]] std::optional<compute::RayMarchConfig>
              parseRayMarchSettings(nlohmann::json const & renderSettings)
            {
                static constexpr char const * const keys[] = {"max_ray_steps",
                                                              "preview_max_ray_steps",
                                                              "max_travel_distance_mm"};
                bool anyPresent = false;
                for (auto const * const key : keys)
                {
                    anyPresent = anyPresent || renderSettings.contains(key);
                }
                if (!anyPresent)
                {
                    return std::nullopt;
                }

                compute::RayMarchConfig config{};
                auto const readSteps =
                  [&renderSettings](char const * const key,
                                    std::uint32_t const minValue,
                                    std::uint32_t const fallback)
                {
                    auto const value =
                      renderSettings.value(key, static_cast<std::int64_t>(fallback));
                    return static_cast<std::uint32_t>(std::clamp(
                      value,
                      static_cast<std::int64_t>(minValue),
                      static_cast<std::int64_t>(compute::MAX_RAY_STEPS)));
                };
                config.maxRaySteps =
                  readSteps("max_ray_steps", compute::MIN_RAY_STEPS, config.maxRaySteps);
                config.previewMaxRaySteps = readSteps("preview_max_ray_steps",
                                                      compute::MIN_PREVIEW_RAY_STEPS,
                                                      config.previewMaxRaySteps);
                config.maxTravelDistanceMm =
                  renderSettings.value("max_travel_distance_mm", config.maxTravelDistanceMm);
                return compute::clampRayMarch(config);
            }

            /// @brief Describe the ray-march budget a render actually used, for the tool response.
            [[nodiscard]] nlohmann::json describeRayMarch(compute::RayMarchConfig const & config)
            {
                return nlohmann::json{{"max_ray_steps", config.maxRaySteps},
                                      {"preview_max_ray_steps", config.previewMaxRaySteps},
                                      {"max_travel_distance_mm", config.maxTravelDistanceMm}};
            }

            /**
             * @brief Merge a requested ray-march budget into the settings of a render request.
             *
             * Translucency and ray-march knobs arrive as separate groups but travel to the backends
             * in one snapshot, so whichever group arrives first has to be extended by the other.
             */
            void mergeRayMarchSettings(std::optional<compute::RenderSettingsSnapshot> & settings,
                                       std::optional<compute::RayMarchConfig> const & rayMarch)
            {
                if (!rayMarch.has_value())
                {
                    return;
                }
                if (!settings.has_value())
                {
                    settings = compute::RenderSettingsSnapshot{};
                }
                compute::applyRayMarch(*settings, *rayMarch);
            }

            /// @brief Describe the translucency a render actually used, for the tool response.
            [[nodiscard]] nlohmann::json describeTranslucency(compute::TranslucencyConfig const & config)
            {
                return nlohmann::json{{"translucency", config.enabled},
                                      {"translucency_reference_thickness_mm",
                                       config.referenceThicknessMm},
                                      {"translucency_interior_step_mm", config.interiorStepSizeMm},
                                      {"translucency_max_surfaces", config.maxSurfaces},
                                      {"translucency_transmittance_floor", config.transmittanceFloor},
                                      {"translucency_max_interior_steps", config.maxInteriorSteps}};
            }

            /// @brief Describe the translucency a render actually used, for the tool response.
            [[nodiscard]] nlohmann::json describeTranslucency(
              std::optional<compute::RenderSettingsSnapshot> const & settings)
            {
                if (!settings.has_value())
                {
                    return describeTranslucency(compute::TranslucencyConfig{});
                }
                return describeTranslucency(compute::readTranslucency(*settings));
            }

            /**
             * @brief Read the ambient-occlusion keys of a render request.
             *
             * Out-of-range values are clamped into the range the marchers tolerate, mirroring the UI
             * sliders. Returns no value when the caller asked for nothing ambient-occlusion related,
             * so the caller keeps the settings it already has.
             */
            [[nodiscard]] std::optional<compute::AmbientOcclusionConfig>
              parseAmbientOcclusionSettings(nlohmann::json const & renderSettings)
            {
                static constexpr char const * const keys[] = {"ao_taps",
                                                              "ao_start_distance_mm",
                                                              "ao_tap_spacing_mm",
                                                              "ao_intensity"};
                bool anyPresent = false;
                for (auto const * const key : keys)
                {
                    anyPresent = anyPresent || renderSettings.contains(key);
                }
                if (!anyPresent)
                {
                    return std::nullopt;
                }

                auto config = compute::AmbientOcclusionConfig{};
                if (renderSettings.contains("ao_taps"))
                {
                    try
                    {
                        auto const taps = renderSettings.at("ao_taps").get<std::int64_t>();
                        config.tapCount =
                          compute::readAmbientOcclusionTaps(taps, config.tapCount);
                    }
                    catch (nlohmann::json::exception const &)
                    {
                        // A malformed tap count keeps the caller's current value.
                    }
                }
                auto const readFloat = [&renderSettings](char const * const key, float const fallback)
                {
                    if (!renderSettings.contains(key))
                    {
                        return fallback;
                    }
                    try
                    {
                        return renderSettings.at(key).get<float>();
                    }
                    catch (nlohmann::json::exception const &)
                    {
                        return fallback;
                    }
                };
                config.startDistanceMm =
                  readFloat("ao_start_distance_mm", config.startDistanceMm);
                config.tapSpacingMm = readFloat("ao_tap_spacing_mm", config.tapSpacingMm);
                config.intensity = readFloat("ao_intensity", config.intensity);
                // The fast tier mirrors the full tier, matching the UI which exposes one spacing
                // and one tap count for both quality levels.
                config.fastTapCount = config.tapCount;
                config.fastTapSpacingMm = config.tapSpacingMm;
                return compute::clampAmbientOcclusion(config);
            }

            /// @brief Describe the ambient-occlusion knobs a render actually used.
            [[nodiscard]] nlohmann::json
              describeAmbientOcclusion(compute::AmbientOcclusionConfig const & config)
            {
                return nlohmann::json{{"ao_taps", config.tapCount},
                                      {"ao_start_distance_mm", config.startDistanceMm},
                                      {"ao_tap_spacing_mm", config.tapSpacingMm},
                                      {"ao_intensity", config.intensity}};
            }

            /**
             * @brief Read the soft-shadow keys of a render request.
             *
             * Out-of-range values are clamped into the range the marchers tolerate, mirroring the UI
             * sliders. Returns no value when the caller asked for nothing shadow related, so the
             * caller keeps the settings it already has.
             */
            [[nodiscard]] std::optional<compute::ShadowConfig>
              parseShadowSettings(nlohmann::json const & renderSettings)
            {
                static constexpr char const * const keys[] = {
                  "shadow_taps",
                  "shadow_softness_mm",
                  "shadow_exit_threshold"};
                bool anyPresent = false;
                for (auto const * const key : keys)
                {
                    anyPresent = anyPresent || renderSettings.contains(key);
                }
                if (!anyPresent)
                {
                    return std::nullopt;
                }

                auto config = compute::ShadowConfig{};
                if (renderSettings.contains("shadow_taps"))
                {
                    try
                    {
                        auto const taps = renderSettings.at("shadow_taps").get<std::int64_t>();
                        config.tapCount = compute::readShadowTaps(
                          taps, compute::MIN_SHADOW_TAPS, config.tapCount);
                    }
                    catch (nlohmann::json::exception const &)
                    {
                        // A malformed tap count keeps the caller's current value.
                    }
                }
                auto const readFloat =
                  [&renderSettings](char const * const key, float const fallback)
                {
                    if (!renderSettings.contains(key))
                    {
                        return fallback;
                    }
                    try
                    {
                        return renderSettings.at(key).get<float>();
                    }
                    catch (nlohmann::json::exception const &)
                    {
                        return fallback;
                    }
                };
                config.softnessMm = readFloat("shadow_softness_mm", config.softnessMm);
                config.exitThreshold = readFloat("shadow_exit_threshold", config.exitThreshold);
                // The coarse tier mirrors the full tier, matching the UI which exposes one tap
                // count and one softness for both quality levels.
                config.fastTapCount = config.tapCount;
                config.fastSoftnessMm = config.softnessMm;
                config.fastExitThreshold = config.exitThreshold;
                return compute::clampShadow(config);
            }

            /// @brief Describe the soft-shadow knobs a render actually used.
            [[nodiscard]] nlohmann::json describeShadow(compute::ShadowConfig const & config)
            {
                return nlohmann::json{{"shadow_taps", config.tapCount},
                                      {"shadow_softness_mm", config.softnessMm},
                                      {"shadow_exit_threshold", config.exitThreshold}};
            }

            /**
             * @brief Read the field-overlay keys of a render request.
             *
             * Returns no value when the caller asked for nothing field related, so the caller keeps
             * the settings it already has.
             */
            [[nodiscard]] std::optional<compute::FieldConfig>
              parseFieldSettings(nlohmann::json const & renderSettings)
            {
                static constexpr char const * const keys[] = {"field_slice_thickness_mm",
                                                              "field_stack_height_mm",
                                                              "field_stack_thickness_mm"};
                bool anyPresent = false;
                for (auto const * const key : keys)
                {
                    anyPresent = anyPresent || renderSettings.contains(key);
                }
                if (!anyPresent)
                {
                    return std::nullopt;
                }

                auto config = compute::FieldConfig{};
                auto const readFloat =
                  [&renderSettings](char const * const key, float const fallback)
                {
                    if (!renderSettings.contains(key))
                    {
                        return fallback;
                    }
                    try
                    {
                        return renderSettings.at(key).get<float>();
                    }
                    catch (nlohmann::json::exception const &)
                    {
                        return fallback;
                    }
                };
                config.sliceThicknessMm =
                  readFloat("field_slice_thickness_mm", config.sliceThicknessMm);
                config.stackHeightMm = readFloat("field_stack_height_mm", config.stackHeightMm);
                config.stackThicknessMm =
                  readFloat("field_stack_thickness_mm", config.stackThicknessMm);
                return compute::clampField(config);
            }

            /// @brief Describe the field-overlay knobs a render actually used.
            [[nodiscard]] nlohmann::json describeField(compute::FieldConfig const & config)
            {
                return nlohmann::json{{"field_slice_thickness_mm", config.sliceThicknessMm},
                                      {"field_stack_height_mm", config.stackHeightMm},
                                      {"field_stack_thickness_mm", config.stackThicknessMm}};
            }

            [[nodiscard]] nlohmann::json renderWebGpuPng(
              Document & document,
              std::string const & outputPath,
              unsigned int const width,
              unsigned int const height,
              std::string const & format,
              float const quality,
              std::optional<compute::RenderCamera> camera,
              std::string const & message,
              nlohmann::json additionalData = nlohmann::json::object(),
              std::optional<compute::RenderSettingsSnapshot> settings = std::nullopt)
            {
                if (format != "png")
                {
                    throw std::invalid_argument(
                      "The selected WebGPU thumbnail renderer currently supports PNG output only");
                }

                auto image = document.createThumbnailPng(width, height, std::move(camera), settings);
                auto const outputFile = std::filesystem::path(outputPath);
                if (!outputFile.parent_path().empty())
                {
                    std::filesystem::create_directories(outputFile.parent_path());
                }
                std::ofstream output(outputFile, std::ios::binary);
                if (!output)
                {
                    throw std::runtime_error("Unable to open thumbnail output file");
                }
                output.write(reinterpret_cast<char const *>(image.data.data()),
                             static_cast<std::streamsize>(image.data.size()));
                if (!output)
                {
                    throw std::runtime_error("Unable to write thumbnail output file");
                }

                nlohmann::json response = { {"success", true},
                                            {"message", message},
                                            {"outputPath", outputPath},
                                            {"actualWidth", image.width},
                                            {"actualHeight", image.height},
                                            {"requestedWidth", width},
                                            {"requestedHeight", height},
                                            {"format", "png"},
                                            {"quality", quality} };
                for (auto const & [key, value] : additionalData.items())
                {
                    response[key] = value;
                }
                return response;
            }

            [[nodiscard]] nlohmann::json computeBoundingBoxResponse(Document & document)
            {
                auto const bbox = document.computeBoundingBox();

                // Calculate center and size
                std::array<float, 3> min = {bbox.min.x, bbox.min.y, bbox.min.z};
                std::array<float, 3> max = {bbox.max.x, bbox.max.y, bbox.max.z};
                std::array<float, 3> center = {(bbox.min.x + bbox.max.x) / 2.0f,
                                               (bbox.min.y + bbox.max.y) / 2.0f,
                                               (bbox.min.z + bbox.max.z) / 2.0f};
                std::array<float, 3> size = {
                  bbox.max.x - bbox.min.x, bbox.max.y - bbox.min.y, bbox.max.z - bbox.min.z};

                nlohmann::json response;
                response["success"] = true;
                response["message"] = "Bounding box calculated successfully";
                response["boundingBox"] = {
                  {"min", min}, {"max", max}, {"center", center}, {"size", size}};
                return response;
            }

            [[nodiscard]] nlohmann::json computeOptimalCameraPositionResponse(Document & document)
            {
                auto const bbox = document.computeBoundingBox();

                // Create an orbital camera and set it up optimally for the bounding box
                ui::OrbitalCamera optimalCamera;

                // Set good viewing angles (similar to thumbnail generation)
                optimalCamera.setAngle(0.6f, -2.0f);

                // Center the camera on the bounding box
                optimalCamera.centerView(bbox);

                // Update camera position
                optimalCamera.snapToTarget();

                // Adjust distance to fit the model in view (using reasonable viewport size).
                // The document renders through the neutral backend, so frame for its frustum.
                const float viewportSize = 512.0f;
                optimalCamera.adjustDistanceToTarget(
                  bbox, viewportSize, viewportSize, ui::OrbitalCamera::NEUTRAL_PROJECTION_SCALE);

                // Final update
                optimalCamera.snapToTarget();

                // Get the calculated camera parameters
                auto eyePosition = optimalCamera.getEyePosition();
                auto lookAt = optimalCamera.getLookAt();

                nlohmann::json response;
                response["success"] = true;
                response["message"] = "Optimal camera position calculated successfully";
                response["camera_settings"] = {
                  {"eye_position", {eyePosition.x, eyePosition.y, eyePosition.z}},
                  {"target_position", {lookAt.x, lookAt.y, lookAt.z}},
                  {"up_vector", {0.0f, 0.0f, 1.0f}}, // Standard up vector
                  {"field_of_view", 45.0f}           // Standard FOV
                };
                return response;
            }
        }

        namespace detail
        {
            std::optional<compute::RenderSettingsSnapshot>
            parseInspectionRenderSettings(nlohmann::json const & renderSettings)
            {
                auto settings = parseTranslucencySettings(renderSettings);
                auto const ambientOcclusion = parseAmbientOcclusionSettings(renderSettings);
                auto const shadow = parseShadowSettings(renderSettings);
                auto const field = parseFieldSettings(renderSettings);
                bool const hasOrthoWidth = renderSettings.contains("ortho_width_mm");
                bool const hasOrthoHeight = renderSettings.contains("ortho_height_mm");
                if (!settings.has_value())
                {
                    settings.emplace();
                }
                if (ambientOcclusion.has_value())
                {
                    compute::applyAmbientOcclusion(*settings, *ambientOcclusion);
                }
                if (shadow.has_value())
                {
                    compute::applyShadow(*settings, *shadow);
                }
                if (field.has_value())
                {
                    compute::applyField(*settings, *field);
                }
                if (renderSettings.contains("show_field"))
                {
                    compute::setFieldOverlayEnabled(*settings, renderSettings.value("show_field", false));
                }
                if (renderSettings.contains("show_stack"))
                {
                    compute::setStackOverlayEnabled(*settings, renderSettings.value("show_stack", false));
                }
                if (hasOrthoWidth)
                {
                    settings->orthoWidthMm =
                      std::max(0.0f, renderSettings.value("ortho_width_mm", 0.0f));
                }
                if (hasOrthoHeight)
                {
                    settings->orthoHeightMm =
                      std::max(0.0f, renderSettings.value("ortho_height_mm", 0.0f));
                }
                bool const disableAo =
                  renderSettings.value("disable_ao", !renderSettings.value("enable_ao", false));
                settings->flags &= ~compute::RENDER_FLAG_DISABLE_AO;
                if (disableAo)
                {
                    settings->flags |= compute::RENDER_FLAG_DISABLE_AO;
                }
                bool const disableShadows =
                  renderSettings.value("disable_shadows",
                                       !renderSettings.value("enable_shadows", false));
                settings->flags &= ~compute::RENDER_FLAG_DISABLE_SHADOWS;
                if (disableShadows)
                {
                    settings->flags |= compute::RENDER_FLAG_DISABLE_SHADOWS;
                }
                return settings;
            }
        } // namespace detail

        RenderingTool::RenderingTool(Application * app)
            : MCPToolBase(app)
        {
        }

#ifndef GLADIUS_ENABLE_OPENCL
                nlohmann::json RenderingTool::renderToFile(const std::string & outputPath,
                                                           unsigned int width,
                                                           unsigned int height,
                                                           const std::string & format,
                                                           float quality)
                {
                    if (!validateActiveDocument())
                    {
                        return createToolError(getLastErrorMessage());
                    }

                    try
                    {
                        auto document = m_application->getCurrentDocument();
                        if (!document)
                        {
                            throw std::runtime_error("No active document");
                        }
                        return renderWebGpuPng(*document,
                                               outputPath,
                                               width,
                                               height,
                                               format,
                                               quality,
                                               {},
                                               "Rendering completed successfully");
                    }
                    catch (std::exception const & error)
                    {
                        setErrorMessage("Rendering failed: " + std::string{error.what()});
                        return createToolError(getLastErrorMessage());
                    }
                }

                nlohmann::json RenderingTool::renderWithCamera(
                  const std::string & outputPath,
                  const nlohmann::json & cameraSettings,
                  const nlohmann::json & renderSettings)
                {
                    if (!validateActiveDocument())
                    {
                        return createToolError(getLastErrorMessage());
                    }

                    try
                    {
                        auto document = m_application->getCurrentDocument();
                        if (!document)
                        {
                            throw std::runtime_error("No active document");
                        }
                        auto const width = renderSettings.value("width", 256u);
                        auto const height = renderSettings.value("height", 256u);
                        auto const format = renderSettings.value("format", std::string{"png"});
                        auto const quality = renderSettings.value("quality", 0.9f);
                        auto const translucency =
                          detail::parseInspectionRenderSettings(renderSettings);
                        auto settings = translucency;
                        mergeRayMarchSettings(settings, parseRayMarchSettings(renderSettings));
                        auto additionalData = nlohmann::json{
                          {"cameraSettings", cameraSettings},
                          {"renderSettings", renderSettings},
                          {"translucency", describeTranslucency(translucency)},
                          {"ray_march",
                           describeRayMarch(settings.has_value()
                                              ? compute::readRayMarch(*settings)
                                              : compute::RayMarchConfig{})}};
                        return renderWebGpuPng(*document,
                                               outputPath,
                                               width,
                                               height,
                                               format,
                                               quality,
                                               parseRenderCamera(cameraSettings),
                                               "Camera-based rendering completed successfully",
                                               std::move(additionalData),
                                               settings);
                    }
                    catch (std::exception const & error)
                    {
                        setErrorMessage("Camera-based rendering failed: " +
                                        std::string{error.what()});
                        return createToolError(getLastErrorMessage());
                    }
                }

                nlohmann::json RenderingTool::generateThumbnail(const std::string & outputPath,
                                        unsigned int size)
                {
                    if (!validateActiveDocument())
                    {
                        return createToolError(getLastErrorMessage());
                    }

                    try
                    {
                        auto document = m_application->getCurrentDocument();
                        if (!document)
                        {
                            throw std::runtime_error("No active document");
                        }

                        return renderWebGpuPng(*document,
                                               outputPath,
                                               size,
                                               size,
                                               "png",
                                               1.0f,
                                               {},
                                               "Thumbnail generated successfully",
                                               {{"size", size}});
                    }
                    catch (const std::exception & e)
                    {
                        setErrorMessage("Thumbnail generation failed: " + std::string(e.what()));
                        return createToolError(getLastErrorMessage());
                    }
                }

                nlohmann::json RenderingTool::getOptimalCameraPosition()
                {
                    if (!validateActiveDocument())
                    {
                        return createToolError(getLastErrorMessage());
                    }

                    try
                    {
                        auto document = m_application->getCurrentDocument();
                        if (!document)
                        {
                            throw std::runtime_error("No active document");
                        }
                        return computeOptimalCameraPositionResponse(*document);
                    }
                    catch (const std::exception & e)
                    {
                        setErrorMessage("Camera position calculation failed: " + std::string(e.what()));
                        return createToolError(getLastErrorMessage());
                    }
                }

                nlohmann::json RenderingTool::getModelBoundingBox()
                {
                    if (!validateActiveDocument())
                    {
                        return createToolError(getLastErrorMessage());
                    }

                    try
                    {
                        auto document = m_application->getCurrentDocument();
                        if (!document)
                        {
                            throw std::runtime_error("No active document");
                        }
                        return computeBoundingBoxResponse(*document);
                    }
                    catch (const std::exception & e)
                    {
                        setErrorMessage("Bounding box calculation failed: " + std::string(e.what()));
                        return createToolError(getLastErrorMessage());
                    }
                }

                nlohmann::json RenderingTool::renderPlaneIntersection(
                  const std::string & outputPath,
                  const nlohmann::json & options)
                {
                    if (!validateActiveDocument())
                    {
                        return createToolError(getLastErrorMessage());
                    }

                    try
                    {
                        auto document = m_application->getCurrentDocument();
                        if (!document)
                        {
                            throw std::runtime_error("No active document");
                        }
                        compute::PlaneIntersectionSpec spec;
                        spec.preset = options.value("preset", std::string{});
                        if (options.contains("offset_mm") && options["offset_mm"].is_number())
                        {
                            spec.offsetMm = options["offset_mm"].get<float>();
                        }
                        if (options.contains("origin_mm") && options["origin_mm"].is_array() &&
                            options["origin_mm"].size() == 3u)
                        {
                            spec.originMm = {options["origin_mm"][0].get<float>(),
                                             options["origin_mm"][1].get<float>(),
                                             options["origin_mm"][2].get<float>()};
                        }
                        if (options.contains("normal") && options["normal"].is_array() &&
                            options["normal"].size() == 3u)
                        {
                            spec.normal = {options["normal"][0].get<float>(),
                                           options["normal"][1].get<float>(),
                                           options["normal"][2].get<float>()};
                        }
                        std::string const modeStr =
                          options.value("mode", std::string{"distance_field"});
                        if (modeStr == "shaded")
                        {
                            spec.mode = compute::PlaneIntersectionMode::Shaded;
                        }
                        else if (modeStr == "distance_field")
                        {
                            spec.mode = compute::PlaneIntersectionMode::DistanceField;
                        }
                        else
                        {
                            throw std::invalid_argument(
                              "mode must be 'distance_field' or 'shaded'");
                        }
                        spec.width = options.value("width", 512u);
                        spec.height = options.value("height", 512u);
                        spec.spanMm = std::max(0.0f, options.value("span_mm", 0.0f));
                        spec.gridSpacingMm =
                          std::max(0.0f, options.value("grid_spacing_mm", 10.0f));
                        spec.drawScaleBar = options.value("draw_scale_bar", true);

                        auto const framing = compute::resolveViewportBounds(*document);
                        auto const renderBounds = framing.bounds;

                        auto const resolved =
                          compute::resolvePlaneIntersection(spec, renderBounds);
                        auto image = document->createThumbnailPng(
                          resolved.width, resolved.height, resolved.camera, resolved.settings);
                        if (spec.drawScaleBar)
                        {
                            compute::annotatePlaneIntersectionPng(image, resolved);
                        }

                        std::uint32_t const metricW = std::min(resolved.width, 256u);
                        std::uint32_t const metricH = std::min(resolved.height, 256u);
                        auto const sdfSamples =
                          document->sampleSdfPlane(resolved, metricW, metricH);
                        auto const metrics = compute::computePlaneIntersectionMetrics(
                          sdfSamples, metricW, metricH, resolved.widthMm, resolved.heightMm);

                        auto const outputFile = std::filesystem::path(outputPath);
                        if (!outputFile.parent_path().empty())
                        {
                            std::filesystem::create_directories(outputFile.parent_path());
                        }
                        std::ofstream output(outputFile, std::ios::binary);
                        if (!output)
                        {
                            throw std::runtime_error(
                              "Unable to open plane intersection output file");
                        }
                        output.write(reinterpret_cast<char const *>(image.data.data()),
                                     static_cast<std::streamsize>(image.data.size()));
                        if (!output)
                        {
                            throw std::runtime_error(
                              "Unable to write plane intersection output file");
                        }

                        nlohmann::json result = {{"success", true},
                                                 {"message", "Plane intersection rendered successfully"},
                                                 {"outputPath", outputPath},
                                                 {"actualWidth", image.width},
                                                 {"actualHeight", image.height},
                                                 {"format", "png"},
                                                 {"plane", resolved.toMetadataJson()},
                                                 {"metrics", metrics.toJson()}};
                        result.update(framing.toJson());
                        if (auto const failure = document->getBoundsFailure(); failure.has_value())
                        {
                            result["boundsWarning"] = failure->toText();
                        }
                        return result;
                    }
                    catch (const std::exception & e)
                    {
                        setErrorMessage("Plane intersection rendering failed: " +
                                        std::string(e.what()));
                        return createToolError(getLastErrorMessage());
                    }
                }

#else
        std::shared_ptr<ComputeCore> RenderingTool::getValidatedComputeCore()
        {
            auto document = m_application->getCurrentDocument();
            if (!document)
            {
                setErrorMessage("No active document");
                return nullptr;
            }

            auto core = document->getCore();
            if (!core)
            {
                setErrorMessage("No compute core available");
                return nullptr;
            }

            return core;
        }

        bool RenderingTool::prepareModelForRendering(std::shared_ptr<ComputeCore> core)
        {
            auto document = m_application->getCurrentDocument();
            if (!document)
            {
                setErrorMessage("No active document");
                return false;
            }

            // Ensure assembly is updated before rendering
            try
            {
                document->refreshModelBlocking();
            }
            catch (const std::exception & e)
            {
                setErrorMessage("Assembly update failed: " + std::string(e.what()));
                return false;
            }

            // Prepare the model for rendering
            if (!core->prepareImageRendering())
            {
                setErrorMessage(
                  "Model preparation for rendering failed: This may be due to model "
                  "compilation errors, SDF precomputation failure, or invalid bounding box. "
                  "Check model validation for detailed OpenCL compilation errors.");
                return false;
            }

            return true;
        }

        bool RenderingTool::validateRenderFormat(const std::string & format)
        {
            if (format != "png" && format != "jpg")
            {
                setErrorMessage("Unsupported format: " + format + ". Supported formats: png, jpg");
                return false;
            }
            return true;
        }

        void RenderingTool::createOutputDirectory(const std::string & outputPath)
        {
            std::filesystem::path outputFilePath(outputPath);
            std::filesystem::create_directories(outputFilePath.parent_path());
        }

        nlohmann::json RenderingTool::createSuccessResponse(const std::string & message,
                                                            const std::string & outputPath,
                                                            unsigned int requestedWidth,
                                                            unsigned int requestedHeight,
                                                            const std::string & format,
                                                            float quality,
                                                            const nlohmann::json & additionalData)
        {
            nlohmann::json response;
            response["success"] = true;
            response["message"] = message;
            response["outputPath"] = outputPath;
            response["actualWidth"] = 256;  // Current thumbnail system limitation
            response["actualHeight"] = 256; // Current thumbnail system limitation
            response["requestedWidth"] = requestedWidth;
            response["requestedHeight"] = requestedHeight;
            response["format"] = format;
            response["quality"] = quality;

            // Merge any additional data
            for (auto & [key, value] : additionalData.items())
            {
                response[key] = value;
            }

            return response;
        }

        nlohmann::json RenderingTool::renderToFile(const std::string & outputPath,
                                                   unsigned int width,
                                                   unsigned int height,
                                                   const std::string & format,
                                                   float quality)
        {
            nlohmann::json response;

            if (!validateActiveDocument())
            {
                response["success"] = false;
                response["error"] = getLastErrorMessage();
                return response;
            }

            // Validate format
            if (!validateRenderFormat(format))
            {
                response["success"] = false;
                response["error"] = getLastErrorMessage();
                return response;
            }

            try
            {
                auto document = m_application->getCurrentDocument();
                if (!document)
                {
                    throw std::runtime_error("No active document");
                }
                auto const backend = document->getBackendKind();
                if (backend.has_value() &&
                    *backend == compute::ComputeBackendKind::WebGPU)
                {
                    return renderWebGpuPng(*document,
                                           outputPath,
                                           width,
                                           height,
                                           format,
                                           quality,
                                           {},
                                           "Rendering completed successfully");
                }

                // Get validated compute core
                auto core = getValidatedComputeCore();
                if (!core)
                {
                    response["success"] = false;
                    response["error"] = getLastErrorMessage();
                    return response;
                }

                // Prepare model for rendering
                if (!prepareModelForRendering(core))
                {
                    response["success"] = false;
                    response["error"] = getLastErrorMessage();
                    return response;
                }

                // Create output directory and render
                createOutputDirectory(outputPath);
                core->saveThumbnail(outputPath);

                return createSuccessResponse(
                  "Rendering completed successfully (using thumbnail system - "
                  "currently limited to 256x256 resolution)",
                  outputPath,
                  width,
                  height,
                  format,
                  quality);
            }
            catch (const std::exception & e)
            {
                setErrorMessage("Rendering failed: " + std::string(e.what()));
                response["success"] = false;
                response["error"] = getLastErrorMessage();
                return response;
            }
        }

        nlohmann::json RenderingTool::renderWithCamera(const std::string & outputPath,
                                                       const nlohmann::json & cameraSettings,
                                                       const nlohmann::json & renderSettings)
        {
            nlohmann::json response;

            if (!validateActiveDocument())
            {
                response["success"] = false;
                response["error"] = getLastErrorMessage();
                return response;
            }

            // Parse camera settings
            if (!cameraSettings.contains("eye_position") ||
                !cameraSettings.contains("target_position"))
            {
                setErrorMessage(
                  "Camera settings must contain 'eye_position' and 'target_position'");
                response["success"] = false;
                response["error"] = getLastErrorMessage();
                return response;
            }

            auto eyePos = cameraSettings["eye_position"];
            auto targetPos = cameraSettings["target_position"];

            if (!eyePos.is_array() || eyePos.size() != 3 || !targetPos.is_array() ||
                targetPos.size() != 3)
            {
                setErrorMessage("Camera positions must be arrays of 3 numbers [x, y, z]");
                response["success"] = false;
                response["error"] = getLastErrorMessage();
                return response;
            }

            // Extract render settings (with defaults)
            std::string format = renderSettings.value("format", "png");
            unsigned int width = renderSettings.value("width", 256);
            unsigned int height = renderSettings.value("height", 256);
            float quality = renderSettings.value("quality", 0.9f);

            // Validate format
            if (!validateRenderFormat(format))
            {
                response["success"] = false;
                response["error"] = getLastErrorMessage();
                return response;
            }

            try
            {
                auto document = m_application->getCurrentDocument();
                if (!document)
                {
                    throw std::runtime_error("No active document");
                }
                auto const backend = document->getBackendKind();
                auto const requestedTranslucencySettings =
                  parseTranslucencySettings(renderSettings);
                auto const requestedRayMarchSettings = parseRayMarchSettings(renderSettings);
                auto const inspectionSettings =
                  detail::parseInspectionRenderSettings(renderSettings);
                auto settings = inspectionSettings;
                mergeRayMarchSettings(settings, requestedRayMarchSettings);
                auto const rayMarchDescription = describeRayMarch(
                  settings.has_value() ? compute::readRayMarch(*settings)
                                       : compute::RayMarchConfig{});
                auto const shadowDescription = describeShadow(
                  settings.has_value() ? compute::readShadow(*settings) : compute::ShadowConfig{});
                auto const fieldDescription = describeField(
                  settings.has_value() ? compute::readField(*settings) : compute::FieldConfig{});
                if (backend.has_value() &&
                    *backend == compute::ComputeBackendKind::WebGPU)
                {
                    auto additionalData = nlohmann::json{
                      {"cameraSettings", cameraSettings},
                      {"renderSettings", renderSettings},
                      {"translucency", describeTranslucency(inspectionSettings)},
                      {"ray_march", rayMarchDescription},
                      {"shadows", shadowDescription},
                      {"fields", fieldDescription}};
                    return renderWebGpuPng(*document,
                                           outputPath,
                                           width,
                                           height,
                                           format,
                                           quality,
                                           parseRenderCamera(cameraSettings),
                                           "Camera-based rendering completed successfully",
                                           std::move(additionalData),
                                           settings);
                }

                // Get validated compute core
                auto core = getValidatedComputeCore();
                if (!core)
                {
                    response["success"] = false;
                    response["error"] = getLastErrorMessage();
                    return response;
                }

                // Prepare model for rendering
                if (!prepareModelForRendering(core))
                {
                    response["success"] = false;
                    response["error"] = getLastErrorMessage();
                    return response;
                }

                // Store current camera settings to restore later
                auto originalEyePos = core->getResourceContext()->getEyePosition();
                auto originalViewMat = core->getResourceContext()->getModelViewPerspectiveMat();
                auto const originalTranslucency =
                  compute::readTranslucency(core->getResourceContext()->getRenderingSettings());
                auto const originalRayMarch =
                  compute::readRayMarch(core->getResourceContext()->getRenderingSettings());
                constexpr std::uint32_t kInspectionFlags =
                  compute::RENDER_FLAG_DISABLE_AO | compute::RENDER_FLAG_DISABLE_SHADOWS;
                auto & activeRenderSettings = core->getResourceContext()->getRenderingSettings();
                std::uint32_t const originalInspectionFlags =
                  activeRenderSettings.flags & kInspectionFlags;
                if (requestedTranslucencySettings.has_value())
                {
                    // The OpenCL backend reads its rendering settings from the resource context,
                    // so a one-off request has to be pushed for this render and popped afterwards.
                    compute::applyTranslucency(
                      activeRenderSettings, compute::readTranslucency(*requestedTranslucencySettings));
                }
                if (requestedRayMarchSettings.has_value())
                {
                    compute::applyRayMarch(activeRenderSettings, *requestedRayMarchSettings);
                }
                activeRenderSettings.flags =
                  (activeRenderSettings.flags & ~kInspectionFlags) |
                  (inspectionSettings->flags & kInspectionFlags);

                try
                {
                    // Create and configure orbital camera with provided settings
                    ui::OrbitalCamera customCamera;

                    // Set the look-at target
                    ui::Position lookAtPos(targetPos[0].get<float>(),
                                           targetPos[1].get<float>(),
                                           targetPos[2].get<float>());
                    customCamera.setLookAt(lookAtPos);

                    // Calculate angles from eye position and target
                    ui::Position eyePosition(
                      eyePos[0].get<float>(), eyePos[1].get<float>(), eyePos[2].get<float>());

                    // Calculate direction vector from target to eye
                    ui::Position direction = eyePosition - lookAtPos;

                    // Calculate pitch and yaw from direction vector
                    float distance = direction.norm();
                    float pitch = std::asin(direction.z() / distance);
                    float yaw = std::atan2(direction.y(), direction.x());

                    customCamera.setAngle(pitch, yaw);
                    customCamera.snapToTarget();

                    // Apply the custom camera settings
                    core->applyCamera(customCamera);

                    // Create output directory and render
                    createOutputDirectory(outputPath);
                    core->saveThumbnail(outputPath);

                    // Read back what the render really used - the core clears the flag again when
                    // the model has no translucency entry point to answer it with.
                    auto const effective =
                      compute::readTranslucency(core->getResourceContext()->getRenderingSettings());
                    auto const effectiveRayMarch =
                      compute::readRayMarch(core->getResourceContext()->getRenderingSettings());

                    // Restore original camera settings
                    core->getResourceContext()->setEyePosition(originalEyePos);
                    core->getResourceContext()->setModelViewPerspectiveMat(originalViewMat);
                    compute::applyTranslucency(core->getResourceContext()->getRenderingSettings(),
                                               originalTranslucency);
                    compute::applyRayMarch(core->getResourceContext()->getRenderingSettings(),
                                           originalRayMarch);
                    activeRenderSettings.flags =
                      (activeRenderSettings.flags & ~kInspectionFlags) | originalInspectionFlags;

                    nlohmann::json additionalData = {{"cameraSettings", cameraSettings},
                                                     {"renderSettings", renderSettings},
                                                     {"translucency", describeTranslucency(effective)},
                                                     {"ray_march", describeRayMarch(effectiveRayMarch)}};

                    return createSuccessResponse(
                      "Camera-based rendering completed successfully (using thumbnail system - "
                      "currently limited to 256x256 resolution)",
                      outputPath,
                      width,
                      height,
                      format,
                      quality,
                      additionalData);
                }
                catch (const std::exception & /* e */)
                {
                    // Restore original camera settings on error
                    core->getResourceContext()->setEyePosition(originalEyePos);
                    core->getResourceContext()->setModelViewPerspectiveMat(originalViewMat);
                    compute::applyTranslucency(core->getResourceContext()->getRenderingSettings(),
                                               originalTranslucency);
                    compute::applyRayMarch(core->getResourceContext()->getRenderingSettings(),
                                           originalRayMarch);
                    activeRenderSettings.flags =
                      (activeRenderSettings.flags & ~kInspectionFlags) | originalInspectionFlags;
                    throw; // Re-throw the exception
                }
            }
            catch (const std::exception & e)
            {
                setErrorMessage("Camera-based rendering failed: " + std::string(e.what()));
                response["success"] = false;
                response["error"] = getLastErrorMessage();
                return response;
            }
        }

        nlohmann::json RenderingTool::generateThumbnail(const std::string & outputPath,
                                                        unsigned int size)
        {
            nlohmann::json response;

            if (!validateActiveDocument())
            {
                response["success"] = false;
                response["error"] = getLastErrorMessage();
                return response;
            }

            try
            {
                auto document = m_application->getCurrentDocument();
                if (!document)
                {
                    throw std::runtime_error("No active document");
                }
                auto const backend = document->getBackendKind();
                if (backend.has_value() &&
                    *backend == compute::ComputeBackendKind::WebGPU)
                {
                    return renderWebGpuPng(*document,
                                           outputPath,
                                           size,
                                           size,
                                           "png",
                                           1.0f,
                                           {},
                                           "Thumbnail generated successfully",
                                           {{"size", size}});
                }

                // Get validated compute core
                auto core = getValidatedComputeCore();
                if (!core)
                {
                    response["success"] = false;
                    response["error"] = getLastErrorMessage();
                    return response;
                }

                // Prepare model for rendering
                if (!prepareModelForRendering(core))
                {
                    response["success"] = false;
                    response["error"] = getLastErrorMessage();
                    return response;
                }

                // Create output directory and generate thumbnail
                createOutputDirectory(outputPath);
                core->saveThumbnail(outputPath);

                nlohmann::json additionalData = {{"size", size}};
                return createSuccessResponse("Thumbnail generated successfully",
                                             outputPath,
                                             size,
                                             size,
                                             "png",
                                             1.0f,
                                             additionalData);
            }
            catch (const std::exception & e)
            {
                setErrorMessage("Thumbnail generation failed: " + std::string(e.what()));
                response["success"] = false;
                response["error"] = getLastErrorMessage();
                return response;
            }
        }

        nlohmann::json RenderingTool::getOptimalCameraPosition()
        {
            nlohmann::json response;

            if (!validateActiveDocument())
            {
                response["success"] = false;
                response["error"] = getLastErrorMessage();
                return response;
            }

            try
            {
                auto document = m_application->getCurrentDocument();
                if (document && document->getBackendKind() == compute::ComputeBackendKind::WebGPU)
                {
                    return computeOptimalCameraPositionResponse(*document);
                }

                // Get validated compute core
                auto core = getValidatedComputeCore();
                if (!core)
                {
                    response["success"] = false;
                    response["error"] = getLastErrorMessage();
                    return response;
                }

                // Get the bounding box to calculate optimal camera position
                auto boundingBoxOpt = core->getBoundingBox();
                if (!boundingBoxOpt.has_value())
                {
                    setErrorMessage("No bounding box available for camera position calculation");
                    response["success"] = false;
                    response["error"] = getLastErrorMessage();
                    return response;
                }

                auto bbox = boundingBoxOpt.value();

                // Create an orbital camera and set it up optimally for the bounding box
                ui::OrbitalCamera optimalCamera;

                // Set good viewing angles (similar to thumbnail generation)
                optimalCamera.setAngle(0.6f, -2.0f);

                // Center the camera on the bounding box
                optimalCamera.centerView(bbox);

                // Update camera position
                optimalCamera.snapToTarget();

                // Adjust distance to fit the model in view (using reasonable viewport size)
                const float viewportSize = 512.0f;
                optimalCamera.adjustDistanceToTarget(bbox, viewportSize, viewportSize);

                // Final update
                optimalCamera.snapToTarget();

                // Get the calculated camera parameters
                auto eyePosition = optimalCamera.getEyePosition();
                auto lookAt = optimalCamera.getLookAt();

                response["success"] = true;
                response["message"] = "Optimal camera position calculated successfully";
                response["camera_settings"] = {
                  {"eye_position", {eyePosition.x, eyePosition.y, eyePosition.z}},
                  {"target_position", {lookAt.x, lookAt.y, lookAt.z}},
                  {"up_vector", {0.0f, 0.0f, 1.0f}}, // Standard up vector
                  {"field_of_view", 45.0f}           // Standard FOV
                };
                return response;
            }
            catch (const std::exception & e)
            {
                setErrorMessage("Camera position calculation failed: " + std::string(e.what()));
                response["success"] = false;
                response["error"] = getLastErrorMessage();
                return response;
            }
        }

        nlohmann::json RenderingTool::getModelBoundingBox()
        {
            nlohmann::json response;

            if (!validateActiveDocument())
            {
                response["success"] = false;
                response["error"] = getLastErrorMessage();
                return response;
            }

            try
            {
                auto document = m_application->getCurrentDocument();
                if (document && document->getBackendKind() == compute::ComputeBackendKind::WebGPU)
                {
                    return computeBoundingBoxResponse(*document);
                }

                // Get validated compute core
                auto core = getValidatedComputeCore();
                if (!core)
                {
                    response["success"] = false;
                    response["error"] = getLastErrorMessage();
                    return response;
                }

                // Get the bounding box from the compute core
                auto boundingBoxOpt = core->getBoundingBox();
                if (!boundingBoxOpt.has_value())
                {
                    setErrorMessage(
                      "No bounding box available - model may not be compiled or valid");
                    response["success"] = false;
                    response["error"] = getLastErrorMessage();
                    return response;
                }

                auto bbox = boundingBoxOpt.value();

                // Calculate center and size
                std::array<float, 3> min = {bbox.min.x, bbox.min.y, bbox.min.z};
                std::array<float, 3> max = {bbox.max.x, bbox.max.y, bbox.max.z};
                std::array<float, 3> center = {(bbox.min.x + bbox.max.x) / 2.0f,
                                               (bbox.min.y + bbox.max.y) / 2.0f,
                                               (bbox.min.z + bbox.max.z) / 2.0f};
                std::array<float, 3> size = {
                  bbox.max.x - bbox.min.x, bbox.max.y - bbox.min.y, bbox.max.z - bbox.min.z};

                response["success"] = true;
                response["message"] = "Bounding box calculated successfully";
                response["boundingBox"] = {
                  {"min", min}, {"max", max}, {"center", center}, {"size", size}};
                return response;
            }
            catch (const std::exception & e)
            {
                setErrorMessage("Bounding box calculation failed: " + std::string(e.what()));
                response["success"] = false;
                response["error"] = getLastErrorMessage();
                return response;
            }
        }

        nlohmann::json RenderingTool::renderPlaneIntersection(const std::string & outputPath,
                                                              const nlohmann::json & options)
        {
            if (!validateActiveDocument())
            {
                return createToolError(getLastErrorMessage());
            }

            try
            {
                auto document = m_application->getCurrentDocument();
                if (!document)
                {
                    throw std::runtime_error("No active document");
                }
                compute::PlaneIntersectionSpec spec;
                spec.preset = options.value("preset", std::string{});
                if (options.contains("offset_mm") && options["offset_mm"].is_number())
                {
                    spec.offsetMm = options["offset_mm"].get<float>();
                }
                if (options.contains("origin_mm") && options["origin_mm"].is_array() &&
                    options["origin_mm"].size() == 3u)
                {
                    spec.originMm = {options["origin_mm"][0].get<float>(),
                                     options["origin_mm"][1].get<float>(),
                                     options["origin_mm"][2].get<float>()};
                }
                if (options.contains("normal") && options["normal"].is_array() &&
                    options["normal"].size() == 3u)
                {
                    spec.normal = {options["normal"][0].get<float>(),
                                   options["normal"][1].get<float>(),
                                   options["normal"][2].get<float>()};
                }
                std::string const modeStr = options.value("mode", std::string{"distance_field"});
                if (modeStr == "shaded")
                {
                    spec.mode = compute::PlaneIntersectionMode::Shaded;
                }
                else if (modeStr == "distance_field")
                {
                    spec.mode = compute::PlaneIntersectionMode::DistanceField;
                }
                else
                {
                    throw std::invalid_argument("mode must be 'distance_field' or 'shaded'");
                }
                spec.width = options.value("width", 512u);
                spec.height = options.value("height", 512u);
                spec.spanMm = std::max(0.0f, options.value("span_mm", 0.0f));
                spec.gridSpacingMm = std::max(0.0f, options.value("grid_spacing_mm", 10.0f));
                spec.drawScaleBar = options.value("draw_scale_bar", true);

                auto const framing = compute::resolveViewportBounds(*document);
                auto const renderBounds = framing.bounds;

                auto const resolved = compute::resolvePlaneIntersection(spec, renderBounds);
                auto image = document->createThumbnailPng(
                  resolved.width, resolved.height, resolved.camera, resolved.settings);
                if (spec.drawScaleBar)
                {
                    compute::annotatePlaneIntersectionPng(image, resolved);
                }

                std::uint32_t const metricW = std::min(resolved.width, 256u);
                std::uint32_t const metricH = std::min(resolved.height, 256u);
                auto const sdfSamples = document->sampleSdfPlane(resolved, metricW, metricH);
                auto const metrics = compute::computePlaneIntersectionMetrics(
                  sdfSamples, metricW, metricH, resolved.widthMm, resolved.heightMm);

                createOutputDirectory(outputPath);
                std::ofstream output(outputPath, std::ios::binary);
                if (!output)
                {
                    throw std::runtime_error("Unable to open plane intersection output file");
                }
                output.write(reinterpret_cast<char const *>(image.data.data()),
                             static_cast<std::streamsize>(image.data.size()));
                if (!output)
                {
                    throw std::runtime_error("Unable to write plane intersection output file");
                }

                nlohmann::json result = {{"success", true},
                                         {"message", "Plane intersection rendered successfully"},
                                         {"outputPath", outputPath},
                                         {"actualWidth", image.width},
                                         {"actualHeight", image.height},
                                         {"format", "png"},
                                         {"plane", resolved.toMetadataJson()},
                                         {"metrics", metrics.toJson()}};
                result.update(framing.toJson());
                if (auto const failure = document->getBoundsFailure(); failure.has_value())
                {
                    result["boundsWarning"] = failure->toText();
                }
                return result;
            }
            catch (const std::exception & e)
            {
                setErrorMessage("Plane intersection rendering failed: " + std::string(e.what()));
                return createToolError(getLastErrorMessage());
            }
        }
#endif
    }
}
