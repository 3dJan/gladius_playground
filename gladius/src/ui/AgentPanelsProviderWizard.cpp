#include "AgentPanels.h"
#include "SetupWizardCommon.h"
#include "../design/ManufacturingValidator.h"

#include "AgentRequestTuning.h"
#include "ClipboardImageHelper.h"
#include "WebCredentialDialog.h"
#include "AgentDemoState.h"
#include "OrbitalCamera.h"
#include "SignalColors.h"
#include "../ConfigManager.h"
#include "../Document.h"
#include "../compute/ViewportFraming.h"
#include "../ExpressionParser.h"
#include "../ExpressionToGraphConverter.h"
#include "../ProgramSnippetApplier.h"
#include "../agent/VisionJudge.h"
#include "../agent/providers/AnthropicProvider.h"
#include "../agent/providers/FallbackProvider.h"
#include "../agent/providers/OpenAiProvider.h"
#include "../agent/trace/AgentTrace.h"
#include "../agent/trace/AgentTraceProfile.h"
#include "../design/Renderability.h"
#if defined(GLADIUS_ENABLE_OPENCL)
#include "../compute/ComputeCore.h"
#endif

#ifndef __EMSCRIPTEN__
#include <sago/platform_folders.h>
#endif

#include <IconsFontAwesome5.h>
#include <imgui.h>
#include <lodepng.h>
#include <tinyfiledialogs/tinyfiledialogs.h>
#if defined(GLADIUS_UI_BACKEND_OPENGL)
#include <glad/glad.h>
#endif
#if defined(GLADIUS_UI_BACKEND_WEBGPU)
#include "../compute/ApplicationComputeRuntime.h"
#include "../webgpu/WebGPUComputeContext.h"
#endif

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>


namespace
{
    /// @brief Index of the profile the wizard edits for @p desiredName, or npos
    /// @details The name is the identity the user sees, so a matching profile is reused instead
    ///          of creating a duplicate. @p ownedId keeps the profile already opened by this
    ///          wizard session as the target even after it was renamed.
    [[nodiscard]] std::size_t findWizardTargetProfile(
      std::vector<gladius::agent::ProviderProfile> const & profiles,
      std::string const & desiredName,
      std::string const & ownedId)
    {
        if (!desiredName.empty())
        {
            for (std::size_t i = 0; i < profiles.size(); ++i)
            {
                if (profiles[i].name == desiredName)
                {
                    return i;
                }
            }
        }
        if (!ownedId.empty())
        {
            for (std::size_t i = 0; i < profiles.size(); ++i)
            {
                if (profiles[i].id == ownedId)
                {
                    return i;
                }
            }
        }
        return std::numeric_limits<std::size_t>::max();
    }
} // namespace


namespace gladius::ui
{
    void AgentPanels::openProviderSetupWizard()
    {
        m_showSetupWizard = true;
        m_wizardStep = 0;
        m_wizardPresetIndex = 0;
        m_wizardProfileId.clear();
        m_wizardDraftProfileId.clear();
        std::snprintf(m_wizardNameBuf, sizeof(m_wizardNameBuf), "OpenRouter");
        std::snprintf(m_wizardEndpointBuf, sizeof(m_wizardEndpointBuf), "https://openrouter.ai/api/v1");
        m_wizardApiKeyBuf[0] = '\0';
        m_wizardApiType = static_cast<int>(agent::ApiType::OpenAiCompatible);
    }

