#include "RenderWindow.h"

#include "../ConfigManager.h"

#include "imgui.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#endif

namespace gladius::ui
{
    namespace
    {
        std::string const QUALITY_TIER_KEY = "qualityTier";

        /**
         * @brief Tier requested outside the app: a `?tier=` query parameter or the
         *        `GLADIUS_QUALITY` environment variable.
         * @details Mirrors the `?layout=` override, so a phone or a small browser window can be
         *          measured at a fixed tier without changing the stored setting. `quality` is already
         *          taken by the in-page benchmark (a render scale factor), hence `tier`.
         */
        [[nodiscard]] compute::QualityTierSelection qualityTierSelectionFromEnvironment()
        {
#ifdef __EMSCRIPTEN__
            char name[16] = {0};
            EM_ASM({
                var match = /[?&]tier=([a-z]+)/.exec(window.location.search);
                if (!match)
                {
                    return;
                }
                var ptr = $0;
                var value = match[1].substring(0, 15);
                for (var i = 0; i < value.length; ++i)
                {
                    HEAPU8[ptr + i] = value.charCodeAt(i);
                }
                HEAPU8[ptr + value.length] = 0;
            },
               name);
            return compute::qualityTierSelectionFromString(name);
#else
            char const * const value = std::getenv("GLADIUS_QUALITY");
            return value != nullptr && *value != '\0'
                     ? compute::qualityTierSelectionFromString(value)
                     : compute::QualityTierSelection::Auto;
#endif
        }
    } // namespace

    compute::QualityTierSelection RenderWindow::loadQualityTierSelection()
    {
        auto const fromEnvironment = qualityTierSelectionFromEnvironment();
        if (fromEnvironment != compute::QualityTierSelection::Auto)
        {
            m_qualityTierFromEnvironment = true;
            return fromEnvironment;
        }

        if (m_configManager == nullptr)
        {
            return compute::QualityTierSelection::Auto;
        }

        auto const stored = m_configManager->getValue<std::string>(
          "renderWindow", QUALITY_TIER_KEY, std::string{"auto"});
        return compute::qualityTierSelectionFromString(stored);
    }

    void RenderWindow::saveQualityTierSelection(compute::QualityTierSelection selection) const
    {
        if (m_configManager == nullptr)
        {
            return;
        }

        m_configManager->setValue("renderWindow",
                                  QUALITY_TIER_KEY,
                                  std::string{compute::qualityTierSelectionToString(selection)});
        m_configManager->save();
    }

    void RenderWindow::savePrecomputedSdfAccelerationEnabled(bool enabled) const
    {
        if (m_configManager == nullptr)
        {
            return;
        }

        m_configManager->setValue(
          "renderWindow", "precomputedSdfAccelerationEnabled", enabled);
        m_configManager->save();
    }

    void RenderWindow::setQualityTierSelection(compute::QualityTierSelection selection)
    {
        if (selection == m_qualityTierSelection)
        {
            return;
        }

        // A query parameter or environment override stays authoritative until the user
        // picks a tier in the UI.
        m_qualityTierFromEnvironment = false;
        m_qualityTierSelection = selection;
        (void) refreshQualityTier(getActiveRenderBackendSession());
    }

    bool RenderWindow::qualityTierCalibrationRequested(
      async_rendering::RenderTaskType const type) noexcept
    {
        // Preview frames are deliberately tiny: their fixed submission overhead would dominate the
        // measured rate, so only full-quality work is eligible.
        auto const fullQuality = type == async_rendering::RenderTaskType::StaticFullFrameProbe ||
                                 type == async_rendering::RenderTaskType::RealtimeFullFrame ||
                                 type == async_rendering::RenderTaskType::ProgressiveHighQualityChunk;
        if (!fullQuality || !m_qualityTierCalibration.wantsSample())
        {
            return false;
        }
        m_qualityTierCalibration.claimFrame();
        // The window only closes on measured device time, so report its progress periodically: a
        // tier that never changes would otherwise leave no trace of a calibration that stalled.
        if (m_qualityTierCalibration.claimedFrames() % 32u == 0u)
        {
            std::cerr << "[QualityTier] calibration bands="
                      << m_qualityTierCalibration.usableSamples() << '/'
                      << m_qualityTierCalibration.claimedFrames() << " measuredMs="
                      << m_qualityTierCalibration.sampledBusyMs() << " steps="
                      << m_qualityTierCalibration.sampledSteps() << '\n';
        }
        return true;
    }

    void RenderWindow::recordQualityTierSamples(
      std::vector<async_rendering::NeutralFrameSubmissionResult> const & completions)
    {
        if (m_qualityTierCalibration.isSampled())
        {
            return;
        }
        for (auto const & completion : completions)
        {
            auto const & result = completion.taskResult;
            if (!result.succeeded() || !result.gpuBusyTimeAvailable || result.marchSteps == 0ull)
            {
                continue;
            }
            auto const busyMs = static_cast<double>(result.gpuBusyNs) / 1'000'000.0;
            auto const rate = m_qualityTierCalibration.addSample(result.marchSteps, busyMs);
            if (!rate.has_value())
            {
                continue;
            }
            // The measured rate is what makes or breaks an auto tier decision, so state it once.
            auto const * session = getActiveRenderBackendSession();
            auto const timestamps = session != nullptr && session->getDeviceProfile().gpuTimestampsAvailable;
            std::cerr << "[QualityTier] measured " << *rate << " steps/s from the fastest band: "
                      << m_qualityTierCalibration.bestBandSteps() << " steps in "
                      << m_qualityTierCalibration.bestBandBusyMs() << " ms of "
                      << (timestamps ? "gpu pass" : "queue") << " time (window "
                      << m_qualityTierCalibration.sampledSteps() << " steps / "
                      << m_qualityTierCalibration.sampledBusyMs() << " ms)\n";
            return;
        }
    }

