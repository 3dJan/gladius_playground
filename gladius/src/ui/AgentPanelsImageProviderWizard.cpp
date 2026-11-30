#include "AgentPanels.h"
#include "SetupWizardCommon.h"

#include <IconsFontAwesome5.h>
#include <imgui.h>

#include <algorithm>
#include <cstdio>

namespace gladius::ui
{
    namespace
    {
        struct ImagePreset
        {
            char const * label;
            agent::ImageApiType apiType;
            char const * endpoint;
            char const * model;
            char const * defaultSize;
            bool keyOptional;
        };

        constexpr ImagePreset kImagePresets[] = {
          {"OpenAI Images (gpt-image-1 / dall-e-3)", agent::ImageApiType::OpenAiCompatible,
           "https://api.openai.com/v1", "dall-e-3", "1024x1024", false},
          {"Stable Diffusion WebUI / Forge (Local)", agent::ImageApiType::SdWebUi,
           "http://127.0.0.1:7860", "", "512x512", true},
          {"Google Gemini / Imagen", agent::ImageApiType::GeminiImagen,
           "https://generativelanguage.googleapis.com/v1beta", "imagen-3.0-generate-002",
           "1024x1024", false},
          {"Custom Endpoint", agent::ImageApiType::OpenAiCompatible, "http://localhost:7860", "",
           "512x512", true}};

        constexpr int kImageWizardSteps = 3;
    } // namespace

    void AgentPanels::openImageProviderSetupWizard()
    {
        m_showImageSetupWizard = true;
        m_imageWizardStep = 0;
        m_imageWizardPresetIndex = 0;
        // Prefill step 1 from the current config when a backend is already set up, so re-running
        // the wizard fine-tunes instead of silently resetting it.
        if (m_imageProviderConfig.endpoint.empty())
        {
            m_imageWizardApiType = static_cast<int>(kImagePresets[0].apiType);
            std::snprintf(m_imageWizardEndpointBuf, sizeof(m_imageWizardEndpointBuf), "%s",
                          kImagePresets[0].endpoint);
            std::snprintf(m_imageWizardModelBuf, sizeof(m_imageWizardModelBuf), "%s",
                          kImagePresets[0].model);
            std::snprintf(m_imageWizardSizeBuf, sizeof(m_imageWizardSizeBuf), "%s",
                          kImagePresets[0].defaultSize);
        }
        else
        {
            m_imageWizardApiType = static_cast<int>(m_imageProviderConfig.apiType);
            std::snprintf(m_imageWizardEndpointBuf, sizeof(m_imageWizardEndpointBuf), "%s",
                          m_imageProviderConfig.endpoint.c_str());
            std::snprintf(m_imageWizardModelBuf, sizeof(m_imageWizardModelBuf), "%s",
                          m_imageProviderConfig.model.c_str());
            std::snprintf(m_imageWizardSizeBuf, sizeof(m_imageWizardSizeBuf), "%s",
                          m_imageProviderConfig.defaultSize.c_str());
        }
        m_imageWizardApiKeyBuf[0] = '\0';
    }

    void AgentPanels::applyImageWizardStep1()
    {
        m_imageProviderConfig.apiType = static_cast<agent::ImageApiType>(m_imageWizardApiType);
        m_imageProviderConfig.endpoint = m_imageWizardEndpointBuf;
        m_imageProviderConfig.model = m_imageWizardModelBuf;
        m_imageProviderConfig.defaultSize = m_imageWizardSizeBuf;
#ifndef __EMSCRIPTEN__
        if (m_imageWizardApiKeyBuf[0] != '\0')
        {
            m_imageProviderConfig.apiKey = m_imageWizardApiKeyBuf;
            m_imageWizardApiKeyBuf[0] = '\0';
        }
#endif
        saveSettings();
    }

