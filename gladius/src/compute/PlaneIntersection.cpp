#include "PlaneIntersection.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <lodepng.h>
#include <stdexcept>
#include <vector>

namespace gladius::compute
{
    namespace
    {
        using Vec3 = std::array<float, 3>;

        [[nodiscard]] Vec3 add(Vec3 const & a, Vec3 const & b) noexcept
        {
            return {a[0] + b[0], a[1] + b[1], a[2] + b[2]};
        }

        [[nodiscard]] Vec3 scale(Vec3 const & v, float const s) noexcept
        {
            return {v[0] * s, v[1] * s, v[2] * s};
        }

        [[nodiscard]] float dot(Vec3 const & a, Vec3 const & b) noexcept
        {
            return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
        }

        [[nodiscard]] Vec3 cross(Vec3 const & a, Vec3 const & b) noexcept
        {
            return {a[1] * b[2] - a[2] * b[1],
                    a[2] * b[0] - a[0] * b[2],
                    a[0] * b[1] - a[1] * b[0]};
        }

        [[nodiscard]] Vec3 normalize(Vec3 const & v, char const * const name)
        {
            float const len = std::sqrt(dot(v, v));
            if (!std::isfinite(len) || len <= 1.0e-6f)
            {
                throw std::invalid_argument(std::string{name} + " must be non-zero and finite");
            }
            return {v[0] / len, v[1] / len, v[2] / len};
        }

        void setPixel(std::vector<unsigned char> & rgba,
                      std::uint32_t const width,
                      std::uint32_t const height,
                      int const x,
                      int const y,
                      std::array<unsigned char, 4> const & color) noexcept
        {
            if (x < 0 || y < 0 || x >= static_cast<int>(width) || y >= static_cast<int>(height))
            {
                return;
            }
            auto const idx = (static_cast<std::size_t>(y) * width + static_cast<std::size_t>(x)) * 4u;
            rgba[idx + 0u] = color[0];
            rgba[idx + 1u] = color[1];
            rgba[idx + 2u] = color[2];
            rgba[idx + 3u] = color[3];
        }

        void drawLine(std::vector<unsigned char> & rgba,
                      std::uint32_t const width,
                      std::uint32_t const height,
                      int x0,
                      int y0,
                      int const x1,
                      int const y1,
                      std::array<unsigned char, 4> const & color,
                      int const thickness = 1) noexcept
        {
            int const dx = std::abs(x1 - x0);
            int const sx = x0 < x1 ? 1 : -1;
            int const dy = -std::abs(y1 - y0);
            int const sy = y0 < y1 ? 1 : -1;
            int err = dx + dy;
            int const half = thickness / 2;

            while (true)
            {
                for (int oy = -half; oy <= half; ++oy)
                {
                    for (int ox = -half; ox <= half; ++ox)
                    {
                        setPixel(rgba, width, height, x0 + ox, y0 + oy, color);
                    }
                }
                if (x0 == x1 && y0 == y1)
                {
                    break;
                }
                int const e2 = 2 * err;
                if (e2 >= dy)
                {
                    err += dy;
                    x0 += sx;
                }
                if (e2 <= dx)
                {
                    err += dx;
                    y0 += sy;
                }
            }
        }

        void fillRect(std::vector<unsigned char> & rgba,
                      std::uint32_t const width,
                      std::uint32_t const height,
                      int const x0,
                      int const y0,
                      int const w,
                      int const h,
                      std::array<unsigned char, 4> const & color) noexcept
        {
            for (int y = y0; y < y0 + h; ++y)
            {
                for (int x = x0; x < x0 + w; ++x)
                {
                    setPixel(rgba, width, height, x, y, color);
                }
            }
        }

