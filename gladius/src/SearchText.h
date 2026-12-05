#pragma once

#include <cctype>
#include <set>
#include <string>
#include <vector>

namespace gladius::search
{
    /// @brief Words that carry no retrieval signal in a design prompt
    /// @details Without this filter almost every knowledge or library entry "matches" every
    ///          request, because natural-language prompts are full of filler words.
    inline bool isStopword(std::string const & token)
    {
        static std::set<std::string> const stopwords = {
          "a",     "an",    "and",   "any",   "are",   "as",    "at",    "be",     "been",  "best",
          "but",   "by",    "can",   "could", "create", "design", "do",   "does",   "for",   "from",
          "get",   "good",  "has",   "have",  "how",   "i",     "if",    "in",     "into",  "is",
          "it",    "its",   "just",  "like",  "make",  "model", "need",  "new",    "no",    "not",
          "of",    "old",   "on",    "one",   "or",    "our",   "out",   "over",   "part",  "please",
          "should","so",    "some",  "stuff", "than",  "that",  "the",   "their",  "them",  "then",
          "there", "these", "they",  "thing", "this",  "three", "to",    "two",    "under", "up",
          "use",   "using", "want",  "we",    "what",  "when",  "where", "which",  "will",  "with",
          "would", "you"};
        return stopwords.count(token) > 0;
    }

    /// @brief Lowercase alphanumeric tokens of at least two characters
    inline std::vector<std::string> tokenizeLower(std::string const & text)
    {
        std::vector<std::string> tokens;
        std::string cur;
        for (unsigned char c : text)
        {
            if (std::isalnum(c))
            {
                cur.push_back(static_cast<char>(std::tolower(c)));
            }
            else if (!cur.empty())
            {
                if (cur.size() >= 2)
                {
                    tokens.push_back(cur);
                }
                cur.clear();
            }
        }
        if (cur.size() >= 2)
        {
            tokens.push_back(std::move(cur));
        }
        return tokens;
    }

    /// @brief Query tokens with filler words removed
    inline std::vector<std::string> queryTokens(std::string const & text)
    {
        std::vector<std::string> tokens;
        for (auto & token : tokenizeLower(text))
        {
            if (!isStopword(token))
            {
                tokens.push_back(std::move(token));
            }
        }
        return tokens;
    }
} // namespace gladius::search