    void RenderWindow::applyCanvasDprCap() const
    {
#ifdef __EMSCRIPTEN__
        // The canvas backing store is chosen by the shell; the tier only states the ceiling.
        EM_ASM({
            if (window.gladiusSetCanvasDprCap)
            {
                window.gladiusSetCanvasDprCap($0);
            }
        },
           m_qualityTierSettings.browserCanvasDprCap);
#endif
    }

    bool RenderWindow::renderQualityTierMenuSection()
    {
        if (!m_neutralBackendActive)
        {
            return false;
        }

        ImGui::Separator();
        ImGui::TextDisabled("Device quality");

        auto const selection = m_qualityTierSelection;
        char const * const names[] = {"Auto", "Low", "Medium", "High"};
        std::size_t current = 0u;
        for (std::size_t i = 0u; i < std::size(names); ++i)
        {
            if (names[i] == std::string{compute::qualityTierSelectionToString(selection)})
            {
                current = i;
            }
        }

        ImGui::SetNextItemWidth(150.f * m_uiScale);
        bool changed = false;
        if (ImGui::BeginCombo("Quality Tier", names[current]))
        {
            for (std::size_t i = 0u; i < std::size(names); ++i)
            {
                bool const selected = i == current;
                if (ImGui::Selectable(names[i], selected))
                {
                    setQualityTierSelection(
                      compute::qualityTierSelectionFromString(names[i]));
                    saveQualityTierSelection(m_qualityTierSelection);
                    changed = true;
                }
                if (selected)
                {
                    ImGui::SetItemDefaultFocus();
                }
            }
            ImGui::EndCombo();
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip(
              "Scales resolution, march steps and dispatch size to the GPU.\n"
              "Auto derives the tier from the adapter and the surface.");
        }

        char const * const suffix = m_qualityTierFromEnvironment ? " (from URL/environment)" : "";
        ImGui::TextDisabled("In use: %s%s",
                            compute::qualityTierToString(m_activeQualityTier),
                            suffix);
        return changed;
    }

    void RenderWindow::applyViewportPixelBudget(std::uint32_t & ioWidth,
                                                std::uint32_t & ioHeight) const
    {
        (void) compute::fitViewportToPixelBudget(
          ioWidth, ioHeight, activeMaxFramePixels(), ioWidth, ioHeight);
    }

    bool RenderWindow::refreshQualityTier(compute::RenderBackendSession * session)
    {
        auto profile = session != nullptr ? session->getDeviceProfile() : compute::GpuDeviceProfile{};
        // GPU names cannot tell an Apple phone from an Apple desktop, so the surface profile is the
        // signal that actually distinguishes them.
        profile.compactSurface = m_compactSurface;
        profile.measuredStepsPerSecond = m_qualityTierCalibration.measuredStepsPerSecond();

        auto const tier = compute::chooseQualityTier(profile, m_qualityTierSelection);
        // A browser device answers its limits only after the asynchronous device request has
        // resolved, so the first decision may run on an empty profile. Re-derive as soon as the
        // profile becomes usable (and later when a measured calibration lands).
        auto const profileUsable = profile.available || profile.measuredStepsPerSecond > 0.0;
        auto const selectionChanged = m_qualityTierSelection != m_qualityTierSelectionRequested;
        if (tier == m_activeQualityTier && !selectionChanged &&
            profileUsable == m_qualityTierProfileUsable)
        {
            return false;
        }

        m_qualityTierProfileUsable = profileUsable;
        m_qualityTierSelectionRequested = m_qualityTierSelection;
        m_activeQualityTier = tier;
        m_qualityTierSettings = compute::settingsForQualityTier(tier);
        applyCanvasDprCap();
        // The tier is derived from data the user cannot see, so state the decision and the
        // inputs. stderr lands in the browser console, which is the only device trace we get.
        std::cerr << "[QualityTier] " << compute::qualityTierToString(tier) << " ("
                  << compute::qualityTierSelectionToString(m_qualityTierSelection)
                  << ") available=" << profile.available
                  << " mobile=" << profile.mobileClass
                  << " compact=" << profile.compactSurface
                  << " timestamps=" << profile.gpuTimestampsAvailable
                  << " stepsPerSecond=" << profile.measuredStepsPerSecond
                  << " bands=" << m_qualityTierCalibration.usableSamples() << '/'
                  << m_qualityTierCalibration.claimedFrames() << " measuredMs="
                  << m_qualityTierCalibration.sampledBusyMs() << '\n';
        return true;
    }


}
