#pragma once

#include "Conversation.h"
#include "PermissionPolicy.h"

#include <map>
#include <string>

namespace gladius::agent
{
    /// @brief Classifies the data produced by a tool
    enum class ToolDataKind
    {
        Conversation,
        ModelMetadata,
        Validation,
        RawGeometry
    };

    /// @brief Returns the privacy category of a tool's arguments and result
    [[nodiscard]] ToolDataKind toolDataKind(std::string const & toolName) noexcept;

    /// @brief True when an image may be included in a provider request
    [[nodiscard]] bool isImageAllowed(ImageContent const & image,
                                      PrivacySettings const & privacy) noexcept;

    /// @brief Redacts a tool payload without changing its JSON shape where possible
    [[nodiscard]] nlohmann::json
    redactToolPayload(nlohmann::json const & payload,
                      PrivacySettings const & privacy,
                      std::string const & toolName);

    /// @brief Applies privacy to one history message on a provider-only copy
    /// @details Tool calls and results are retained so their exchange stays valid; only payloads
    ///          and disallowed content parts are changed or removed.
    [[nodiscard]] Message
    filterMessageForPrivacy(Message const & message,
                            PrivacySettings const & privacy,
                            std::map<std::string, std::string> const & toolNamesByCallId,
                            bool * droppedPart = nullptr);
} // namespace gladius::agent
