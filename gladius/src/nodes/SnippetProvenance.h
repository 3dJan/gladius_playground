#pragma once

#include "nodesfwd.h"

#include <cstddef>
#include <map>
#include <string>

namespace gladius::nodes
{
    struct AuthoredSnippetSpan
    {
        std::size_t startLine{};
        std::size_t endLine{};
        std::size_t generatedLine{};
        std::string symbol;
        std::string excerpt;
        std::size_t statementOffset{};
    };

    struct SnippetProvenance
    {
        std::string canonicalSnippet;
        std::map<NodeId, AuthoredSnippetSpan> spans;
        bool isProgramBody{};
    };
}
