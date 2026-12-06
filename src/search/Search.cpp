#include "search/Search.h"
#include "platform/Encoding.h"

#include <algorithm>

namespace notepadx {
namespace {

constexpr size_t kMaxMatchSpans = 250000;
constexpr size_t kMaxReplacementBytes = 256 * 1024 * 1024;

} // namespace

bool SearchEngine::prepare(const SearchOptions& options, std::string& error) {
    if (!options.samePattern(compiledOptions_)) {
        compiledOptions_.query = options.query;
        compiledOptions_.caseSensitive = options.caseSensitive;
        compiledOptions_.wholeWord = options.wholeWord;
        compiledOptions_.isRegex = options.isRegex;
        compileError_.clear();
        regexEngine_.compile(options.query, options.caseSensitive, options.wholeWord, options.isRegex, &compileError_);
    }
    error = compileError_;
    return regexEngine_.isCompiled();
}

SearchMatches SearchEngine::findAll(std::string_view text, const SearchOptions& options, std::stop_token stop) {
    SearchMatches result;
    if (options.query.empty()) {
        return result;
    }
    if (!prepare(options, result.error)) {
        result.status = MatchStatus::Error;
        return result;
    }
    result.status = regexEngine_.forEachMatch(text, false, [&](const MatchResult& match) {
        if (result.matches.size() == kMaxMatchSpans) {
            result.error = "Too many matches to list. Refine the search.";
            return false;
        }
        result.matches.push_back(match);
        return true;
    }, stop, result.error);
    if (result.status != MatchStatus::Matched) {
        result.matches = std::vector<MatchSpan>{};
    }
    return result;
}

SearchResult SearchEngine::navigate(std::span<const MatchSpan> matches, size_t position, bool backward,
                                    bool wrapAround, std::optional<size_t> selectedMatch) {
    if (matches.empty()) {
        return SearchResult{.statusText = "No matches found"};
    }

    const auto count = static_cast<ptrdiff_t>(matches.size());
    ptrdiff_t index;
    if (selectedMatch && *selectedMatch < matches.size()) {
        index = static_cast<ptrdiff_t>(*selectedMatch) + (backward ? -1 : 1);
    } else {
        const auto first = std::lower_bound(matches.begin(), matches.end(), position,
                                            [](MatchSpan match, size_t pos) { return match.start < pos; });
        index = (first - matches.begin()) - (backward ? 1 : 0);
    }
    const bool wrapped = index < 0 || index >= count;
    if (wrapped) {
        if (!wrapAround) {
            return SearchResult{.statusText = backward ? "No earlier matches" : "No further matches"};
        }
        index = backward ? count - 1 : 0;
    }

    const auto& result = matches[static_cast<size_t>(index)];
    return SearchResult{
        .found = true,
        .matchIndex = static_cast<size_t>(index) + 1,
        .totalMatches = matches.size(),
        .startPos = result.start,
        .endPos = result.end,
        .statusText = std::to_string(index + 1) + " of " + std::to_string(count) + (wrapped ? " (wrapped)" : "")
    };
}

SearchResult SearchEngine::findNext(std::string_view text, size_t currentPos, const SearchOptions& options) {
    auto result = findAll(text, options);
    if (result.status == MatchStatus::Error) {
        return SearchResult{.statusText = std::move(result.error)};
    }
    return navigate(result.matches, currentPos, false, options.wrapAround);
}

SearchResult SearchEngine::findPrevious(std::string_view text, size_t currentPos, const SearchOptions& options) {
    auto result = findAll(text, options);
    if (result.status == MatchStatus::Error) {
        return SearchResult{.statusText = std::move(result.error)};
    }
    return navigate(result.matches, currentPos, true, options.wrapAround);
}

ReplacementResult SearchEngine::replaceAll(std::string_view text, const SearchOptions& options, std::stop_token stop) {
    ReplacementResult result;
    if (options.query.empty()) {
        return result;
    }
    if (!prepare(options, result.error) || !Encoding::isValidUtf8(options.replacement)) {
        result.status = MatchStatus::Error;
        if (result.error.empty()) {
            result.error = "The replacement contains invalid UTF-8.";
        }
        return result;
    }

    const size_t limit = std::max(kMaxReplacementBytes, text.size());
    size_t last = 0;
    auto appendUnchanged = [&](size_t end) {
        if (end - last > limit - result.text.size()) {
            result.error = "The replacement output is too large.";
            return false;
        }
        result.text.append(text.substr(last, end - last));
        return true;
    };
    result.status = regexEngine_.forEachMatch(text, options.isRegex, [&](const MatchResult& match) {
        if (result.count == 0) {
            result.text.reserve(text.size());
        }
        if (!appendUnchanged(match.start) ||
            !regexEngine_.appendReplacement(result.text, text, match, options.replacement, limit)) {
            result.error = "The replacement output is too large.";
            return false;
        }
        last = match.end;
        ++result.count;
        return true;
    }, stop, result.error);
    if (result.status == MatchStatus::Matched && appendUnchanged(text.size())) {
        return result;
    }
    if (result.status == MatchStatus::Matched) {
        result.status = MatchStatus::Error;
    }
    result.text = std::string{};
    result.count = 0;
    return result;
}

ReplacementResult SearchEngine::replaceSelection(std::string_view text, MatchSpan selection, const SearchOptions& options,
                                                   std::stop_token stop) {
    ReplacementResult result;
    if (options.query.empty()) {
        return result;
    }
    if (!prepare(options, result.error) || !Encoding::isValidUtf8(options.replacement)) {
        result.status = MatchStatus::Error;
        if (result.error.empty()) {
            result.error = "The replacement contains invalid UTF-8.";
        }
        return result;
    }
    MatchResult match;
    result.status = regexEngine_.matchSelection(text, selection, match, stop, result.error);
    if (result.status == MatchStatus::Matched) {
        if (!regexEngine_.appendReplacement(result.text, text, match, options.replacement, kMaxReplacementBytes)) {
            return ReplacementResult{.status = MatchStatus::Error, .text = {}, .count = 0,
                                     .error = "The replacement output is too large."};
        }
        result.count = 1;
    }
    return result;
}

} // namespace notepadx