    void AgentPanels::renderProviderSetupWizard()
    {
        ImGui::SetNextWindowSize(ImVec2(520.f, 400.f), ImGuiCond_FirstUseEver);
        if (!ImGui::Begin("Provider Setup Wizard", &m_showSetupWizard))
        {
            ImGui::End();
            return;
        }

        struct Preset
        {
            char const * label;
            char const * idPrefix;
            char const * name;
            char const * endpoint;
            agent::ApiType apiType;
            bool keyOptional;
        };
        static constexpr Preset kPresets[] = {
          {"OpenRouter (Cloud & Free Models)", "openrouter", "OpenRouter", "https://openrouter.ai/api/v1", agent::ApiType::OpenAiCompatible, true},
          {"OpenAI", "openai", "OpenAI", "https://api.openai.com/v1", agent::ApiType::OpenAiCompatible, false},
          {"Anthropic", "anthropic", "Anthropic", "https://api.anthropic.com/v1", agent::ApiType::Anthropic, false},
          {"Ollama (Local)", "ollama", "Ollama", "http://localhost:11434/v1", agent::ApiType::OpenAiCompatible, true},
          {"LM Studio (Local)", "lmstudio", "LM Studio", "http://localhost:1234/v1", agent::ApiType::OpenAiCompatible, true},
          {"Strata (Local)", "strata", "Strata", "http://127.0.0.1:47831/v1", agent::ApiType::Anthropic, true},
          {"Custom Endpoint", "custom", "Custom Provider", "http://localhost:8080/v1", agent::ApiType::OpenAiCompatible, true}};

        setupWizard::renderStepHeader(m_wizardStep, 3);

        if (m_wizardStep == 0)
        {
            ImGui::TextWrapped("Choose an AI provider preset to configure:");
            ImGui::Spacing();
            std::vector<char const *> labels;
            labels.reserve(std::size(kPresets));
            for (auto const & preset : kPresets)
            {
                labels.push_back(preset.label);
            }
            setupWizard::renderPresetList(labels, m_wizardPresetIndex);
            ImGui::Spacing();
            if (setupWizard::renderNavigation(false, "Next >") == setupWizard::NavAction::Forward)
            {
                auto const & p = kPresets[m_wizardPresetIndex];
                std::snprintf(m_wizardNameBuf, sizeof(m_wizardNameBuf), "%s", p.name);
                std::snprintf(m_wizardEndpointBuf, sizeof(m_wizardEndpointBuf), "%s", p.endpoint);
                m_wizardApiType = static_cast<int>(p.apiType);
                m_wizardApiKeyBuf[0] = '\0';
                // Reserve the id the wizard will use, so the browser credential form can be
                // opened for a profile that does not exist yet. Once reserved it is kept across
                // back/forward navigation: a key saved for it must stay reachable.
                if (m_wizardDraftProfileId.empty())
                {
                    m_wizardDraftProfileId =
                      agent::makeUniqueProfileId(m_providerProfiles, p.idPrefix);
                }
                m_wizardStep = 1;
            }
        }
        else if (m_wizardStep == 1)
        {
            auto const & p = kPresets[m_wizardPresetIndex];
            ImGui::InputText("Profile Name", m_wizardNameBuf, sizeof(m_wizardNameBuf));
            std::string const effectiveName =
              m_wizardNameBuf[0] != '\0' ? std::string{m_wizardNameBuf} : std::string{p.name};
            std::size_t const existingTarget =
              findWizardTargetProfile(m_providerProfiles, effectiveName, m_wizardProfileId);
            if (existingTarget != std::numeric_limits<std::size_t>::max())
            {
                ImGui::SameLine();
                ImGui::TextColored(colorWarn(), "Modifying existing profile");
            }
            ImGui::InputText("Endpoint URL", m_wizardEndpointBuf, sizeof(m_wizardEndpointBuf));
            char const * apiTypes[] = {"OpenAI-compatible", "Anthropic Messages"};
            ImGui::Combo("API Type", &m_wizardApiType, apiTypes, 2);
#ifdef __EMSCRIPTEN__
            renderWebCredentialRow(m_wizardDraftProfileId,
                                   std::string(p.name) + " API key",
                                   p.keyOptional);
#else
            ImGui::InputText(p.keyOptional ? "API Key (optional)" : "API Key",
                             m_wizardApiKeyBuf,
                             sizeof(m_wizardApiKeyBuf),
                             ImGuiInputTextFlags_Password);
#endif
            ImGui::Spacing();
            bool const canQuery = m_wizardEndpointBuf[0] != '\0' && !m_modelFetchRunning.load();
            bool proceed = false;
            switch (setupWizard::renderNavigation(true, "Query Models & Continue >", canQuery))
            {
            case setupWizard::NavAction::Back:
                m_wizardStep = 0;
                break;
            case setupWizard::NavAction::Forward:
                proceed = true;
                break;
            default:
                break;
            }
            if (proceed)
            {
                std::size_t target = existingTarget;
                if (target == std::numeric_limits<std::size_t>::max())
                {
                    agent::ProviderProfile prof;
                    prof.id = agent::makeUniqueProfileId(m_providerProfiles, p.idPrefix);
                    prof.name = agent::makeUniqueProfileName(m_providerProfiles, effectiveName);
                    prof.apiType = static_cast<agent::ApiType>(m_wizardApiType);
                    prof.endpoint = m_wizardEndpointBuf;
                    m_providerProfiles.push_back(std::move(prof));
                    target = m_providerProfiles.size() - 1;
                }
                else
                {
                    // Back/forward navigation must keep tuning the same profile instead of
                    // appending another copy of it.
                    auto & prof = m_providerProfiles[target];
                    prof.name =
                      agent::makeUniqueProfileName(m_providerProfiles, effectiveName, prof.id);
                    prof.apiType = static_cast<agent::ApiType>(m_wizardApiType);
                    prof.endpoint = m_wizardEndpointBuf;
                }
                std::string const targetId = m_providerProfiles[target].id;
                m_editingProfileIndex = static_cast<int>(target);
                m_wizardProfileId = targetId;
                m_wizardDraftProfileId = targetId;
                saveSettings();
#ifndef __EMSCRIPTEN__
                if (m_wizardApiKeyBuf[0] != '\0')
                {
                    setProfileCredential(targetId, m_wizardApiKeyBuf);
                    m_wizardApiKeyBuf[0] = '\0';
                }
#endif
                bool const freeOnly =
                  (m_wizardPresetIndex == 0 && !hasProfileCredential(targetId));
                startModelFetch(targetId, freeOnly, false);
                m_wizardStep = 2;
            }
        }
        else
        {
            auto pit = std::find_if(m_providerProfiles.begin(),
                                    m_providerProfiles.end(),
                                    [&](agent::ProviderProfile const & prof) {
                                        return prof.id == m_wizardProfileId;
                                    });
            if (m_modelFetchRunning.load())
            {
                ImGui::TextDisabled("Querying available models and context limits...");
            }
            else if (!m_modelFetchStatus.empty())
            {
                ImGui::TextWrapped("%s", m_modelFetchStatus.c_str());
            }

            if (pit != m_providerProfiles.end() && m_queriedModelsProfileId == pit->id
                && !m_queriedModels.empty())
            {
                ImGui::InputTextWithHint(
                  "##WizardModelFilter", "Filter models...", m_modelFilterBuf, sizeof(m_modelFilterBuf));
                ImGui::BeginChild("WizardModels", ImVec2(0.f, 200.f), true);
                std::string filterLower(m_modelFilterBuf);
                std::transform(filterLower.begin(),
                               filterLower.end(),
                               filterLower.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                for (auto const & qm : m_queriedModels)
                {
                    if (!filterLower.empty())
                    {
                        std::string idLow = qm.id;
                        std::transform(idLow.begin(),
                                       idLow.end(),
                                       idLow.begin(),
                                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        if (idLow.find(filterLower) == std::string::npos)
                        {
                            continue;
                        }
                    }
                    auto mit = std::find(pit->models.begin(), pit->models.end(), qm.id);
                    bool inProfile = (mit != pit->models.end());
                    std::string label = qm.id + " [" + qm.formatPriceSummary();
                    if (qm.contextLength > 0)
                    {
                        label += ", " + std::to_string(qm.contextLength / 1000) + "k ctx";
                    }
                    if (qm.supportsVision)
                    {
                        label += ", Vision";
                    }
                    label += "]";
                    if (ImGui::Checkbox(label.c_str(), &inProfile))
                    {
                        if (inProfile && mit == pit->models.end())
                        {
                            pit->models.push_back(qm.id);
                            if (m_primarySelection.profileId.empty() && isModelUsable(*pit, qm.id))
                            {
                                m_primarySelection = agent::ModelSelection{pit->id, qm.id};
                                applyModelContextLimit();
                            }
                        }
                        else if (!inProfile && mit != pit->models.end())
                        {
                            pit->models.erase(mit);
                        }
                        saveSettings();
                    }
                }
                ImGui::EndChild();
            }

            ImGui::Spacing();
            switch (setupWizard::renderNavigation(true, "Finish"))
            {
            case setupWizard::NavAction::Back:
                m_wizardStep = 1;
                break;
            case setupWizard::NavAction::Forward:
                if (pit != m_providerProfiles.end() && m_primarySelection.profileId.empty())
                {
                    for (auto const & m : pit->models)
                    {
                        if (isModelUsable(*pit, m))
                        {
                            m_primarySelection = agent::ModelSelection{pit->id, m};
                            break;
                        }
                    }
                }
                applyModelContextLimit();
                saveSettings();
                m_showSetupWizard = false;
                break;
            default:
                break;
            }
        }
        ImGui::End();

        // Covers both "Finish" and closing the window: a key configured for a profile that was
        // never created must not linger in the credential store.
        if (!m_showSetupWizard)
        {
            discardWizardDraft();
        }
    }


} // namespace gladius::ui
