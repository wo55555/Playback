#pragma once

#include "playback/core/util/PathUtf8.h"
#include "playback/ports/PlatformHost.h"

#include <filesystem>
#include <format>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

namespace playback::ports {

template <typename T>
[[nodiscard]] inline decltype(auto) normalizeLogArg(T&& arg) {
    using Decayed = std::decay_t<T>;
    if constexpr (std::is_same_v<Decayed, std::filesystem::path>) {
        return playback::core::util::pathToUtf8(arg);
    } else if constexpr (std::is_same_v<Decayed, std::error_code>) {
        return arg.message();
    } else {
        return std::forward<T>(arg);
    }
}

struct PortLogger {
    template <typename First, typename... Rest>
    using FormatString = std::format_string<
        std::decay_t<decltype(normalizeLogArg(std::declval<First>()))>,
        std::decay_t<decltype(normalizeLogArg(std::declval<Rest>()))>...>;

    void trace(std::string_view message) const { logMessage(LogLevel::Trace, message); }
    template <typename First, typename... Rest>
    void trace(FormatString<First, Rest...> fmt, First&& first, Rest&&... rest) const {
        logFormatted(
            LogLevel::Trace,
            fmt.get(),
            normalizeLogArg(std::forward<First>(first)),
            normalizeLogArg(std::forward<Rest>(rest))...
        );
    }

    void debug(std::string_view message) const { logMessage(LogLevel::Debug, message); }
    template <typename First, typename... Rest>
    void debug(FormatString<First, Rest...> fmt, First&& first, Rest&&... rest) const {
        logFormatted(
            LogLevel::Debug,
            fmt.get(),
            normalizeLogArg(std::forward<First>(first)),
            normalizeLogArg(std::forward<Rest>(rest))...
        );
    }

    void info(std::string_view message) const { logMessage(LogLevel::Info, message); }
    template <typename First, typename... Rest>
    void info(FormatString<First, Rest...> fmt, First&& first, Rest&&... rest) const {
        logFormatted(
            LogLevel::Info,
            fmt.get(),
            normalizeLogArg(std::forward<First>(first)),
            normalizeLogArg(std::forward<Rest>(rest))...
        );
    }

    void warn(std::string_view message) const { logMessage(LogLevel::Warn, message); }
    template <typename First, typename... Rest>
    void warn(FormatString<First, Rest...> fmt, First&& first, Rest&&... rest) const {
        logFormatted(
            LogLevel::Warn,
            fmt.get(),
            normalizeLogArg(std::forward<First>(first)),
            normalizeLogArg(std::forward<Rest>(rest))...
        );
    }

    void error(std::string_view message) const { logMessage(LogLevel::Error, message); }
    template <typename First, typename... Rest>
    void error(FormatString<First, Rest...> fmt, First&& first, Rest&&... rest) const {
        logFormatted(
            LogLevel::Error,
            fmt.get(),
            normalizeLogArg(std::forward<First>(first)),
            normalizeLogArg(std::forward<Rest>(rest))...
        );
    }

private:
    template <typename... Args>
    static void logFormatted(LogLevel level, std::string_view fmt, Args&&... args) {
        logMessage(level, std::vformat(fmt, std::make_format_args(args...)));
    }
};

[[nodiscard]] inline PortLogger const& portLogger() noexcept {
    static PortLogger const logger{};
    return logger;
}

} // namespace playback::ports
