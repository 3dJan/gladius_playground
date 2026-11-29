#pragma once

#include "../../compute/RenderContracts.h"

#include <nlohmann/json.hpp>

#include <optional>

namespace gladius::mcp::tools::detail
{
    [[nodiscard]] std::optional<compute::RenderSettingsSnapshot>
    parseInspectionRenderSettings(nlohmann::json const & renderSettings);
}
