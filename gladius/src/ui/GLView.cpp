#include "GLView.h"
#include "Theme.h"
#include "FontGlyphRanges.h"
#include "../IconFontCppHeaders/IconsFontAwesome5.h"
#if defined(GLADIUS_UI_BACKEND_OPENGL)
#include <glad/glad.h>
#include <imgui_impl_opengl2.h>
#elif defined(GLADIUS_UI_BACKEND_WEBGPU)
#include <imgui_impl_wgpu.h>
#include "../webgpu/WebGPUComputeContext.h"
#endif

#include <imgui_impl_glfw.h>
#ifdef _WIN32
#include <imgui_impl_win32.h>
#endif
#include "imgui.h"
#ifdef ENABLE_UI_TESTING
// Fix X11 collision
#ifdef KeyPress
#undef KeyPress
#endif
#include "imgui_te_engine.h"
#include "imgui_te_context.h"
#include "imgui_te_ui.h"
#endif

#include <GLFW/glfw3.h>

#ifdef __EMSCRIPTEN__
#include <cmrc/cmrc.hpp>
CMRC_DECLARE(gladius_resources);
#endif

#if defined(GLADIUS_UI_BACKEND_WEBGPU) && defined(__linux__) && !defined(__EMSCRIPTEN__)
#define GLFW_EXPOSE_NATIVE_X11
#endif
#if defined(_WIN32)
#define GLFW_EXPOSE_NATIVE_WIN32
#endif
#if defined(__APPLE__)
#define GLFW_EXPOSE_NATIVE_COCOA
#include "WebGpuSurfaceMac.h"
#endif
#if (defined(GLADIUS_UI_BACKEND_WEBGPU) && !defined(__EMSCRIPTEN__)) || defined(_WIN32) || defined(__APPLE__)
#include <GLFW/glfw3native.h>
#endif
#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#include <emscripten/html5.h>
#endif
#include "Profiling.h"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fmt/format.h>
#include <iostream>
#include <string_view>
#include <sago/platform_folders.h>
#include <thread>
#include <lodepng.h>

namespace gladius
{

    GLView::GLView() = default;

#if defined(__APPLE__) && defined(GLADIUS_UI_BACKEND_WEBGPU)
    /// ImGui's GLFW backend refreshes the monitor list every frame. On macOS a
    /// monitor can temporarily lose its NSScreen association, which makes GLFW
    /// report the two platform errors below before continuing with defaults.
    /// They are harmless log noise, so they are filtered out.
    bool isBenignMacMonitorError(int error, const char * description)
    {
        if (error != GLFW_PLATFORM_ERROR || description == nullptr)
        {
            return false;
        }

        std::string_view const message{description};
        return message.find("Cannot query workarea without screen") != std::string_view::npos ||
               message.find("Cannot query content scale without screen") != std::string_view::npos;
    }
#endif

    void errorCallback(int error, const char * description)
    {
#if defined(__APPLE__) && defined(GLADIUS_UI_BACKEND_WEBGPU)
        if (isBenignMacMonitorError(error, description))
        {
            return;
        }
#endif
        // Validate description pointer to prevent potential buffer overruns
        if (description != nullptr)
        {
            std::cerr << "Error: " << error << " " << description << "\n";
        }
        else
        {
            std::cerr << "Error: " << error << " (no description)\n";
        }
    }

#if (defined(__EMSCRIPTEN__) || defined(__APPLE__)) && defined(GLADIUS_UI_BACKEND_WEBGPU)
    /**
     * @brief Scale finalized draw data from logical units to physical backbuffer pixels.
     *
     * The bundled WebGPU backend builds its orthographic projection from
     * DisplayPos/DisplaySize only, while it derives viewport, scissor and clip
     * rects from FramebufferScale * DisplaySize. On a HiDPI display that leaves
     * the UI in the top left quarter of the window, so the draw data is scaled
     * uniformly and FramebufferScale is reset to one.
     */
    void scaleDrawDataToFramebuffer(ImDrawData * const drawData)
    {
        if (drawData == nullptr)
        {
            return;
        }

        auto const framebufferScale = drawData->FramebufferScale;
        if (framebufferScale.x == 1.0f && framebufferScale.y == 1.0f)
        {
            return;
        }

        drawData->DisplayPos.x *= framebufferScale.x;
        drawData->DisplayPos.y *= framebufferScale.y;
        drawData->DisplaySize.x *= framebufferScale.x;
        drawData->DisplaySize.y *= framebufferScale.y;

        for (int listIndex = 0; listIndex < drawData->CmdLists.Size; ++listIndex)
        {
            ImDrawList * const drawList = drawData->CmdLists[listIndex];
            for (int vertexIndex = 0; vertexIndex < drawList->VtxBuffer.Size; ++vertexIndex)
            {
                ImVec2 & position = drawList->VtxBuffer[vertexIndex].pos;
                position.x *= framebufferScale.x;
                position.y *= framebufferScale.y;
            }
            for (int commandIndex = 0; commandIndex < drawList->CmdBuffer.Size; ++commandIndex)
            {
                ImVec4 & clipRect = drawList->CmdBuffer[commandIndex].ClipRect;
                clipRect.x *= framebufferScale.x;
                clipRect.y *= framebufferScale.y;
                clipRect.z *= framebufferScale.x;
                clipRect.w *= framebufferScale.y;
            }
        }

        drawData->FramebufferScale = ImVec2(1.0f, 1.0f);
    }
#endif

    GLView::~GLView()
    {
        // Only tear down if we actually initialized a window/context
        if (m_initialized)
        {
            // Explicitly save ImGui settings before destroying context
            if (!m_iniFileNameStorage.empty())
            {
                try
                {
                    ImGui::SaveIniSettingsToDisk(m_iniFileNameStorage.c_str());
                }
                catch (...)
                {
                    // Ignore save errors during destruction to prevent exceptions
                    std::cerr << "Warning: Failed to save ImGui settings during destruction\n";
                }
            }

            // Clear window user pointer to prevent dangling references
            if (m_window)
            {
                glfwSetWindowUserPointer(m_window, nullptr);
            }

#if defined(GLADIUS_UI_BACKEND_OPENGL)
            ImGui_ImplOpenGL2_Shutdown();
#elif defined(GLADIUS_UI_BACKEND_WEBGPU)
            if (m_webgpuRendererInitialized)
            {
                webgpu::WebGPUComputeContext::DeviceLock const lock(*m_webgpuContext);
                ImGui_ImplWGPU_Shutdown();
                m_webgpuRendererInitialized = false;
                if (m_webgpuSurface)
                {
                    m_webgpuSurface.Unconfigure();
                    m_webgpuSurface = nullptr;
                }
            }
            m_webgpuSurfaceWidth = 0u;
            m_webgpuSurfaceHeight = 0u;
#endif
            ImGui_ImplGlfw_Shutdown();
#ifdef __EMSCRIPTEN__
            EM_ASM({
                if (window.__gladiusClipboardView === $0) {
                    window.__gladiusClipboardView = 0;
                }
            }, reinterpret_cast<std::uintptr_t>(this));
#endif

#ifdef ENABLE_UI_TESTING
            if (m_testEngine)
            {
                ImGuiTestEngine_Stop(m_testEngine);
                ImGuiTestEngine_DestroyContext(m_testEngine);
                m_testEngine = nullptr;
            }
#endif

            ImGui::DestroyContext();
            // Terminate GLFW only after this view has released its native window.
            glfwTerminate();
        }
    }

    void GLView::ensureInitialized()
    {
        // Lazily create the window and GL context if not already done
        if (!m_initialized)
        {
            init();
        }
    }

#if defined(GLADIUS_UI_BACKEND_WEBGPU)
    void GLView::setWebGPUContext(std::shared_ptr<webgpu::WebGPUComputeContext> context)
    {
        m_webgpuContext = std::move(context);
    }
#endif

    void GLView::storeWindowSettings()
    {
        ImGuiIO & io = ImGui::GetIO();

        m_windowSettings.width = static_cast<int>(io.DisplaySize.x);
        m_windowSettings.height = static_cast<int>(io.DisplaySize.y);
        glfwGetWindowPos(m_window, &m_windowSettings.x, &m_windowSettings.y);

        // Explicitly save ImGui settings to ensure current window positions are stored
        if (!m_iniFileNameStorage.empty())
        {
            try
            {
                ImGui::SaveIniSettingsToDisk(m_iniFileNameStorage.c_str());
            }
            catch (const std::exception & ex)
            {
                std::cerr << "Warning: Failed to save ImGui settings: " << ex.what() << "\n";
            }
        }
    }

