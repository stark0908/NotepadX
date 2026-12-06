#include "search/Regex.h"
#include "platform/Encoding.h"

#include <chrono>

#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

namespace notepadx {
namespace {

using Clock = std::chrono::steady_clock;
constexpr auto kMatchTimeLimit = std::chrono::seconds(3);

std::string matchError(int code) {
    PCRE2_UCHAR buffer[256];
    const auto length = pcre2_get_error_message(code, buffer, sizeof(buffer));
    if (length <= 0) {
        return "Regular expression error " + std::to_string(code);
    }
    return std::string(reinterpret_cast<const char*>(buffer), static_cast<size_t>(length));
}

} // namespace

struct RegexEngine::Impl {
    pcre2_code* code{nullptr};
    pcre2_match_data* matchData{nullptr};
    pcre2_match_context* matchContext{nullptr};
    uint32_t captureCount{0};
    bool crlfIsNewline{false};
    std::stop_token stop;
    Clock::time_point deadline;
    unsigned int callouts{0};

    ~Impl() {
        if (matchContext) {
            pcre2_match_context_free(matchContext);
        }
        if (matchData) {
            pcre2_match_data_free(matchData);
        }
        if (code) {
            pcre2_code_free(code);
        }
    }
};

RegexEngine::RegexEngine() = default;

RegexEngine::~RegexEngine() = default;

RegexEngine::RegexEngine(RegexEngine&& other) noexcept = default;
RegexEngine& RegexEngine::operator=(RegexEngine&& other) noexcept = default;

void RegexEngine::cleanup() {
    impl_.reset();
}

bool RegexEngine::isCompiled() const noexcept {
    return impl_ != nullptr && impl_->code != nullptr;
}

std::string RegexEngine::escapePattern(std::string_view literal) {
    static const std::string_view specialChars = R"(\.^$*+?()[]{}|)";
    std::string escaped;
    escaped.reserve(literal.size() * 2);

    for (char c : literal) {
        if (specialChars.find(c) != std::string_view::npos) {
            escaped.push_back('\\');
        }
        escaped.push_back(c);
    }
    return escaped;
}

bool RegexEngine::compile(std::string_view query,
                          bool caseSensitive,
                          bool wholeWord,
                          bool isRegex,
                          std::string* errorMsg) {
    cleanup();

    if (query.empty()) {
        if (errorMsg) *errorMsg = "Empty search pattern";
        return false;
    }

    std::string patternStr = isRegex ? std::string(query) : escapePattern(query);
    if (wholeWord) {
        patternStr = "\\b(?:" + patternStr + ")\\b";
    }

    uint32_t compileFlags = PCRE2_UTF | PCRE2_MULTILINE | PCRE2_NEVER_BACKSLASH_C;
    if (wholeWord) {
        compileFlags |= PCRE2_UCP;
    }
    if (isRegex) {
        compileFlags |= PCRE2_AUTO_CALLOUT;
    }
    if (!caseSensitive) {
        compileFlags |= PCRE2_CASELESS;
    }

    int errCode = 0;
    PCRE2_SIZE errOffset = 0;
    pcre2_code* code = pcre2_compile(
        reinterpret_cast<PCRE2_SPTR>(patternStr.c_str()),
        patternStr.size(),
        compileFlags,
        &errCode,
        &errOffset,
        nullptr
    );

    if (!code) {
        if (errorMsg) {
            *errorMsg = matchError(errCode) + " (pattern byte " + std::to_string(errOffset) + ")";
        }
        return false;
    }

    auto compiled = std::make_unique<Impl>();
    compiled->code = code;
    compiled->matchData = pcre2_match_data_create_from_pattern(code, nullptr);
    compiled->matchContext = pcre2_match_context_create(nullptr);
    if (!compiled->matchData || !compiled->matchContext) {
        if (errorMsg) *errorMsg = "Failed to create match data";
        return false;
    }

    pcre2_pattern_info(code, PCRE2_INFO_CAPTURECOUNT, &compiled->captureCount);
    uint32_t newline = 0;
    pcre2_pattern_info(code, PCRE2_INFO_NEWLINE, &newline);
    compiled->crlfIsNewline = newline == PCRE2_NEWLINE_CRLF || newline == PCRE2_NEWLINE_ANYCRLF ||
                              newline == PCRE2_NEWLINE_ANY;
    pcre2_set_match_limit(compiled->matchContext, 1000000);
    pcre2_set_depth_limit(compiled->matchContext, 10000);
    pcre2_set_callout(compiled->matchContext, +[](pcre2_callout_block*, void* data) {
        auto* impl = static_cast<Impl*>(data);
        if (impl->stop.stop_requested() || (++impl->callouts % 256 == 0 && Clock::now() >= impl->deadline)) {
            return PCRE2_ERROR_CALLOUT;
        }
        return 0;
    }, compiled.get());
    impl_ = std::move(compiled);
    return true;
}

MatchStatus RegexEngine::match(std::string_view subject, size_t startOffset, uint32_t flags,
                               bool captures, MatchResult& result, std::string& error) const {
    if (impl_->stop.stop_requested()) {
        return MatchStatus::Cancelled;
    }
    if (Clock::now() >= impl_->deadline) {
        error = "The search exceeded its time limit.";
        return MatchStatus::Error;
    }

    const int rc = pcre2_match(
        impl_->code,
        reinterpret_cast<PCRE2_SPTR>(subject.empty() ? "" : subject.data()),
        subject.size(),
        startOffset,
        flags,
        impl_->matchData,
        impl_->matchContext
    );

    if (rc == PCRE2_ERROR_NOMATCH) {
        return MatchStatus::NoMatch;
    }
    if (rc < 0) {
        if (impl_->stop.stop_requested()) {
            return MatchStatus::Cancelled;
        }
        error = rc == PCRE2_ERROR_CALLOUT ? "The search exceeded its time limit." : matchError(rc);
        return MatchStatus::Error;
    }
    const PCRE2_SIZE* ovector = pcre2_get_ovector_pointer(impl_->matchData);
    result.start = ovector[0];
    result.end = ovector[1];
    if (result.start < startOffset || result.end < result.start || result.end > subject.size() ||
        (result.end < subject.size() && (static_cast<unsigned char>(subject[result.end]) & 0xC0) == 0x80)) {
        error = "The pattern returned an invalid UTF-8 byte range.";
        return MatchStatus::Error;
    }
    if (captures) {
        result.captureGroups.resize(impl_->captureCount + 1);
        for (size_t i = 0; i < result.captureGroups.size(); ++i) {
            result.captureGroups[i] = i < static_cast<size_t>(rc)
                ? std::pair{ovector[2 * i], ovector[2 * i + 1]}
                : std::pair<size_t, size_t>{PCRE2_UNSET, PCRE2_UNSET};
        }
    }
    return MatchStatus::Matched;
}

MatchStatus RegexEngine::forEachMatch(std::string_view subject, bool captures,
                                      const std::function<bool(const MatchResult&)>& visitor,
                                      std::stop_token stop, std::string& error) const {
    if (!isCompiled()) {
        error = "No compiled search pattern.";
        return MatchStatus::Error;
    }
    if (stop.stop_requested()) {
        return MatchStatus::Cancelled;
    }
    impl_->stop = stop;
    impl_->deadline = Clock::now() + kMatchTimeLimit;
    impl_->callouts = 0;
    if (!Encoding::isValidUtf8(subject)) {
        error = "The document contains invalid UTF-8.";
        return MatchStatus::Error;
    }

    size_t offset = 0;
    bool retryNonempty = false;
    bool found = false;
    MatchResult res;
    for (;;) {
        const uint32_t flags = PCRE2_NO_UTF_CHECK | (retryNonempty ? PCRE2_ANCHORED | PCRE2_NOTEMPTY_ATSTART : 0);
        const auto status = match(subject, offset, flags, captures, res, error);
        if (status == MatchStatus::NoMatch) {
            if (!retryNonempty || offset == subject.size()) {
                return found ? MatchStatus::Matched : MatchStatus::NoMatch;
            }
            if (impl_->crlfIsNewline && subject.substr(offset, 2) == "\r\n") {
                offset += 2;
            } else {
                do {
                    ++offset;
                } while (offset < subject.size() && (static_cast<unsigned char>(subject[offset]) & 0xC0) == 0x80);
            }
            retryNonempty = false;
            continue;
        }
        if (status != MatchStatus::Matched) {
            return status;
        }
        if (!visitor(res)) {
            return MatchStatus::Error;
        }
        found = true;
        offset = res.end;
        retryNonempty = res.empty();
    }
}

MatchStatus RegexEngine::matchSelection(std::string_view subject, MatchSpan selection, MatchResult& result,
                                        std::stop_token stop, std::string& error) const {
    if (!isCompiled() || selection.end < selection.start || selection.end > subject.size()) {
        error = "The selected byte range is invalid.";
        return MatchStatus::Error;
    }
    impl_->stop = stop;
    impl_->deadline = Clock::now() + kMatchTimeLimit;
    impl_->callouts = 0;
    const uint32_t flags = PCRE2_ANCHORED | (selection.empty() ? 0 : PCRE2_NOTEMPTY_ATSTART);
    const auto status = match(subject, selection.start, flags, true, result, error);
    if ((status == MatchStatus::Matched && static_cast<const MatchSpan&>(result) == selection) ||
        status == MatchStatus::Error || status == MatchStatus::Cancelled) {
        return status;
    }
    // A pattern using \K can report a start after the position where matching began.
    bool selected = false;
    bool passed = false;
    const auto scanned = forEachMatch(subject, true, [&](const MatchResult& candidate) {
        selected = static_cast<const MatchSpan&>(candidate) == selection;
        passed = candidate.start > selection.start;
        if (selected) {
            result = candidate;
        }
        return !selected && !passed;
    }, stop, error);
    if (selected) return MatchStatus::Matched;
    if (passed || scanned == MatchStatus::Matched) return MatchStatus::NoMatch;
    return scanned;
}

std::vector<MatchResult> RegexEngine::matchAll(std::string_view subject) const {
    std::vector<MatchResult> matches;
    std::string error;
    const auto status = forEachMatch(subject, true, [&matches](const MatchResult& match) {
        matches.push_back(match);
        return true;
    }, {}, error);
    if (status != MatchStatus::Matched) {
        matches.clear();
    }
    return matches;
}

std::string RegexEngine::expandReplacement(std::string_view subject,
                                          const MatchResult& match,
                                          std::string_view replacement) const {
    std::string result;
    appendReplacement(result, subject, match, replacement, result.max_size());
    return result;
}

bool RegexEngine::appendReplacement(std::string& output, std::string_view subject,
                                    const MatchResult& match, std::string_view replacement,
                                    size_t limit) const {
    auto append = [&](std::string_view value) {
        if (output.size() > limit || value.size() > limit - output.size()) {
            return false;
        }
        output.append(value);
        return true;
    };

    for (size_t i = 0; i < replacement.size(); ++i) {
        const char c = replacement[i];
        if ((c == '$' || c == '\\') && i + 1 < replacement.size()) {
            const char next = replacement[i + 1];
            if (next >= '1' && next <= '9') {
                const size_t groupIdx = static_cast<size_t>(next - '0');
                if (groupIdx < match.captureGroups.size()) {
                    const auto& [gStart, gEnd] = match.captureGroups[groupIdx];
                    if (gStart <= gEnd && gEnd <= subject.size() && !append(subject.substr(gStart, gEnd - gStart))) {
                        return false;
                    }
                    ++i;
                    continue;
                }
            }
            if (next == '0' || next == '&') {
                if (match.end <= subject.size() && !append(subject.substr(match.start, match.length()))) {
                    return false;
                }
                ++i;
                continue;
            }
            if (next == '$' || next == '\\') {
                if (!append(replacement.substr(i + 1, 1))) {
                    return false;
                }
                ++i;
                continue;
            }
        }
        if (!append(replacement.substr(i, 1))) {
            return false;
        }
    }
    return true;
}

} // namespace notepadx