    void AgentPanels::renderImageProviderSetupWizard()
    {
        ImGui::SetNextWindowSize(ImVec2(520.f, 400.f), ImGuiCond_FirstUseEver);
        if (!ImGui::Begin("Image Generation Setup Wizard", &m_showImageSetupWizard))
        {
            ImGui::End();
            return;
        }

        setupWizard::renderStepHeader(m_imageWizardStep, kImageWizardSteps);

        if (m_imageWizardStep == 0)
        {
            ImGui::TextWrapped("Choose an image generation backend:");
            ImGui::Spacing();
            std::vector<char const *> labels;
            labels.reserve(std::size(kImagePresets));
            for (auto const & p : kImagePresets)
            {
                labels.push_back(p.label);
            }
            setupWizard::renderPresetList(labels, m_imageWizardPresetIndex);
            ImGui::Spacing();
            if (setupWizard::renderNavigation(false, "Next >") == setupWizard::NavAction::Forward)
            {
                auto const & p = kImagePresets[static_cast<std::size_t>(m_imageWizardPresetIndex)];
                m_imageWizardApiType = static_cast<int>(p.apiType);
                std::snprintf(m_imageWizardEndpointBuf, sizeof(m_imageWizardEndpointBuf), "%s",
                              p.endpoint);
                std::snprintf(m_imageWizardModelBuf, sizeof(m_imageWizardModelBuf), "%s", p.model);
                std::snprintf(m_imageWizardSizeBuf, sizeof(m_imageWizardSizeBuf), "%s",
                              p.defaultSize);
                m_imageWizardApiKeyBuf[0] = '\0';
                m_imageWizardStep = 1;
            }
        }
        else if (m_imageWizardStep == 1)
        {
            auto const & p = kImagePresets[static_cast<std::size_t>(m_imageWizardPresetIndex)];
            char const * imgApiTypes[] = {
              "OpenAI-compatible (/images/generations)",
              "SD WebUI / Forge (/sdapi/v1/txt2img)",
              "Google Gemini / Imagen"};
            ImGui::Combo("Image Backend", &m_imageWizardApiType, imgApiTypes, 3);
            ImGui::InputText("Image Endpoint", m_imageWizardEndpointBuf,
                             sizeof(m_imageWizardEndpointBuf));
            ImGui::InputText("Image Model", m_imageWizardModelBuf, sizeof(m_imageWizardModelBuf));
            ImGui::InputText("Default Image Size", m_imageWizardSizeBuf,
                             sizeof(m_imageWizardSizeBuf));
            ImGui::Spacing();
#ifdef __EMSCRIPTEN__
            // Browser builds edit the live config through the DOM credential form; the wizard
            // only guides the remaining fields and applies them at Finish.
            renderImageCredentialEditor();
#else
            ImGui::InputText(p.keyOptional ? "API Key (optional)" : "API Key",
                             m_imageWizardApiKeyBuf, sizeof(m_imageWizardApiKeyBuf),
                             ImGuiInputTextFlags_Password);
#endif
            ImGui::Spacing();
            bool const canContinue = m_imageWizardEndpointBuf[0] != '\0';
            if (setupWizard::renderNavigation(true, "Apply & Continue >", canContinue)
                == setupWizard::NavAction::Forward)
            {
                applyImageWizardStep1();
                m_imageWizardStep = 2;
            }
        }
        else
        {
            char const * backendNames[] = {"OpenAI-compatible", "SD WebUI / Forge",
                                           "Google Gemini / Imagen"};
            int const apiType = std::clamp(m_imageWizardApiType, 0, 2);
            ImGui::TextWrapped("Backend: %s", backendNames[apiType]);
            ImGui::TextWrapped("Endpoint: %s", m_imageWizardEndpointBuf);
            if (m_imageWizardModelBuf[0] != '\0')
            {
                ImGui::TextWrapped("Model: %s", m_imageWizardModelBuf);
            }
            ImGui::TextWrapped("Default size: %s", m_imageWizardSizeBuf);
#ifdef __EMSCRIPTEN__
            ImGui::TextDisabled("Credential configured through the browser form.");
#else
            ImGui::TextDisabled("Credential: %s", m_imageProviderConfig.apiKey.empty()
                                                      ? "not configured"
                                                      : "configured");
#endif
            ImGui::Spacing();
            if (setupWizard::renderNavigation(true, "Finish") == setupWizard::NavAction::Forward)
            {
                applyImageWizardStep1();
                m_showImageSetupWizard = false;
            }
        }
        ImGui::End();
    }

} // namespace gladius::ui