        /// @brief Minimal 5x7 bitmap glyphs for digits, '.', 'm', 'x', 'p', '/', 'X', 'Y', 'Z', ' '.
        [[nodiscard]] std::array<std::uint8_t, 7> glyphRows(char const ch) noexcept
        {
            switch (ch)
            {
            case '0': return {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E};
            case '1': return {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E};
            case '2': return {0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F};
            case '3': return {0x0E, 0x11, 0x01, 0x06, 0x01, 0x11, 0x0E};
            case '4': return {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02};
            case '5': return {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E};
            case '6': return {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E};
            case '7': return {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08};
            case '8': return {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E};
            case '9': return {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C};
            case '.': return {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C};
            case 'm': return {0x00, 0x00, 0x1A, 0x15, 0x15, 0x11, 0x11};
            case 'p': return {0x00, 0x00, 0x1E, 0x11, 0x1E, 0x10, 0x10};
            case 'x': return {0x00, 0x00, 0x11, 0x0A, 0x04, 0x0A, 0x11};
            case '/': return {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10};
            case 'X': return {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11};
            case 'Y': return {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04};
            case 'Z': return {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F};
            default: return {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
            }
        }

        void drawText(std::vector<unsigned char> & rgba,
                      std::uint32_t const width,
                      std::uint32_t const height,
                      int x,
                      int const y,
                      std::string const & text,
                      std::array<unsigned char, 4> const & color,
                      int const scalePx = 1) noexcept
        {
            for (char const ch : text)
            {
                auto const rows = glyphRows(ch);
                for (int r = 0; r < 7; ++r)
                {
                    for (int c = 0; c < 5; ++c)
                    {
                        if ((rows[static_cast<std::size_t>(r)] & (1u << (4 - c))) != 0u)
                        {
                            fillRect(rgba,
                                     width,
                                     height,
                                     x + c * scalePx,
                                     y + r * scalePx,
                                     scalePx,
                                     scalePx,
                                     color);
                        }
                    }
                }
                x += 6 * scalePx;
            }
        }

        [[nodiscard]] float chooseNiceScaleBarMm(float const targetMm) noexcept
        {
            static constexpr float kCandidates[] = {
              0.5f, 1.0f, 2.0f, 5.0f, 10.0f, 20.0f, 25.0f, 50.0f, 100.0f, 200.0f, 500.0f};
            float best = kCandidates[0];
            float bestDiff = std::abs(best - targetMm);
            for (float const c : kCandidates)
            {
                float const diff = std::abs(c - targetMm);
                if (diff < bestDiff)
                {
                    best = c;
                    bestDiff = diff;
                }
            }
            return best;
        }
    } // namespace

    nlohmann::json ResolvedPlaneIntersection::toMetadataJson() const
    {
        float const halfW = 0.5f * widthMm;
        float const halfH = 0.5f * heightMm;
        auto const corner = [&](float const uSign, float const vSign) -> std::array<float, 3>
        {
            return {originMm[0] + uSign * halfW * right[0] + vSign * halfH * up[0],
                    originMm[1] + uSign * halfW * right[1] + vSign * halfH * up[1],
                    originMm[2] + uSign * halfW * right[2] + vSign * halfH * up[2]};
        };

        return {{"originMm", originMm},
                {"normal", normal},
                {"right", right},
                {"up", up},
                {"mode", mode == PlaneIntersectionMode::Shaded ? "shaded" : "distance_field"},
                {"width", width},
                {"height", height},
                {"widthMm", widthMm},
                {"heightMm", heightMm},
                {"mmPerPixel", mmPerPixel},
                {"gridSpacingMm", gridSpacingMm},
                {"cornersWorldMm",
                 {{"topLeft", corner(-1.0f, 1.0f)},
                  {"topRight", corner(1.0f, 1.0f)},
                  {"bottomLeft", corner(-1.0f, -1.0f)},
                  {"bottomRight", corner(1.0f, -1.0f)}}}};
    }

    nlohmann::json PlaneIntersectionMetrics::toJson() const
    {
        return {{"available", available},
                {"filledAreaMm2", filledAreaMm2},
                {"contourLengthMm", contourLengthMm},
                {"perimeterToAreaRatio", perimeterToAreaRatio},
                {"sampleWidth", sampleWidth},
                {"sampleHeight", sampleHeight}};
    }

