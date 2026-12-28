#include "AgentPanels.h"
#include "ViewportPickComment.h"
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
#include "../io/ImageNormalizer.h"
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
    bool AgentPanels::stageSurfaceComment(std::string const & text, StagedSurfaceComment const & comment)
    {
        if (!m_document || !comment.isCurrent(*m_document) || !m_prompt.draft().empty() || m_surfaceComment)
        {
            return false;
        }
        m_surfaceComment = std::make_shared<StagedSurfaceComment>(comment);
        m_prompt.setDraft(text);
        setVisible(true);
        return true;
    }

    void AgentPanels::submitComposer()
    {
        if (m_surfaceComment)
        {
            if (!m_document || !m_surfaceComment->isCurrent(*m_document))
            {
                m_lastError = "The staged surface pick is stale. Remove it or pick the surface again.";
                return;
            }
            if (m_prompt.draft().find_first_not_of(" \t\r\n") == std::string::npos)
            {
                m_lastError = "Enter a comment before sending the surface pick.";
                return;
            }
            if (!m_running.load() && !hasUsableModel())
            {
                m_lastError = "No provider or model is ready to answer";
                m_lastProviderError = agent::classifyErrorText(m_lastError, true);
                return;
            }
            if (m_running.load() && m_steering.size() >= m_steering.capacity())
            {
                m_lastError = "The steering queue is full. Send the surface pick after this run.";
                return;
            }
            auto context = m_surfaceComment->context;
            context["section_image_attached"] = false;
            if (!m_surfaceComment->sectionPng.empty() && primaryModelSupportsVision() &&
                m_policy.privacy().allowReferenceImages)
            {
                if (!attachImageBytes("surface-cross-section.png", m_surfaceComment->sectionPng, "image/png"))
                {
                    return;
                }
                context["section_image_attached"] = true;
            }
            m_prompt.setDraft(m_prompt.draft() + "\n\nSurface pick context:\n" + context.dump());
            m_surfaceComment.reset();
        }
        // Recorded before the draft is consumed: a prompt the user sent is worth recalling even
        // when a run is already active and the text becomes a steering message.
        recordPromptHistory(m_prompt.draft());
        if (m_running.load())
        {
            queueSteer();
            return;
        }
        startRun(m_prompt.consumeDraft());
    }

    void AgentPanels::queueSteer()
    {
        std::string const text = m_prompt.consumeDraft();
        agent::SteeringMessage steer;
        steer.text = text;
        steer.submittedAt = std::chrono::steady_clock::now();
        for (auto & img : m_pendingImages)
        {
            if (!img.comment.empty())
            {
                steer.text += "\n[Attached image '" + img.filename + "' comment: " + img.comment
                            + "]";
            }
            if (m_imageViewer.isOpen() && m_imageViewer.currentKey() == img.previewKey)
            {
                m_imageViewer.close();
            }
            steer.images.emplace_back(
              agent::ImageContent{std::move(img.bytes), std::move(img.mimeType)});
        }
        m_pendingImages.clear();

        if (steer.text.empty() && steer.images.empty())
        {
            return;
        }
        if (!m_steering.push(std::move(steer)))
        {
            m_lastError = std::to_string(m_steering.capacity())
                        + " steering messages are already queued - send after this run";
            return;
        }
        m_lastError.clear();
        m_lastProviderError = {};
    }

    void AgentPanels::restoreSteers(std::vector<agent::SteeringMessage> steers)
    {
        if (steers.empty())
        {
            return;
        }
        // Re-enter the composer rather than answering itself: the user decides whether the message
        // still applies now that the run is over.
        std::string draft = m_prompt.draft();
        for (auto & steer : steers)
        {
            if (!draft.empty())
            {
                draft += "\n\n";
            }
            draft += steer.text;
            for (auto & image : steer.images)
            {
                m_pendingImages.emplace_back(
                  PendingImageAttachment{"steered image",
                                         std::move(image.data),
                                         std::move(image.mimeType),
                                         "",
                                         "steer_" + std::to_string(m_nextAttachmentId++)});
            }
        }
        m_prompt.setDraft(std::move(draft));
    }

    void AgentPanels::applyLeftoverSteers()
    {
        std::vector<agent::SteeringMessage> leftovers;
        {
            std::lock_guard<std::mutex> lock(m_leftoverSteersMutex);
            leftovers.swap(m_leftoverSteers);
        }
        // Messages the user queued for a run they stopped come back to the composer; after a run
        // that simply finished they start the follow-up run the user had already typed.
        bool const stopped = m_runWasStopped;
        m_runWasStopped = false;
        if (stopped || leftovers.empty())
        {
            restoreSteers(std::move(leftovers));
        }
        else
        {
            std::vector<agent::SteeringMessage> rest(
              std::make_move_iterator(leftovers.begin() + 1),
              std::make_move_iterator(leftovers.end()));
            restoreSteers(std::move(rest));
            startRun(leftovers.front().text);
            for (auto & image : leftovers.front().images)
            {
                m_pendingImages.emplace_back(
                  PendingImageAttachment{"steered image",
                                         std::move(image.data),
                                         std::move(image.mimeType),
                                         "",
                                         "steer_" + std::to_string(m_nextAttachmentId++)});
            }
        }
        // Anything still waiting was queued for a run that is over.
        restoreSteers(m_steering.drain());
        applyPendingGoalEdit();
        m_requirementEdits.applyTo(m_graph);
    }

    void AgentPanels::stopRun()
    {
        m_cancellation.requestCancellation();
        // A paused loop parks on the run thread; release it before joining or cancelling.
        m_runControl.resume();
        m_pendingLimitKind.reset();
        m_pendingLimitError.clear();
        m_pendingLimitUsed = 0;
        {
            std::lock_guard<std::mutex> lock(m_confirmMutex);
            m_confirmationResolved = true;
            m_confirmationApproved = false;
        }
        m_confirmCv.notify_all();
        // A question on screen would otherwise park the run thread forever.
        m_userDecisions.abandon("Run stopped");
        // Whatever the user queued for a run they just stopped goes back to them, not into a run
        // that never happens. The loop already handed back anything it had not consumed.
        m_steering.abandon();
        m_runWasStopped = true;
        m_autoRetryPending = false;
#ifdef __EMSCRIPTEN__
        m_webConfirmHandle = {};
        m_webRunTask.reset();
#else
        if (m_workerThread.joinable())
        {
            m_workerThread.join();
        }
#endif
        m_running.store(false);
    }

    void AgentPanels::applyModelContextLimit()
    {
        agent::ContextPolicy policy;
        int ctxLen = 0;
        for (auto const & prof : m_providerProfiles)
        {
            if (prof.id != m_primarySelection.profileId)
            {
                continue;
            }
            auto it = prof.modelMetadata.find(m_primarySelection.model);
            if (it != prof.modelMetadata.end() && it->second.contextLength > 0)
            {
                ctxLen = it->second.contextLength;
            }
            if (it != prof.modelMetadata.end() && it->second.maxOutputTokens > 0 &&
                m_maxOutputTokens > it->second.maxOutputTokens)
            {
                // The endpoint rejects more completion tokens than the model supports, so a
                // manually configured budget is clamped to the discovered ceiling.
                m_maxOutputTokens = it->second.maxOutputTokens;
            }
            break;
        }
        if (m_contextWindowTokens > 0)
        {
            ctxLen = m_contextWindowTokens;
        }
        if (ctxLen > 0)
        {
            // Reserve 25% for system prompt, tool definitions, and completion tokens.
            policy.maxContextTokens = (static_cast<std::size_t>(ctxLen) * 3u) / 4u;
            if (m_maxOutputTokens > ctxLen / 2)
            {
                m_maxOutputTokens = std::max(1024, ctxLen / 4);
            }
        }
        policy.maxImagesInHistory = 2;
        policy.imagePruneChunk = 2;
        // The token budget alone does not keep a request acceptable: an endpoint also refuses a body
        // that is too large to read, which is a byte limit no token count sees. Sized well under the
        // smallest request-body limit in use so the history is pruned before the request is refused.
        policy.maxPayloadBytes = io::ImageSizeBudget::kMaxAggregateImageBytes
                              + io::ImageSizeBudget::kMaxAggregateImageBytes / 2;
        m_contextBuilder.setContextPolicy(policy);
    }



} // namespace gladius::ui
