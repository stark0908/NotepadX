#include <gtest/gtest.h>
#include "search/Regex.h"
#include "search/Search.h"

using namespace notepadx;

TEST(RegexEngineTest, PlainTextMatching) {
    RegexEngine re;
    std::string err;
    EXPECT_TRUE(re.compile("hello", false, false, false, &err));

    std::string text = "Hello world, HELLO friend, hello!";
    auto matches = re.matchAll(text);
    ASSERT_EQ(matches.size(), 3);
    EXPECT_EQ(matches[0].start, 0);
    EXPECT_EQ(matches[0].end, 5);
    EXPECT_EQ(matches[1].start, 13);
    EXPECT_EQ(matches[1].end, 18);
    EXPECT_EQ(matches[2].start, 27);
    EXPECT_EQ(matches[2].end, 32);
}

TEST(RegexEngineTest, CaseSensitiveAndWholeWord) {
    RegexEngine re;
    EXPECT_TRUE(re.compile("cat", true, true, false));

    std::string text = "cat Cat concatenate cat.";
    auto matches = re.matchAll(text);
    ASSERT_EQ(matches.size(), 2);
    EXPECT_EQ(matches[0].start, 0);
    EXPECT_EQ(matches[1].start, 20);
}

TEST(RegexEngineTest, RegexCaptureGroupReplacement) {
    RegexEngine re;
    EXPECT_TRUE(re.compile(R"((\w+)\s*=\s*(\d+))", false, false, true));

    std::string text = "width = 100, height = 200";
    auto matches = re.matchAll(text);
    ASSERT_EQ(matches.size(), 2);

    std::string rep1 = re.expandReplacement(text, matches[0], "$1: [$2 px]");
    EXPECT_EQ(rep1, "width: [100 px]");

    std::string rep2 = re.expandReplacement(text, matches[1], "$1: [$2 px]");
    EXPECT_EQ(rep2, "height: [200 px]");

    // Full match ($0) and literal preservation of out-of-bounds group ($3)
    std::string rep3 = re.expandReplacement(text, matches[0], "[$0] and $3");
    EXPECT_EQ(rep3, "[width = 100] and $3");
}

TEST(SearchEngineTest, FindNextAndPreviousWithWrap) {
    SearchEngine se;
    SearchOptions opt{
        .query = "target",
        .replacement = "",
        .caseSensitive = true,
        .wholeWord = false,
        .isRegex = false,
        .wrapAround = true
    };

    std::string text = "target first ... target second ... target third";

    auto r1 = se.findNext(text, 0, opt);
    EXPECT_TRUE(r1.found);
    EXPECT_EQ(r1.startPos, 0);
    EXPECT_EQ(r1.matchIndex, 1);
    EXPECT_EQ(r1.totalMatches, 3);

    auto r2 = se.findNext(text, 10, opt);
    EXPECT_TRUE(r2.found);
    EXPECT_EQ(r2.startPos, 17);
    EXPECT_EQ(r2.matchIndex, 2);

    // After 35, should wrap to index 1
    auto r3 = se.findNext(text, 40, opt);
    EXPECT_TRUE(r3.found);
    EXPECT_EQ(r3.startPos, 0);
    EXPECT_EQ(r3.matchIndex, 1);

    // Find previous from end
    auto p1 = se.findPrevious(text, 40, opt);
    EXPECT_TRUE(p1.found);
    EXPECT_EQ(p1.startPos, 35);
    EXPECT_EQ(p1.matchIndex, 3);

    // Find previous before first match should wrap to last
    auto p2 = se.findPrevious(text, 0, opt);
    EXPECT_TRUE(p2.found);
    EXPECT_EQ(p2.startPos, 35);
    EXPECT_EQ(p2.matchIndex, 3);
}

TEST(SearchEngineTest, ReplaceAll) {
    SearchEngine se;
    SearchOptions opt{
        .query = "foo",
        .replacement = "bar",
        .caseSensitive = true,
        .wholeWord = false,
        .isRegex = false,
        .wrapAround = true
    };

    std::string text = "foo and foo or foo!";
    const auto result = se.replaceAll(text, opt);
    EXPECT_EQ(result.status, MatchStatus::Matched);
    EXPECT_EQ(result.count, 3);
    EXPECT_EQ(result.text, "bar and bar or bar!");
}