    void GLView::addViewCallBack(const ViewCallBack & func)
    {
        m_viewCallBacks.emplace_back(func);
    }

    void GLView::clearViewCallback()
    {
        m_viewCallBacks.clear();
    }

    void GLView::setRequestCloseCallBack(const ViewCallBack & func)
    {
        m_close = func;
    }

    void GLView::init()
    {
        LOG_SCOPE_DURATION_NAMED("GLView::init()");
        if (m_initialized)
        {
            return;
        }
        if (!glfwInit())
        {
            std::cerr << "Initialization of OpenGL context failed\n";
            return;
        }

        glfwSetErrorCallback(errorCallback);
    #if defined(GLADIUS_UI_BACKEND_OPENGL)
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 2);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 0);
    #else
        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    #endif

        m_window = glfwCreateWindow(
          1920, 1080, "Gladius - Advanced Cheese Grater Creator", nullptr, nullptr);

        if (!m_window)
        {
            std::cerr << "Window creation failed\n";
            glfwTerminate();
            return;
        }

#ifdef __EMSCRIPTEN__
        // GLFW initializes the canvas at the requested window size. Restore the
        // browser viewport's device-pixel backing size after window creation.
        EM_ASM({
            if (typeof window.gladiusResizeCanvasToDevicePixels === 'function') {
                window.gladiusResizeCanvasToDevicePixels();
            }
        });
#endif

        static auto staticDropCallback = [](GLFWwindow * window, int count, const char ** paths)
        {
            // Get the GLView instance from the window user pointer
            GLView * view = static_cast<GLView *>(glfwGetWindowUserPointer(window));
            if (view)
            {
                view->handleDropCallback(window, count, paths);
            }
        };

        // Set the window user pointer to this instance
        glfwSetWindowUserPointer(m_window, this);
        glfwSetDropCallback(m_window, staticDropCallback);

    #if defined(GLADIUS_UI_BACKEND_OPENGL)
        glfwMakeContextCurrent(m_window);
        if (!gladLoadGLLoader((GLADloadproc) glfwGetProcAddress))
        {
            std::cerr << "Initializing glad failed\n";
            glfwDestroyWindow(m_window);
            m_window = nullptr;
            glfwTerminate();
            return;
        }
        glShadeModel(GL_FLAT);
    #endif
        initImgUI();

        // Pointer device class decides the touch layout independently of window size.
        detectInputEnvironment();

        // determine hdpi scaling
        determineUiScale();
        static auto staticWindowSizeCallback = [](GLFWwindow * window, int width, int height)
        {
            // Get the GLView instance from the window user pointer
            GLView * view = static_cast<GLView *>(glfwGetWindowUserPointer(window));
            if (view)
            {
                view->determineUiScale();
            }
        };

        static auto staticContentScaleCallback = [](GLFWwindow * window, float xscale, float yscale)
        {
            // Get the GLView instance from the window user pointer
            GLView * view = static_cast<GLView *>(glfwGetWindowUserPointer(window));
            if (view)
            {
                view->determineUiScale(xscale, yscale);
            }
        };

        glfwSetWindowSizeCallback(m_window, staticWindowSizeCallback);
        glfwSetWindowContentScaleCallback(m_window, staticContentScaleCallback);

        applyFullscreenMode();
        m_initialized = true;
    }

    void GLView::setGladiusTheme(ImGuiIO & io)
    {
        ImGuiStyle & style = ImGui::GetStyle();
        style.AntiAliasedFill = true;
        style.AntiAliasedLines = true;
        io.FontAllowUserScaling = false;

        applyTheme(m_currentTheme);
    }

    void GLView::initImgUI()
    {
        LOG_SCOPE_DURATION_NAMED("GLView::initImgUI()");
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO & io = ImGui::GetIO();

        // Set up the UI configuration file path
#ifndef __EMSCRIPTEN__
        try
        {
            std::filesystem::path gladiusConfigDir =
              sago::getConfigHome() / std::filesystem::path{"gladius"};
            m_gladiusImgUiFilename = gladiusConfigDir / "ui.config";

            if (!std::filesystem::is_directory(gladiusConfigDir))
            {
                std::filesystem::create_directory(gladiusConfigDir);
            }

            // If our custom config doesn't exist yet but the default ImGui one does, copy it
            if (!std::filesystem::is_regular_file(m_gladiusImgUiFilename) && io.IniFilename &&
                std::filesystem::is_regular_file(io.IniFilename))
            {
                std::filesystem::copy_file(io.IniFilename, m_gladiusImgUiFilename);
            }
        }
        catch (const std::filesystem::filesystem_error & ex)
        {
            std::cerr << "Warning: Failed to set up UI config directory: " << ex.what() << "\n";
            // Fall back to default ImGui behavior
            m_gladiusImgUiFilename.clear();
        }
#else
        // Browser builds keep ImGui settings in browser-managed storage rather
        // than attempting to access a native configuration directory.
        io.IniFilename = nullptr;
#endif

        // Set the ini filename storage before using it
        if (!m_gladiusImgUiFilename.empty())
        {
            try
            {
                m_iniFileNameStorage = m_gladiusImgUiFilename.string();
                io.IniFilename = m_iniFileNameStorage.c_str();

                // If our custom config exists, load it immediately
                if (std::filesystem::is_regular_file(m_gladiusImgUiFilename))
                {
                    try
                    {
                        ImGui::LoadIniSettingsFromDisk(m_iniFileNameStorage.c_str());
                    }
                    catch (const std::exception & ex)
                    {
                        std::cerr << "Warning: Failed to load ImGui layout from "
                                  << m_iniFileNameStorage << ": " << ex.what()
                                  << ". Using default layout.\n";
                        // Continue with default layout - ImGui will handle this gracefully
                    }
                }
            }
            catch (const std::exception & ex)
            {
                std::cerr << "Warning: Failed to set up ImGui config file: " << ex.what() << "\n";
                // Clear the filename storage to use ImGui defaults
                m_iniFileNameStorage.clear();
                io.IniFilename = nullptr;
            }
        }
        else
        {
            // Use ImGui defaults if config setup failed
            m_iniFileNameStorage.clear();
            io.IniFilename = nullptr;
        }
#ifdef IMGUI_HAS_DOCK
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
#endif
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
        // io.ConfigFlags |= ImGuiConfigFlags_ViewportsEnable;
        io.ConfigWindowsMoveFromTitleBarOnly = true;
        io.ConfigInputTrickleEventQueue = true;

#ifdef __EMSCRIPTEN__
        // The browser build has no native config directory. Load the shipped
        // docking layout from the embedded resources as its initial layout.
        try
        {
            auto const resources = cmrc::gladius_resources::get_filesystem();
            if (resources.exists("src/imgui.ini"))
            {
                auto const layout = resources.open("src/imgui.ini");
                ImGui::LoadIniSettingsFromMemory(layout.begin(), layout.size());
            }
        }
        catch (const std::exception & ex)
        {
            std::cerr << "Warning: Failed to load embedded ImGui layout: " << ex.what() << "\n";
        }
#endif

        setGladiusTheme(io);

        auto const font_scaling_factor = 2.f;
        auto const font_size_in_pixels = 16.f;

        ui::buildCommonUiGlyphRanges(*io.Fonts, m_uiGlyphRanges);

        // Load main font with fallback
        if (!io.Fonts->AddFontFromFileTTF("misc/fonts/Roboto-Medium.ttf",
                                          font_size_in_pixels * font_scaling_factor,
                                          nullptr,
                                          m_uiGlyphRanges.Data))
        {
            std::cerr << "Warning: Could not load Roboto-Medium.ttf, using default font\n";
            io.Fonts->AddFontDefault();
        }

        // merge in icons from Font Awesome
        static const ImWchar icons_ranges[] = {ICON_MIN_FA, ICON_MAX_FA, 0};
        ImFontConfig icons_config;
        icons_config.MergeMode = true;
        icons_config.PixelSnapH = true;
        icons_config.GlyphOffset.y += 4.f;

        if (!io.Fonts->AddFontFromFileTTF("misc/fonts/fa-solid-900.ttf",
                                          font_size_in_pixels * font_scaling_factor,
                                          &icons_config,
                                          icons_ranges))
        {
            std::cerr
              << "Warning: Could not load fa-solid-900.ttf, icons may not display correctly\n";
        }

#if defined(GLADIUS_UI_BACKEND_WEBGPU)
        // The WebGPU renderer can become available after the first ImGui frame.
        // Build the CPU atlas now so ImGui::NewFrame can safely select a font.
        if (!io.Fonts->Build())
        {
            std::cerr << "Warning: Could not build the ImGui font atlas\n";
        }
#endif

        io.FontGlobalScale /= font_scaling_factor;

        // backup the style
        m_originalStyle = ImGui::GetStyle();

        // Setup Platform/Renderer bindings
#if defined(GLADIUS_UI_BACKEND_OPENGL)
        ImGui_ImplGlfw_InitForOpenGL(m_window, true);
        ImGui_ImplOpenGL2_Init();
#else
        ImGui_ImplGlfw_InitForOther(m_window, true);
#ifdef __EMSCRIPTEN__
        ImGui_ImplGlfw_InstallEmscriptenCallbacks(m_window, "#gladius-canvas");
        ImGuiPlatformIO & platformIO = ImGui::GetPlatformIO();
        platformIO.Platform_ClipboardUserData = this;
        platformIO.Platform_GetClipboardTextFn = [](ImGuiContext *) -> char const * {
            auto const * view =
              static_cast<GLView const *>(ImGui::GetPlatformIO().Platform_ClipboardUserData);
            return view != nullptr ? view->getWebClipboardText() : "";
        };
        platformIO.Platform_SetClipboardTextFn = [](ImGuiContext *, char const * text) {
            auto * view =
              static_cast<GLView *>(ImGui::GetPlatformIO().Platform_ClipboardUserData);
            std::string const value = (text != nullptr) ? text : "";
            if (view != nullptr)
            {
                view->setWebClipboardText(value);
            }
            EM_ASM({
                const ptr = $0;
                const len = $1;
                if (!ptr || len <= 0 || !navigator.clipboard || !navigator.clipboard.writeText) {
                    return;
                }
                const str = new TextDecoder("utf-8").decode(HEAPU8.subarray(ptr, ptr + len));
                navigator.clipboard.writeText(str).catch(() => {});
            }, value.data(), static_cast<int>(value.size()));
        };
        installWebTouchCallbacks();
        EM_ASM({
            window.__gladiusClipboardView = $0;
            if (!window.__gladiusPasteInstalled) {
                window.__gladiusPasteInstalled = true;
                window.addEventListener("paste", (e) => {
                    const viewPtr = window.__gladiusClipboardView;
                    if (!viewPtr || !e.clipboardData) {
                        return;
                    }
                    const text = e.clipboardData.getData("text/plain");
                    if (typeof text !== "string") {
                        return;
                    }
                    const bytes = new TextEncoder().encode(text);
                    const ptr = _malloc(bytes.length + 1);
                    HEAPU8.set(bytes, ptr);
                    HEAPU8[ptr + bytes.length] = 0;
                    _gladiusOnWebClipboardPaste(viewPtr, ptr);
                    _free(ptr);
                }, true);
            }
        }, reinterpret_cast<std::uintptr_t>(this));
#endif
#endif

#ifdef ENABLE_UI_TESTING
        m_testEngine = ImGuiTestEngine_CreateContext();
        ImGuiTestEngineIO& test_io = ImGuiTestEngine_GetIO(m_testEngine);
        test_io.ConfigVerboseLevel = ImGuiTestVerboseLevel_Info;
        test_io.ConfigVerboseLevelOnError = ImGuiTestVerboseLevel_Debug;
        test_io.ConfigRunSpeed = ImGuiTestRunSpeed_Fast;

        ImGuiTestEngine_Start(m_testEngine, ImGui::GetCurrentContext());
#endif
    }

