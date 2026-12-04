#include "webgpu/WebGPUDeviceCapabilities.h"

#include <algorithm>
#include <cctype>
#include <span>
#include <string_view>

namespace gladius::webgpu
{
    namespace
    {
        std::string toString(wgpu::StringView const value)
        {
            if (value.data == nullptr)
            {
                return {};
            }

            if (value.length == wgpu::kStrlen)
            {
                return {value.data};
            }

            return {value.data, value.length};
        }

        std::string toLower(std::string const & value)
        {
            auto lowered = value;
            std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                           [](unsigned char const c) { return static_cast<char>(std::tolower(c)); });
            return lowered;
        }

        bool containsAny(std::string const & haystack, std::span<std::string_view const> const needles)
        {
            return std::any_of(needles.begin(), needles.end(),
                               [&haystack](std::string_view const needle)
                               { return haystack.find(needle) != std::string::npos; });
        }
    }

    namespace detail
    {
        bool isMobileGpuFamily(std::string const & vendor,
                               std::string const & architecture,
                               std::string const & device,
                               std::string const & description)
        {
            // Concatenated and lower-cased: drivers put the family name in whichever field they
            // like, and some leave several empty.
            auto const haystack = toLower(vendor + " " + architecture + " " + device + " " + description);
            if (haystack.empty())
            {
                return false;
            }

            // All lower-case: the haystack is already lower-cased.
            //
            // Apple is deliberately absent: its GPUs are named "Apple GPU"/AGX on iPhone *and* on
            // M-series Macs, so the name cannot separate them and mis-classifying a Mac would
            // degrade the desktop path. Phones are caught by the compact-surface signal in the UI
            // layer and by the measured-throughput path instead.
            constexpr std::string_view mobileFamilies[] = {
              "adreno", "mali", "powervr", "power vr", "imaginations", "img rogued", "tegra",
              "vivante", "videocore", "vx700", "exynos", "kirin", "snapdragon", "helio",
              "dimensity"};
            return containsAny(haystack, mobileFamilies);
        }
    }

    std::string WebGPUDeviceCapabilities::describe() const
    {
        if (!available)
        {
            return "unknown adapter";
        }

        auto const nonEmpty = [](std::string const & value) -> std::string
        { return value.empty() ? "?" : value; };

        return nonEmpty(vendor) + " / " + nonEmpty(architecture) + " / " + nonEmpty(device) +
               " (invocations/wg " + std::to_string(maxComputeInvocationsPerWorkgroup) +
               ", wgDim " + std::to_string(maxComputeWorkgroupsPerDimension) +
               ", tex3D " + std::to_string(maxTextureDimension3D) +
               ", subgroup " + std::to_string(subgroupMinSize) + "-" + std::to_string(subgroupMaxSize) + ")";
    }

    WebGPUDeviceCapabilities queryDeviceCapabilities(wgpu::Adapter const & adapter)
    {
        WebGPUDeviceCapabilities capabilities;
        if (!adapter)
        {
            return capabilities;
        }

        // Both calls are queried independently: an adapter may answer one and not the other, and
        // a failure must never invalidate the device that was already acquired.
        wgpu::Limits limits{};
        if (adapter.GetLimits(&limits) == wgpu::Status::Success)
        {
            capabilities.maxTextureDimension3D = limits.maxTextureDimension3D;
            capabilities.maxComputeInvocationsPerWorkgroup = limits.maxComputeInvocationsPerWorkgroup;
            capabilities.maxComputeWorkgroupStorageSize = limits.maxComputeWorkgroupStorageSize;
            capabilities.maxComputeWorkgroupsPerDimension = limits.maxComputeWorkgroupsPerDimension;
            capabilities.maxStorageBufferBindingSize = limits.maxStorageBufferBindingSize;
            capabilities.maxBufferSize = limits.maxBufferSize;
        }

        wgpu::AdapterInfo adapterInfo{};
        if (adapter.GetInfo(&adapterInfo) == wgpu::Status::Success)
        {
            capabilities.adapterType = adapterInfo.adapterType;
            capabilities.backendType = adapterInfo.backendType;
            capabilities.vendor = toString(adapterInfo.vendor);
            capabilities.architecture = toString(adapterInfo.architecture);
            capabilities.device = toString(adapterInfo.device);
            capabilities.description = toString(adapterInfo.description);
            capabilities.vendorID = adapterInfo.vendorID;
            capabilities.deviceID = adapterInfo.deviceID;
            capabilities.subgroupMinSize = adapterInfo.subgroupMinSize;
            capabilities.subgroupMaxSize = adapterInfo.subgroupMaxSize;
        }

        capabilities.available = true;
        return capabilities;
    }

    void refreshDeviceCapabilities(WebGPUDeviceCapabilities & capabilities,
                                   wgpu::Device const & device)
    {
        if (!device)
        {
            return;
        }

        wgpu::Limits limits{};
        if (device.GetLimits(&limits) == wgpu::Status::Success)
        {
            capabilities.maxTextureDimension3D = limits.maxTextureDimension3D;
            capabilities.maxComputeInvocationsPerWorkgroup = limits.maxComputeInvocationsPerWorkgroup;
            capabilities.maxComputeWorkgroupStorageSize = limits.maxComputeWorkgroupStorageSize;
            capabilities.maxComputeWorkgroupsPerDimension = limits.maxComputeWorkgroupsPerDimension;
            capabilities.maxStorageBufferBindingSize = limits.maxStorageBufferBindingSize;
            capabilities.maxBufferSize = limits.maxBufferSize;
        }

        wgpu::AdapterInfo adapterInfo{};
        if (device.GetAdapterInfo(&adapterInfo) == wgpu::Status::Success)
        {
            capabilities.adapterType = adapterInfo.adapterType;
            capabilities.backendType = adapterInfo.backendType;
            capabilities.vendor = toString(adapterInfo.vendor);
            capabilities.architecture = toString(adapterInfo.architecture);
            capabilities.device = toString(adapterInfo.device);
            capabilities.description = toString(adapterInfo.description);
            capabilities.vendorID = adapterInfo.vendorID;
            capabilities.deviceID = adapterInfo.deviceID;
            capabilities.subgroupMinSize = adapterInfo.subgroupMinSize;
            capabilities.subgroupMaxSize = adapterInfo.subgroupMaxSize;
        }

        capabilities.available = true;
    }
}
