#pragma once

#include <algorithm>
#include <cstddef>
#include <string_view>
#include <vector>

// Line breaking for mixed CJK and Latin text, kept free of ImGui so it can be tested.
namespace playback::editor::ui::text_wrap {

struct Line {
    std::size_t begin{};
    std::size_t end{};
};

[[nodiscard]] inline std::size_t codePointLength(char lead) {
    auto const c = static_cast<unsigned char>(lead);
    if (c < 0x80) return 1;
    if ((c >> 5) == 0x6) return 2;
    if ((c >> 4) == 0xE) return 3;
    if ((c >> 3) == 0x1E) return 4;
    return 1;
}

[[nodiscard]] inline std::size_t boundedCodePointLength(std::string_view text, std::size_t pos) {
    return std::min(text.size() - pos, codePointLength(text[pos]));
}

// Letters, digits and + - _ form one unbreakable run, such as "Ctrl+".
[[nodiscard]] inline bool isWordChar(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '-'
        || c == '_';
}

[[nodiscard]] inline bool isOneOf(std::string_view codePoint, std::string_view list) {
    for (std::size_t i = 0; i < list.size();) {
        std::size_t const n = boundedCodePointLength(list, i);
        if (list.substr(i, n) == codePoint) return true;
        i += n;
    }
    return false;
}

// Never at the end of a line.
[[nodiscard]] inline bool isOpening(std::string_view codePoint) {
    return isOneOf(codePoint, "\xEF\xBC\x88\xE3\x80\x8C\xE3\x80\x8E\xE3\x80\x8A\xE2\x80\x9C([");
}

// Never at the start of a line.
[[nodiscard]] inline bool isClosing(std::string_view codePoint) {
    return isOneOf(
        codePoint,
        "\xEF\xBC\x89\xE3\x80\x8D\xE3\x80\x8F\xE3\x80\x8B\xE2\x80\x9D\xEF\xBC\x8C\xE3\x80\x82\xE3\x80\x81\xEF\xBC\x9B"
        "\xEF\xBC\x9A\xEF\xBC\x81\xEF\xBC\x9F),.;:!?]"
    );
}

// End of the unbreakable piece starting at i: opening marks, then a word run or one character, then closing marks.
[[nodiscard]] inline std::size_t atomEnd(std::string_view text, std::size_t i) {
    auto const  codePoint = [&](std::size_t at) { return text.substr(at, boundedCodePointLength(text, at)); };
    std::size_t j         = i;
    while (j < text.size() && isOpening(codePoint(j))) j += boundedCodePointLength(text, j);
    if (j < text.size() && isWordChar(text[j])) {
        while (j < text.size() && isWordChar(text[j])) ++j;
    } else if (j < text.size() && text[j] != ' ' && text[j] != '\n') {
        j += boundedCodePointLength(text, j);
    }
    while (j < text.size() && isClosing(codePoint(j))) j += boundedCodePointLength(text, j);
    return j == i ? i + boundedCodePointLength(text, i) : j;
}

// Greedy wrap to width. Breaks fall between pieces; spaces at a break are dropped, and a piece wider than a whole
// line is split by character. measure(std::string_view) returns the drawn width.
template <class Measure>
[[nodiscard]] std::vector<Line> wrap(std::string_view text, float width, Measure&& measure) {
    std::vector<Line> lines;
    std::size_t       lineBegin = 0;
    std::size_t       lineEnd   = 0;
    float             lineWidth = 0.0f;
    bool              lineEmpty = true;
    auto const        breakAt   = [&](std::size_t next) {
        lines.push_back({lineBegin, lineEnd});
        lineBegin = next;
        lineEnd   = next;
        lineWidth = 0.0f;
        lineEmpty = true;
    };
    std::size_t i = 0;
    while (i < text.size()) {
        if (text[i] == '\n') {
            breakAt(i + 1);
            ++i;
            continue;
        }
        if (text[i] == ' ') {
            std::size_t j = i;
            while (j < text.size() && text[j] == ' ') ++j;
            if (lineEmpty) {
                lineBegin = j;
                lineEnd   = j;
            } else {
                lineWidth += measure(text.substr(i, j - i));
            }
            i = j;
            continue;
        }
        std::size_t const end = atomEnd(text, i);
        float const       w   = measure(text.substr(i, end - i));
        if (!lineEmpty && lineWidth + w > width) breakAt(i);
        if (lineEmpty && w > width) {
            for (std::size_t k = i; k < end;) {
                std::size_t const n  = boundedCodePointLength(text, k);
                float const       cw = measure(text.substr(k, n));
                if (!lineEmpty && lineWidth + cw > width) breakAt(k);
                lineWidth += cw;
                lineEnd    = k + n;
                lineEmpty  = false;
                k         += n;
            }
        } else {
            lineWidth += w;
            lineEnd    = end;
            lineEmpty  = false;
        }
        i = end;
    }
    if (!lineEmpty || lines.empty()) lines.push_back({lineBegin, lineEnd});
    return lines;
}

} // namespace playback::editor::ui::text_wrap
