#pragma once

#include <cstddef>
#include <filesystem>
#include <format>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace playback::i18n {

struct LoadResult {
    bool        ok{false};
    std::size_t loadedLocales{0};
    std::size_t loadedEntries{0};
    std::string error;
};

class Catalog {
public:
    static Catalog& instance();

    LoadResult loadDirectory(std::filesystem::path const& dir, std::string_view defaultLocale = "en_US");
    bool       loadLocaleJson(std::string_view localeCode, std::string_view jsonText);
    void       clear();

    void                      setActiveLocale(std::string_view localeCode);
    [[nodiscard]] std::string activeLocale() const;

    [[nodiscard]] std::string lookup(std::string_view key, std::string_view localeCode = {}) const;
    [[nodiscard]] bool        hasKey(std::string_view key, std::string_view localeCode = {}) const;

    template <typename... Args>
    [[nodiscard]] std::string translate(std::string_view key, Args&&... args) const {
        std::string const pattern = lookup(key);
        if constexpr (sizeof...(Args) == 0) {
            return pattern;
        } else {
            try {
                return std::vformat(pattern, std::make_format_args(args...));
            } catch (std::format_error const&) {
                return pattern;
            }
        }
    }

    [[nodiscard]] static std::string normalizeLocale(std::string_view localeCode);

private:
    using StringMap = std::unordered_map<std::string, std::string>;

    [[nodiscard]] std::string const*
    findInLocaleLocked(std::string const& normalizedLocale, std::string_view key) const;

    mutable std::shared_mutex                  mMutex;
    std::unordered_map<std::string, StringMap> mTables;
    std::string                                mActiveLocale{"en_us"};
    std::string                                mFallbackLocale{"en_us"};
};

inline LoadResult loadDirectory(std::filesystem::path const& dir, std::string_view defaultLocale = "en_US") {
    return Catalog::instance().loadDirectory(dir, defaultLocale);
}

inline void setActiveLocale(std::string_view localeCode) { Catalog::instance().setActiveLocale(localeCode); }

[[nodiscard]] inline std::string lookup(std::string_view key, std::string_view localeCode = {}) {
    return Catalog::instance().lookup(key, localeCode);
}

template <typename... Args>
[[nodiscard]] std::string tr(std::string_view key, Args&&... args) {
    return Catalog::instance().translate(key, std::forward<Args>(args)...);
}

namespace literals {

struct TrKey {
    std::string_view key;

    template <typename... Args>
    [[nodiscard]] std::string operator()(Args&&... args) const {
        return tr(key, std::forward<Args>(args)...);
    }

    [[nodiscard]] operator std::string() const { return lookup(key); }
};

[[nodiscard]] constexpr TrKey operator""_tr(char const* str, std::size_t len) noexcept {
    return TrKey{
        std::string_view{str, len}
    };
}

} // namespace literals

} // namespace playback::i18n
