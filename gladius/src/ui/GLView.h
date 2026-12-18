#pragma once

#include "SurfaceProfile.h"
#include "Theme.h"
#include "UiFpsBenchmark.h"
#include "render/OrbitalGestureController.h"

#ifdef __EMSCRIPTEN__
#include <emscripten/html5.h>
#endif

#include <cstdint>
#include <chrono>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>

#include "imgui.h"

#if defined(GLADIUS_UI_BACKEND_WEBGPU)
#include <webgpu/webgpu_cpp.h>
#endif

struct GLFWwindow;
struct ImGuiTestEngine;

namespace gladius::webgpu
{
    class WebGPUComputeContext;
}

namespace gladius
{
    enum class FullscreenMode
    {
        Windowed = 0,
        SingleMonitor = 1,
        SpanAllSameHeight = 2
    };
    using ViewCallBack = std::function<void()>;
    using RequestCloseCallBack = std::function<void()>;
    using FileDropCallBack = std::function<void(const std::filesystem::path &, ImVec2)>;

    struct WindowSettings
    {
        int width = 1280;
        int height = 720;
        int x = 50;
        int y = 50;
        FullscreenMode fullscreenMode{FullscreenMode::Windowed};
    };

    class GLView
    {
      public:
        GLView();

        ~GLView();

        // Ensure a GL context and ImGui are initialized without entering the main loop
        void ensureInitialized();

    #if defined(GLADIUS_UI_BACKEND_WEBGPU)
        void setWebGPUContext(std::shared_ptr<webgpu::WebGPUComputeContext> context);
    #endif

        void startMainLoop();

        /// @brief Start an opt-in frame-cadence benchmark that exits after its report is written.
        void startUiFpsBenchmark(std::filesystem::path outputPath,
                     std::chrono::seconds measurementDuration,
                     std::function<ui::UiFpsBenchmarkState()> readinessProvider);

        void render();

        void setRenderCallback(const ViewCallBack & func);

        void setFileDropCallback(const FileDropCallBack & func);

#ifdef ENABLE_UI_TESTING
        ImGuiTestEngine* getTestEngine() { return m_testEngine; }
#endif


        void applyFullscreenMode();

        [[nodiscard]] size_t getWidth() const;
        [[nodiscard]] size_t getHeight() const;

        /**
         * @brief Get the current UI scale factor
         * @return The UI scale factor
         */
        [[nodiscard]] float getUiScale() const
        {
            return m_uiScale;
        }

        /**
         * @brief Surface class the UI is currently drawn on (desktop or compact/phone)
         * @details Updated once per frame from the window size and the pointer device, so layout
         *          code can ask for it instead of measuring the window itself.
         */
        [[nodiscard]] ui::SurfaceProfile getSurfaceProfile() const noexcept
        {
            return m_surfaceProfile;
        }

        /// @brief Multiplier for touch sensitive sizing; 1.0 on desktop
        [[nodiscard]] float getTouchScale() const noexcept
        {
            return m_touchScale;
        }

        /// @brief Manual layout selection, normally read from settings
        void setLayoutModeOverride(ui::LayoutModeOverride mode);

        /// @brief Manual layout selection currently in effect
        [[nodiscard]] ui::LayoutModeOverride getLayoutModeOverride() const noexcept
        {
            return m_layoutModeOverride;
        }

        /**
         * @brief Apply the layout override that came from persisted settings
         * @param mode Stored layout mode
         * @details Ignored when the surface already carries a layout query parameter or environment
         *          variable, which are the way a desktop browser is coerced into either layout.
         */
        void setStoredLayoutModeOverride(ui::LayoutModeOverride mode);

        /**
         * @brief Set the total UI scale factor (base * user)
         * @param scale The total UI scale factor to set
         */
        void setUiScale(float scale)
        {
            m_uiScale = scale;
        }

        /**
         * @brief Get the OS/monitor-provided base (HiDPI) scale
         */
        [[nodiscard]] float getBaseScale() const
        {
            return m_baseScale;
        }

        /**
         * @brief Get the user-defined additional UI scale factor
         */
        [[nodiscard]] float getUserScale() const
        {
            return m_userScale;
        }

        /**
         * @brief Set the user-defined additional UI scale factor
         * This will be multiplied with the base (HiDPI) scale.
         */
        void setUserScale(float scale);

        /**
         * @brief Adjust user-defined scale by a multiplicative factor and clamp
         * @param factor Multiplicative change (e.g., 1.1 to increase by 10%)
         */
        void adjustUserScale(float factor);

        /**
         * @brief Reset user-defined scale to 1.0
         */
        void resetUserScale();

        void storeWindowSettings();

        void addViewCallBack(const ViewCallBack & func);
        void clearViewCallback();
        void setRequestCloseCallBack(const ViewCallBack & func);

        bool isViewSettingsVisible();
        void setViewSettingsVisible(bool visible);

        [[nodiscard]] bool isFullScreen() const;
        void setFullScreen(bool enableFullscreen);

        // New tri-state fullscreen API
        [[nodiscard]] FullscreenMode getFullscreenMode() const
        {
            return m_windowSettings.fullscreenMode;
        }

        void setFullscreenMode(FullscreenMode mode);
        
