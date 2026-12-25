#include "playback/core/ui/UiFontPlan.h"

#include <filesystem>
#include <limits>
#include <string>
#include <unordered_set>

#include "fakes/FakeGame.h"
#include "playback/ui/HostUi.h"
#include "testing/test_framework.h"

namespace playback::core::ui {
namespace {

TEST(UiFontPlanTest, IdentifiesNotoCjkTtcCaseInsensitively) {
    EXPECT_TRUE(isNotoCjkTtc(std::filesystem::path("/system/fonts/NotoSansCJK-Regular.ttc")));
    EXPECT_TRUE(isNotoCjkTtc(std::filesystem::path("/system/fonts/NotoSansCJK-Regular.TTC")));
    EXPECT_FALSE(isNotoCjkTtc(std::filesystem::path("/system/fonts/NotoSansCJK-Regular.ttf")));
    EXPECT_FALSE(isNotoCjkTtc(std::filesystem::path("/system/fonts/NotoSansCJK-Regular.otf")));
    EXPECT_FALSE(isNotoCjkTtc(std::filesystem::path("C:/Windows/Fonts/msyh.ttc")));
}

TEST(UiFontPlanTest, BuildsWindowsPlanWithoutPrimarySans) {
    UiFontPaths paths;
    paths.cjkFonts = {
        std::filesystem::path("C:/Windows/Fonts/msyh.ttc"),
        std::filesystem::path("C:/Windows/Fonts/msyh.ttf"),
        std::filesystem::path("C:/Windows/Fonts/segoeui.ttf"),
    };
    paths.iconFont = std::filesystem::path("C:/Mod/assets/lucide.ttf");

    std::unordered_set<std::string> const existing = {
        "C:/Windows/Fonts/msyh.ttf",
        "C:/Windows/Fonts/segoeui.ttf",
        "C:/Mod/assets/lucide.ttf",
    };

    auto const plan = buildUiFontPlan(paths, 16.0f, [&](std::filesystem::path const& path) {
        return existing.contains(path.generic_string());
    });

    EXPECT_EQ(plan.baseFontSize, 16.0f);
    EXPECT_TRUE(plan.primaryCandidates.empty());

    ASSERT_EQ(plan.cjkCandidates.size(), 2u);
    EXPECT_EQ(plan.cjkCandidates[0].pathUtf8, "C:/Windows/Fonts/msyh.ttf");
    EXPECT_EQ(plan.cjkCandidates[0].glyphSet, UiFontGlyphSet::ChineseSimplifiedCommon);
    EXPECT_EQ(plan.cjkCandidates[0].preferredFontNo, 0);
    EXPECT_EQ(plan.cjkCandidates[0].fallbackFontNo, 0);

    EXPECT_EQ(plan.cjkCandidates[1].pathUtf8, "C:/Windows/Fonts/segoeui.ttf");
    EXPECT_EQ(plan.cjkCandidates[1].glyphSet, UiFontGlyphSet::ChineseSimplifiedCommon);
    EXPECT_EQ(plan.cjkCandidates[1].preferredFontNo, 0);
    EXPECT_EQ(plan.cjkCandidates[1].fallbackFontNo, 0);

    ASSERT_TRUE(plan.iconFont.has_value());
    EXPECT_EQ(plan.iconFont->pathUtf8, "C:/Mod/assets/lucide.ttf");
    EXPECT_EQ(plan.iconFont->glyphSet, UiFontGlyphSet::LucideIcons);
    EXPECT_EQ(plan.iconFont->glyphOffsetY, kLucideIconGlyphOffsetY);
    EXPECT_EQ(plan.iconFont->fixedAdvanceX, 16.0f);
    EXPECT_EQ(plan.iconFontDisplayPath, "C:/Mod/assets/lucide.ttf");
}

TEST(UiFontPlanTest, BuildsAndroidPlanWithPrimarySansAndNotoCjkFontNo) {
    UiFontPaths paths;
    paths.primarySansFonts = {
        std::filesystem::path("/system/fonts/RobotoStatic-Regular.ttf"),
        std::filesystem::path("/system/fonts/Roboto-Regular.ttf"),
        std::filesystem::path("/system/fonts/RobotoStatic-Regular.ttf"),
    };
    paths.cjkFonts = {
        std::filesystem::path("/system/fonts/NotoSansCJK-Regular.ttc"),
        std::filesystem::path("/system/fonts/MiSans.ttf"),
        std::filesystem::path("/system/fonts/NotoSansCJK-Regular.ttc"),
    };

    auto const plan = buildUiFontPlan(paths, 20.0f, [](std::filesystem::path const&) { return true; });

    EXPECT_EQ(plan.baseFontSize, 20.0f);

    ASSERT_EQ(plan.primaryCandidates.size(), 2u);
    EXPECT_EQ(plan.primaryCandidates[0].pathUtf8, "/system/fonts/RobotoStatic-Regular.ttf");
    EXPECT_EQ(plan.primaryCandidates[0].glyphSet, UiFontGlyphSet::DefaultLatin);
    EXPECT_EQ(plan.primaryCandidates[1].pathUtf8, "/system/fonts/Roboto-Regular.ttf");
    EXPECT_EQ(plan.primaryCandidates[1].glyphSet, UiFontGlyphSet::DefaultLatin);

    ASSERT_EQ(plan.cjkCandidates.size(), 2u);
    EXPECT_EQ(plan.cjkCandidates[0].pathUtf8, "/system/fonts/NotoSansCJK-Regular.ttc");
    EXPECT_EQ(plan.cjkCandidates[0].glyphSet, UiFontGlyphSet::ChineseSimplifiedCommon);
    EXPECT_EQ(plan.cjkCandidates[0].preferredFontNo, 2);
    EXPECT_EQ(plan.cjkCandidates[0].fallbackFontNo, 0);

    EXPECT_EQ(plan.cjkCandidates[1].pathUtf8, "/system/fonts/MiSans.ttf");
    EXPECT_EQ(plan.cjkCandidates[1].glyphSet, UiFontGlyphSet::ChineseSimplifiedCommon);
    EXPECT_EQ(plan.cjkCandidates[1].preferredFontNo, 0);
    EXPECT_EQ(plan.cjkCandidates[1].fallbackFontNo, 0);

    EXPECT_FALSE(plan.iconFont.has_value());
    EXPECT_TRUE(plan.iconFontDisplayPath.empty());
}

TEST(UiFontPlanTest, HandlesMissingIconAndInvalidBaseFontSize) {
    auto const previous = game::fake::hostState();
    game::fake::HostState host;
    host.fonts.iconFont = std::filesystem::path("/assets/lucide.ttf");
    game::fake::setHostState(host);
    auto const paths = playback::ui::uiFontPaths();
    game::fake::setHostState(previous);

    auto const neverExists = [](std::filesystem::path const&) { return false; };

    auto const zeroPlan = buildUiFontPlan(paths, 0.0f, neverExists);
    EXPECT_EQ(zeroPlan.baseFontSize, 18.0f);
    EXPECT_FALSE(zeroPlan.iconFont.has_value());
    EXPECT_FALSE(zeroPlan.iconFontDisplayPath.empty());
    EXPECT_EQ(zeroPlan.iconFontDisplayPath, "/assets/lucide.ttf");

    auto const nanPlan = buildUiFontPlan(paths, std::numeric_limits<float>::quiet_NaN(), neverExists);
    EXPECT_EQ(nanPlan.baseFontSize, 18.0f);
    EXPECT_FALSE(nanPlan.iconFont.has_value());
    EXPECT_FALSE(nanPlan.iconFontDisplayPath.empty());
    EXPECT_EQ(nanPlan.iconFontDisplayPath, "/assets/lucide.ttf");

    auto const negativePlan = buildUiFontPlan(paths, -5.0f, neverExists);
    EXPECT_EQ(negativePlan.baseFontSize, 18.0f);
    EXPECT_FALSE(negativePlan.iconFont.has_value());
}

} // namespace
} // namespace playback::core::ui
