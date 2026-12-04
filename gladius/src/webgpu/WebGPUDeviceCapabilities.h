#pragma once

#include <cstdint>
#include <string>

#ifdef Always
#undef Always
#endif

#ifdef True
#undef True
#endif

#ifdef False
#undef False
#endif

#include <webgpu/webgpu_cpp.h>

namespace gladius::webgpu
{
    namespace detail
    {
        /**
         * @brief True when the identity strings name a known phone/tablet GPU family.
         *
         * @c AdapterType alone cannot detect a phone: an Apple M-series reports IntegratedGPU just
         * like an Intel laptop iGPU, and some mobile drivers report Unknown. Matching the vendor and
         * architecture strings catches Arm mobile parts (Adreno, Mali, PowerVR, Apple, Tegra) that
         * share their naming with the SoC.
         */
        [[nodiscard]] bool isMobileGpuFamily(std::string const & vendor,
                                             std::string const & architecture,
                                             std::string const & device,
                                             std::string const & description);
    }

    /**
     * @brief The adapter limits and identity that decide how much work a frame may take.
     *
     * Desktop and phone-class GPUs differ by more than an order of magnitude in ray-march
     * throughput, so the render path needs the adapter's own numbers instead of constants tuned
     * on one machine. Only the limits that actually change a render decision are kept.
     */
    struct WebGPUDeviceCapabilities
    {
        /// @brief True when the adapter responded to GetLimits()/GetInfo(); false keeps desktop defaults.
        bool available{false};

        /// @brief AdapterType reported by the driver (DiscreteGPU, IntegratedGPU, CPU, Unknown).
        wgpu::AdapterType adapterType{wgpu::AdapterType::Unknown};
        /// @brief BackendType reported by the driver (Metal, Vulkan, D3D12, ...).
        wgpu::BackendType backendType{wgpu::BackendType::Undefined};
        std::string vendor;
        std::string architecture;
        std::string device;
        std::string description;

        /// @brief Largest 3D texture edge; bounds the precomputed-SDF grid.
        std::uint32_t maxTextureDimension3D{0u};
        std::uint32_t maxComputeInvocationsPerWorkgroup{0u};
        std::uint32_t maxComputeWorkgroupStorageSize{0u};
        std::uint32_t maxComputeWorkgroupsPerDimension{0u};
        std::uint64_t maxStorageBufferBindingSize{0u};
        std::uint64_t maxBufferSize{0u};

        std::uint32_t subgroupMinSize{0u};
        std::uint32_t subgroupMaxSize{0u};
        std::uint32_t vendorID{0u};
        std::uint32_t deviceID{0u};

        /// @brief True when the driver identifies a phone/tablet-class GPU family.
        [[nodiscard]] bool isMobileClass() const noexcept
        {
            return detail::isMobileGpuFamily(vendor, architecture, device, description);
        }

        /// @brief True for the documented WebGPU minimums, i.e. the driver told us nothing useful.
        [[nodiscard]] bool hasUsableLimits() const noexcept
        {
            return available && maxComputeInvocationsPerWorkgroup > 0u && maxTextureDimension3D > 0u;
        }

        /// @brief Human-readable one-liner for the diagnostics/benchmark report.
        [[nodiscard]] std::string describe() const;
    };

    /**
     * @brief Reads the adapter limits and identity once, right after adapter acquisition.
     *
     * Never throws and never invalidates the context: an adapter that does not answer leaves
     * @ref WebGPUDeviceCapabilities::available false so the caller keeps the desktop defaults.
     */
    [[nodiscard]] WebGPUDeviceCapabilities queryDeviceCapabilities(wgpu::Adapter const & adapter);

    /**
     * @brief Fills in whatever @ref queryDeviceCapabilities could not read, from the created device.
     *
     * @details The browser WebGPU stack answers `GetLimits()`/`GetAdapterInfo()` on the Device only;
     *          the Adapter calls return an error there. Desktop adapters answer both, so this is the
     *          path that makes the tier policy see real limits in a browser. Already-known fields are
     *          kept, so a later device query can never erase adapter information.
     */
    void refreshDeviceCapabilities(WebGPUDeviceCapabilities & capabilities,
                                   wgpu::Device const & device);
}
