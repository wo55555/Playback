#include "playback/editor/ui/components/TextWrap.h"

#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace playback::editor::ui::text_wrap;

int gFailureCount = 0;

void check(bool condition, char const* expr, int line) {
    if (condition) return;
    std::cerr << "FAIL line " << line << ": " << expr << '\n';
    ++gFailureCount;
}

#define CHECK(cond) check((cond), #cond, __LINE__)

// Every character is one unit wide.
std::vector<std::string> wrapped(std::string_view text, float width) {
    auto const measure = [](std::string_view s) {
        float n = 0.0f;
        for (std::size_t i = 0; i < s.size(); i += codePointLength(s[i])) n += 1.0f;
        return n;
    };
    std::vector<std::string> out;
    for (auto const line : wrap(text, width, measure)) out.emplace_back(text.substr(line.begin, line.end - line.begin));
    return out;
}

void testLatinRunStaysWhole() {
    auto const lines = wrapped(
        "\xE6\x8B\x96\xE5\x8A\xA8\xE4\xBB\xBB\xE4\xB8\x80\xE9\x80\x89\xE4\xB8\xAD\xE7\x9A\x84"
        "\xE5\x85\xB3\xE9\x94\xAE\xE5\xB8\xA7\xEF\xBC\x9B"
        "Ctrl+\xE5\x8D\x95\xE5\x87\xBB",
        13.0f
    );
    CHECK(lines.size() == 2);
    CHECK(lines.size() == 2 && lines[1].rfind("Ctrl+", 0) == 0);
}

void testOpeningBracketMovesDown() {
    // 添加相机关键帧（或 P
    auto const lines = wrapped(
        "\xE6\xB7\xBB\xE5\x8A\xA0\xE7\x9B\xB8\xE6\x9C\xBA\xE5\x85\xB3\xE9\x94\xAE\xE5\xB8\xA7"
        "\xEF\xBC\x88\xE6\x88\x96 P",
        8.0f
    );
    CHECK(lines.size() == 2);
    CHECK(lines.size() == 2 && lines[1].rfind("\xEF\xBC\x88", 0) == 0);
}

void testClosingPunctuationStaysUp() {
    // 一二三四五，六 at width 5: 五， moves down together.
    auto const lines =
        wrapped("\xE4\xB8\x80\xE4\xBA\x8C\xE4\xB8\x89\xE5\x9B\x9B\xE4\xBA\x94\xEF\xBC\x8C\xE5\x85\xAD", 5.0f);
    CHECK(lines.size() == 2);
    CHECK(lines.size() == 2 && lines[1].rfind("\xE4\xBA\x94\xEF\xBC\x8C", 0) == 0);
}

void testOverlongWordSplits() {
    auto const lines = wrapped("abcdefghij", 4.0f);
    CHECK((lines == std::vector<std::string>{"abcd", "efgh", "ij"}));
}

void testSpacesAndNewlines() {
    CHECK((wrapped("ab cd", 3.0f) == std::vector<std::string>{"ab", "cd"}));
    CHECK((wrapped("ab cd", 10.0f) == std::vector<std::string>{"ab cd"}));
    CHECK((wrapped("a\nb", 10.0f) == std::vector<std::string>{"a", "b"}));
    CHECK((wrapped("", 10.0f) == std::vector<std::string>{""}));
}

void testTruncatedUtf8TailsBounded() {
    auto const measure = [](std::string_view s) { return static_cast<float>(s.size()); };
    for (std::string_view const sample : {
             std::string_view{"\xC3"},
             std::string_view{"a\xC3"},
             std::string_view{"\xE4\xB8"},
             std::string_view{"ab\xE4\xB8"},
             std::string_view{"\xF0\x9F\x98"},
             std::string_view{"abc\xF0\x9F\x98"},
             std::string_view{"\xEF\xBC\x88\xE4\xB8"},
         }) {
        for (float const width : {0.5f, 2.0f, 16.0f}) {
            auto const lines = wrap(sample, width, measure);
            CHECK(!lines.empty());
            for (auto const line : lines) {
                CHECK(line.begin <= line.end);
                CHECK(line.end <= sample.size());
            }
        }
    }
}

} // namespace

void runTextWrapTests() {
    testLatinRunStaysWhole();
    testOpeningBracketMovesDown();
    testClosingPunctuationStaysUp();
    testOverlongWordSplits();
    testSpacesAndNewlines();
    testTruncatedUtf8TailsBounded();
    if (gFailureCount != 0) {
        std::cerr << gFailureCount << " TextWrap test(s) failed\n";
        std::exit(EXIT_FAILURE);
    }
}