#if defined(GLADIUS_UI_BACKEND_WEBGPU)
    void GLView::initializeWebGPURenderer()
    {
        if (!m_window || !m_webgpuContext || !m_webgpuContext->isValid() || m_webgpuRendererInitialized)
        {
            return;
        }

#ifndef __EMSCRIPTEN__
        webgpu::WebGPUComputeContext::DeviceLock const lock(*m_webgpuContext);
#endif

#if defined(__EMSCRIPTEN__)
        wgpu::EmscriptenSurfaceSourceCanvasHTMLSelector surfaceSource;
        surfaceSource.selector = "#gladius-canvas";
#elif defined(__linux__)
        wgpu::SurfaceSourceXlibWindow surfaceSource;
        surfaceSource.display = glfwGetX11Display();
        surfaceSource.window = static_cast<std::uint64_t>(glfwGetX11Window(m_window));
#elif defined(_WIN32)
        wgpu::SurfaceSourceWindowsHWND surfaceSource;
        surfaceSource.hinstance = GetModuleHandle(nullptr);
        surfaceSource.hwnd = glfwGetWin32Window(m_window);
#elif defined(__APPLE__)
        wgpu::SurfaceSourceMetalLayer surfaceSource = createMetalSurfaceSource(m_window);
        if (!surfaceSource.layer)
        {
            std::cerr << "Unable to create Metal surface for WebGPU\n";
            return;
        }
#else
        std::cerr << "WebGPU surfaces are not implemented for this platform\n";
        return;
#endif

        wgpu::SurfaceDescriptor surfaceDescriptor;
        surfaceDescriptor.nextInChain = &surfaceSource;
        m_webgpuSurface = m_webgpuContext->getInstance().CreateSurface(&surfaceDescriptor);
        if (!m_webgpuSurface)
        {
            std::cerr << "Unable to create the WebGPU window surface\n";
            return;
        }

        wgpu::SurfaceCapabilities capabilities;
        if (!m_webgpuSurface.GetCapabilities(m_webgpuContext->getAdapter(), &capabilities) ||
            capabilities.formatCount == 0u || capabilities.alphaModeCount == 0u)
        {
            std::cerr << "Unable to query WebGPU surface capabilities\n";
            m_webgpuSurface = nullptr;
            return;
        }

        m_webgpuSurfaceFormat = capabilities.formats[0];
        int framebufferWidth = 0;
        int framebufferHeight = 0;
        glfwGetFramebufferSize(m_window, &framebufferWidth, &framebufferHeight);
#ifdef __EMSCRIPTEN__
        int canvasWidth = EM_ASM_INT({
            var canvas = document.getElementById('gladius-canvas');
            return canvas ? canvas.width : 0;
        });
        int canvasHeight = EM_ASM_INT({
            var canvas = document.getElementById('gladius-canvas');
            return canvas ? canvas.height : 0;
        });
        if (canvasWidth > 0 && canvasHeight > 0)
        {
            framebufferWidth = canvasWidth;
            framebufferHeight = canvasHeight;
        }
#endif
        m_webgpuSurfaceWidth = static_cast<std::uint32_t>(std::max(framebufferWidth, 1));
        m_webgpuSurfaceHeight = static_cast<std::uint32_t>(std::max(framebufferHeight, 1));
        wgpu::SurfaceConfiguration configuration;
        configuration.device = m_webgpuContext->getDevice();
        configuration.format = m_webgpuSurfaceFormat;
        configuration.usage = wgpu::TextureUsage::RenderAttachment;
        configuration.width = m_webgpuSurfaceWidth;
        configuration.height = m_webgpuSurfaceHeight;
        configuration.alphaMode = wgpu::CompositeAlphaMode::Auto;
        configuration.presentMode = wgpu::PresentMode::Fifo;
        m_webgpuSurface.Configure(&configuration);

        ImGui_ImplWGPU_InitInfo initInfo{};
        initInfo.Device = m_webgpuContext->getDevice().Get();
        initInfo.NumFramesInFlight = 3;
        initInfo.RenderTargetFormat = static_cast<WGPUTextureFormat>(m_webgpuSurfaceFormat);
        initInfo.DepthStencilFormat = WGPUTextureFormat_Undefined;
        if (!ImGui_ImplWGPU_Init(&initInfo))
        {
            std::cerr << "Unable to initialize the ImGui WebGPU renderer\n";
            m_webgpuSurface.Unconfigure();
            m_webgpuSurface = nullptr;
            return;
        }

        m_webgpuRendererInitialized = true;
    }

    void GLView::renderWebGPUFrame()
    {
        if (!m_webgpuRendererInitialized || !m_webgpuContext || !m_webgpuSurface)
        {
            return;
        }
#ifdef __EMSCRIPTEN__
        if (!m_webgpuContext->isValid())
        {
            return;
        }
#endif

        int framebufferWidth = 0;
        int framebufferHeight = 0;
        glfwGetFramebufferSize(m_window, &framebufferWidth, &framebufferHeight);
#ifdef __EMSCRIPTEN__
        int canvasWidth = EM_ASM_INT({
            var canvas = document.getElementById('gladius-canvas');
            return canvas ? canvas.width : 0;
        });
        int canvasHeight = EM_ASM_INT({
            var canvas = document.getElementById('gladius-canvas');
            return canvas ? canvas.height : 0;
        });
        if (canvasWidth > 0 && canvasHeight > 0)
        {
            framebufferWidth = canvasWidth;
            framebufferHeight = canvasHeight;
        }
#endif
        if (framebufferWidth <= 0 || framebufferHeight <= 0)
        {
            return;
        }

        {
#ifndef __EMSCRIPTEN__
            webgpu::WebGPUComputeContext::DeviceLock const lock(*m_webgpuContext);
#endif
            auto const width = static_cast<std::uint32_t>(framebufferWidth);
            auto const height = static_cast<std::uint32_t>(framebufferHeight);
            if (width != m_webgpuSurfaceWidth || height != m_webgpuSurfaceHeight)
            {
                wgpu::SurfaceConfiguration configuration;
                configuration.device = m_webgpuContext->getDevice();
                configuration.format = m_webgpuSurfaceFormat;
                configuration.usage = wgpu::TextureUsage::RenderAttachment;
                configuration.width = width;
                configuration.height = height;
                configuration.alphaMode = wgpu::CompositeAlphaMode::Auto;
                configuration.presentMode = wgpu::PresentMode::Fifo;
                m_webgpuSurface.Configure(&configuration);
                m_webgpuSurfaceWidth = width;
                m_webgpuSurfaceHeight = height;
            }
            wgpu::SurfaceTexture surfaceTexture;
            m_webgpuSurface.GetCurrentTexture(&surfaceTexture);
            if (surfaceTexture.status != wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal &&
                surfaceTexture.status != wgpu::SurfaceGetCurrentTextureStatus::SuccessSuboptimal)
            {
                return;
            }

            wgpu::TextureView view = surfaceTexture.texture.CreateView();
            wgpu::CommandEncoder encoder = m_webgpuContext->getDevice().CreateCommandEncoder();
            wgpu::RenderPassColorAttachment colorAttachment;
            colorAttachment.view = view;
            colorAttachment.loadOp = wgpu::LoadOp::Clear;
            colorAttachment.storeOp = wgpu::StoreOp::Store;
            colorAttachment.clearValue = {0.14, 0.14, 0.14, 1.0};
            wgpu::RenderPassDescriptor renderPassDescriptor;
            renderPassDescriptor.colorAttachmentCount = 1u;
            renderPassDescriptor.colorAttachments = &colorAttachment;
            wgpu::RenderPassEncoder renderPass = encoder.BeginRenderPass(&renderPassDescriptor);

            ImGui_ImplWGPU_RenderDrawData(ImGui::GetDrawData(), renderPass.Get());

            renderPass.End();
            wgpu::CommandBuffer commandBuffer = encoder.Finish();
            m_webgpuContext->getQueue().Submit(1u, &commandBuffer);
#ifdef __EMSCRIPTEN__
            std::string const webgpuError = m_webgpuContext->getErrorMessage();
            if (!webgpuError.empty())
            {
                EM_ASM({
                    var status = document.getElementById('gladius-status');
                    if (status) status.textContent = UTF8ToString($0);
                }, webgpuError.c_str());
            }
#endif
#ifndef __EMSCRIPTEN__
            m_webgpuSurface.Present();
            m_webgpuContext->processEvents();
#endif
        }
    }
