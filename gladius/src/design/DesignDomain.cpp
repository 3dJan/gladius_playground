#include "DesignDomain.h"

#include "../Document.h"
#include "CadGates.h"
#include "DesignGraph.h"

#include <algorithm>
#include <cmath>
#include <cctype>
#include <nlohmann/json.hpp>
#include <string_view>
#include <vector>

namespace gladius::design
{
    namespace
    {
        bool looksLikeEnvelopeKey(std::string const & key)
        {
            std::string lower;
            lower.reserve(key.size());
            for (unsigned char c : key)
            {
                lower.push_back(static_cast<char>(std::tolower(c)));
            }
            // Interfaces declare their extent under several names; missing one silently falls
            // back to the nominal domain, which then looks like the model was clipped.
            return lower.find("envelope") != std::string::npos
                   || lower.find("boundingbox") != std::string::npos
                   || lower.find("bounding_box") != std::string::npos
                   || lower.find("dimensions") != std::string::npos
                   || lower.find("extent") != std::string::npos
                   || lower.find("size") != std::string::npos;
        }

        /// @brief Collects the largest dimension of every envelope-like array of three numbers
        void collectEnvelopeDimensions(nlohmann::json const & value,
                                       std::string const & key,
                                       std::vector<double> & dimensions)
        {
            if (value.is_object())
            {
                for (auto const & [childKey, child] : value.items())
                {
                    collectEnvelopeDimensions(child, childKey, dimensions);
                }
                return;
            }
            if (value.is_array() && value.size() == 3 && looksLikeEnvelopeKey(key))
            {
                bool numeric = true;
                double largest = 0.0;
                for (auto const & entry : value)
                {
                    if (!entry.is_number())
                    {
                        numeric = false;
                        break;
                    }
                    largest = std::max(largest, std::abs(entry.get<double>()));
                }
                if (numeric && largest > 0.0)
                {
                    dimensions.push_back(largest);
                }
            }
        }
    } // namespace

    double designDomainHalfExtent(DesignGraph const & graph)
    {
        std::vector<double> dimensions;
        if (auto const configuration = graph.activeConfiguration(); configuration.has_value())
        {
            for (auto const & [nodeId, variantId] : configuration->selectedVariants)
            {
                (void) nodeId;
                auto const * variant = graph.findVariant(variantId);
                if (variant == nullptr)
                {
                    continue;
                }
                for (auto const & interfaceSpec : variant->interfaces)
                {
                    collectEnvelopeDimensions(interfaceSpec.specification, "", dimensions);
                }
                collectEnvelopeDimensions(variant->parameters, "", dimensions);
            }
        }
        if (dimensions.empty())
        {
            // Without a declared envelope, keep a generous nominal domain: the design probe
            // domain is much larger, and a 50 mm default silently clips any larger part.
            return kDefaultDesignHalfExtentMm;
        }
        double const largest = *std::max_element(dimensions.begin(), dimensions.end());
        double const halfExtent = largest * 0.5 * kDesignDomainMargin;
        return std::clamp(halfExtent, kDomainHalfExtentMm, kMaxDesignDomainHalfExtentMm);
    }

    std::array<double, 3> designOriginMm(Document const & document)
    {
        auto const & buildItems = document.getBuildItems();
        if (buildItems.empty())
        {
            return {0.0, 0.0, 0.0};
        }
        // 3MF transforms use the row-vector convention, so the translation is the last row.
        auto const & transform = buildItems.front().getTransform();
        return {transform[3][0], transform[3][1], transform[3][2]};
    }
} // namespace gladius::design
