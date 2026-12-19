#include "playback/platform/android/runtime/AndroidGameAnchors.h"

#include <iostream>
#include <regex>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace {
void writeChar(unsigned char c) {
    constexpr char hex[] = "0123456789abcdef";
    if (c < 0x20u) std::cout << "\\u00" << hex[c >> 4] << hex[c & 15];
    else std::cout << c;
}

// Preserve the embedded report's JSON syntax and existing string escapes.
void writeAnchors(std::string_view json) {
    bool quoted = false, escaped = false;
    for (char c : json) {
        if (escaped) escaped = false;
        else if (c == '"') quoted = !quoted;
        else if (quoted && c == '\\') escaped = true;
        if (quoted) writeChar(static_cast<unsigned char>(c));
        else std::cout << c;
    }
}

void writeStrings(auto const& values) {
    std::cout << '[';
    bool first = true;
    for (std::string_view value : values) {
        if (!first) std::cout << ',';
        first = false;
        std::cout << '"';
        for (char c : value) {
            if (c == '"' || c == '\\') std::cout << '\\';
            writeChar(static_cast<unsigned char>(c));
        }
        std::cout << '"';
    }
    std::cout << ']';
}

std::vector<std::string> report(playback::platform::android::AndroidGameAnchors const& a, bool summaryOnly) {
    auto const summary = summarizeAnchors(a);
    auto const json    = a.toJson();
    std::cout << std::boolalpha << "{\"mcpeFound\":" << a.mcpeFound << ",\"resolved\":" << summary.resolved
              << ",\"total\":" << summary.total << ",\"hasAllPacketLayouts\":" << a.packets.hasAllPacketLayouts()
              << ",\"hasRemapAllPacketLayouts\":" << a.packets.hasRemapAllPacketLayouts()
              << ",\"missingRemapAllGroups\":";
    writeStrings(a.packets.missingRemapAllGroups());
    std::cout << ",\"errors\":";
    writeStrings(a.errors);
    std::cout << ",\"notes\":";
    writeStrings(a.notes);
    std::cout << ",\"missing\":";
    writeStrings(summary.missing);

    // Match boolean has* members, excluding escaped quotes inside diagnostic strings.
    std::regex const predicate(R"re([{,]\s*"(has\w+)"\s*:\s*(true|false))re");
    std::vector<std::string> failed;
    if (!a.packets.hasAllPacketLayouts()) failed.push_back("hasAllPacketLayouts");
    if (!a.packets.hasRemapAllPacketLayouts()) failed.push_back("hasRemapAllPacketLayouts");
    std::cout << ",\"predicates\":{";
    auto const begin = std::sregex_iterator(json.begin(), json.end(), predicate);
    for (auto it = begin; it != std::sregex_iterator{}; ++it) {
        if (it != begin) std::cout << ',';
        std::cout << '"' << (*it)[1] << "\":" << (*it)[2];
        if ((*it)[2] == "false") failed.push_back((*it)[1]);
    }
    std::cout << "},\"falsePredicates\":";
    writeStrings(failed);
    if (!summaryOnly) {
        std::cout << ",\"anchors\":";
        writeAnchors(json);
    }
    std::cout << "}\n";
    return failed;
}
} // namespace

int main(int argc, char** argv) {
    bool summaryOnly = false;
    bool reportOnly = false;
    std::unordered_set<std::string_view> allowed;
    std::string path;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg = argv[i];
        if (arg == "--summary-only" && !summaryOnly) summaryOnly = true;
        else if (arg == "--report-only" && !reportOnly) reportOnly = true;
        else if (arg == "--allow-false" && i + 1 < argc) {
            std::string_view list = argv[++i];
            for (;;) {
                auto const comma = list.find(',');
                auto const name = list.substr(0, comma);
                if (name.empty() || name.starts_with('-')) return 2;
                allowed.insert(name);
                if (comma == list.npos) break;
                list.remove_prefix(comma + 1);
            }
        } else if (path.empty() && !arg.empty() && !arg.starts_with('-')) path = arg;
        else return 2;
    }
    if (path.empty()) {
        std::cerr << "Usage: android_anchor_verify [--summary-only] [--report-only] "
                     "[--allow-false <predicate,...>] <libminecraftpe.so>\n";
        return 2;
    }
    auto const anchors = playback::platform::android::resolveAndroidGameAnchorsFromFile(path);
    auto const failed = report(anchors, summaryOnly);
    if (!reportOnly) {
        for (auto const& name : failed) {
            if (!allowed.contains(name)) return 1;
        }
    }
    return anchors.mcpeFound && anchors.errors.empty() ? 0 : 1;
}