#endif

    auto GLView::isViewSettingsVisible() -> bool
    {
        return m_showViewSettings;
    }

    void GLView::setViewSettingsVisible(bool visible)
    {
        m_showViewSettings = visible;
    }

    void GLView::displayUI()
    {
        bool webgpuRendererInitializedLate = false;
#if defined(GLADIUS_UI_BACKEND_OPENGL)
        glDisable(GL_CULL_FACE);
        // Start the Dear ImGui frame
        ImGui_ImplOpenGL2_NewFrame();
#elif defined(GLADIUS_UI_BACKEND_WEBGPU)
        if (!m_webgpuRendererInitialized && m_webgpuContext && m_webgpuContext->isValid())
        {
            initializeWebGPURenderer();
        }
        if (m_webgpuRendererInitialized)
        {
    #ifdef __EMSCRIPTEN__
            ImGui_ImplWGPU_NewFrame();
    #else
            webgpu::WebGPUComputeContext::DeviceLock const lock(*m_webgpuContext);
            ImGui_ImplWGPU_NewFrame();
#endif
        }
#endif

        ImGui_ImplGlfw_NewFrame();

#ifdef __EMSCRIPTEN__
                {
                        ImGuiIO & io = ImGui::GetIO();
                        double canvasCssWidth = 0.0;
                        double canvasCssHeight = 0.0;
                        int canvasWidth = 0;
                        int canvasHeight = 0;
                        auto const cssSizeResult =
                            emscripten_get_element_css_size("#gladius-canvas", &canvasCssWidth, &canvasCssHeight);
                        auto const canvasSizeResult =
                            emscripten_get_canvas_element_size("#gladius-canvas", &canvasWidth, &canvasHeight);
                        if (cssSizeResult == EMSCRIPTEN_RESULT_SUCCESS &&
                                canvasSizeResult == EMSCRIPTEN_RESULT_SUCCESS && canvasCssWidth > 0.0 &&
                                canvasCssHeight > 0.0 && canvasWidth > 0 && canvasHeight > 0)
                        {
                                // GLFW mouse events are in CSS pixels, so keep ImGui layout and
                                // hit-testing in CSS coordinates until draw data is finalized.
                                io.DisplaySize = ImVec2(static_cast<float>(canvasCssWidth),
                                                                                static_cast<float>(canvasCssHeight));
                                io.DisplayFramebufferScale = ImVec2(
                                    static_cast<float>(canvasWidth) / io.DisplaySize.x,
                                    static_cast<float>(canvasHeight) / io.DisplaySize.y);
                        }
                }
#endif

// ImGuiTestEngineHook_PreNewFrame is handled natively when IMGUI_ENABLE_TEST_ENGINE is defined.

    // DisplaySize is final at this point on both backends, so the surface profile is per frame.
    updateSurfaceProfile();

        ImGui::NewFrame();


#ifdef ENABLE_UI_TESTING
        if (m_testEngine && m_show_demo_window)
        {
            ImGuiTestEngine_ShowTestEngineWindows(m_testEngine, NULL);
        }
#endif
        if (m_showViewSettings)
        {
            ImGui::Begin("Settings", &m_showViewSettings);
            if (ImGui::CollapsingHeader("Misc"))
            {
                // Window mode selector
                static const char * items[] = {"Windowed",
                                               "Fullscreen (Current Display)",
                                               "Fullscreen (Span Same Height Displays)"};
                int modeIndex = static_cast<int>(m_windowSettings.fullscreenMode);
                if (ImGui::Combo("Window Mode", &modeIndex, items, IM_ARRAYSIZE(items)))
                {
                    setFullscreenMode(static_cast<FullscreenMode>(modeIndex));
                }
                ImGui::Checkbox("Demo Window", &m_show_demo_window);
                if (m_show_demo_window)
                {
                    ImGui::ShowDemoWindow(&m_show_demo_window);
                }
                ImGui::TextUnformatted(fmt::format("Application average {} ms/frame, {} FPS",
                                                   1000.f / ImGui::GetIO().Framerate,
                                                   ImGui::GetIO().Framerate)
                                         .c_str());
            }

            // zoom / dpi scaling
            ImGui::Text("UI Scaling");
            ImGui::Text("Base: %.2f  User: %.2f  Total: %.2f", m_baseScale, m_userScale, m_uiScale);
            if (ImGui::SliderFloat("User UI Scaling", &m_userScale, 0.25f, 5.0f))
            {
                recomputeTotalScale();
            }
            ImGui::SameLine();
            if (ImGui::Button("Reset"))
            {
                resetUserScale();
            }

            ImGui::End();
        }
        // Set all scales in style to the same value
        ImGui::GetIO().FontGlobalScale = m_uiScale * 0.5f;
        ImGui::GetStyle() = m_originalStyle;
        ImGuiStyle & style = ImGui::GetStyle();
        style.ScaleAllSizes(m_uiScale);
        applyCompactStyle(style);

        auto const viewCallbacksStart =
          m_uiFpsBenchmark ? ui::UiFpsBenchmark::Clock::now()
                           : ui::UiFpsBenchmark::Clock::time_point{};
        for (std::size_t callbackIndex = 0; callbackIndex < m_viewCallBacks.size(); ++callbackIndex)
        {
            m_viewCallBacks[callbackIndex]();
        }
        m_uiFpsBenchmarkViewCallbacksMs =
          m_uiFpsBenchmark
            ? std::chrono::duration<double, std::milli>(
                ui::UiFpsBenchmark::Clock::now() - viewCallbacksStart)
                .count()
            : 0.0;


#if defined(GLADIUS_UI_BACKEND_WEBGPU)
        // Compute initialization can complete from the UI callback above. In that
        // case initialize the renderer before finalizing this same ImGui frame.
        if (!m_webgpuRendererInitialized && m_webgpuContext && m_webgpuContext->isValid())
        {
            initializeWebGPURenderer();
            webgpuRendererInitializedLate = true;
        }
#endif

        // Rendering
        try {
            ImGui::Render();
        } catch (std::exception const & ex) {
            (void)ex; // ex is only consumed by the Emscripten diagnostics below
#ifdef __EMSCRIPTEN__
            EM_ASM({
                var msg = UTF8ToString($0);
                var status = document.getElementById('gladius-status');
                if (status) status.textContent = 'ImGui::Render EXC: ' + msg;
            }, ex.what());
#endif
        }
#if (defined(__EMSCRIPTEN__) || defined(__APPLE__)) && defined(GLADIUS_UI_BACKEND_WEBGPU)
        scaleDrawDataToFramebuffer(ImGui::GetDrawData());
#endif
        ImGuiIO & io = ImGui::GetIO();
    #if defined(GLADIUS_UI_BACKEND_OPENGL)
        glViewport(0, 0, (GLsizei) io.DisplaySize.x, (GLsizei) io.DisplaySize.y);
        glUseProgram(0);
        ImGui_ImplOpenGL2_RenderDrawData(ImGui::GetDrawData());
    #elif defined(GLADIUS_UI_BACKEND_WEBGPU)
        if (!webgpuRendererInitializedLate)
        {
            try {
                renderWebGPUFrame();
            } catch (std::exception const & ex) {
#ifdef __EMSCRIPTEN__
                EM_ASM({
                    var msg = UTF8ToString($0);
                    var status = document.getElementById('gladius-status');
                    if (status) status.textContent = 'renderWebGPUFrame EXC: ' + msg;
                }, ex.what());
#endif
            }
        }
    #endif
#ifdef IMGUI_HAS_VIEWPORT
        if (io.ConfigFlags & ImGuiConfigFlags_ViewportsEnable)
        {
            GLFWwindow * backup_current_context = glfwGetCurrentContext();
            ImGui::UpdatePlatformWindows();
            ImGui::RenderPlatformWindowsDefault();
            glfwMakeContextCurrent(backup_current_context);
        }
#endif

#ifdef ENABLE_UI_TESTING
        if (m_testEngine)
        {
            ImGuiTestEngine_PostSwap(m_testEngine);
        }
#endif
    }

    void GLView::determineUiScale()
    {
    #ifdef __EMSCRIPTEN__
        // ImGui and GLFW both use CSS-pixel coordinates in the browser. The
        // renderer applies the canvas backing-store scale separately.
        m_baseScale = 1.0f;
        recomputeTotalScale();
        return;
    #endif

#ifdef _WIN32
        // Windows DPI scaling
        HWND hwnd = glfwGetWin32Window(m_window);
        if (hwnd)
        {
            m_baseScale = ImGui_ImplWin32_GetDpiScaleForHwnd(hwnd);
            recomputeTotalScale();
            return;
        }

        ImGui_ImplWin32_EnableDpiAwareness();
#endif

        // First, try to use GLFW's content scale detection (preferred method)
        float xscale, yscale;
        glfwGetWindowContentScale(m_window, &xscale, &yscale);

        // GLFW's content scale is more reliable as it considers system DPI settings
        if (xscale > 0.0f && yscale > 0.0f)
        {
            m_baseScale = (xscale + yscale) / 2.0f;
            recomputeTotalScale();
            return;
        }

        // Fallback to framebuffer vs window size ratio (legacy method)
        int width, height;
        glfwGetWindowSize(m_window, &width, &height);
        int fbWidth, fbHeight;
        glfwGetFramebufferSize(m_window, &fbWidth, &fbHeight);

        if (width > 0 && height > 0 && fbWidth > 0 && fbHeight > 0)
        {
            float hdpiScalingX = static_cast<float>(fbWidth) / static_cast<float>(width);
            float hdpiScalingY = static_cast<float>(fbHeight) / static_cast<float>(height);
            m_baseScale = (hdpiScalingX + hdpiScalingY) / 2.0f;
        }
        else
        {
            // Final fallback
            m_baseScale = 1.0f;
        }

        recomputeTotalScale();
    }

    void GLView::determineUiScale(float xscale, float yscale)
    {
        // Overload that accepts scale parameters directly (for use in GLFW callbacks)
        // This avoids calling glfwGetWindowContentScale() within the callback,
        // which can trigger Cocoa errors on macOS when display association is unstable

        if (xscale > 0.0f && yscale > 0.0f)
        {
            m_baseScale = (xscale + yscale) / 2.0f;
        }
        else
        {
            // Fallback to the no-parameter version
            determineUiScale();
            return;
        }

        recomputeTotalScale();
    }

    void GLView::recomputeTotalScale()
    {
        // Clamp user scale to a reasonable range
        if (m_userScale < 0.25f)
            m_userScale = 0.25f;
        if (m_userScale > 5.0f)
            m_userScale = 5.0f;
        m_uiScale = m_baseScale * m_userScale;
    }

    void GLView::updateSurfaceProfile()
    {
        ui::SurfaceDescription surface;
        surface.size = ImGui::GetIO().DisplaySize;
        surface.coarsePointer = m_coarsePointer;

        m_surfaceProfile = ui::resolveSurfaceProfile(surface, m_layoutModeOverride);
        m_touchScale = ui::touchScaleFor(m_surfaceProfile, surface.size.x);
        ui::SurfaceProfileStore::instance().publish(m_surfaceProfile, m_touchScale);
    }

    void GLView::detectInputEnvironment()
    {
#ifdef __EMSCRIPTEN__
        // The shell publishes the input capability before the runtime starts; matchMedia is the
        // fallback for a page that was built without the shell changes.
        m_coarsePointer = EM_ASM_INT({
            if (window.gladiusInputEnvironment)
            {
                return window.gladiusInputEnvironment.coarsePointer ? 1 : 0;
            }
            if (!window.matchMedia)
            {
                return 0;
            }
            return window.matchMedia('(pointer: coarse)').matches ? 1 : 0;
        }) != 0;

        // A query parameter lets a small desktop browser area be inspected in either layout.
        char layoutName[16] = {0};
        EM_ASM({
            var match = /[?&]layout=([a-z]+)/.exec(window.location.search);
            if (!match)
            {
                return;
            }
            var ptr = $0;
            var name = match[1].substring(0, 15);
            for (var i = 0; i < name.length; ++i)
            {
                HEAPU8[ptr + i] = name.charCodeAt(i);
            }
            HEAPU8[ptr + name.length] = 0;
        },
           layoutName);
        m_layoutModeOverride = ui::layoutModeOverrideFromString(layoutName);
        m_layoutOverrideFromEnvironment = m_layoutModeOverride != ui::LayoutModeOverride::Auto;
#else
        char const * const value = std::getenv("GLADIUS_LAYOUT");
        if (value != nullptr && *value != '\0')
        {
            m_layoutModeOverride = ui::layoutModeOverrideFromString(value);
            m_layoutOverrideFromEnvironment = m_layoutModeOverride != ui::LayoutModeOverride::Auto;
        }
#endif
    }

    void GLView::setStoredLayoutModeOverride(ui::LayoutModeOverride mode)
    {
        if (m_layoutOverrideFromEnvironment)
        {
            return;
        }
        setLayoutModeOverride(mode);
    }

    void GLView::setLayoutModeOverride(ui::LayoutModeOverride mode)
    {
        m_layoutModeOverride = mode;
        updateSurfaceProfile();
    }

