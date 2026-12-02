#include "playback/core/i18n/I18n.h"
#include "playback/core/util/PathUtf8.h"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>

namespace {

int gCoreFailureCount = 0;

void coreCheck(bool condition, char const* expr, int line) {
    if (condition) return;
    std::cerr << "FAIL CoreI18nAndPathTests line " << line << ": " << expr << '\n';
    ++gCoreFailureCount;
}

#define CORE_CHECK(expr) coreCheck((expr), #expr, __LINE__)

void testPathUtf8RoundTrip() {
    using namespace playback::core::util;

    std::string const utf8Name = "replays/中文录像_2026/bgm_测试.mp3";
    auto const        p        = utf8ToPath(utf8Name);
    CORE_CHECK(normalizeForwardSlashes(pathToUtf8(p)) == utf8Name);
    CORE_CHECK(normalizeForwardSlashes("a\\b\\c.wav") == "a/b/c.wav");
}

void testI18nCatalogLookupAndFormat() {
    using namespace playback::i18n;
    using namespace playback::i18n::literals;

    auto& catalog = Catalog::instance();
    catalog.clear();

    CORE_CHECK(catalog.loadLocaleJson(
        "en_US",
        R"({
            "playback": {
                "greeting": "Hello {}!",
                "mixed": "Selected {0} keys and {1} cuts",
                "speed": "{:.2f} fps",
                "onlyEn": "English Fallback",
                "broken": "Bad {format"
            }
        })"
    ));
    // Include UTF-8 BOM to verify BOM tolerance.
    CORE_CHECK(catalog.loadLocaleJson(
        "zh-CN",
        "\xEF\xBB\xBF"
        R"({
            "playback": {
                "greeting": "你好 {}！",
                "speed": "{:.2f} 帧/秒"
            }
        })"
    ));

    catalog.setActiveLocale("zh_CN.UTF-8");
    CORE_CHECK(catalog.activeLocale() == "zh_cn");
    CORE_CHECK("playback.greeting"_tr("Alex") == "你好 Alex！");
    CORE_CHECK("playback.speed"_tr(59.946) == "59.95 帧/秒");
    // Missing in zh_CN -> falls back to en_US.
    CORE_CHECK("playback.onlyEn"_tr() == "English Fallback");
    CORE_CHECK("playback.mixed"_tr(3, 2) == "Selected 3 keys and 2 cuts");
    // Language-family fallback (zh_TW -> zh_CN).
    CORE_CHECK(catalog.lookup("playback.greeting", "zh_TW") == "你好 {}！");
    // Malformed format pattern must not throw.
    CORE_CHECK("playback.broken"_tr(123) == "Bad {format");
    // Missing key returns key verbatim.
    CORE_CHECK("playback.missing.key"_tr() == "playback.missing.key");

    catalog.clear();
}

void testLoadRepoLangDirectory() {
    using namespace playback::i18n;
    auto const langDir = std::filesystem::path("src") / "lang";
    if (!std::filesystem::exists(langDir)) {
        return;
    }

    auto&      catalog = Catalog::instance();
    auto const res     = catalog.loadDirectory(langDir, "en_US");
    CORE_CHECK(res.ok);
    CORE_CHECK(res.loadedLocales >= 2);
    CORE_CHECK(res.loadedEntries > 100);
    CORE_CHECK(catalog.lookup("playback.command.record.started", "en_US") == "Recording started");
    CORE_CHECK(catalog.lookup("playback.command.record.started", "zh_CN") == "已开始录制");
    catalog.clear();
}

} // namespace

void runCoreI18nAndPathTests() {
    testPathUtf8RoundTrip();
    testI18nCatalogLookupAndFormat();
    testLoadRepoLangDirectory();
    if (gCoreFailureCount != 0) {
        std::cerr << gCoreFailureCount << " CoreI18nAndPathTests failure(s)\n";
        std::exit(EXIT_FAILURE);
    }
}
