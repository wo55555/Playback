#pragma once

#include "playback/utils/PathUtf8.h"
#include "playback/game/System.h"

#include <filesystem>
#include <format>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

namespace playback::log {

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

template <class... Args>
using FormatString = std::format_string<std::decay_t<decltype(normalizeLogArg(std::declval<Args>()))>...>;

namespace detail {
template <class... Args>
void formatted(game::Context& ctx, game::LogLevel level, std::string_view fmt, Args&&... args) {
    game::system::log(ctx, level, std::vformat(fmt, std::make_format_args(args...)));
}
} // namespace detail
inline void trace(game::Context& ctx, std::string_view message) {
    game::system::log(ctx, game::LogLevel::Trace, message);
}
template <class... Args>
    requires(sizeof...(Args) > 0)
void trace(game::Context& ctx, FormatString<Args...> fmt, Args&&... args) {
    detail::formatted(ctx, game::LogLevel::Trace, fmt.get(), normalizeLogArg(std::forward<Args>(args))...);
}
inline void debug(game::Context& ctx, std::string_view message) {
    game::system::log(ctx, game::LogLevel::Debug, message);
}
template <class... Args>
    requires(sizeof...(Args) > 0)
void debug(game::Context& ctx, FormatString<Args...> fmt, Args&&... args) {
    detail::formatted(ctx, game::LogLevel::Debug, fmt.get(), normalizeLogArg(std::forward<Args>(args))...);
}
inline void info(game::Context& ctx, std::string_view message) {
    game::system::log(ctx, game::LogLevel::Info, message);
}
template <class... Args>
    requires(sizeof...(Args) > 0)
void info(game::Context& ctx, FormatString<Args...> fmt, Args&&... args) {
    detail::formatted(ctx, game::LogLevel::Info, fmt.get(), normalizeLogArg(std::forward<Args>(args))...);
}
inline void warn(game::Context& ctx, std::string_view message) {
    game::system::log(ctx, game::LogLevel::Warn, message);
}
template <class... Args>
    requires(sizeof...(Args) > 0)
void warn(game::Context& ctx, FormatString<Args...> fmt, Args&&... args) {
    detail::formatted(ctx, game::LogLevel::Warn, fmt.get(), normalizeLogArg(std::forward<Args>(args))...);
}
inline void error(game::Context& ctx, std::string_view message) {
    game::system::log(ctx, game::LogLevel::Error, message);
}
template <class... Args>
    requires(sizeof...(Args) > 0)
void error(game::Context& ctx, FormatString<Args...> fmt, Args&&... args) {
    detail::formatted(ctx, game::LogLevel::Error, fmt.get(), normalizeLogArg(std::forward<Args>(args))...);
}
inline void fatal(game::Context& ctx, std::string_view message) {
    game::system::log(ctx, game::LogLevel::Fatal, message);
}
template <class... Args>
    requires(sizeof...(Args) > 0)
void fatal(game::Context& ctx, FormatString<Args...> fmt, Args&&... args) {
    detail::formatted(ctx, game::LogLevel::Fatal, fmt.get(), normalizeLogArg(std::forward<Args>(args))...);
}

} // namespace playback::log