#ifdef __EMSCRIPTEN__
    void GLView::installWebTouchCallbacks()
    {
        // GLFW maps only the first touch onto mouse input, which gives single finger orbit for
        // free. Pinch and two-finger pan need the raw touch stream.
        emscripten_set_touchstart_callback("#gladius-canvas", this, true, &GLView::webTouchCallback);
        emscripten_set_touchmove_callback("#gladius-canvas", this, true, &GLView::webTouchCallback);
        emscripten_set_touchend_callback("#gladius-canvas", this, true, &GLView::webTouchCallback);
        emscripten_set_touchcancel_callback("#gladius-canvas", this, true,
                                            &GLView::webTouchCallback);
    }

    EM_BOOL GLView::webTouchCallback(int eventType,
                                     const EmscriptenTouchEvent * event,
                                     void * userData)
    {
        auto * view = static_cast<GLView *>(userData);
        if (view == nullptr || event == nullptr)
        {
            return false;
        }

        for (int index = 0; index < event->numTouches; ++index)
        {
            EmscriptenTouchPoint const & touch = event->touches[index];
            if (!touch.isChanged)
            {
                continue;
            }

            switch (eventType)
            {
              case EMSCRIPTEN_EVENT_TOUCHSTART:
                view->m_touchGestures.beginTouch(touch.identifier,
                                                 static_cast<float>(touch.clientX),
                                                 static_cast<float>(touch.clientY));
                break;
              case EMSCRIPTEN_EVENT_TOUCHMOVE:
                view->m_touchGestures.moveTouch(touch.identifier,
                                                static_cast<float>(touch.clientX),
                                                static_cast<float>(touch.clientY));
                break;
              case EMSCRIPTEN_EVENT_TOUCHEND:
              case EMSCRIPTEN_EVENT_TOUCHCANCEL:
                view->m_touchGestures.endTouch(touch.identifier);
                break;
              default:
                break;
            }
        }
        // Consuming the move is what stops the phone from scrolling or pinch-zooming the page
        // underneath the canvas. A single tap still has to reach GLFW for orbit and UI input.
        return eventType == EMSCRIPTEN_EVENT_TOUCHMOVE;
    }
