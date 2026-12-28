#include "CpuImageSampling.h"

#include "ImagePayloadSerializer.h"
#include "kernel/types.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>

namespace gladius::nodes
{
    namespace
    {
        std::array<float, 2> getTiledCoordinate(float const value, int const tile)
        {
            switch (tile)
            {
            case TTS_REPEAT:
                return {std::min(value - std::floor(value), std::nextafter(1.f, 0.f)), 1.f};
            case TTS_MIRROR:
            {
                auto const offset = value + static_cast<float>(value < 0.f);
                auto const repeated = std::fmod(std::abs(offset), 2.f);
                auto const slope = offset < 0.f ? -1.f : 1.f;
                return repeated >= 1.f ? std::array{1.f - repeated, -slope}
                                       : std::array{repeated, slope};
            }
            case TTS_CLAMP:
                return {std::clamp(value, 0.f, 1.f), value < 0.f || value >= 1.f ? 0.f : 1.f};
            default:
                return {value, 1.f};
            }
        }
    }

    template <typename Fetch>
    std::array<float, 4> sampleVoxels(std::array<float, 3> const & dimensions,
                                      std::array<int, 3> const & tiles,
                                      bool const linear,
                                      float3 const uvw,
                                      bool const differentiate,
                                      Fetch const & fetch)
    {
        std::array const coordinates{uvw.x, uvw.y, uvw.z};
        std::array<float, 3> base{}, fraction{}, scale{};
        auto const undefined = std::numeric_limits<float>::quiet_NaN();
        for (std::size_t axis = 0; axis < coordinates.size(); ++axis)
        {
            if (!std::isfinite(coordinates[axis]))
            {
                return {undefined, undefined, undefined, undefined};
            }
            auto const [mapped, slope] = getTiledCoordinate(coordinates[axis], tiles[axis]);
            auto const dimension = dimensions[axis];
            auto const texel = mapped * dimension;
            if (!std::isfinite(texel) || texel < -0x1p31f || texel >= 0x1p31f)
            {
                return {undefined, undefined, undefined, undefined};
            }
            base[axis] = linear ? std::floor(texel) : std::trunc(texel);
            fraction[axis] = texel - base[axis];
            scale[axis] = slope * dimension;
            if (differentiate && dimension != 0.f && mapped == 0.f &&
                (tiles[axis] == TTS_REPEAT || tiles[axis] == TTS_MIRROR))
            {
                scale[axis] = undefined;
            }
        }
        auto const voxelAt = [&](int const x, int const y, int const z)
        {
            return fetch(static_cast<int>(base[0]) + x, static_cast<int>(base[1]) + y,
                         static_cast<int>(base[2]) + z);
        };
        if (!linear)
        {
            auto const partial = [&](std::size_t const axis)
            {
                return differentiate && (std::isnan(scale[axis]) ||
                                         (scale[axis] != 0.f && base[axis] != 0.f && fraction[axis] == 0.f))
                         ? undefined
                         : 0.f;
            };
            return {voxelAt(0, 0, 0), partial(0), partial(1), partial(2)};
        }

        auto const c000 = voxelAt(0, 0, 0);
        auto const c100 = voxelAt(1, 0, 0);
        auto const c010 = voxelAt(0, 1, 0);
        auto const c110 = voxelAt(1, 1, 0);
        auto const c001 = voxelAt(0, 0, 1);
        auto const c101 = voxelAt(1, 0, 1);
        auto const c011 = voxelAt(0, 1, 1);
        auto const c111 = voxelAt(1, 1, 1);
        auto const [x, y, z] = fraction;
        auto const c00 = std::lerp(c000, c100, x);
        auto const c01 = std::lerp(c001, c101, x);
        auto const c10 = std::lerp(c010, c110, x);
        auto const c11 = std::lerp(c011, c111, x);
        auto const c0 = std::lerp(c00, c10, y);
        auto const c1 = std::lerp(c01, c11, y);
        auto const value = std::lerp(c0, c1, z);
        if (!differentiate)
        {
            return {value};
        }
        return {value,
                scale[0] * std::lerp(std::lerp(c100 - c000, c110 - c010, y),
                                     std::lerp(c101 - c001, c111 - c011, y), z),
                scale[1] * std::lerp(c10 - c00, c11 - c01, z),
                scale[2] * (c1 - c0)};
    }

    std::array<float, 4> sampleCpuImage(std::span<std::uint32_t const> payload,
                                        std::array<int, 3> const & tiles,
                                        bool const linear,
                                        std::size_t const channel,
                                        float3 const uvw,
                                        bool const differentiate)
    {
        std::array const dimensions{static_cast<float>(payload[0]), static_cast<float>(payload[1]),
                                    static_cast<float>(payload[2])};
        auto const count = static_cast<std::size_t>(payload[0]) * payload[1] * payload[2];
        auto const fetch = [&](int const x, int const y, int const z)
        {
            double const index = static_cast<double>(x) + static_cast<double>(y) * payload[0] +
                                 static_cast<double>(z) * payload[0] * payload[1];
            auto const clamped = static_cast<std::size_t>(
              std::clamp(index, 0.0, static_cast<double>(count - 1)));
            if (payload[3] == io::IMAGE_PAYLOAD_ENCODING_PACKED_GRAYSCALE8)
            {
                auto const word = payload[io::IMAGE_PAYLOAD_HEADER_WORDS + clamped / 4];
                auto const value = (word >> ((clamped % 4) * 8)) & 0xFFu;
                return channel == 3 ? 1.f : static_cast<float>(value) / 255.f;
            }
            return std::bit_cast<float>(payload[io::IMAGE_PAYLOAD_HEADER_WORDS + clamped * 4 + channel]);
        };
        return sampleVoxels(dimensions, tiles, linear, uvw, differentiate, fetch);
    }

    std::array<float, 4> sampleCpuVoxelImage(CpuVoxelImage const & image,
                                            std::array<int, 3> const & tiles,
                                            float3 const uvw,
                                            bool const differentiate)
    {
        auto const [x, y, z] = image.dimensions;
        return sampleVoxels({x, y, z}, tiles, true, uvw, differentiate, image.voxelAt);
    }
}
