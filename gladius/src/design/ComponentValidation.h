#pragma once

#include "CadGates.h"
#include "Renderability.h"

#include <cstddef>
#include <string>

namespace gladius
{
    class Document;
}

namespace gladius::design
{
    /// @brief Deterministic checks run on the design document before a component is accepted
    struct ComponentValidationResult
    {
        bool passed = false;
        std::string error;
        RenderabilityFacts facts;
        std::size_t flatNodeCount = 0;
        GateResult domainGate;
        GateResult budgetGate;
    };

    /**
     * @brief Run deterministic implicit-CAD checks on the design document.
     * @details Verifies renderability facts, domain bounds against the design envelope, and the
     *          flattened program node budget before a component is accepted.
     * @param document Document holding the composed design
     * @param maxFlatNodes Flattened node budget
     * @param halfExtentMm Half extent of the evaluation domain; defaults to the nominal domain
     * @param includeBounds True when a backend runtime can measure bounds
     */
    [[nodiscard]] ComponentValidationResult
    validateComponentDocument(Document & document,
                              std::size_t maxFlatNodes,
                              double halfExtentMm = kDomainHalfExtentMm,
                              bool includeBounds = true);

} // namespace gladius::design