#endif

    void GLView::applyCompactStyle(ImGuiStyle & style)
    {
        float const scale = m_touchScale;
        if (m_surfaceProfile != ui::SurfaceProfile::Compact || scale <= 1.0f)
        {
            return;
        }

        // Fingers need clear gaps between hit areas, and the scrollbar has to be grabbable. Only
        // spacing grows; glyph size stays where the user put it so text does not overflow.
        style.FramePadding.x *= scale;
        style.FramePadding.y *= scale;
        style.ItemSpacing.x *= scale;
        style.ItemSpacing.y *= scale;
        // The scrollbar is the only scroll affordance a finger can grab on the web build (there is
        // no wheel and ImGui 1.91 has no touch flick), so it gets a touch-sized floor.
        style.ScrollbarSize =
          ui::scrollbarSizeFor(style.ScrollbarSize, m_surfaceProfile, scale);
    }

    void GLView::handleDropCallback(GLFWwindow * window, int count, const char ** paths)
    {
        // Validate parameters to prevent buffer overruns
        if (paths == nullptr || count <= 0)
        {
            return;
        }

        // Capture the cursor position at the time of the drop so it can be
        // forwarded to the drop handler (e.g. to position a new node there).
        double cursorX = 0.0;
        double cursorY = 0.0;
        if (window)
        {
            glfwGetCursorPos(window, &cursorX, &cursorY);
        }
        ImVec2 const screenPos{static_cast<float>(cursorX), static_cast<float>(cursorY)};

        for (int i = 0; i < count; ++i)
        {
            if (paths[i] != nullptr)
            {
                try
                {
                    m_fileDrop(std::filesystem::path(paths[i]), screenPos);
                }
                catch (const std::exception & ex)
                {
                    std::cerr << "Warning: Failed to process dropped file '" << paths[i]
                              << "': " << ex.what() << "\n";
                }
            }
        }
    }

    GLFWmonitor * findCurrentMonitor(GLFWwindow * window)
    {
        if (!window)
        {
            return nullptr;
        }

        int sizeMonitors;
        auto monitors = glfwGetMonitors(&sizeMonitors);
        if (sizeMonitors < 1 || !monitors)
        {
            return nullptr;
        }

        int windowX;
        int windowY;
        glfwGetWindowPos(window, &windowX, &windowY);

        int windowWidth;
        int windowHeight;
        glfwGetWindowSize(window, &windowWidth, &windowHeight);

        auto * bestmonitor = monitors[0];
        int maxOverlap = 0;
        for (int i = 0; i < sizeMonitors; ++i)
        {
            if (!monitors[i])
            {
                continue;
            }

            auto const mode = glfwGetVideoMode(monitors[i]);
            if (!mode)
            {
                continue;
            }

            int monitorX;
            int monitorY;
            glfwGetMonitorPos(monitors[i], &monitorX, &monitorY);

            auto overlap = std::max(0,
                                    std::min(windowX + windowWidth, monitorX + mode->width) -
                                      std::max(windowX, monitorX)) *
                           std::max(0,
                                    std::min(windowY + windowHeight, monitorY + mode->height) -
                                      std::max(windowY, monitorY));

            if (overlap > maxOverlap)
            {
                maxOverlap = overlap;
                bestmonitor = monitors[i];
            }
        }

        return bestmonitor;
    }

    // Helper: compute union rectangle across monitors that match the reference monitor height
    // and are horizontally aligned (same Y position). This avoids spanning vertically when
    // monitors are stacked.
    static bool computeSpanAcrossSameHeightMonitors(GLFWmonitor * reference,
                                                    int & outX,
                                                    int & outY,
                                                    int & outW,
                                                    int & outH)
    {
        if (!reference)
        {
            return false;
        }

        const GLFWvidmode * refMode = glfwGetVideoMode(reference);
        if (!refMode)
        {
            return false;
        }

        int count = 0;
        GLFWmonitor ** monitors = glfwGetMonitors(&count);
        if (!monitors || count <= 0)
        {
            return false;
        }

        // Initialize with reference monitor rect
        int refX = 0, refY = 0;
        glfwGetMonitorPos(reference, &refX, &refY);
        int minX = refX;
        int maxX = refX + refMode->width;

        for (int i = 0; i < count; ++i)
        {
            GLFWmonitor * m = monitors[i];
            if (!m)
                continue;
            const GLFWvidmode * mode = glfwGetVideoMode(m);
            if (!mode)
                continue;
            // Only consider monitors with exactly the same height
            if (mode->height != refMode->height)
                continue;
            int mx = 0, my = 0;
            glfwGetMonitorPos(m, &mx, &my);
            // Allow some tolerance in vertical alignment (e.g., WM rounding or fractional scaling)
            // Span only monitors whose Y differs at most by 100 px from the reference row
            int const deltaY = my - refY;
            if (deltaY < -100 || deltaY > 100)
                continue;
            minX = std::min(minX, mx);
            maxX = std::max(maxX, mx + mode->width);
        }

        outX = minX;
        outY = refY;
        outW = maxX - minX;
        outH = refMode->height;

        return true;
    }

    // Determine if spanning across multiple monitors is actually available.
    // We consider it available if the computed spanning rectangle is wider than the reference
    // monitor.
    static bool isSpanAcrossSameHeightAvailable(GLFWmonitor * reference)
    {
        if (!reference)
        {
            return false;
        }
        auto const * refMode = glfwGetVideoMode(reference);
        if (!refMode)
        {
            return false;
        }
        int x = 0, y = 0, w = 0, h = 0;
        if (!computeSpanAcrossSameHeightMonitors(reference, x, y, w, h))
        {
            return false;
        }
        return w > refMode->width;
    }

    void GLView::applyFullscreenMode()
    {
        if (!m_window || !m_initialized)
        {
            return;
        }

        const bool modeChanged = (m_windowSettings.fullscreenMode != m_appliedFullscreenMode);

        if (!modeChanged)
        {
            return;
        }

        // Find appropriate monitor
        auto * monitor = findCurrentMonitor(m_window);
        if (!monitor)
        {
            monitor = glfwGetPrimaryMonitor();
        }
        if (!monitor)
        {
            std::cerr << "Warning: No monitor available for fullscreen mode\n";
            return;
        }

        // If span mode is selected but not available, fall back to single-monitor fullscreen
        auto desiredMode = m_windowSettings.fullscreenMode;
        if (desiredMode == FullscreenMode::SpanAllSameHeight &&
            !isSpanAcrossSameHeightAvailable(monitor))
        {
            desiredMode = FullscreenMode::SingleMonitor;
            m_windowSettings.fullscreenMode = desiredMode;
        }

        // Helper lambda to switch to single-monitor fullscreen
        auto switchToSingleMonitor = [&]()
        {
            const GLFWvidmode * mode = glfwGetVideoMode(monitor);
            if (!mode)
            {
                std::cerr << "Warning: Could not get video mode for monitor\n";
                return false;
            }
            glfwSetWindowMonitor(
              m_window, monitor, 0, 0, mode->width, mode->height, mode->refreshRate);
            return true;
        };

        // Apply the desired mode
        switch (desiredMode)
        {
        case FullscreenMode::SingleMonitor:
            if (switchToSingleMonitor())
            {
                m_appliedFullscreenMode = FullscreenMode::SingleMonitor;
            }
            break;

        case FullscreenMode::SpanAllSameHeight:
        {
            int x = 0, y = 0, w = 0, h = 0;
            if (!computeSpanAcrossSameHeightMonitors(monitor, x, y, w, h))
            {
                // Spanning not possible; fall back to single-monitor fullscreen
                if (switchToSingleMonitor())
                {
                    m_windowSettings.fullscreenMode = FullscreenMode::SingleMonitor;
                    m_appliedFullscreenMode = FullscreenMode::SingleMonitor;
                }
            }
            else
            {
                // Borderless fullscreen window across all matching-height monitors
                glfwSetWindowMonitor(m_window, nullptr, x, y, w, h, GLFW_DONT_CARE);
                glfwSetWindowAttrib(m_window, GLFW_DECORATED, GLFW_FALSE);
                glfwSetWindowAttrib(m_window, GLFW_RESIZABLE, GLFW_FALSE);
                glfwSetWindowPos(m_window, x, y);
                glfwSetWindowSize(m_window, w, h);
                m_appliedFullscreenMode = FullscreenMode::SpanAllSameHeight;
            }
            break;
        }

        case FullscreenMode::Windowed:
        default:
            // Set window attributes before changing mode
            glfwSetWindowAttrib(m_window, GLFW_DECORATED, GLFW_TRUE);
            glfwSetWindowAttrib(m_window, GLFW_RESIZABLE, GLFW_TRUE);
            // Switch to windowed mode
            glfwSetWindowMonitor(m_window,
                                 nullptr,
                                 m_windowSettings.x,
                                 m_windowSettings.y,
                                 m_windowSettings.width,
                                 m_windowSettings.height,
                                 GLFW_DONT_CARE);
            // Force the window manager to recognize the changes (X11 workaround)
            glfwHideWindow(m_window);
            glfwShowWindow(m_window);
            m_appliedFullscreenMode = FullscreenMode::Windowed;
            break;
        }
    }

    auto GLView::getWidth() const -> size_t
    {
        return static_cast<size_t>(ImGui::GetIO().DisplaySize.x);
    }

    auto GLView::getHeight() const -> size_t
    {
        return static_cast<size_t>(ImGui::GetIO().DisplaySize.y);
    }

    void GLView::render()
    {
        if (!m_window)
        {
            return;
        }

        auto const frameStart = ui::UiFpsBenchmark::Clock::now();
        bool const benchmarkActive = m_uiFpsBenchmark != nullptr;
        FrameMark;

    #if defined(GLADIUS_UI_BACKEND_OPENGL)
        glfwMakeContextCurrent(m_window);
    #endif
        auto const renderCallbackStart =
          benchmarkActive ? ui::UiFpsBenchmark::Clock::now()
                          : ui::UiFpsBenchmark::Clock::time_point{};
        try
        {
            m_render();
        }
        catch (std::exception const & ex)
        {
#ifdef __EMSCRIPTEN__
            EM_ASM({
                var msg = UTF8ToString($0);
                var status = document.getElementById('gladius-status');
                if (status) status.textContent = 'render EXC: ' + msg;
                console.error('render exception:', msg);
            }, ex.what());
#else
            std::cerr << "Render exception: " << ex.what() << "\n";
#endif
        }
                auto const applicationRenderMs =
                    benchmarkActive
                        ? std::chrono::duration<double, std::milli>(ui::UiFpsBenchmark::Clock::now() -
                                                                                                                renderCallbackStart)
                                .count()
                        : 0.0;

                auto const uiDisplayStart =
                    benchmarkActive ? ui::UiFpsBenchmark::Clock::now()
                                                    : ui::UiFpsBenchmark::Clock::time_point{};
        try
        {
            displayUI();
        }
        catch (std::exception const & ex)
        {
#ifdef __EMSCRIPTEN__
            EM_ASM({
                var msg = UTF8ToString($0);
                var status = document.getElementById('gladius-status');
                if (status) status.textContent = 'displayUI EXC: ' + msg;
                console.error('displayUI exception:', msg);
            }, ex.what());
#else
            std::cerr << "DisplayUI exception: " << ex.what() << "\n";
#endif
        }
                auto const uiDisplayMs =
                    benchmarkActive
                        ? std::chrono::duration<double, std::milli>(ui::UiFpsBenchmark::Clock::now() -
                                                                                                                uiDisplayStart)
                                .count()
                        : 0.0;

        // ImGui automatically saves settings periodically, but this ensures
        // we're using our custom file path if ImGui decides to save this frame
        ImGuiIO & io = ImGui::GetIO();
        if (io.WantSaveIniSettings && !m_iniFileNameStorage.empty())
        {
            io.IniFilename = m_iniFileNameStorage.c_str();
        }

        processPendingScreenshot();

                auto const bufferSwapStart =
                    benchmarkActive ? ui::UiFpsBenchmark::Clock::now()
                                                    : ui::UiFpsBenchmark::Clock::time_point{};
    #if defined(GLADIUS_UI_BACKEND_OPENGL)
        glfwSwapBuffers(m_window);
    #endif
                auto const bufferSwapMs =
                    benchmarkActive
                        ? std::chrono::duration<double, std::milli>(ui::UiFpsBenchmark::Clock::now() -
                                                                                                                bufferSwapStart)
                                .count()
                        : 0.0;

        if (m_uiFpsBenchmark)
        {
            try
            {
                auto benchmarkState = m_uiFpsBenchmarkReadiness
                                        ? m_uiFpsBenchmarkReadiness()
                                        : ui::UiFpsBenchmarkState{};
                benchmarkState.stageTimings.preDisplayHookMs = applicationRenderMs;
                benchmarkState.stageTimings.viewCallbacksMs = m_uiFpsBenchmarkViewCallbacksMs;
                benchmarkState.stageTimings.uiDisplayMs = uiDisplayMs;
                benchmarkState.stageTimings.bufferSwapMs = bufferSwapMs;
                auto const & io = ImGui::GetIO();
                bool const completed = m_uiFpsBenchmark->recordFrame(
                  frameStart,
                  ui::UiFpsBenchmark::Clock::now(),
                  benchmarkState,
                  static_cast<std::uint32_t>(std::max(io.DisplaySize.x, 0.0f)),
                  static_cast<std::uint32_t>(std::max(io.DisplaySize.y, 0.0f)),
                  {io.DisplayFramebufferScale.x, io.DisplayFramebufferScale.y},
                  m_isAnimationRunning);
                if (completed)
                {
                    std::cerr << "[UI FPS benchmark] "
                              << (m_uiFpsBenchmark->didTimeOut()
                                    ? "Timed out waiting for a settled frame; report written to "
                                    : "Report written to ")
                              << m_uiFpsBenchmark->outputPath().string() << '\n';
                    m_stateCloseRequested = true;
                }
            }
            catch (std::exception const & exception)
            {
                std::cerr << "[UI FPS benchmark] Failed: " << exception.what() << '\n';
                m_stateCloseRequested = true;
            }
        }
    }

    std::chrono::milliseconds getTimeStamp_ms()
    {
        auto duration = std::chrono::system_clock::now().time_since_epoch();
        return std::chrono::duration_cast<std::chrono::milliseconds>(duration);
    }

    void GLView::startMainLoop()
    {
        // Lazy init of window and ImGui when UI actually starts
        if (!m_initialized)
        {
            init();
        }

#ifdef __EMSCRIPTEN__
        emscripten_set_main_loop_arg(
          [](void * const userData)
          {
              auto * const view = static_cast<GLView *>(userData);
              try
              {
                  glfwPollEvents();
                  if (!view->m_stateCloseRequested)
                  {
                      view->render();
                  }
              }
              catch (std::exception const & exception)
              {
#ifdef __EMSCRIPTEN__
                  EM_ASM({
                      var msg = UTF8ToString($0);
                      var status = document.getElementById('gladius-status');
                      if (status) status.textContent = 'frame EXC: ' + msg;
                      console.error('frame exception:', msg);
                  }, exception.what());
#else
                  std::cerr << "Fatal WebAssembly frame error: " << exception.what() << "\n";
#endif
                  view->m_stateCloseRequested = true;
              }
              catch (...)
              {
#ifdef __EMSCRIPTEN__
                  EM_ASM({
                      var status = document.getElementById('gladius-status');
                      if (status) status.textContent = 'frame EXC: unknown';
                      console.error('frame exception: unknown');
                  });
#else
                  std::cerr << "Fatal WebAssembly frame error: unknown exception\n";
#endif
                  view->m_stateCloseRequested = true;
              }
          },
          this,
                    0,
                    true);
        emscripten_exit_with_live_runtime();
#else

        auto lastAnimationTimePoint_ms = getTimeStamp_ms();
        auto lastFrame_ms = getTimeStamp_ms();
        auto constexpr minFrameDurationAnimation =
          std::chrono::milliseconds{static_cast<int>(1000. / 120.)};
        auto constexpr minFrameDurationStatic =
          std::chrono::milliseconds{static_cast<int>(1000. / 60.)};
        try
        {
            while (!m_stateCloseRequested)
            {
                if (glfwWindowShouldClose(m_window))
                {
                    // Save window settings only if we're in windowed mode
                    if (m_appliedFullscreenMode == FullscreenMode::Windowed)
                    {
                        storeWindowSettings();
                    }

                    glfwSetWindowShouldClose(m_window, GLFW_FALSE);
                    m_close();
                    m_stateCloseRequested = false;
                }

                auto const durationSinceLastFrame_ms = getTimeStamp_ms() - lastFrame_ms;
                auto const minFrameDuration =
                  m_isAnimationRunning ? minFrameDurationAnimation : minFrameDurationStatic;

                auto const delay_ms =
                  std::min(minFrameDuration, minFrameDuration - durationSinceLastFrame_ms);
                std::this_thread::sleep_for(delay_ms);

                if (m_isAnimationRunning)
                {
                    glfwPollEvents();
                    lastAnimationTimePoint_ms = getTimeStamp_ms();
                }
                else
                {
                    auto durationSinceAnimation = getTimeStamp_ms() - lastAnimationTimePoint_ms;
                    // A benchmark measures active UI cadence; do not enter the normal
                    // event-driven idle wait while collecting its frame intervals.
                    if (m_uiFpsBenchmark || durationSinceAnimation < std::chrono::seconds{5})
                    {
                        glfwPollEvents();
                    }
                    else
                    {
                        glfwWaitEventsTimeout(5);
                        lastAnimationTimePoint_ms = getTimeStamp_ms();
                    }
                }

#if defined(GLADIUS_UI_BACKEND_OPENGL)
                glClearColor(0.0f, 0.0f, 0.0f, 1.00f);
                glClear(GL_COLOR_BUFFER_BIT);
                glClear(GL_DEPTH_BUFFER_BIT);
#endif
                render();
                lastFrame_ms = getTimeStamp_ms();
            }
        }
        catch (const std::exception & e)
        {
            std::cerr << e.what() << '\n';
        }
#endif
    }

    void GLView::setRenderCallback(const ViewCallBack & func)
    {
        m_render = func;
    }

        void GLView::startUiFpsBenchmark(
            std::filesystem::path outputPath,
            std::chrono::seconds measurementDuration,
            std::function<ui::UiFpsBenchmarkState()> readinessProvider)
        {
                m_uiFpsBenchmark = std::make_unique<ui::UiFpsBenchmark>(
                    std::move(outputPath), measurementDuration);
                m_uiFpsBenchmarkReadiness = std::move(readinessProvider);
        }

    void GLView::setFileDropCallback(const FileDropCallBack & func)
    {
        m_fileDrop = func;
    }

    auto GLView::isFullScreen() const -> bool
    {
        return m_windowSettings.fullscreenMode != FullscreenMode::Windowed;
    }

    void GLView::setFullScreen(bool enableFullscreen)
    {
        m_windowSettings.fullscreenMode =
          enableFullscreen ? FullscreenMode::SingleMonitor : FullscreenMode::Windowed;
        applyFullscreenMode();
    }

    void GLView::setFullscreenMode(FullscreenMode mode)
    {
        m_windowSettings.fullscreenMode = mode;
        applyFullscreenMode();
    }

    bool GLView::isSpanModeAvailable() const
    {
        if (!m_window || !m_initialized)
        {
            return false;
        }

        auto * monitor = findCurrentMonitor(m_window);
        if (!monitor)
        {
            monitor = glfwGetPrimaryMonitor();
        }

        return monitor && isSpanAcrossSameHeightAvailable(monitor);
    }

    void GLView::startAnimationMode()
    {
        m_isAnimationRunning = true;
    }

    void GLView::stopAnimationMode()
    {
        m_isAnimationRunning = false;
    }
}

