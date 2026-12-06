#pragma once

#include <string>

namespace gladius::design
{
    class DesignGraph;

    /// @brief Largest evaluation-domain half extent a design may need, in millimetres
    /// @details Sampling cost grows with the cube of the domain, so an envelope-derived domain is
    ///          capped instead of trusting an arbitrarily large interface number.
    inline constexpr double kMaxDesignDomainHalfExtentMm = 500.0;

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

} // namespace gladius::design