    PlaneIntersectionMetrics computePlaneIntersectionMetrics(
      std::vector<float> const & sdfValues,
      std::uint32_t const width,
      std::uint32_t const height,
      float const widthMm,
      float const heightMm)
    {
        PlaneIntersectionMetrics metrics;
        if (width < 2u || height < 2u || !std::isfinite(widthMm) || !std::isfinite(heightMm)
            || widthMm <= 0.0f || heightMm <= 0.0f
            || sdfValues.size() != static_cast<std::size_t>(width) * height
            || !std::all_of(sdfValues.begin(), sdfValues.end(),
                            [](float value) { return std::isfinite(value); }))
        {
            return metrics;
        }

        double const dx = static_cast<double>(widthMm) / static_cast<double>(width - 1u);
        double const dy = static_cast<double>(heightMm) / static_cast<double>(height - 1u);
        double const triArea = 0.5 * dx * dy;

        struct Pt2
        {
            double x;
            double y;
        };

        auto accumulateTriangle = [&](Pt2 const & p0,
                                      float const d0,
                                      Pt2 const & p1,
                                      float const d1,
                                      Pt2 const & p2,
                                      float const d2,
                                      double & areaAcc,
                                      double & lengthAcc) {
            bool const in0 = d0 < 0.0f;
            bool const in1 = d1 < 0.0f;
            bool const in2 = d2 < 0.0f;
            int const insideCount = (in0 ? 1 : 0) + (in1 ? 1 : 0) + (in2 ? 1 : 0);
            if (insideCount == 0)
            {
                return;
            }
            if (insideCount == 3)
            {
                areaAcc += triArea;
                return;
            }

            auto lerpPt = [](Pt2 const & a, float const da, Pt2 const & b, float const db) -> Pt2 {
                double const denom = static_cast<double>(da) - static_cast<double>(db);
                double const t =
                  (std::abs(denom) > 1.0e-12) ? (static_cast<double>(da) / denom) : 0.5;
                double const tc = std::clamp(t, 0.0, 1.0);
                return {a.x + tc * (b.x - a.x), a.y + tc * (b.y - a.y)};
            };

            auto dist = [](Pt2 const & a, Pt2 const & b) -> double {
                return std::hypot(b.x - a.x, b.y - a.y);
            };

            if (insideCount == 1)
            {
                Pt2 vIn{}, vA{}, vB{};
                float dIn = 0.0f, dA = 0.0f, dB = 0.0f;
                if (in0)
                {
                    vIn = p0; dIn = d0; vA = p1; dA = d1; vB = p2; dB = d2;
                }
                else if (in1)
                {
                    vIn = p1; dIn = d1; vA = p2; dA = d2; vB = p0; dB = d0;
                }
                else
                {
                    vIn = p2; dIn = d2; vA = p0; dA = d0; vB = p1; dB = d1;
                }
                Pt2 const qA = lerpPt(vIn, dIn, vA, dA);
                Pt2 const qB = lerpPt(vIn, dIn, vB, dB);
                double const subArea =
                  0.5 * std::abs((qA.x - vIn.x) * (qB.y - vIn.y) - (qB.x - vIn.x) * (qA.y - vIn.y));
                areaAcc += subArea;
                lengthAcc += dist(qA, qB);
            }
            else
            {
                Pt2 vOut{}, vA{}, vB{};
                float dOut = 0.0f, dA = 0.0f, dB = 0.0f;
                if (!in0)
                {
                    vOut = p0; dOut = d0; vA = p1; dA = d1; vB = p2; dB = d2;
                }
                else if (!in1)
                {
                    vOut = p1; dOut = d1; vA = p2; dA = d2; vB = p0; dB = d0;
                }
                else
                {
                    vOut = p2; dOut = d2; vA = p0; dA = d0; vB = p1; dB = d1;
                }
                Pt2 const qA = lerpPt(vOut, dOut, vA, dA);
                Pt2 const qB = lerpPt(vOut, dOut, vB, dB);
                double const outArea =
                  0.5 * std::abs((qA.x - vOut.x) * (qB.y - vOut.y) - (qB.x - vOut.x) * (qA.y - vOut.y));
                areaAcc += std::max(0.0, triArea - outArea);
                lengthAcc += dist(qA, qB);
            }
        };

        double totalArea = 0.0;
        double totalLength = 0.0;
        for (std::uint32_t y = 0u; y + 1u < height; ++y)
        {
            double const y0 = static_cast<double>(y) * dy;
            double const y1 = static_cast<double>(y + 1u) * dy;
            for (std::uint32_t x = 0u; x + 1u < width; ++x)
            {
                double const x0 = static_cast<double>(x) * dx;
                double const x1 = static_cast<double>(x + 1u) * dx;

                std::size_t const i00 = static_cast<std::size_t>(y) * width + x;
                std::size_t const i10 = i00 + 1u;
                std::size_t const i01 = static_cast<std::size_t>(y + 1u) * width + x;
                std::size_t const i11 = i01 + 1u;

                float const d00 = sdfValues[i00];
                float const d10 = sdfValues[i10];
                float const d01 = sdfValues[i01];
                float const d11 = sdfValues[i11];

                accumulateTriangle({x0, y0}, d00, {x1, y0}, d10, {x1, y1}, d11, totalArea, totalLength);
                accumulateTriangle({x0, y0}, d00, {x1, y1}, d11, {x0, y1}, d01, totalArea, totalLength);
            }
        }

        metrics.available = true;
        metrics.filledAreaMm2 = totalArea;
        metrics.contourLengthMm = totalLength;
        metrics.perimeterToAreaRatio = (totalArea > 1.0e-9) ? (totalLength / totalArea) : 0.0;
        metrics.sampleWidth = width;
        metrics.sampleHeight = height;
        return metrics;
    }