// User scale controls
namespace gladius
{
    void GLView::setUserScale(float scale)
    {
        m_userScale = scale;
        recomputeTotalScale();
    }

    void GLView::adjustUserScale(float factor)
    {
        m_userScale *= factor;
        recomputeTotalScale();
    }

    void GLView::resetUserScale()
    {
        m_userScale = 1.0f;
        recomputeTotalScale();
    }

    std::future<bool> GLView::requestScreenshot(const std::string& outputPath)
    {
        std::lock_guard<std::mutex> lock(m_screenshotMutex);
        m_screenshotPath = outputPath;
        m_screenshotPromise = std::make_shared<std::promise<bool>>();
        
        // Ensure UI wakes up if it was idle
        glfwPostEmptyEvent();

        return m_screenshotPromise->get_future();
    }

    void GLView::processPendingScreenshot()
    {
        std::string currentPath;
        std::shared_ptr<std::promise<bool>> currentPromise;

        {
            std::lock_guard<std::mutex> lock(m_screenshotMutex);
            if (!m_screenshotPromise) {
                return;
            }
            currentPath = m_screenshotPath;
            currentPromise = m_screenshotPromise;
            
            // clear state so we don't capture multiple times
            m_screenshotPath.clear();
            m_screenshotPromise.reset();
        }

        if (!m_window || currentPath.empty()) {
            currentPromise->set_value(false);
            return;
        }

        int width = 0, height = 0;
        glfwGetFramebufferSize(m_window, &width, &height);

        if (width <= 0 || height <= 0) {
            currentPromise->set_value(false);
            return;
        }

        std::vector<unsigned char> pixels(width * height * 4);
        
        // Make sure we're reading from the frame buffer
    #if defined(GLADIUS_UI_BACKEND_OPENGL)
        glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());

