#include "playback/core/i18n/I18n.h"

#include "playback/core/util/PathUtf8.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <mutex>
#include <sstream>

namespace playback::i18n {

namespace {

void flattenJsonObject(
    nlohmann::json const&                         node,
    std::string const&                            prefix,
    std::unordered_map<std::string, std::string>& out
) {
    if (!node.is_object()) {
        return;
    }
    for (auto it = node.begin(); it != node.end(); ++it) {
        std::string const key = prefix.empty() ? it.key() : (prefix + "." + it.key());
        if (it.value().is_object()) {
            flattenJsonObject(it.value(), key, out);
        } else if (it.value().is_string()) {
            out[key] = it.value().get<std::string>();
        }
    }
}

std::string stripUtf8Bom(std::string_view text) {
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF && static_cast<unsigned char>(text[1]) == 0xBB
        && static_cast<unsigned char>(text[2]) == 0xBF) {
        text.remove_prefix(3);
    }
    return std::string(text);
}

std::string languagePrefix(std::string const& normalizedLocale) {
    auto const pos = normalizedLocale.find('_');
    return pos == std::string::npos ? normalizedLocale : normalizedLocale.substr(0, pos);
}

} // namespace

Catalog& Catalog::instance() {
    static Catalog sInstance;
    return sInstance;
}

std::string Catalog::normalizeLocale(std::string_view localeCode) {
    auto const dotPos = localeCode.find('.');
    if (dotPos != std::string_view::npos) {
        localeCode = localeCode.substr(0, dotPos);
    }
    auto const atPos = localeCode.find('@');
    if (atPos != std::string_view::npos) {
        localeCode = localeCode.substr(0, atPos);
    }

    std::string out;
    out.reserve(localeCode.size());
    for (unsigned char const ch : localeCode) {
        if (ch == '-' || ch == ' ') {
            out.push_back('_');
        } else {
            out.push_back(static_cast<char>(std::tolower(ch)));
        }
    }
    return out;
}

LoadResult Catalog::loadDirectory(std::filesystem::path const& dir, std::string_view defaultLocale) {
    LoadResult      result;
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) {
        result.error = "Language directory not found: " + core::util::pathToUtf8(dir);
        return result;
    }

    std::unordered_map<std::string, StringMap> loaded;
    for (auto const& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) {
            result.error = "Failed iterating language directory: " + ec.message();
            return result;
        }
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        auto const& filePath = entry.path();
        std::string ext      = core::util::pathToUtf8(filePath.extension());
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        if (ext != ".json") {
            continue;
        }

        std::ifstream input(filePath, std::ios::binary);
        if (!input.is_open()) {
            continue;
        }
        std::ostringstream buffer;
        buffer << input.rdbuf();

        std::string const localeKey = normalizeLocale(core::util::pathToUtf8(filePath.stem()));
        if (localeKey.empty()) {
            continue;
        }

        try {
            auto const parsed = nlohmann::json::parse(stripUtf8Bom(buffer.str()));
            if (!parsed.is_object()) {
                continue;
            }
            StringMap& table = loaded[localeKey];
            flattenJsonObject(parsed, {}, table);
        } catch (nlohmann::json::exception const& e) {
            result.error = "Failed parsing " + core::util::pathToUtf8(filePath.filename()) + ": " + e.what();
        }
    }

    if (loaded.empty()) {
        if (result.error.empty()) {
            result.error = "No valid language JSON files found in: " + core::util::pathToUtf8(dir);
        }
        return result;
    }

    std::size_t const loadedLocales = loaded.size();
    std::size_t       totalEntries  = 0;
    for (auto const& [locale, table] : loaded) {
        totalEntries += table.size();
    }

    {
        std::unique_lock lock(mMutex);
        mTables                             = std::move(loaded);
        std::string const normalizedDefault = normalizeLocale(defaultLocale);
        if (!normalizedDefault.empty()) {
            mActiveLocale = normalizedDefault;
        }
    }

    result.ok            = true;
    result.loadedLocales = loadedLocales;
    result.loadedEntries = totalEntries;
    return result;
}

bool Catalog::loadLocaleJson(std::string_view localeCode, std::string_view jsonText) {
    std::string const localeKey = normalizeLocale(localeCode);
    if (localeKey.empty()) {
        return false;
    }
    try {
        auto const parsed = nlohmann::json::parse(stripUtf8Bom(jsonText));
        if (!parsed.is_object()) {
            return false;
        }
        StringMap table;
        flattenJsonObject(parsed, {}, table);
        std::unique_lock lock(mMutex);
        mTables[localeKey] = std::move(table);
        return true;
    } catch (nlohmann::json::exception const&) {
        return false;
    }
}

void Catalog::clear() {
    std::unique_lock lock(mMutex);
    mTables.clear();
    mActiveLocale = mFallbackLocale;
}

void Catalog::setActiveLocale(std::string_view localeCode) {
    std::string const normalized = normalizeLocale(localeCode);
    if (normalized.empty()) {
        return;
    }
    std::unique_lock lock(mMutex);
    mActiveLocale = normalized;
}

std::string Catalog::activeLocale() const {
    std::shared_lock lock(mMutex);
    return mActiveLocale;
}

std::string const* Catalog::findInLocaleLocked(std::string const& normalizedLocale, std::string_view key) const {
    auto const tableIt = mTables.find(normalizedLocale);
    if (tableIt != mTables.end()) {
        if (auto const entryIt = tableIt->second.find(std::string(key)); entryIt != tableIt->second.end()) {
            return &entryIt->second;
        }
    }

    // Match same language family (e.g. zh_tw -> zh_cn) when the exact region table is absent.
    std::string const lang = languagePrefix(normalizedLocale);
    if (!lang.empty()) {
        for (auto const& [candidateLocale, table] : mTables) {
            if (languagePrefix(candidateLocale) == lang) {
                if (auto const entryIt = table.find(std::string(key)); entryIt != table.end()) {
                    return &entryIt->second;
                }
            }
        }
    }
    return nullptr;
}

std::string Catalog::lookup(std::string_view key, std::string_view localeCode) const {
    if (key.empty()) {
        return {};
    }

    std::shared_lock  lock(mMutex);
    std::string const targetLocale = localeCode.empty() ? mActiveLocale : normalizeLocale(localeCode);

    if (auto const* hit = findInLocaleLocked(targetLocale, key)) {
        return *hit;
    }
    if (targetLocale != mFallbackLocale) {
        if (auto const* fallbackHit = findInLocaleLocked(mFallbackLocale, key)) {
            return *fallbackHit;
        }
    }
    return std::string(key);
}

bool Catalog::hasKey(std::string_view key, std::string_view localeCode) const {
    if (key.empty()) {
        return false;
    }
    std::shared_lock  lock(mMutex);
    std::string const targetLocale = localeCode.empty() ? mActiveLocale : normalizeLocale(localeCode);
    if (findInLocaleLocked(targetLocale, key) != nullptr) {
        return true;
    }
    if (targetLocale != mFallbackLocale) {
        return findInLocaleLocked(mFallbackLocale, key) != nullptr;
    }
    return false;
}

} // namespace playback::i18n
