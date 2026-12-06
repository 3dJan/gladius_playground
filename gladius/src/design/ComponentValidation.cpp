#include "ComponentValidation.h"

#include "../Document.h"
#include "DesignDomain.h"

namespace gladius::design
{
    ComponentValidationResult validateComponentDocument(Document & document,
                                                        std::size_t maxFlatNodes,
                                                        double halfExtentMm,
                                                        bool includeBounds)
    {
        ComponentValidationResult result;
        result.facts = collectRenderabilityFacts(&document, includeBounds);
        if (!result.facts.isRenderable())
        {
            result.error = result.facts.blockersAsText();
            return result;
        }

        if (includeBounds || result.facts.boundsNumeric)
        {
            // The measured bounds are world coordinates, so the domain has to be expressed in the
            // same frame: a template-placed model sits on the build plate, not at the origin.
            auto const origin = designOriginMm(document);
            std::array<double, 3> const domainMin{
              origin[0] - halfExtentMm, origin[1] - halfExtentMm, origin[2] - halfExtentMm};
            std::array<double, 3> const domainMax{
              origin[0] + halfExtentMm, origin[1] + halfExtentMm, origin[2] + halfExtentMm};
            result.domainGate = checkDomainBounds(result.facts, domainMin, domainMax);
            if (!result.domainGate.passed)
            {
                result.error = result.domainGate.message;
                return result;
            }
        }
        else
        {
            result.domainGate = GateResult::pass({{"skipped", "no_backend_runtime"}});
        }

        result.budgetGate = checkFlatNodeBudget(document, maxFlatNodes);
        result.flatNodeCount = result.budgetGate.evidence.value("expectedNodeCount", std::size_t{0});
        if (!result.budgetGate.passed)
        {
            result.error = result.budgetGate.message;
            return result;
        }

        result.passed = true;
        return result;
    }
} // namespace gladius::design