        // OpenGL reads bottom-to-top, lodepng expects top-to-bottom.
        std::vector<unsigned char> flipped(pixels.size());
        for (int y = 0; y < height; ++y) {
            std::copy(pixels.begin() + y * width * 4,
                      pixels.begin() + (y + 1) * width * 4,
                      flipped.begin() + (height - 1 - y) * width * 4);
        }

        unsigned error = lodepng::encode(currentPath, flipped, width, height);
        if (error) {
            std::cerr << "Screenshot lodepng encode error " << error << ": " << lodepng_error_text(error) << std::endl;
        }

        currentPromise->set_value(error == 0);
#else
    (void) pixels;
    currentPromise->set_value(false);
#endif
    }

#ifdef __EMSCRIPTEN__
    void GLView::setWebClipboardText(std::string text)
    {
        m_webClipboardText = std::move(text);
    }

    char const * GLView::getWebClipboardText() const noexcept
    {
        return m_webClipboardText.c_str();
    }
#endif
}

#ifdef __EMSCRIPTEN__
extern "C" EMSCRIPTEN_KEEPALIVE void gladiusOnWebClipboardPaste(void * userData,
                                                                char const * text)
{
    if (userData == nullptr || text == nullptr)
    {
        return;
    }
    auto * view = static_cast<gladius::GLView *>(userData);
    view->setWebClipboardText(text);
}
#endif

