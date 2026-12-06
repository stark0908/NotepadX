#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <functional>

namespace notepadx {

struct MatchSpan {
    size_t start{0};
    size_t end{0};

    [[nodiscard]] size_t length() const noexcept { return end >= start ? end - start : 0; }
    [[nodiscard]] bool empty() const noexcept { return start == end; }
    bool operator==(const MatchSpan&) const = default;
};

struct MatchResult : MatchSpan {
    std::vector<std::pair<size_t, size_t>> captureGroups;
};

enum class MatchStatus { Matched, NoMatch, Error, Cancelled };

class RegexEngine {
public:
    RegexEngine();
    ~RegexEngine();

    RegexEngine(const RegexEngine&) = delete;
    RegexEngine& operator=(const RegexEngine&) = delete;

    RegexEngine(RegexEngine&& other) noexcept;
    RegexEngine& operator=(RegexEngine&& other) noexcept;

    bool compile(std::string_view query,
                 bool caseSensitive,
                 bool wholeWord,
                 bool isRegex,
                 std::string* errorMsg = nullptr);

    [[nodiscard]] bool isCompiled() const noexcept;

    [[nodiscard]] std::vector<MatchResult> matchAll(std::string_view subject) const;
    MatchStatus forEachMatch(std::string_view subject, bool captures,
                             const std::function<bool(const MatchResult&)>& visitor,
                             std::stop_token stop, std::string& error) const;
    MatchStatus matchSelection(std::string_view subject, MatchSpan selection, MatchResult& result,
                               std::stop_token stop, std::string& error) const;

    [[nodiscard]] std::string expandReplacement(std::string_view subject,
                                               const MatchResult& match,
                                               std::string_view replacement) const;
    bool appendReplacement(std::string& output, std::string_view subject, const MatchResult& match,
                           std::string_view replacement, size_t limit) const;

    static std::string escapePattern(std::string_view literal);

private:
    void cleanup();
    MatchStatus match(std::string_view subject, size_t startOffset, uint32_t flags,
                      bool captures, MatchResult& result, std::string& error) const;

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace notepadx