TEST(SearchEngineTest, ZeroWidthMatchesAdvanceWithoutDuplicatingOrSplittingUtf8) {
    SearchEngine se;
    SearchOptions opt{.query = "(?=b)", .replacement = "X", .isRegex = true};
    const auto replaced = se.replaceAll("ab", opt);
    EXPECT_EQ(replaced.count, 1);
    EXPECT_EQ(replaced.text, "aXb");

    opt.query = "(?=.)|$";
    const auto found = se.findAll("éé", opt);
    EXPECT_EQ(found.status, MatchStatus::Matched);
    EXPECT_EQ(found.matches, (std::vector<MatchSpan>{{0, 0}, {2, 2}, {4, 4}}));
    EXPECT_EQ(SearchEngine::navigate(found.matches, 0, false, true, 0).startPos, 2u);
    EXPECT_EQ(SearchEngine::navigate(found.matches, 0, true, true, 0).startPos, 4u);
}

TEST(SearchEngineTest, ZeroWidthAlternativesAndOverlappingLookaheads) {
    SearchEngine se;
    SearchOptions opt{.query = "(?=a)|a", .isRegex = true};
    EXPECT_EQ(se.findAll("a", opt).matches, (std::vector<MatchSpan>{{0, 0}, {0, 1}}));

    opt.query = "(?=(aa))";
    const auto overlapping = se.findAll(std::string(4096, 'a'), opt);
    ASSERT_EQ(overlapping.matches.size(), 4095u);
    EXPECT_EQ(overlapping.matches.back(), (MatchSpan{4094, 4094}));

    opt.query = "^$";
    EXPECT_EQ(se.findAll("", opt).matches, (std::vector<MatchSpan>{{0, 0}}));
}

TEST(SearchEngineTest, ReplacementUsesContextAndTreatsUnsetGroupsAsEmpty) {
    SearchEngine se;
    SearchOptions opt{.query = "^foo$", .replacement = "bar", .isRegex = true};
    EXPECT_EQ(se.replaceSelection("xfooy", {1, 4}, opt).status, MatchStatus::NoMatch);
    opt.query = "(?<=x)foo(?=y)";
    EXPECT_EQ(se.replaceSelection("xfooy", {1, 4}, opt).text, "bar");
    opt.query = R"(x\Kfoo)";
    EXPECT_EQ(se.replaceSelection("xfooy", {1, 4}, opt).text, "bar");

    opt.query = "(a)(b)?";
    opt.replacement = "[$2][$3]";
    EXPECT_EQ(se.replaceAll("a", opt).text, "[][$3]");
}

TEST(SearchEngineTest, DoesNotReturnPartialReplacementOnErrorOrCancellation) {
    SearchEngine se;
    SearchOptions opt{.query = "(", .replacement = "z", .isRegex = true};
    EXPECT_EQ(se.replaceAll("a", opt).status, MatchStatus::Error);

    opt.query = "(*LIMIT_MATCH=20)(*NO_START_OPT)(?:x|(?:a+)+b)";
    const auto failure = se.replaceAll("x" + std::string(500, 'a') + "c", opt);
    EXPECT_EQ(failure.status, MatchStatus::Error);
    EXPECT_EQ(failure.count, 0u);
    EXPECT_TRUE(failure.text.empty());

    std::stop_source stop;
    stop.request_stop();
    opt.query = "a";
    const auto cancelled = se.replaceAll("aaaa", opt, stop.get_token());
    EXPECT_EQ(cancelled.status, MatchStatus::Cancelled);
    EXPECT_EQ(cancelled.count, 0u);
    EXPECT_TRUE(cancelled.text.empty());
}

TEST(SearchEngineTest, WholeWordUsesUnicodeBoundaries) {
    SearchEngine se;
    SearchOptions opt{.query = "é", .wholeWord = true};
    EXPECT_EQ(se.findAll("é péé é", opt).matches, (std::vector<MatchSpan>{{0, 2}, {9, 11}}));
}
