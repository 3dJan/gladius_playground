#pragma once

#include <array>
#include <string>

namespace gladius
{
    class Document;
}

namespace gladius::design
{
    class DesignGraph;

    /// @brief Largest evaluation-domain half extent a design may need, in millimetres
    /// @details Sampling cost grows with the cube of the domain, so an envelope-derived domain is
    ///          capped instead of trusting an arbitrarily large interface number.
    inline constexpr double kMaxDesignDomainHalfExtentMm = 500.0;

    /// @brief Domain used when no interface envelope is declared, in millimetres
    /// @details Large enough for typical parts (the probe domain is far larger), so a missing
    ///          envelope cannot silently clip the geometry the agent is inspecting.
    inline constexpr double kDefaultDesignHalfExtentMm = 200.0;

    /// @brief Margin factor applied to the envelope half extent to leave headroom for probes
    inline constexpr double kDesignDomainMargin = 1.2;

    /**
     * @brief Half extent of the evaluation domain that fits the design's interface envelopes.
     * @details Reads envelope-like numbers (`envelopeMm`, `boxEnvelopeMm`, `envelope`, ...) from the
     *          active configuration's interface specifications and returns half of the largest
     *          dimension plus a margin. Falls back to the nominal design domain when no envelope is
     *          declared, and is capped at `kMaxDesignDomainHalfExtentMm`.
     */
    [[nodiscard]] double designDomainHalfExtent(DesignGraph const & graph);

    /**
     * @brief Placement of the design model in world coordinates, in millimetres.
     * @details A document loaded from a template can carry a build-item transform that puts the
     *          model on the build plate (the shipped template uses (200, 200, 100)). Bounds
     *          probes measure world coordinates, so the evaluation domain a gate compares
     *          against must be centred on this origin instead of assuming the model is centred
     *          at (0, 0, 0). Returns the origin when the document has no build items.
     */
    [[nodiscard]] std::array<double, 3> designOriginMm(Document const & document);

} // namespace gladius::design
