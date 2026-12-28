#include "BoundsFailure.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fmt/format.h>

namespace gladius::compute
{
    namespace
    {
        [[nodiscard]] std::array<double, 6> toJsonArray(RenderEvaluationDomain const & domain)
        {
            return {static_cast<double>(domain.min[0]), static_cast<double>(domain.min[1]),
                    static_cast<double>(domain.min[2]), static_cast<double>(domain.max[0]),
                    static_cast<double>(domain.max[1]), static_cast<double>(domain.max[2])};
        }

        [[nodiscard]] std::array<double, 6> toJsonArray(RenderBounds const & bounds)
        {
            return {static_cast<double>(bounds.min[0]), static_cast<double>(bounds.min[1]),
                    static_cast<double>(bounds.min[2]), static_cast<double>(bounds.max[0]),
                    static_cast<double>(bounds.max[1]), static_cast<double>(bounds.max[2])};
        }

        /// @brief Millimetres a measured box reaches past the nominal domain, per face.
        void fillOffDomain(BoundsFailureDiagnostic & diagnostic,
                           RenderBounds const & bounds,
                           double const halfExtent)
        {
            for (std::size_t axis = 0u; axis < 3u; ++axis)
            {
                diagnostic.offDomainMm[axis] =
                  std::max(0.0, -halfExtent - static_cast<double>(bounds.min[axis]));
                diagnostic.offDomainMm[3u + axis] =
                  std::max(0.0, static_cast<double>(bounds.max[axis]) - halfExtent);
            }
        }

        /// @brief Human-readable repair for the outcome, so the agent knows what to change.
        void fillFix(BoundsFailureDiagnostic & diagnostic,
                     BoundsResult const & result,
                     double const halfExtent)
        {
            double const worstOverflow =
              *std::max_element(diagnostic.offDomainMm.begin(), diagnostic.offDomainMm.end());

            if (isDomainClipped(result))
            {
                if (diagnostic.hasClippedBounds && worstOverflow > 0.0)
                {
                    auto const mm = [](double const value)
                    {
                        char buffer[32];
                        std::snprintf(buffer, sizeof(buffer), "%g", value);
                        return std::string{buffer};
                    };
                    diagnostic.fix =
                      "Geometry reaches or exceeds the +" + mm(-halfExtent) + "/" + mm(halfExtent)
                      + " mm evaluation domain (worst overflow " + mm(worstOverflow)
                      + " mm), so it is clipped to flat faces there. Reduce the size or scale the "
                        "implicit surface inside that domain.";
                }
                else
                {
                    diagnostic.fix =
                      "The implicit surface extends without limits, so its extent was cut off at "
                      "the edge of the sampled region. Constrain the surface with an intersection "
                      "against a bounded primitive or scale it into the design domain.";
                }
                return;
            }

            if (result.errorCode == BoundsErrorCode::NoSurface)
            {
                diagnostic.fix =
                  "No surface was found inside the sampled region. Check that the root output is "
                  "connected and that the shape field is negative inside the intended volume.";
                return;
            }

            diagnostic.fix = result.diagnostics.message;
        }
    }

    nlohmann::json BoundsFailureDiagnostic::toJson() const
    {
        nlohmann::json json = {{"boundsStatus", status}, {"boundsErrorCode", errorCode}};
        if (hasClippedBounds)
        {
            json["clippedBoundsMm"] = clippedBoundsMm;
        }
        json["probeDomainMm"] = probeDomainMm;
        if (std::any_of(offDomainMm.begin(), offDomainMm.end(),
                        [](double const value) { return value > 0.0; }))
        {
            json["offDomainMm"] = offDomainMm;
        }
        if (!message.empty())
        {
            json["boundsMessage"] = message;
        }
        if (!fix.empty())
        {
            json["fix"] = fix;
        }
        return json;
    }

    std::string BoundsFailureDiagnostic::toText() const
    {
        std::string text = std::string{"out_of_bounds: "}
                           + (message.empty() ? ("Model bounds are not authoritative (" + errorCode + ")")
                                              : message);
        if (!fix.empty())
        {
            text += " -> " + fix;
        }
        return text;
    }