    ResolvedPlaneIntersection resolvePlaneIntersection(PlaneIntersectionSpec const & spec,
                                                       RenderBounds const & bounds)
    {
        if (spec.width == 0u || spec.height == 0u)
        {
            throw std::invalid_argument("Plane intersection width and height must be positive");
        }
        if (!std::isfinite(spec.spanMm) || spec.spanMm < 0.0f)
        {
            throw std::invalid_argument("Plane intersection spanMm must be non-negative");
        }
        if (!std::isfinite(spec.gridSpacingMm) || spec.gridSpacingMm < 0.0f)
        {
            throw std::invalid_argument("Plane intersection gridSpacingMm must be non-negative");
        }

        RenderBounds const effectiveBounds =
          bounds.isValid() ? bounds : RenderBounds{.min = {-40.0f, -40.0f, -40.0f},
                                                   .max = {40.0f, 40.0f, 40.0f}};
        Vec3 const center = {
          (effectiveBounds.min[0] + effectiveBounds.max[0]) * 0.5f,
          (effectiveBounds.min[1] + effectiveBounds.max[1]) * 0.5f,
          (effectiveBounds.min[2] + effectiveBounds.max[2]) * 0.5f};

        Vec3 origin = spec.originMm;
        Vec3 normal = spec.normal;
        Vec3 right{1.0f, 0.0f, 0.0f};
        Vec3 up{0.0f, 1.0f, 0.0f};

        if (!spec.preset.empty())
        {
            if (spec.preset == "xy")
            {
                normal = {0.0f, 0.0f, 1.0f};
                right = {1.0f, 0.0f, 0.0f};
                up = {0.0f, 1.0f, 0.0f};
                origin = {center[0], center[1], spec.offsetMm.value_or(center[2])};
            }
            else if (spec.preset == "xz")
            {
                normal = {0.0f, -1.0f, 0.0f};
                right = {1.0f, 0.0f, 0.0f};
                up = {0.0f, 0.0f, 1.0f};
                origin = {center[0], spec.offsetMm.value_or(center[1]), center[2]};
            }
            else if (spec.preset == "yz")
            {
                normal = {1.0f, 0.0f, 0.0f};
                right = {0.0f, 1.0f, 0.0f};
                up = {0.0f, 0.0f, 1.0f};
                origin = {spec.offsetMm.value_or(center[0]), center[1], center[2]};
            }
            else
            {
                throw std::invalid_argument("Unsupported plane preset '" + spec.preset +
                                            "' (expected 'xy', 'xz', or 'yz')");
            }
        }
        else
        {
            normal = normalize(spec.normal, "plane normal");
            Vec3 const forward = scale(normal, -1.0f);
            Vec3 upCandidate = spec.upHint.has_value()
                                 ? normalize(*spec.upHint, "up_hint")
                                 : Vec3{0.0f, 0.0f, 1.0f};
            if (std::abs(dot(forward, upCandidate)) > 0.99f)
            {
                upCandidate = {0.0f, 1.0f, 0.0f};
            }
            right = normalize(cross(forward, upCandidate), "plane right");
            up = normalize(cross(right, forward), "plane up");
        }

        float const aspect = static_cast<float>(spec.height) / static_cast<float>(spec.width);
        float widthMm = spec.spanMm;
        float heightMm = spec.spanMm * aspect;
        if (spec.spanMm <= 0.0f)
        {
            float maxAbsR = 1.0f;
            float maxAbsU = 1.0f;
            for (int ix = 0; ix < 2; ++ix)
            {
                float const cx = (ix == 0) ? effectiveBounds.min[0] : effectiveBounds.max[0];
                for (int iy = 0; iy < 2; ++iy)
                {
                    float const cy = (iy == 0) ? effectiveBounds.min[1] : effectiveBounds.max[1];
                    for (int iz = 0; iz < 2; ++iz)
                    {
                        float const cz = (iz == 0) ? effectiveBounds.min[2] : effectiveBounds.max[2];
                        Vec3 const rel = {cx - origin[0], cy - origin[1], cz - origin[2]};
                        maxAbsR = std::max(maxAbsR, std::abs(dot(rel, right)));
                        maxAbsU = std::max(maxAbsU, std::abs(dot(rel, up)));
                    }
                }
            }
            constexpr float kPadding = 1.15f;
            widthMm = 2.0f * maxAbsR * kPadding;
            heightMm = 2.0f * maxAbsU * kPadding;
            if (heightMm < widthMm * aspect)
            {
                heightMm = widthMm * aspect;
            }
            else
            {
                widthMm = heightMm / aspect;
            }
        }

        float const diag = std::sqrt(
          std::pow(effectiveBounds.max[0] - effectiveBounds.min[0], 2.0f) +
          std::pow(effectiveBounds.max[1] - effectiveBounds.min[1], 2.0f) +
          std::pow(effectiveBounds.max[2] - effectiveBounds.min[2], 2.0f));
        float const eyeOffset = std::max(diag, 50.0f) * 2.0f;
        Vec3 const eye = add(origin, scale(normal, eyeOffset));

        ResolvedPlaneIntersection resolved;
        resolved.originMm = origin;
        resolved.normal = normal;
        resolved.right = right;
        resolved.up = up;
        resolved.mode = spec.mode;
        resolved.width = spec.width;
        resolved.height = spec.height;
        resolved.widthMm = widthMm;
        resolved.heightMm = heightMm;
        resolved.mmPerPixel = widthMm / static_cast<float>(spec.width);
        resolved.gridSpacingMm = spec.gridSpacingMm;
        resolved.camera = RenderCamera{
          .eyePosition = eye,
          .forwardDirection = scale(normal, -1.0f),
          .rightDirection = right,
          .upDirection = up,
          .projection = ProjectionMode::Orthographic};
        resolved.settings = RenderSettingsSnapshot{};
        resolved.settings.flags = RENDER_FLAG_DISABLE_AO | RENDER_FLAG_DISABLE_SHADOWS;
        resolved.settings.orthoWidthMm = widthMm;
        resolved.settings.orthoHeightMm = heightMm;
        resolved.settings.planeIntersectionMode = static_cast<std::uint32_t>(spec.mode);
        resolved.settings.planeOriginMm = origin;
        resolved.settings.planeNormal = normal;
        resolved.settings.planeGridSpacingMm = spec.gridSpacingMm;
        return resolved;
    }