        // Check if spanning across multiple monitors is available
        [[nodiscard]] bool isSpanModeAvailable() const;
        
        void startAnimationMode();
#ifdef __EMSCRIPTEN__
        void setWebClipboardText(std::string text);
        [[nodiscard]] char const * getWebClipboardText() const noexcept;

        /**
         * @brief Two-finger camera gestures collected from the browser canvas
         * @details GLFW maps only the first touch to mouse input, so pinch and two-finger pan have
         *          to be tracked separately and only exist on the web build.
         */
        [[nodiscard]] ui::async_rendering::OrbitalGestureController & touchGestures() noexcept
        {
            return m_touchGestures;
        }
#endif
        void stopAnimationMode();

        // [[nodiscard]]
        // HWND getNativeWindowHandle();

        // Request a screenshot to be saved at the end of the next rendered frame
        std::future<bool> requestScreenshot(const std::string& outputPath);

        /// Get the current theme
        [[nodiscard]] ThemeId getCurrentTheme() const
        {
            return m_currentTheme;
        }

        /// Change the active theme (takes effect immediately)
        void setCurrentTheme(ThemeId theme)
        {
            m_currentTheme = theme;
            applyTheme(m_currentTheme);
            m_originalStyle = ImGui::GetStyle();
        }

      private:
        void init();
        void setGladiusTheme(ImGuiIO & io);
        void initImgUI();

    #if defined(GLADIUS_UI_BACKEND_WEBGPU)
        void initializeWebGPURenderer();
        void renderWebGPUFrame();

        std::shared_ptr<webgpu::WebGPUComputeContext> m_webgpuContext;
        wgpu::Surface m_webgpuSurface;
        wgpu::TextureFormat m_webgpuSurfaceFormat{wgpu::TextureFormat::Undefined};
        std::uint32_t m_webgpuSurfaceWidth = 0u;
        std::uint32_t m_webgpuSurfaceHeight = 0u;
        bool m_webgpuRendererInitialized = false;
    #endif

        void displayUI();
        void determineUiScale();
        void determineUiScale(float xscale, float yscale);
        void recomputeTotalScale();

        /// @brief Re-derives the surface profile and touch scale from the current display size
        void updateSurfaceProfile();

        /// @brief Reads the pointer device class and any layout override handed in by the platform
        void detectInputEnvironment();

#ifdef __EMSCRIPTEN__
        /// @brief Registers the raw touch listeners that feed the two-finger camera gestures
        void installWebTouchCallbacks();

        static EM_BOOL webTouchCallback(int eventType,
                                        const EmscriptenTouchEvent * event,
                                        void * userData);
#endif

        /// @brief Grows the spacing that separates hit areas when running compact
        void applyCompactStyle(ImGuiStyle & style);
        void processPendingScreenshot();

        static void noOp()
        {
        }

        static void noOpFileDrop(const std::filesystem::path &, ImVec2)
        {
        }

        void handleDropCallback(GLFWwindow * window, int count, const char ** paths);
        ViewCallBack m_render = noOp;
        RequestCloseCallBack m_close = noOp;
        std::unique_ptr<ui::UiFpsBenchmark> m_uiFpsBenchmark;
        std::function<ui::UiFpsBenchmarkState()> m_uiFpsBenchmarkReadiness;
        double m_uiFpsBenchmarkViewCallbacksMs{0.0};

        FileDropCallBack m_fileDrop = noOpFileDrop;
        std::string m_screenshotPath;
        std::shared_ptr<std::promise<bool>> m_screenshotPromise;
        std::mutex m_screenshotMutex;
        // applied tri-state fullscreen mode (current native window state)
        FullscreenMode m_appliedFullscreenMode{FullscreenMode::Windowed};
        WindowSettings m_windowSettings;

        std::vector<ViewCallBack> m_viewCallBacks;
        bool m_show_demo_window{false};
        bool m_showViewSettings{false};

        std::filesystem::path m_gladiusImgUiFilename{};
        std::string m_iniFileNameStorage{}; // Stores the string for ImGui ini filename
        GLFWwindow * m_window{nullptr};
        bool m_isAnimationRunning = false;
        bool m_stateCloseRequested = false;
        bool m_initialized = false; // true once a window and ImGui context have been created

        ImGuiStyle m_originalStyle;
        float m_uiScale = 1.0f;   // total = base * user
        float m_baseScale = 1.0f; // detected from OS/monitor/DPI
        float m_userScale = 1.0f; // user preference, persisted
        ui::SurfaceProfile m_surfaceProfile{ui::SurfaceProfile::Desktop};
        ui::LayoutModeOverride m_layoutModeOverride{ui::LayoutModeOverride::Auto};
        float m_touchScale{1.0f};
        bool m_coarsePointer{false};
        bool m_layoutOverrideFromEnvironment{false};
        ThemeId m_currentTheme{ThemeId::Modern}; // active theme
        
        /// ImGui retains this pointer until it builds the font atlas.
        ImVector<ImWchar> m_uiGlyphRanges;

#ifdef ENABLE_UI_TESTING
        ImGuiTestEngine* m_testEngine = nullptr;
#endif
#ifdef __EMSCRIPTEN__
        std::string m_webClipboardText;
        ui::async_rendering::OrbitalGestureController m_touchGestures;
#endif
    };
}