    bool isDomainClipped(BoundsResult const & result) noexcept
    {
        return result.touchesProbeDomain || result.errorCode == BoundsErrorCode::DomainClipped ||
               result.diagnostics.touchedProbeDomain;
    }

    std::string formatBoundsFailureForUser(BoundsResult const & result)
    {
        auto const formatBox = [](RenderBounds const & bounds)
        {
            return fmt::format("({:g}, {:g}, {:g}) mm to ({:g}, {:g}, {:g}) mm",
                                bounds.min[0],
                                bounds.min[1],
                                bounds.min[2],
                                bounds.max[0],
                                bounds.max[1],
                                bounds.max[2]);
        };
        auto const & domain = result.probeDomain;
        auto const sampledRegion = formatBox(
          RenderBounds{.min = {domain.min[0], domain.min[1], domain.min[2]},
                        .max = {domain.max[0], domain.max[1], domain.max[2]}});

        if (isDomainClipped(result))
        {
            std::string message = fmt::format(
              "The model surface reaches the edge of the measured region from {}, so its real "
              "size is unknown.",
              sampledRegion);
            if (result.modelBounds.has_value() && result.modelBounds->isFiniteOrdered())
            {
                message += fmt::format(" The measured surface spans {}.",
                                        formatBox(*result.modelBounds));
            }
            message +=
              " If the model is larger than that region, move or scale it so it fits inside; if "
              "the surface is unbounded, intersect it with a finite shape such as a box.";
            return message;
        }

        if (result.errorCode == BoundsErrorCode::NoSurface)
        {
            return fmt::format(
              "No surface was found inside the region from {}. Make sure the model is inside "
              "that region and that the root shape output is connected.",
              sampledRegion);
        }

        if (result.errorCode == BoundsErrorCode::NoFiniteDomain)
        {
            return fmt::format(
              "The model's distance field returned non-finite values inside the region from {}. "
              "Check the graph for invalid inputs or divisions by zero.",
              sampledRegion);
        }

        if (!result.diagnostics.message.empty())
        {
            return result.diagnostics.message;
        }

        return fmt::format("The model size could not be determined ({}).",
                            toString(result.errorCode));
    }

    BoundsFailureDiagnostic describeBoundsFailure(BoundsResult const & result,
                                                  double const domainHalfExtentMm)
    {
        BoundsFailureDiagnostic diagnostic;
        diagnostic.status = toString(result.status);
        diagnostic.errorCode = toString(result.errorCode);
        diagnostic.message = result.diagnostics.message;
        diagnostic.probeDomainMm = toJsonArray(result.probeDomain);

        if (result.modelBounds.has_value() && result.modelBounds->isFiniteOrdered())
        {
            diagnostic.hasClippedBounds = true;
            diagnostic.clippedBoundsMm = toJsonArray(*result.modelBounds);
            fillOffDomain(diagnostic, *result.modelBounds, domainHalfExtentMm);
        }

        fillFix(diagnostic, result, domainHalfExtentMm);
        return diagnostic;
    }

    RenderBounds resolveCaptureBounds(BoundsResult const & result, RenderBounds const & fallback)
    {
        if (result.modelBounds.has_value() && result.modelBounds->hasPositiveExtent())
        {
            // Clamp into the probed region: a surface that touches the domain boundary is meant
            // to run off the edge of the frame, and the camera fit must not be distorted by the
            // clipped extreme.
            RenderBounds bounds = *result.modelBounds;
            for (std::size_t axis = 0u; axis < 3u; ++axis)
            {
                bounds.min[axis] =
                  std::max(bounds.min[axis], result.probeDomain.min[axis]);
                bounds.max[axis] = std::min(bounds.max[axis], result.probeDomain.max[axis]);
            }
            if (bounds.hasPositiveExtent())
            {
                return bounds;
            }
        }
        return fallback;
    }
}
