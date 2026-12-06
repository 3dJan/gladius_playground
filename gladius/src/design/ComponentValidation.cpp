#include "ComponentValidation.h"

#include "../Document.h"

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
            result.domainGate = checkDomainBounds(result.facts, halfExtentMm);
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
