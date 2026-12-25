#pragma once

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <vector>

namespace playback::core::replay {

struct ReplayCommandTarget {
    std::string key;
    std::string name;
    std::string typeId;
    bool        isPlayer{false};
    bool        currentlyHidden{false};
};

struct ReplayCommandResult {
    bool                     handled{false};
    bool                     ok{false};
    bool                     showAll{false};
    bool                     setHidden{false};
    std::vector<std::string> targetKeys;
    std::string              message;
};

namespace detail {

[[nodiscard]] inline std::string_view trimReplayCommandWhitespace(std::string_view text) noexcept {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
        text.remove_suffix(1);
    }
    return text;
}

[[nodiscard]] inline bool asciiEqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline std::string_view stripMinecraftPrefix(std::string_view typeId) noexcept {
    constexpr std::string_view kPrefix = "minecraft:";
    if (typeId.size() >= kPrefix.size() && asciiEqualsIgnoreCase(typeId.substr(0, kPrefix.size()), kPrefix)) {
        return typeId.substr(kPrefix.size());
    }
    return typeId;
}

[[nodiscard]] inline std::string_view nextReplayCommandToken(std::string_view& rest) noexcept {
    rest = trimReplayCommandWhitespace(rest);
    if (rest.empty()) return {};
    size_t pos = 0;
    while (pos < rest.size() && !std::isspace(static_cast<unsigned char>(rest[pos]))) {
        ++pos;
    }
    std::string_view const token = rest.substr(0, pos);
    rest.remove_prefix(pos);
    return token;
}

[[nodiscard]] inline std::string_view unquoteSelectorValue(std::string_view value) noexcept {
    value = trimReplayCommandWhitespace(value);
    if (value.size() >= 2 && ((value.front() == '"' && value.back() == '"')
                              || (value.front() == '\'' && value.back() == '\''))) {
        return value.substr(1, value.size() - 2);
    }
    return value;
}

struct EntitySelectorFilter {
    bool             hasType{false};
    bool             hasName{false};
    std::string_view typeValue;
    std::string_view nameValue;
};

[[nodiscard]] inline bool parseEntitySelectorArgs(std::string_view args, EntitySelectorFilter& out) noexcept {
    args = trimReplayCommandWhitespace(args);
    if (args.empty()) return false;

    size_t pos = 0;
    while (pos < args.size()) {
        while (pos < args.size() && std::isspace(static_cast<unsigned char>(args[pos]))) {
            ++pos;
        }
        size_t const start = pos;
        char         quote = '\0';
        while (pos < args.size()) {
            char const ch = args[pos];
            if (quote != '\0') {
                if (ch == quote) quote = '\0';
            } else if (ch == '"' || ch == '\'') {
                quote = ch;
            } else if (ch == ',') {
                break;
            }
            ++pos;
        }
        if (quote != '\0') return false;

        std::string_view const entry = trimReplayCommandWhitespace(args.substr(start, pos - start));
        if (pos < args.size() && args[pos] == ',') ++pos;
        if (entry.empty()) return false;

        size_t const eq = entry.find('=');
        if (eq == std::string_view::npos) return false;
        std::string_view const key = trimReplayCommandWhitespace(entry.substr(0, eq));
        std::string_view const val = unquoteSelectorValue(entry.substr(eq + 1));
        if (val.empty()) return false;

        if (asciiEqualsIgnoreCase(key, "type")) {
            out.hasType   = true;
            out.typeValue = stripMinecraftPrefix(val);
        } else if (asciiEqualsIgnoreCase(key, "name")) {
            out.hasName   = true;
            out.nameValue = val;
        } else {
            return false;
        }
    }
    return out.hasType || out.hasName;
}

[[nodiscard]] inline std::string formatEntityCountMessage(std::string_view verb, size_t count) {
    std::string out(verb);
    out.push_back(' ');
    out.append(std::to_string(count));
    out.append(count == 1 ? " entity." : " entities.");
    return out;
}

} // namespace detail

