#pragma once

#if defined(__EMSCRIPTEN__) && defined(GLADIUS_ENABLE_WEBGPU)

#include <string>

namespace gladius
{
    /**
     * @brief In-page ray-march benchmark for the Emscripten/WASM build.
     *
     * @details gtests are not built under Emscripten, so the native benchmark corpus of
     *          `tests/unittests/WebGPURayMarchPerf_tests.cpp` cannot measure the browser render
     *          path. This runner measures the example corpus inside the running web build and emits
     *          the same schemaVersion 1 sample fields plus device information and device independent
     *          throughput, so web numbers stay comparable with native ones through
     *          `scripts/bench_compare.py` and `scripts/web_bench_compare.py`.
     *
     *          The browser event loop owns the pump: the runner installs its own
     *          requestAnimationFrame loop, because the WebGPU callbacks the submission helpers would
     *          otherwise spin on are only delivered by that loop.
     */
    class WebBenchmark
    {
      public:
        /// @brief The singleton driven by the HTML shell's query parameter hooks.
        [[nodiscard]] static WebBenchmark & getInstance();

        /**
         * @brief Starts a run described by the JSON the shell built from the URL query parameters.
         * @return False when a run is already in progress or the request is unusable.
         */
        bool start(std::string const & runJson);

        /// @brief Advances the run by one animation frame. Returns true while it keeps running.
        bool tick();

        [[nodiscard]] bool isRunning() const noexcept;
        [[nodiscard]] bool isFinished() const noexcept;

        /// @brief The schemaVersion 1 report, empty until the run produces one.
        [[nodiscard]] std::string const & getReportJson() const noexcept;

        /// @brief Latest human readable progress line, for the shell's status area.
        [[nodiscard]] std::string getProgressLine() const;

        /// @brief Path of the report written into the browser virtual filesystem.
        [[nodiscard]] std::string getReportPath() const;

      private:
        WebBenchmark();
        ~WebBenchmark();

        class Impl;
        Impl * m_impl{nullptr};
    };
}

#endif
