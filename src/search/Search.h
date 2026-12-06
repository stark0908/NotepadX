#pragma once

#include "search/Regex.h"

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace notepadx {

struct SearchOptions {
    std::string query;
    std::string replacement;
    bool caseSensitive{false};
    bool wholeWord{false};
    bool isRegex{false};
    bool wrapAround{true};

    [[nodiscard]] bool samePattern(const SearchOptions& other) const {
        return query == other.query && caseSensitive == other.caseSensitive &&
               wholeWord == other.wholeWord && isRegex == other.isRegex;
    }
};

struct SearchResult {
    bool found{false};
    size_t matchIndex{0};  // 1-based, e.g. 3 of 17
    size_t totalMatches{0};
    size_t startPos{0};
    size_t endPos{0};
    std::string statusText;
};

struct SearchMatches {
    MatchStatus status{MatchStatus::NoMatch};
    std::vector<MatchSpan> matches;
    std::string error;
};

struct ReplacementResult {
    MatchStatus status{MatchStatus::NoMatch};
    std::string text;
    size_t count{0};
    std::string error;
};

class SearchEngine {
public:
    SearchEngine() = default;
    ~SearchEngine() = default;

    SearchResult findNext(std::string_view text,
                          size_t currentPos,
                          const SearchOptions& options);

    SearchResult findPrevious(std::string_view text,
                              size_t currentPos,
                              const SearchOptions& options);

    [[nodiscard]] SearchMatches findAll(std::string_view text, const SearchOptions& options,
                                       std::stop_token stop = {});

    ReplacementResult replaceAll(std::string_view text, const SearchOptions& options, std::stop_token stop = {});
    ReplacementResult replaceSelection(std::string_view text, MatchSpan selection, const SearchOptions& options,
                                       std::stop_token stop = {});

    static SearchResult navigate(std::span<const MatchSpan> matches, size_t position, bool backward,
                                 bool wrapAround, std::optional<size_t> selectedMatch = std::nullopt);

private:
    bool prepare(const SearchOptions& options, std::string& error);

    RegexEngine regexEngine_;
    SearchOptions compiledOptions_;
    std::string compileError_;
};

} // namespace notepadx