    void annotatePlaneIntersectionPng(gladius::PlainImage & pngImage,
                                      ResolvedPlaneIntersection const & resolved)
    {
        if (pngImage.data.empty() || pngImage.width == 0u || pngImage.height == 0u)
        {
            return;
        }
        std::vector<unsigned char> rgba;
        unsigned w = 0u;
        unsigned h = 0u;
        if (lodepng::decode(rgba, w, h, pngImage.data) != 0u || w == 0u || h == 0u)
        {
            return;
        }

        // Bottom-left scale bar
        float const targetBarMm = resolved.widthMm * 0.22f;
        float const barMm = chooseNiceScaleBarMm(targetBarMm);
        int const barPx = std::clamp(
          static_cast<int>(std::round(barMm / std::max(resolved.mmPerPixel, 1.0e-5f))),
          16,
          static_cast<int>(w / 2u));

        int const margin = 12;
        int const barY = static_cast<int>(h) - margin - 6;
        int const barX = margin + 4;
        fillRect(rgba, w, h, margin, barY - 22, std::max(barPx + 12, 110), 28, {12, 14, 18, 200});
        drawLine(rgba, w, h, barX, barY, barX + barPx, barY, {255, 255, 255, 255}, 2);
        drawLine(rgba, w, h, barX, barY - 4, barX, barY + 4, {255, 255, 255, 255}, 1);
        drawLine(rgba, w, h, barX + barPx, barY - 4, barX + barPx, barY + 4, {255, 255, 255, 255}, 1);

        char labelBuf[64];
        if (barMm >= 1.0f)
        {
            std::snprintf(labelBuf, sizeof(labelBuf), "%.0fmm", barMm);
        }
        else
        {
            std::snprintf(labelBuf, sizeof(labelBuf), "%.1fmm", barMm);
        }
        drawText(rgba, w, h, barX, barY - 16, labelBuf, {255, 255, 255, 255}, 1);

        // Bottom-right projected XYZ coordinate triad
        int const triadCx = static_cast<int>(w) - 32;
        int const triadCy = static_cast<int>(h) - 32;
        fillRect(rgba, w, h, triadCx - 24, triadCy - 24, 48, 48, {12, 14, 18, 190});
        constexpr float kAxisLen = 18.0f;
        struct AxisDraw
        {
            Vec3 vec;
            char label;
            std::array<unsigned char, 4> color;
        };
        AxisDraw const axes[3] = {
          {{1.0f, 0.0f, 0.0f}, 'X', {255, 90, 90, 255}},
          {{0.0f, 1.0f, 0.0f}, 'Y', {90, 235, 110, 255}},
          {{0.0f, 0.0f, 1.0f}, 'Z', {95, 165, 255, 255}}};
        for (auto const & ax : axes)
        {
            float const px = dot(ax.vec, resolved.right);
            float const py = dot(ax.vec, resolved.up);
            if (std::abs(px) < 0.05f && std::abs(py) < 0.05f)
            {
                continue;
            }
            int const ex = triadCx + static_cast<int>(std::round(px * kAxisLen));
            int const ey = triadCy - static_cast<int>(std::round(py * kAxisLen));
            drawLine(rgba, w, h, triadCx, triadCy, ex, ey, ax.color, 2);
            drawText(rgba, w, h, ex + 2, ey - 3, std::string(1, ax.label), ax.color, 1);
        }

        std::vector<unsigned char> encoded;
        if (lodepng::encode(encoded, rgba, w, h) == 0u)
        {
            pngImage.data = std::move(encoded);
        }
    }
} // namespace gladius::compute