// Parses and resolves replay visibility commands:
//   /hide <selector>, /show <selector>, /playback hide <selector>, /playback show <selector>
[[nodiscard]] inline ReplayCommandResult
dispatchReplayCommand(std::string_view rawCommand, std::vector<ReplayCommandTarget> const& targets) {
    ReplayCommandResult result;

    std::string_view rest = detail::trimReplayCommandWhitespace(rawCommand);
    if (!rest.empty() && rest.front() == '/') {
        rest.remove_prefix(1);
    }

    std::string_view const first = detail::nextReplayCommandToken(rest);
    if (first.empty()) return result;

    bool             hasPlaybackPrefix = false;
    std::string_view verb              = first;
    if (detail::asciiEqualsIgnoreCase(first, "playback")) {
        hasPlaybackPrefix = true;
        verb              = detail::nextReplayCommandToken(rest);
    }

    if (detail::asciiEqualsIgnoreCase(verb, "hide")) {
        result.setHidden = true;
    } else if (detail::asciiEqualsIgnoreCase(verb, "show")) {
        result.setHidden = false;
    } else {
        return result;
    }
    result.handled = true;

    std::string_view const selector = detail::trimReplayCommandWhitespace(rest);
    if (selector.empty()) {
        result.message = hasPlaybackPrefix ? (result.setHidden ? "Usage: /playback hide <selector>"
                                                               : "Usage: /playback show <selector>")
                                           : (result.setHidden ? "Usage: /hide <selector>" : "Usage: /show <selector>");
        return result;
    }

    if (detail::asciiEqualsIgnoreCase(selector, "all") || selector == "*") {
        if (!result.setHidden) {
            result.ok      = true;
            result.showAll = true;
            result.message = "Shown all entities.";
            return result;
        }
        result.targetKeys.reserve(targets.size());
        for (auto const& target : targets) {
            result.targetKeys.push_back(target.key);
        }
    } else if (detail::asciiEqualsIgnoreCase(selector, "@e")) {
        result.targetKeys.reserve(targets.size());
        for (auto const& target : targets) {
            result.targetKeys.push_back(target.key);
        }
    } else if (detail::asciiEqualsIgnoreCase(selector, "@a")) {
        for (auto const& target : targets) {
            if (target.isPlayer) result.targetKeys.push_back(target.key);
        }
    } else if (detail::asciiEqualsIgnoreCase(selector, "@p")) {
        ReplayCommandTarget const* picked = nullptr;
        for (auto const& target : targets) {
            if (target.isPlayer) {
                picked = &target;
                break;
            }
        }
        if (!picked && !targets.empty()) {
            picked = &targets.front();
        }
        if (picked) {
            result.targetKeys.push_back(picked->key);
        }
    } else if (selector.size() >= 3 && (selector.substr(0, 3) == "@e[" || selector.substr(0, 3) == "@E[")) {
        detail::EntitySelectorFilter filter;
        if (selector.back() != ']'
            || !detail::parseEntitySelectorArgs(selector.substr(3, selector.size() - 4), filter)) {
            result.message = "Invalid selector: " + std::string(selector);
            return result;
        }
        for (auto const& target : targets) {
            bool const typeMatch =
                !filter.hasType
                || detail::asciiEqualsIgnoreCase(detail::stripMinecraftPrefix(target.typeId), filter.typeValue);
            bool const nameMatch =
                !filter.hasName || detail::asciiEqualsIgnoreCase(target.name, filter.nameValue);
            if (typeMatch && nameMatch) {
                result.targetKeys.push_back(target.key);
            }
        }
    } else {
        for (auto const& target : targets) {
            if (target.key == selector || detail::asciiEqualsIgnoreCase(target.name, selector)) {
                result.targetKeys.push_back(target.key);
            }
        }
    }

    std::ranges::sort(result.targetKeys);
    auto const tail = std::ranges::unique(result.targetKeys);
    result.targetKeys.erase(tail.begin(), tail.end());

    if (result.targetKeys.empty()) {
        result.message = "No matching entities found.";
        return result;
    }

    result.ok      = true;
    result.message = detail::formatEntityCountMessage(result.setHidden ? "Hidden" : "Shown", result.targetKeys.size());
    return result;
}

} // namespace playback::core::replay
