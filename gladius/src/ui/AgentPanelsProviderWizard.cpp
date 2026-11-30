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
                // opened for a profile that does not exist yet.
                std::string const idPrefix(p.idPrefix);
                m_wizardDraftProfileId = idPrefix;
                int suffix = 2;
                while (std::any_of(m_providerProfiles.begin(),
                                   m_providerProfiles.end(),
                                   [&](agent::ProviderProfile const & prof) {
                                       return prof.id == m_wizardDraftProfileId;
                                   }))
                {
                    m_wizardDraftProfileId = idPrefix + "_" + std::to_string(suffix++);
                }
                m_wizardStep = 1;
            }
        }
        else if (m_wizardStep == 1)
        {
            auto const & p = kPresets[m_wizardPresetIndex];
            ImGui::InputText("Profile Name", m_wizardNameBuf, sizeof(m_wizardNameBuf));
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
                std::string const prefix = p.idPrefix;
                std::string newId = prefix;
                int suffix = 2;
                while (std::any_of(m_providerProfiles.begin(),
                                   m_providerProfiles.end(),
                                   [&](agent::ProviderProfile const & prof) {
                                       return prof.id == newId;
                                   }))
                {
                    newId = prefix + "_" + std::to_string(suffix++);
                }
                agent::ProviderProfile prof;
                prof.id = newId;
                prof.name = m_wizardNameBuf[0] != '\0' ? m_wizardNameBuf : p.name;
                prof.apiType = static_cast<agent::ApiType>(m_wizardApiType);
                prof.endpoint = m_wizardEndpointBuf;
                m_providerProfiles.push_back(std::move(prof));
                m_editingProfileIndex = static_cast<int>(m_providerProfiles.size()) - 1;
                m_wizardProfileId = newId;
                m_wizardDraftProfileId = newId;
                saveSettings();
#ifndef __EMSCRIPTEN__
                if (m_wizardApiKeyBuf[0] != '\0')
                {
                    setProfileCredential(newId, m_wizardApiKeyBuf);
                    m_wizardApiKeyBuf[0] = '\0';
                }
#endif
                bool const freeOnly =
                  (m_wizardPresetIndex == 0 && !hasProfileCredential(newId));
                startModelFetch(m_wizardProfileId, freeOnly, false);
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
