#include "AgentPanels.h"
#include "../design/ManufacturingValidator.h"

#include "AgentRequestTuning.h"
#include "ClipboardImageHelper.h"
#include "WebCredentialDialog.h"
#include "AgentDemoState.h"
#include "OrbitalCamera.h"
#include "SignalColors.h"
#include "../ConfigManager.h"
#include "../Document.h"
#include "../compute/ApplicationComputeRuntime.h"
#include "../compute/AsyncTaskBridge.h"
#if defined(GLADIUS_ENABLE_WEBGPU)
#include "../webgpu/WebGPUComputeContext.h"
#endif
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
#if defined(__has_include) && __has_include(<stb_image.h>)
#define GLADIUS_HAS_STB_IMAGE 1
#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>
#else
#define GLADIUS_HAS_STB_IMAGE 0
#include <lodepng.h>
#endif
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
#include <string>
#include <string_view>

namespace gladius::ui
{
    bool decodeImageToRgba(std::vector<std::byte> const & imageBytes,
                           std::vector<unsigned char> & rgbaOut,
                           unsigned & widthOut,
                           unsigned & heightOut)
    {
        rgbaOut.clear();
        widthOut = 0;
        heightOut = 0;
        if (imageBytes.empty()
            || imageBytes.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        {
            return false;
        }
#if GLADIUS_HAS_STB_IMAGE
        int w = 0;
        int h = 0;
        int channels = 0;
        unsigned char * decoded = stbi_load_from_memory(
          reinterpret_cast<stbi_uc const *>(imageBytes.data()),
          static_cast<int>(imageBytes.size()),
          &w,
          &h,
          &channels,
          4);
        if (decoded == nullptr || w <= 0 || h <= 0)
        {
            if (decoded != nullptr)
            {
                stbi_image_free(decoded);
            }
            return false;
        }
        std::size_t const totalBytes =
          static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u;
        rgbaOut.assign(decoded, decoded + totalBytes);
        stbi_image_free(decoded);
        widthOut = static_cast<unsigned>(w);
        heightOut = static_cast<unsigned>(h);
        return true;
#else
        unsigned w = 0;
        unsigned h = 0;
        unsigned const err = lodepng::decode(
          rgbaOut,
          w,
          h,
          reinterpret_cast<unsigned char const *>(imageBytes.data()),
          imageBytes.size());
        if (err != 0 || w == 0 || h == 0)
        {
            rgbaOut.clear();
            return false;
        }
        widthOut = w;
        heightOut = h;
        return true;
#endif
    }

    AgentPanels::AgentPanels()
        : m_executor(m_registry,
                     [this](tools::ToolDefinition const & def, nlohmann::json const & args) {
                         return m_policy.evaluateTool(def, args);
                     })
    {
        m_credentialStore = agent::createCredentialStore();
        m_knowledge.setStoragePath(agent::KnowledgeStore::defaultStoragePath());
        (void) m_knowledge.load();
        (void) m_catalogue.loadDefaultCatalogue();
        (void) m_manufacturingRules.loadDefaultCatalogue();

        m_toolCtx = std::make_unique<design::DesignToolContext>(design::DesignToolContext{
          m_graph,
          m_catalogue,
          m_transactions,
          m_checkpoints,
          nullptr,
          &m_manufacturingRules,
          /*manufacturingRulesUserFile=*/{},
          [this](int w,
                 int h,
                 std::string const & cam,
                 compute::ProjectionMode projection) -> coro::task<design::ViewportCaptureResult> {
              design::ViewportCaptureResult result;
              if (!m_document)
              {
                  result.error = "Viewport capture requires an active document";
                  co_return result;
              }
              try
              {
#if defined(GLADIUS_ENABLE_OPENCL)
                  if (auto core = m_document->getCore())
                  {
                      (void) core->prepareImageRendering();
                  }
#endif
                  auto const clampedW = static_cast<std::uint32_t>(std::clamp(w, 64, 1024));
                  auto const clampedH = static_cast<std::uint32_t>(std::clamp(h, 64, 1024));
                  std::string effectiveCam = cam;
                  auto effectiveProjection = projection;
                  constexpr std::string_view kPerspectivePrefix = "perspective:";
                  constexpr std::string_view kOrthographicPrefix = "orthographic:";
                  if (effectiveCam.rfind(kPerspectivePrefix, 0) == 0)
                  {
                      effectiveProjection = compute::ProjectionMode::Perspective;
                      effectiveCam.erase(0, kPerspectivePrefix.size());
                  }
                  else if (effectiveCam.rfind(kOrthographicPrefix, 0) == 0)
                  {
                      effectiveProjection = compute::ProjectionMode::Orthographic;
                      effectiveCam.erase(0, kOrthographicPrefix.size());
                  }
                  auto const pumpWebGpu = [this]
                  {
                      if (auto * runtime = m_document->getBackendRuntime())
                      {
                          if (auto context = runtime->getWebGPUContext())
                          {
                              context->processEvents();
                          }
                      }
                  };
                  auto const viewportBounds =
                    co_await compute::driveAsyncTask(compute::resolveViewportBoundsAsync(*m_document),
                                                     pumpWebGpu);

                  constexpr float kQuarterPi = 0.7853981633974483f;
                  std::pair<float, float> pitchYaw{kQuarterPi * 0.8f, -2.0f};
                  if (effectiveCam == "front")
                      pitchYaw = {0.0f, -1.5707963f};
                  else if (effectiveCam == "back")
                      pitchYaw = {0.0f, 1.5707963f};
                  else if (effectiveCam == "top")
                      pitchYaw = {1.55f, -1.5707963f};
                  else if (effectiveCam == "bottom")
                      pitchYaw = {-1.55f, -1.5707963f};
                  else if (effectiveCam == "side" || effectiveCam == "right")
                      pitchYaw = {0.0f, -3.1415927f};
                  else if (effectiveCam == "left")
                      pitchYaw = {0.0f, 0.0f};

                  auto const & b = viewportBounds.bounds;
                  BoundingBox bounds{float4{b.min[0], b.min[1], b.min[2], 0.0f},
                                     float4{b.max[0], b.max[1], b.max[2], 0.0f}};
                  std::optional<compute::RenderCamera> renderCam;
                  if (effectiveCam != "default"
                      || effectiveProjection == compute::ProjectionMode::Orthographic)
                  {
                      OrbitalCamera camera;
                      camera.setLookAt({(bounds.min.x + bounds.max.x) * 0.5f,
                                        (bounds.min.y + bounds.max.y) * 0.5f,
                                        (bounds.min.z + bounds.max.z) * 0.5f});
                      camera.setAngle(pitchYaw.first, pitchYaw.second);
                      camera.setProjectionMode(effectiveProjection);
                      camera.snapToTarget();
                      camera.adjustDistanceToTarget(
                        bounds,
                        static_cast<float>(clampedW),
                        static_cast<float>(clampedH),
                        OrbitalCamera::NEUTRAL_PROJECTION_SCALE);
                      camera.zoom(0.6f);
                      camera.snapToTarget();
                      auto const eye = camera.getEyePosition();
                      auto const matrix = camera.computeModelViewPerspectiveMatrix();
                      renderCam = compute::RenderCamera{
                        .eyePosition = {eye.x, eye.y, eye.z},
                        .forwardDirection = {matrix.s8, matrix.s9, matrix.sa},
                        .rightDirection = {matrix.s0, matrix.s1, matrix.s2},
                        .upDirection = {matrix.s4, matrix.s5, matrix.s6},
                        .projection = effectiveProjection};
                  }

                  compute::RenderSettingsSnapshot renderSettings{};
                  if (effectiveProjection == compute::ProjectionMode::Orthographic)
                  {
                      auto const frame = compute::fitOrthographicFrame(
                        *renderCam, viewportBounds.bounds, clampedW, clampedH);
                      renderCam = frame.camera;
                      renderSettings = frame.settings;
                      result.framing = {{"projection", "orthographic"},
                                        {"width", clampedW},
                                        {"height", clampedH},
                                        {"mmPerPixel", frame.mmPerPixel},
                                        {"orthographicWidthMm", frame.widthMm},
                                        {"orthographicHeightMm", frame.heightMm}};
                  }
                  else
                  {
                      result.framing = {{"projection", "perspective"},
                                        {"width", clampedW},
                                        {"height", clampedH},
                                        {"scale", "depth-dependent"}};
                  }
                  result.framing.update(viewportBounds.toJson());
                  renderSettings.flags = compute::RENDER_FLAG_DISABLE_AO |
                                         compute::RENDER_FLAG_DISABLE_SHADOWS |
                                         compute::RENDER_FLAG_ENABLE_TRANSLUCENCY;

#if defined(GLADIUS_ENABLE_WEBGPU)
                  auto const png = co_await compute::driveAsyncTask(
                    m_document->createThumbnailPngAsync(clampedW, clampedH, renderCam, renderSettings),
                    pumpWebGpu);
#else
                  auto const png = m_document->createThumbnailPng(
                    clampedW, clampedH, renderCam, renderSettings);
#endif
                  // The renderer may have framed the capture with a clipped or fallback box; the
                  // reason belongs next to the image so the model can fix the extent.
                  if (auto const captureFailure = m_document->getCaptureBoundsFailure();
                      captureFailure.has_value())
                  {
                      result.framing.update(captureFailure->toJson());
                      result.framing["boundsAuthoritative"] = false;
                  }
                  if (png.data.empty())
                  {
                      result.error = "Viewport renderer returned an empty PNG image";
                      co_return result;
                  }
                  result.png.resize(png.data.size());
                  std::transform(png.data.begin(), png.data.end(), result.png.begin(), [](unsigned char b) {
                      return static_cast<std::byte>(b);
                  });
              }
              catch (std::exception const & exception)
              {
                  result.error = std::string("Viewport capture failed: ") + exception.what();
              }
              co_return result;
          },
          {},
          [this]() { m_documentModifiedPending.store(true); },
          &m_skills,
          &m_todos,
          &m_knowledge,
          false,
          0,
          0,
          [this](agent::ImageGenerationRequest const & req,
                 io::CancellationToken const & cancellation)
            -> coro::task<agent::ImageGenerationResponse> {
              auto provider = agent::createImageProvider(m_imageProviderConfig);
              auto resp = co_await provider->generate(req, cancellation);
              if (resp.success && !resp.image.data.empty())
              {
                  m_eventQueue.push(agent::ImageGeneratedEvent{resp.image, req.prompt});
              }
              co_return resp;
          },
          // Autonomy can change between runs, so the policy is read when a question arrives.
          [this](agent::UserQuestion const & question, io::CancellationToken const & cancellation)
            -> coro::task<agent::UserDecisionResult> {
              co_return co_await agent::makeAskUserCallback(m_userDecisions, decisionPolicy())(
                question, cancellation);
          },
          0});
        m_toolCtx->validateModel = design::ManufacturingValidator::makeValidationCallback(
          m_toolCtx->document, m_catalogue, std::nullopt, &m_manufacturingRules);
        m_toolCtx->onDesignStateChanged = [this]() { publishUiSnapshot(); };
        m_toolCtx->libraryIndex = &m_libraryIndex;
        design::registerDesignTools(m_registry, *m_toolCtx);
        m_contextBuilder.setAvailableSkills(m_registry, m_skills);
    }

    AgentPanels::~AgentPanels()
    {
        stopRun();
#ifdef __EMSCRIPTEN__
        m_webModelFetchTask.reset();
#else
        if (m_modelFetchThread.joinable())
        {
            m_modelFetchThread.join();
        }
        m_imageFetchCancel.requestCancellation();
        if (m_imageFetchThread.joinable())
        {
            m_imageFetchThread.join();
        }
#endif
        saveSessionState();
        releaseTextures();
    }

    void AgentPanels::releaseTextures()
    {
#if defined(GLADIUS_UI_BACKEND_OPENGL)
        for (auto & [key, tex] : m_previewTextures)
        {
            if (tex.glTextureId != 0)
            {
                GLuint id = tex.glTextureId;
                glDeleteTextures(1, &id);
                tex.glTextureId = 0;
            }
        }
#endif
        m_previewTextures.clear();
    }

    std::uintptr_t AgentPanels::getOrCreatePreviewTexture(std::string const & key,
                                                          std::vector<std::byte> const & imageBytes,
                                                          int & outW,
                                                          int & outH)
    {
        outW = 0;
        outH = 0;
        if (imageBytes.empty())
        {
            return 0;
        }
#if defined(GLADIUS_UI_BACKEND_OPENGL)
        auto it = m_previewTextures.find(key);
        if (it != m_previewTextures.end() && it->second.sourceBytes == imageBytes.size()
            && it->second.glTextureId != 0)
        {
            outW = it->second.width;
            outH = it->second.height;
            return static_cast<std::uintptr_t>(it->second.glTextureId);
        }

        std::vector<unsigned char> rgba;
        unsigned w = 0;
        unsigned h = 0;
        if (!decodeImageToRgba(imageBytes, rgba, w, h))
        {
            return 0;
        }

        GLuint texId = 0;
        if (it != m_previewTextures.end() && it->second.glTextureId != 0)
        {
            texId = it->second.glTextureId;
        }
        else
        {
            glGenTextures(1, &texId);
        }

        glBindTexture(GL_TEXTURE_2D, texId);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexImage2D(GL_TEXTURE_2D,
                     0,
                     GL_RGBA,
                     static_cast<GLsizei>(w),
                     static_cast<GLsizei>(h),
                     0,
                     GL_RGBA,
                     GL_UNSIGNED_BYTE,
                     rgba.data());
        glBindTexture(GL_TEXTURE_2D, 0);

        CachedTexture entry;
        entry.glTextureId = texId;
        entry.textureId = static_cast<std::uintptr_t>(texId);
        entry.width = static_cast<int>(w);
        entry.height = static_cast<int>(h);
        entry.sourceBytes = imageBytes.size();
        m_previewTextures[key] = std::move(entry);
        outW = static_cast<int>(w);
        outH = static_cast<int>(h);
        return static_cast<std::uintptr_t>(texId);
#elif defined(GLADIUS_UI_BACKEND_WEBGPU)
        auto it = m_previewTextures.find(key);
        if (it != m_previewTextures.end() && it->second.sourceBytes == imageBytes.size()
            && it->second.textureId != 0)
        {
            outW = it->second.width;
            outH = it->second.height;
            return it->second.textureId;
        }

        auto * runtime = m_document != nullptr ? m_document->getBackendRuntime() : nullptr;
        auto webgpuCtx = runtime != nullptr ? runtime->getWebGPUContext() : nullptr;
        if (!webgpuCtx || !webgpuCtx->isValid())
        {
            return 0;
        }

        std::vector<unsigned char> rgba;
        unsigned w = 0;
        unsigned h = 0;
        if (!decodeImageToRgba(imageBytes, rgba, w, h))
        {
            return 0;
        }

        webgpu::WebGPUComputeContext::DeviceLock const deviceLock(*webgpuCtx);
        wgpu::TextureDescriptor descriptor;
        descriptor.label = "Gladius Agent Preview Texture";
        descriptor.usage = wgpu::TextureUsage::CopyDst | wgpu::TextureUsage::TextureBinding;
        descriptor.dimension = wgpu::TextureDimension::e2D;
        descriptor.size = {.width = w, .height = h, .depthOrArrayLayers = 1u};
        descriptor.format = wgpu::TextureFormat::RGBA8Unorm;
        descriptor.mipLevelCount = 1u;
        descriptor.sampleCount = 1u;

        auto texture = webgpuCtx->getDevice().CreateTexture(&descriptor);
        auto textureView = texture ? texture.CreateView() : wgpu::TextureView{};
        if (!texture || !textureView)
        {
            return 0;
        }

        auto const rowBytes = static_cast<std::size_t>(w) * 4u;
        auto const alignedBytesPerRow = (rowBytes + 255u) & ~std::size_t{255u};
        std::vector<unsigned char> uploadData(alignedBytesPerRow * h, 0u);
        for (unsigned row = 0u; row < h; ++row)
        {
            std::copy_n(rgba.data() + row * rowBytes,
                        rowBytes,
                        uploadData.data() + row * alignedBytesPerRow);
        }

        wgpu::TexelCopyTextureInfo destination;
        destination.texture = texture;
        wgpu::TexelCopyBufferLayout layout;
        layout.bytesPerRow = static_cast<std::uint32_t>(alignedBytesPerRow);
        layout.rowsPerImage = h;
        wgpu::Extent3D writeSize{.width = w, .height = h, .depthOrArrayLayers = 1u};
        webgpuCtx->getQueue().WriteTexture(&destination,
                                           uploadData.data(),
                                           uploadData.size(),
                                           &layout,
                                           &writeSize);

        CachedTexture entry;
        entry.wgpuTexture = std::move(texture);
        entry.wgpuTextureView = std::move(textureView);
        entry.textureId = reinterpret_cast<std::uintptr_t>(entry.wgpuTextureView.Get());
        entry.width = static_cast<int>(w);
        entry.height = static_cast<int>(h);
        entry.sourceBytes = imageBytes.size();

        std::uintptr_t const id = entry.textureId;
        m_previewTextures[key] = std::move(entry);
        outW = static_cast<int>(w);
        outH = static_cast<int>(h);
        return id;
#else
        (void) key;
        return 0;
#endif
    }

    void AgentPanels::setVisible(bool visible)
    {
        m_visible = visible;
        if (m_configManager != nullptr)
        {
            m_configManager->setValue<bool>("Agent", "panelVisible", m_visible);
            m_configManager->save();
        }
    }

    void AgentPanels::toggleVisible()
    {
        setVisible(!m_visible);
    }

    void AgentPanels::bind(Document * document,
                           ConfigManager * configManager,
                           std::function<void()> onDocumentModified)
    {
        m_document = document;
        m_configManager = configManager;
        m_onDocumentModified = std::move(onDocumentModified);
        if (m_configManager != nullptr)
        {
            auto const userFile = m_configManager->getConfigDir() / "manufacturing_rules.json";
            (void) m_manufacturingRules.loadUserOverrides(userFile);
            if (m_toolCtx)
            {
                m_toolCtx->manufacturingRulesUserFile = userFile;
            }
        }
        if (m_toolCtx)
        {
            m_toolCtx->document = document;
        }
        m_artifacts.bind(m_graph,
                         m_todos,
                         m_checkpoints,
                         document,
                         [this]()
                         {
                             if (m_onDocumentModified)
                             {
                                 m_onDocumentModified();
                             }
                         },
                         [this](std::string const & key,
                                std::vector<std::byte> const & pngBytes,
                                int & outW,
                                int & outH)
                         { return getOrCreatePreviewTexture(key, pngBytes, outW, outH); });
        m_artifacts.setRequirementSource(
          [this]() { return m_requirementEdits.mergedView(uiGraph()); });
        loadSettings();
        loadSessionState();
        loadPromptHistory();
        applyDemoSession();
    }

} // namespace gladius::ui
