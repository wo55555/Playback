#include "playback/editor/ui/components/TextWrap.h"
#include "playback/editor/ui/panels/EntityMenuModel.h"
#include "playback/editor/ui/panels/StatusBarText.h"
#include "playback/editor/ui/panels/TimelineToolbarLayout.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <glm/gtc/matrix_transform.hpp>

#include "testing/test_framework.h"

namespace playback {
namespace {

namespace status_bar       = editor::ui::status_bar;
namespace text_wrap        = editor::ui::text_wrap;
namespace timeline_toolbar = editor::ui::timeline_toolbar;
namespace entity_menu      = editor::ui::entity_menu;

float countUtf8Codepoints(std::string_view text) {
    float n = 0.0f;
    for (char c : text) {
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) n += 1.0f;
    }
    return n;
}

// Every character is one unit wide.
std::vector<std::string> wrapByCodepoint(std::string_view text, float width) {
    auto const measure = [](std::string_view s) {
        float n = 0.0f;
        for (std::size_t i = 0; i < s.size(); i += text_wrap::codePointLength(s[i])) n += 1.0f;
        return n;
    };
    std::vector<std::string> out;
    for (auto const line : text_wrap::wrap(text, width, measure)) {
        out.emplace_back(text.substr(line.begin, line.end - line.begin));
    }
    return out;
}

// Estimated group widths at UI scale 1.5 with English labels.
timeline_toolbar::GroupWidths estimatedToolbarWidths() {
    timeline_toolbar::GroupWidths w;
    w.timecode  = 102.0f;
    w.total     = 140.0f;
    w.play      = 322.0f;
    w.inOut     = 86.0f;
    w.history   = 86.0f;
    w.snap      = 40.0f;
    w.separator = 19.0f;
    w.edge      = 9.0f;
    return w;
}

bool sameDirection(entity_menu::Vec3 const& a, ::glm::dvec3 b) {
    b = ::glm::normalize(b);
    return std::abs(a.x - static_cast<float>(b.x)) <= 1e-3f && std::abs(a.y - static_cast<float>(b.y)) <= 1e-3f
        && std::abs(a.z - static_cast<float>(b.z)) <= 1e-3f;
}

TEST(StatusBarTextTest, FormatsSelectionSummaryForCurrentSelection) {
    EXPECT_TRUE(status_bar::selectionSummary({}).empty());

    status_bar::SelectionCounts counts;
    counts.keyframes = 4;
    counts.cuts      = 1;
    auto parts       = status_bar::selectionSummary(counts);
    ASSERT_EQ(parts.size(), 2u);
    EXPECT_STREQ(parts[0].langKey, "playback.refactorEditor.status.selection.keyframes");
    EXPECT_EQ(parts[0].count, 4u);
    EXPECT_STREQ(parts[1].langKey, "playback.refactorEditor.status.selection.cutOne");
    EXPECT_EQ(parts[1].count, 1u);

    counts           = {};
    counts.keyframes = 1;
    counts.cuts      = 3;
    counts.clips     = 1;
    counts.markers   = 1;
    counts.tracks    = 1;
    parts            = status_bar::selectionSummary(counts);
    ASSERT_EQ(parts.size(), status_bar::kMaxSummaryParts);
    EXPECT_STREQ(parts[0].langKey, "playback.refactorEditor.status.selection.keyframeOne");
    EXPECT_STREQ(parts[1].langKey, "playback.refactorEditor.status.selection.cuts");
    EXPECT_STREQ(parts[2].langKey, "playback.refactorEditor.status.selection.clip");

    counts            = {};
    counts.audioClips = 1;
    counts.cameras    = 1;
    parts             = status_bar::selectionSummary(counts);
    ASSERT_EQ(parts.size(), 2u);
    EXPECT_STREQ(parts[0].langKey, "playback.refactorEditor.status.selection.audioClip");
    EXPECT_STREQ(parts[1].langKey, "playback.refactorEditor.status.selection.camera");

    EXPECT_EQ(status_bar::joinParts({"a", "", "b"}), "a · b");
    EXPECT_TRUE(status_bar::joinParts({}).empty());
}

TEST(StatusBarTextTest, CountsSelectedItemsByCategory) {
    using state::editing::model::SelectedClip;
    using state::editing::model::SelectionModel;

    SelectionModel selection;
    EXPECT_EQ(status_bar::countSelection(selection).keyframes, 0u);
    selection.setKeyframes({
        {"cam_1", 10},
        {"cam_1", 20}
    });
    auto counts = status_bar::countSelection(selection);
    EXPECT_EQ(counts.keyframes, 2u);
    EXPECT_EQ(counts.cuts, 0u);
    EXPECT_EQ(counts.clips, 0u);

    selection.select(SelectedClip{"clip_1"});
    counts = status_bar::countSelection(selection);
    EXPECT_EQ(counts.clips, 1u);
    EXPECT_EQ(counts.keyframes, 0u);

    selection.selectWeatherKeyframes({5, 6, 7});
    EXPECT_EQ(status_bar::countSelection(selection).keyframes, 3u);

    selection.selectSpeedTrack();
    EXPECT_EQ(status_bar::countSelection(selection).tracks, 1u);
}

TEST(StatusBarTextTest, FormatsExportStatusTextAndTonesByState) {
    using exporting::ExportReadiness;
    using exporting::ExportState;
    using status_bar::ExportStatusKind;
    using status_bar::Tone;

    ExportReadiness ready{true, "1080p 60 FPS · H.265 · NVENC", nullptr};
    auto            text = status_bar::exportStatusText(ExportState::Idle, -1, true, ready);
    EXPECT_EQ(text.kind, ExportStatusKind::Ready);
    EXPECT_EQ(text.summary, ready.summary);
    EXPECT_TRUE(text.opensExportPage);
    EXPECT_STREQ(text.langKey, "playback.refactorEditor.status.readyWith");

    ExportReadiness blocked{false, "summary", "playback.refactorEditor.export.invalidOutput"};
    text = status_bar::exportStatusText(ExportState::Idle, -1, true, blocked);
    EXPECT_EQ(text.kind, ExportStatusKind::Blocked);
    EXPECT_EQ(text.tone, Tone::Dim);
    EXPECT_TRUE(text.opensExportPage);
    EXPECT_STREQ(text.langKey, blocked.issueLangKey);

    text = status_bar::exportStatusText(ExportState::Idle, -1, false, ready);
    EXPECT_EQ(text.kind, ExportStatusKind::Unavailable);
    EXPECT_FALSE(text.opensExportPage);

    text = status_bar::exportStatusText(ExportState::Idle, -1, true, ExportReadiness{});
    EXPECT_EQ(text.kind, ExportStatusKind::Unavailable);

    text = status_bar::exportStatusText(ExportState::Running, 42, true, ready);
    EXPECT_EQ(text.kind, ExportStatusKind::Export);
    EXPECT_EQ(text.percent, 42);
    EXPECT_FALSE(text.opensExportPage);
    EXPECT_EQ(text.tone, Tone::Accent);

    text = status_bar::exportStatusText(ExportState::Completed, 100, true, ready);
    EXPECT_EQ(text.percent, -1);
    EXPECT_EQ(text.tone, Tone::Success);
    EXPECT_TRUE(text.opensExportPage);
    EXPECT_EQ(status_bar::exportStatusText(ExportState::Faulted, -1, true, ready).tone, Tone::Error);

    EXPECT_EQ(status_bar::shortReason("请输入有效的输出名称和位置。"), "请输入有效的输出名称和位置");
    EXPECT_EQ(status_bar::shortReason("Enter a valid name."), "Enter a valid name");
    EXPECT_EQ(status_bar::shortReason("No stop"), "No stop");
    EXPECT_EQ(status_bar::fullLangKey("encoderIssue"), "playback.refactorEditor.export.encoderIssue");
    EXPECT_EQ(status_bar::fullLangKey("playback.x"), "playback.x");
}

TEST(StatusBarTextTest, TruncatesAndElidesSegmentsToFitWidth) {
    // Everything fits.
    auto fit = status_bar::fitSegments(100.0f, 2.0f, 20.0f, 30.0f, 40.0f);
    EXPECT_EQ(fit.left, 20.0f);
    EXPECT_EQ(fit.middle, 30.0f);
    EXPECT_EQ(fit.right, 40.0f);

    // The middle shrinks first.
    fit = status_bar::fitSegments(80.0f, 2.0f, 20.0f, 30.0f, 40.0f);
    EXPECT_EQ(fit.left, 20.0f);
    EXPECT_EQ(fit.right, 40.0f);
    EXPECT_EQ(fit.middle, 80.0f - 40.0f - 2.0f - 20.0f - 2.0f);

    // Then it is gone and the left shrinks.
    fit = status_bar::fitSegments(55.0f, 2.0f, 20.0f, 30.0f, 40.0f);
    EXPECT_EQ(fit.middle, 0.0f);
    EXPECT_EQ(fit.right, 40.0f);
    EXPECT_EQ(fit.left, 13.0f);

    // Nothing selected: the left keeps its room.
    fit = status_bar::fitSegments(80.0f, 2.0f, 20.0f, 0.0f, 40.0f);
    EXPECT_EQ(fit.left, 20.0f);
    EXPECT_EQ(fit.middle, 0.0f);

    // The right segment is never wider than the bar.
    fit = status_bar::fitSegments(30.0f, 2.0f, 20.0f, 30.0f, 40.0f);
    EXPECT_EQ(fit.right, 30.0f);
    EXPECT_EQ(fit.left, 0.0f);
    EXPECT_EQ(fit.middle, 0.0f);

    EXPECT_EQ(status_bar::elide("abcdef", 10.0f, countUtf8Codepoints), "abcdef");
    EXPECT_EQ(status_bar::elide("abcdef", 4.0f, countUtf8Codepoints), "abc…");
    EXPECT_EQ(status_bar::elide("已选四个关键帧", 3.0f, countUtf8Codepoints), "已选…");
    EXPECT_TRUE(status_bar::elide("abc", 0.5f, countUtf8Codepoints).empty());
    EXPECT_EQ(status_bar::elide("abc", 1.0f, countUtf8Codepoints), "…");
}

TEST(TextWrapTest, KeepsLatinRunsIntactAcrossLineBreaks) {
    auto const lines = wrapByCodepoint(
        "\xE6\x8B\x96\xE5\x8A\xA8\xE4\xBB\xBB\xE4\xB8\x80\xE9\x80\x89\xE4\xB8\xAD\xE7\x9A\x84"
        "\xE5\x85\xB3\xE9\x94\xAE\xE5\xB8\xA7\xEF\xBC\x9B"
        "Ctrl+\xE5\x8D\x95\xE5\x87\xBB",
        13.0f
    );
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_EQ(lines[1].rfind("Ctrl+", 0), 0u);
}

TEST(TextWrapTest, MovesOpeningBracketToNextLineWithFollowingText) {
    // 添加相机关键帧（或 P
    auto const lines = wrapByCodepoint(
        "\xE6\xB7\xBB\xE5\x8A\xA0\xE7\x9B\xB8\xE6\x9C\xBA\xE5\x85\xB3\xE9\x94\xAE\xE5\xB8\xA7"
        "\xEF\xBC\x88\xE6\x88\x96 P",
        8.0f
    );
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_EQ(lines[1].rfind("\xEF\xBC\x88", 0), 0u);
}

TEST(TextWrapTest, KeepsClosingPunctuationAttachedToPrecedingCharacter) {
    // 一二三四五，六 at width 5: 五， moves down together.
    auto const lines =
        wrapByCodepoint("\xE4\xB8\x80\xE4\xBA\x8C\xE4\xB8\x89\xE5\x9B\x9B\xE4\xBA\x94\xEF\xBC\x8C\xE5\x85\xAD", 5.0f);
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_EQ(lines[1].rfind("\xE4\xBA\x94\xEF\xBC\x8C", 0), 0u);
}

TEST(TextWrapTest, SplitsOverlongWordsAcrossMultipleLines) {
    auto const lines = wrapByCodepoint("abcdefghij", 4.0f);
    EXPECT_EQ(lines, (std::vector<std::string>{"abcd", "efgh", "ij"}));
}

TEST(TextWrapTest, WrapsAtSpacesAndPreservesExplicitNewlines) {
    EXPECT_EQ(wrapByCodepoint("ab cd", 3.0f), (std::vector<std::string>{"ab", "cd"}));
    EXPECT_EQ(wrapByCodepoint("ab cd", 10.0f), (std::vector<std::string>{"ab cd"}));
    EXPECT_EQ(wrapByCodepoint("a\nb", 10.0f), (std::vector<std::string>{"a", "b"}));
    EXPECT_EQ(wrapByCodepoint("", 10.0f), (std::vector<std::string>{""}));
}

TEST(TextWrapTest, BoundsLineOffsetsForTruncatedUtf8Sequences) {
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
            auto const lines = text_wrap::wrap(sample, width, measure);
            EXPECT_FALSE(lines.empty());
            for (auto const line : lines) {
                EXPECT_LE(line.begin, line.end);
                EXPECT_LE(line.end, sample.size());
            }
        }
    }
}

TEST(TimelineToolbarLayoutTest, CentersPlaybackControlsOnWideToolbar) {
    timeline_toolbar::GroupWidths const w = estimatedToolbarWidths();
    timeline_toolbar::Fit const         f = timeline_toolbar::fit(1500.0f, w);
    EXPECT_EQ(f.rows, 1);
    EXPECT_TRUE(f.showTotal);
    EXPECT_NEAR(f.playX, (1500.0f - w.play) * 0.5f, 0.001f);
    EXPECT_NEAR(f.rightX, 1500.0f - timeline_toolbar::rightWidth(w), 0.001f);
    EXPECT_FALSE(f.leftDivider);
    EXPECT_FALSE(f.rightDivider);
}

TEST(TimelineToolbarLayoutTest, ClampsPlaybackControlsAndShowsDividersOnMediumToolbar) {
    timeline_toolbar::GroupWidths const w = estimatedToolbarWidths();

    // Centering is close enough to crowd the right zone without clamping.
    timeline_toolbar::Fit const crowdedRight = timeline_toolbar::fit(900.0f, w);
    EXPECT_EQ(crowdedRight.rows, 1);
    EXPECT_TRUE(crowdedRight.showTotal);
    EXPECT_NEAR(crowdedRight.playX, (900.0f - w.play) * 0.5f, 0.001f);
    EXPECT_FALSE(crowdedRight.leftDivider);
    EXPECT_TRUE(crowdedRight.rightDivider);

    // Narrower still: centering would cross the right separator, so playX clamps leftwards.
    timeline_toolbar::Fit const clampedRight = timeline_toolbar::fit(865.0f, w);
    EXPECT_EQ(clampedRight.rows, 1);
    EXPECT_TRUE(clampedRight.showTotal);
    EXPECT_NEAR(clampedRight.playX, clampedRight.rightX - w.separator - w.play, 0.001f);
    EXPECT_TRUE(clampedRight.leftDivider);
    EXPECT_TRUE(clampedRight.rightDivider);

    // Asymmetric wide left zone: centering would cross the left separator, so playX clamps rightwards.
    timeline_toolbar::GroupWidths wideLeft  = w;
    wideLeft.timecode                       = 200.0f;
    wideLeft.inOut                          = 20.0f;
    wideLeft.history                        = 20.0f;
    wideLeft.snap                           = 20.0f;
    timeline_toolbar::Fit const clampedLeft = timeline_toolbar::fit(840.0f, wideLeft);
    EXPECT_EQ(clampedLeft.rows, 1);
    EXPECT_TRUE(clampedLeft.showTotal);
    EXPECT_NEAR(clampedLeft.playX, timeline_toolbar::leftWidth(wideLeft, true) + wideLeft.separator, 0.001f);
    EXPECT_TRUE(clampedLeft.leftDivider);
    EXPECT_FALSE(clampedLeft.rightDivider);
}

TEST(TimelineToolbarLayoutTest, DropsTotalDurationBeforeWrappingToTwoRows) {
    timeline_toolbar::GroupWidths const w = estimatedToolbarWidths();
    timeline_toolbar::Fit const         f = timeline_toolbar::fit(800.0f, w);
    EXPECT_EQ(f.rows, 1);
    EXPECT_FALSE(f.showTotal);
    EXPECT_GE(f.playX, timeline_toolbar::leftWidth(w, false) + w.separator - 0.001f);
    EXPECT_LE(f.playX, f.rightX - w.separator - w.play + 0.001f);
}

TEST(TimelineToolbarLayoutTest, WrapsToTwoRowsAndManagesTotalDurationOnNarrowToolbar) {
    timeline_toolbar::GroupWidths const w = estimatedToolbarWidths();

    // Wraps to 2 rows, keeps play centered on row 0, and restores total duration when row 0 has room.
    timeline_toolbar::Fit const wrappedWithTotal = timeline_toolbar::fit(650.0f, w);
    EXPECT_EQ(wrappedWithTotal.rows, 2);
    EXPECT_TRUE(wrappedWithTotal.showTotal);
    EXPECT_NEAR(
        wrappedWithTotal.playX,
        std::max(timeline_toolbar::leftWidth(w, true) + w.separator, (650.0f - w.play) * 0.5f),
        0.001f
    );
    EXPECT_NEAR(wrappedWithTotal.rightX, 650.0f - timeline_toolbar::rightWidth(w), 0.001f);
    EXPECT_FALSE(wrappedWithTotal.rightDivider);

    // Narrower still: wrapped row 0 no longer fits total duration either.
    timeline_toolbar::Fit const wrappedWithoutTotal = timeline_toolbar::fit(520.0f, w);
    EXPECT_EQ(wrappedWithoutTotal.rows, 2);
    EXPECT_FALSE(wrappedWithoutTotal.showTotal);
    EXPECT_NEAR(wrappedWithoutTotal.playX, timeline_toolbar::leftWidth(w, false) + w.separator, 0.001f);
    EXPECT_NEAR(wrappedWithoutTotal.rightX, 520.0f - timeline_toolbar::rightWidth(w), 0.001f);
    EXPECT_TRUE(wrappedWithoutTotal.leftDivider);
    EXPECT_FALSE(wrappedWithoutTotal.rightDivider);
}

TEST(TimelineToolbarLayoutTest, DropsTotalDurationImmediatelyBelowOneRowBoundary) {
    timeline_toolbar::GroupWidths const w = estimatedToolbarWidths();
    float const                         full =
        timeline_toolbar::leftWidth(w, true) + w.separator + w.play + w.separator + timeline_toolbar::rightWidth(w);
    timeline_toolbar::Fit const at    = timeline_toolbar::fit(full, w);
    timeline_toolbar::Fit const under = timeline_toolbar::fit(full - 1.0f, w);
    EXPECT_EQ(at.rows, 1);
    EXPECT_TRUE(at.showTotal);
    EXPECT_EQ(under.rows, 1);
    EXPECT_FALSE(under.showTotal);
}

TEST(EntityMenuModelTest, ConvertsScreenCoordinatesToNormalizedDeviceCoordinates) {
    auto const [cx, cy] = entity_menu::screenToNdc(150.0f, 100.0f, 100.0f, 50.0f, 100.0f, 100.0f);
    EXPECT_LT(std::abs(cx), 1e-9);
    EXPECT_LT(std::abs(cy), 1e-9);
    auto const [lx, ty] = entity_menu::screenToNdc(100.0f, 50.0f, 100.0f, 50.0f, 100.0f, 100.0f);
    EXPECT_EQ(lx, -1.0);
    EXPECT_EQ(ty, 1.0);
    auto const [rx, by] = entity_menu::screenToNdc(200.0f, 150.0f, 100.0f, 50.0f, 100.0f, 100.0f);
    EXPECT_EQ(rx, 1.0);
    EXPECT_EQ(by, -1.0);
}

TEST(EntityMenuModelTest, UnprojectsScreenCoordinatesAndReversedDepthToWorldRays) {
    ::glm::dvec3 const eye{10.0, 70.0, -5.0};
    ::glm::dvec3 const centre{14.0, 66.0, 3.0};
    ::glm::dmat4 const view = ::glm::lookAt(eye, centre, ::glm::dvec3{0.0, 1.0, 0.0});
    ::glm::dmat4 const proj = ::glm::perspective(::glm::radians(70.0), 16.0 / 9.0, 0.05, 1000.0);
    ::glm::dmat4 const vp   = proj * view;

    auto const forward = entity_menu::unprojectDirection(vp, 0.0, 0.0);
    ASSERT_TRUE(forward.has_value());
    EXPECT_TRUE(sameDirection(*forward, centre - eye));

    // A world point projected to the screen and back gives the ray through it.
    ::glm::dvec3 const point{3.0, 72.0, 20.0};
    ::glm::dvec4 const clip = vp * ::glm::dvec4{point, 1.0};
    auto const         dir  = entity_menu::unprojectDirection(vp, clip.x / clip.w, clip.y / clip.w);
    ASSERT_TRUE(dir.has_value());
    EXPECT_TRUE(sameDirection(*dir, point - eye));

    // Reversed depth (far plane at 0) must still point away from the camera.
    ::glm::dmat4 reverse{1.0};
    reverse[2][2]                = -1.0;
    reverse[3][2]                = 1.0;
    auto const reversedDirection = entity_menu::unprojectDirection(reverse * vp, clip.x / clip.w, clip.y / clip.w);
    ASSERT_TRUE(reversedDirection.has_value());
    EXPECT_TRUE(sameDirection(*reversedDirection, point - eye));

    EXPECT_FALSE(entity_menu::unprojectDirection(::glm::dmat4{0.0}, 0.0, 0.0).has_value());
}

TEST(EntityMenuModelTest, ExtractsCameraEyeAndPoseFromViewProjectionMatrix) {
    ::glm::dvec3 const eye{10.0, 70.0, -5.0};
    ::glm::dvec3 const centre{14.0, 66.0, 3.0};
    ::glm::dmat4 const view = ::glm::lookAt(eye, centre, ::glm::dvec3{0.0, 1.0, 0.0});
    ::glm::dmat4 const proj = ::glm::perspective(::glm::radians(70.0), 16.0 / 9.0, 0.05, 1000.0);
    ::glm::dmat4 const vp   = proj * view;

    auto const vpEye = entity_menu::eyeFromViewProjection(vp);
    ASSERT_TRUE(vpEye.has_value());
    EXPECT_NEAR(vpEye->x, 10.0f, 1e-3f);
    EXPECT_NEAR(vpEye->y, 70.0f, 1e-3f);
    EXPECT_NEAR(vpEye->z, -5.0f, 1e-3f);
    EXPECT_FALSE(entity_menu::eyeFromViewProjection(::glm::dmat4{0.0}).has_value());

    // The view looks along (4, -4, 8) with a 70 degree vertical FOV.
    auto const pose = entity_menu::poseFromViewProjection(vp);
    ASSERT_TRUE(pose.has_value());
    EXPECT_NEAR(pose->x, 10.0f, 1e-3f);
    EXPECT_NEAR(pose->y, 70.0f, 1e-3f);
    EXPECT_NEAR(pose->z, -5.0f, 1e-3f);
    EXPECT_NEAR(pose->yaw, static_cast<float>(std::atan2(-4.0, 8.0) * 180.0 / 3.14159265358979323846), 0.01f);
    EXPECT_NEAR(
        pose->pitch,
        static_cast<float>(std::asin(4.0 / std::sqrt(96.0)) * 180.0 / 3.14159265358979323846),
        0.01f
    );
    EXPECT_NEAR(pose->fov, 70.0f, 0.01f);
    EXPECT_FALSE(entity_menu::poseFromViewProjection(::glm::dmat4{0.0}).has_value());
}

TEST(EntityMenuModelTest, ExtractsVerticalFovFromPerspectiveProjection) {
    ::glm::mat4 const wideProj = ::glm::perspective(::glm::radians(96.68f), 16.0f / 9.0f, 0.05f, 4096.0f);
    auto const        wideFov  = entity_menu::fovYFromProjection(wideProj);
    ASSERT_TRUE(wideFov.has_value());
    EXPECT_NEAR(*wideFov, 96.68f, 0.01f);
    EXPECT_FALSE(entity_menu::fovYFromProjection(::glm::ortho(-1.0f, 1.0f, -1.0f, 1.0f, 0.1f, 100.0f)).has_value());
    EXPECT_FALSE(entity_menu::fovYFromProjection(::glm::mat4{0.0f}).has_value());
}

TEST(EntityMenuModelTest, UnprojectsWorldAndCameraRelativeGameMatricesConsistently) {
    // Built like the render hook's fallback: float perspective (near 0.05, far 4096) times a float view, both with and
    // without the camera translation. The ray direction is the same either way.
    ::glm::mat4 const gameProj  = ::glm::perspective(::glm::radians(70.0f), 1600.0f / 900.0f, 0.05f, 4096.0f);
    ::glm::mat4 const worldView = ::glm::lookAt(
        ::glm::vec3{-1234.5f, 71.6f, 2048.25f},
        ::glm::vec3{-1230.5f, 66.6f, 2052.25f},
        ::glm::vec3{0, 1, 0}
    );
    ::glm::mat4 const relativeView =
        ::glm::lookAt(::glm::vec3{0.0f}, ::glm::vec3{4.0f, -5.0f, 4.0f}, ::glm::vec3{0, 1, 0});
    ::glm::dvec3 const stone{-1232.0, 68.5, 2050.0};
    ::glm::dvec3 const gameEye{-1234.5, 71.6, 2048.25};
    for (bool const relative : {false, true}) {
        ::glm::dmat4 const game  = ::glm::dmat4{gameProj} * ::glm::dmat4{relative ? relativeView : worldView};
        ::glm::dvec3 const local = relative ? stone - gameEye : stone;
        ::glm::dvec4 const at    = game * ::glm::dvec4{local, 1.0};
        auto const         ray   = entity_menu::unprojectDirection(game, at.x / at.w, at.y / at.w);
        ASSERT_TRUE(ray.has_value());
        EXPECT_TRUE(sameDirection(*ray, stone - gameEye));
        // World-space matrices give the world eye, camera-relative ones the origin.
        auto const         camEye   = entity_menu::eyeFromViewProjection(game);
        ::glm::dvec3 const expected = relative ? ::glm::dvec3{0.0} : gameEye;
        ASSERT_TRUE(camEye.has_value());
        EXPECT_NEAR(camEye->x, static_cast<float>(expected.x), 0.02f);
        EXPECT_NEAR(camEye->y, static_cast<float>(expected.y), 0.02f);
        EXPECT_NEAR(camEye->z, static_cast<float>(expected.z), 0.02f);
    }
}

TEST(EntityMenuModelTest, FormatsBlockAndCameraCoordinateStrings) {
    EXPECT_EQ(entity_menu::formatBlockCoords(-12, 64, 305), "-12 64 305");
    auto const c1 = entity_menu::formatCameraCoords(1.25f, -64.0f, 0.04f);
    EXPECT_TRUE(c1 == "1.2 -64.0 0.0" || c1 == "1.3 -64.0 0.0");
    auto const c2 = entity_menu::formatCameraCoords(10.5f, 70.0f, -3.75f);
    EXPECT_TRUE(c2 == "10.5 70.0 -3.8" || c2 == "10.5 70.0 -3.7");
}

TEST(EntityMenuModelTest, ComputesTeleportPlacementAndAimedCameraAngles) {
    using keyframe::CameraRenderState;
    CameraRenderState const facingZ{10.0f, 64.0f, 10.0f, 0.0f, 30.0f, 0.0f, 70.0f};
    auto const              placed = keyframe::placeBesideEntity(facingZ);
    EXPECT_NEAR(placed.x, 10.0f, 1e-3f);
    EXPECT_NEAR(placed.y, 65.0f, 1e-3f);
    EXPECT_NEAR(placed.z, 7.0f, 1e-3f);
    EXPECT_NEAR(placed.yaw, 0.0f, 1e-3f);
    EXPECT_NEAR(placed.pitch, std::atan2(1.0f, 3.0f) * keyframe::kRadToDeg, 1e-3f);

    CameraRenderState const facingNegX{0.0f, 0.0f, 0.0f, 90.0f, 0.0f, 0.0f, 70.0f};
    auto const              side = keyframe::placeBesideEntity(facingNegX, 2.0f, 0.0f);
    EXPECT_NEAR(side.x, 2.0f, 1e-3f);
    EXPECT_NEAR(side.y, 0.0f, 1e-3f);
    EXPECT_NEAR(side.z, 0.0f, 1e-3f);
    EXPECT_NEAR(side.yaw, 90.0f, 1e-3f);
    EXPECT_NEAR(side.pitch, 0.0f, 1e-3f);

    // A clipped position is re-aimed at the eye; a position on the eye keeps the fallback angles.
    auto const pulled = keyframe::cameraAimedAt({10.0f, 65.0f, 9.0f}, {10.0f, 64.0f, 10.0f}, placed);
    EXPECT_NEAR(pulled.yaw, 0.0f, 1e-3f);
    EXPECT_NEAR(pulled.pitch, 45.0f, 1e-3f);
    auto const same = keyframe::cameraAimedAt({10.0f, 64.0f, 10.0f}, {10.0f, 64.0f, 10.0f}, placed);
    EXPECT_NEAR(same.yaw, placed.yaw, 1e-3f);
    EXPECT_NEAR(same.pitch, placed.pitch, 1e-3f);
}

TEST(EntityMenuModelTest, FormatsEntityCopyIdLabel) {
    using entity_menu::CopyIdKind;

    auto const player = entity_menu::resolveCopyId("8d3a-uuid", true, std::nullopt);
    EXPECT_EQ(player.kind, CopyIdKind::PlayerUuid);
    EXPECT_EQ(player.text, "8d3a-uuid");

    auto const recorder = entity_menu::resolveCopyId("", true, std::string{"rec-uuid"});
    EXPECT_EQ(recorder.kind, CopyIdKind::PlayerUuid);
    EXPECT_EQ(recorder.text, "rec-uuid");

    auto const unknownRecorder = entity_menu::resolveCopyId("", true, std::nullopt);
    EXPECT_EQ(unknownRecorder.kind, CopyIdKind::None);
    EXPECT_FALSE(entity_menu::copyIdState(unknownRecorder).enabled);
    EXPECT_EQ(unknownRecorder.reasonKey, "playback.refactorEditor.viewport.whyUuidUnknown");

    auto const mob = entity_menu::resolveCopyId("entity:-4294967291", false, std::nullopt);
    EXPECT_EQ(mob.kind, CopyIdKind::EntityId);
    EXPECT_EQ(mob.text, "-4294967291");
    EXPECT_TRUE(entity_menu::copyIdState(mob).enabled);

    auto const broken = entity_menu::resolveCopyId("entity:", false, std::nullopt);
    EXPECT_EQ(broken.kind, CopyIdKind::None);
    EXPECT_EQ(broken.reasonKey, "playback.refactorEditor.viewport.whyOnlyPlayersHaveUuid");
}

TEST(EntityMenuModelTest, ResolvesEntityListItemVisibilityStates) {
    EXPECT_TRUE(entity_menu::followState(false).enabled);
    EXPECT_FALSE(entity_menu::followState(true).enabled);
    EXPECT_EQ(entity_menu::followState(true).reasonKey, "playback.refactorEditor.timeline.whyExporting");

    EXPECT_FALSE(entity_menu::setSubjectState({0, false}, false).enabled);
    EXPECT_EQ(
        entity_menu::setSubjectState({0, false}, false).reasonKey,
        "playback.refactorEditor.viewport.whyNeedPersonKeyframe"
    );
    EXPECT_EQ(
        entity_menu::setSubjectState({2, false}, false).reasonKey,
        "playback.refactorEditor.timeline.whyTrackLocked"
    );
    EXPECT_TRUE(entity_menu::setSubjectState({1, true}, false).enabled);
    EXPECT_FALSE(entity_menu::setSubjectState({1, true}, true).enabled);

    EXPECT_EQ(
        entity_menu::lookAtState({0, false}, false).reasonKey,
        "playback.refactorEditor.viewport.whyNeedFreeKeyframe"
    );
    EXPECT_TRUE(entity_menu::lookAtState({3, true}, false).enabled);
    EXPECT_FALSE(entity_menu::lookAtState({3, false}, false).enabled);

    EXPECT_TRUE(entity_menu::hideState(false).enabled);
    EXPECT_FALSE(entity_menu::hideState(true).enabled);

    EXPECT_TRUE(entity_menu::rowButtonState(true, false).enabled);
    EXPECT_FALSE(entity_menu::rowButtonState(false, false).enabled);
    EXPECT_EQ(entity_menu::rowButtonState(false, false).reasonKey, "playback.refactorEditor.world.whyAbsent");
    EXPECT_EQ(entity_menu::rowLabelWidth(10.0f, 100.0f, 30.0f), 60.0f);
    EXPECT_EQ(entity_menu::rowLabelWidth(10.0f, 30.0f, 30.0f), 0.0f);
    EXPECT_EQ(entity_menu::rowButtonState(true, true).reasonKey, "playback.refactorEditor.timeline.whyExporting");
}

TEST(EntityMenuModelTest, FormatsAndFiltersWorldEntityRowLabels) {
    EXPECT_EQ(entity_menu::entityShortId("entity:12348015"), "8015");
    EXPECT_EQ(entity_menu::entityShortId("entity:-12348015"), "8015");
    EXPECT_EQ(entity_menu::entityShortId("entity:42"), "42");
    EXPECT_EQ(entity_menu::entityShortId("entity:10005"), "0005");
    EXPECT_TRUE(entity_menu::entityShortId("entity:abc").empty());
    EXPECT_TRUE(entity_menu::entityShortId("entity:-").empty());
    EXPECT_TRUE(entity_menu::entityShortId("").empty());
    EXPECT_TRUE(entity_menu::entityShortId("0f8e-uuid").empty());

    EXPECT_EQ(entity_menu::entityRowLabel("cow", "entity:-77778015"), "cow #8015");
    EXPECT_EQ(entity_menu::entityRowLabel("Steve", "0f8e-uuid"), "Steve");
    EXPECT_EQ(entity_menu::entityRowLabel("wo555", ""), "wo555");

    EXPECT_TRUE(entity_menu::entityRowMatches("cow #8015", "entity:-77778015", ""));
    EXPECT_TRUE(entity_menu::entityRowMatches("cow #8015", "entity:-77778015", "co"));
    EXPECT_TRUE(entity_menu::entityRowMatches("cow #8015", "entity:-77778015", "7777"));
    EXPECT_TRUE(entity_menu::entityRowMatches("cow #8015", "entity:-77778015", "#7777"));
    EXPECT_FALSE(entity_menu::entityRowMatches("cow #8015", "entity:-77778015", "9999"));
    EXPECT_FALSE(entity_menu::entityRowMatches("steve", "0f8e-uuid", "#"));
    EXPECT_FALSE(entity_menu::entityRowMatches("steve", "0f8e-uuid", "0f8"));
}

TEST(EntityMenuModelTest, SortsWorldEntityRowsByKindRecorderAndPresence) {
    using K = entity_menu::WorldEntityKind;
    struct Row {
        K    kind;
        bool recorder;
        bool present;
        int  id;
    };
    std::vector<Row> rows{
        {K::Mob,    false, true,  1},
        {K::Other,  false, false, 2},
        {K::Player, false, true,  3},
        {K::Mob,    false, false, 4},
        {K::Other,  false, true,  5},
        {K::Player, true,  true,  6},
        {K::Mob,    false, true,  7},
        {K::Player, false, false, 8},
        {K::Player, false, true,  9},
    };
    std::ranges::stable_sort(rows, [](Row const& a, Row const& b) {
        return entity_menu::worldEntityRowBefore(a.kind, a.recorder, a.present, b.kind, b.recorder, b.present);
    });
    std::vector<int> ids;
    for (auto const& row : rows) ids.push_back(row.id);
    std::vector<int> const expected{6, 3, 9, 8, 1, 7, 4, 5, 2};
    EXPECT_EQ(ids, expected);
}

TEST(EntityMenuModelTest, ArrangesFilterChipsIntoRowsAndBalancedGrids) {
    std::array<float, 4> const widths{50.0f, 40.0f, 40.0f, 45.0f};
    auto const                 one = entity_menu::layoutFilterChips(widths, 200.0f, 4.0f);
    ASSERT_EQ(one.size(), 4u);
    EXPECT_EQ(one[0].row, 0);
    EXPECT_EQ(one[3].row, 0);
    EXPECT_NEAR(one[0].x, 0.0f, 1e-3f);
    EXPECT_NEAR(one[1].x, 54.0f, 1e-3f);
    EXPECT_NEAR(one[3].x, 142.0f, 1e-3f);
    EXPECT_NEAR(one[3].width, 45.0f, 1e-3f);

    // 3 + 1 would leave one chip alone, so the grid is 2 x 2 with equal widths.
    auto const grid = entity_menu::layoutFilterChips(widths, 170.0f, 4.0f);
    ASSERT_EQ(grid.size(), 4u);
    EXPECT_EQ(grid[0].row, 0);
    EXPECT_EQ(grid[1].row, 0);
    EXPECT_EQ(grid[2].row, 1);
    EXPECT_EQ(grid[3].row, 1);
    EXPECT_NEAR(grid[0].width, 83.0f, 1e-3f);
    EXPECT_NEAR(grid[3].width, 83.0f, 1e-3f);
    EXPECT_NEAR(grid[1].x, 87.0f, 1e-3f);
    EXPECT_NEAR(grid[2].x, 0.0f, 1e-3f);

    auto const column = entity_menu::layoutFilterChips(widths, 90.0f, 4.0f);
    ASSERT_EQ(column.size(), 4u);
    EXPECT_EQ(column[3].row, 3);
    EXPECT_NEAR(column[3].x, 0.0f, 1e-3f);
    EXPECT_NEAR(column[3].width, 90.0f, 1e-3f);

    std::array<float, 6> const six{30.0f, 30.0f, 30.0f, 30.0f, 30.0f, 30.0f};
    auto const                 sixLayout = entity_menu::layoutFilterChips(six, 110.0f, 4.0f);
    ASSERT_EQ(sixLayout.size(), 6u);
    EXPECT_EQ(sixLayout[2].row, 0);
    EXPECT_EQ(sixLayout[3].row, 1);
    EXPECT_EQ(sixLayout[5].row, 1);

    EXPECT_TRUE(entity_menu::layoutFilterChips(std::span<float const>{}, 100.0f, 4.0f).empty());
}

TEST(EntityMenuModelTest, LaysOutWeatherSegmentRowOrFallsBackToGrid) {
    std::array<float, 6> const labels{24.0f, 12.0f, 12.0f, 12.0f, 12.0f, 12.0f};
    // 84 of text plus 6 x 12 of padding and 5 x 2 of gaps needs 166.
    auto const row = entity_menu::segmentRowOrGrid(labels, 12.0f, 2.0f, 200.0f, 300.0f);
    ASSERT_EQ(row.widths.size(), 6u);
    EXPECT_EQ(row.gridColumns, 0);
    EXPECT_NEAR(row.widths[0], 41.6667f, 1e-2f);
    EXPECT_NEAR(row.widths[5], 29.6667f, 1e-2f);

    auto const exact = entity_menu::segmentRowOrGrid(labels, 12.0f, 2.0f, 166.0f, 300.0f);
    EXPECT_EQ(exact.widths.size(), 6u);

    auto const two = entity_menu::segmentRowOrGrid(labels, 12.0f, 2.0f, 160.0f, 200.0f);
    EXPECT_TRUE(two.widths.empty());
    EXPECT_EQ(two.gridColumns, 2);

    auto const three = entity_menu::segmentRowOrGrid(labels, 12.0f, 2.0f, 160.0f, 150.0f);
    EXPECT_TRUE(three.widths.empty());
    EXPECT_EQ(three.gridColumns, 3);
}

TEST(EntityMenuModelTest, SplitsRowLabelSuffixesAndCountsVisibleTags) {
    auto const trader =
        entity_menu::splitRowLabel(entity_menu::entityRowLabel("wandering_trader", "entity:-1288490188801"));
    EXPECT_EQ(trader.name, "wandering_trader");
    EXPECT_EQ(trader.suffix, " #8801");

    auto const player = entity_menu::splitRowLabel("wo555");
    EXPECT_EQ(player.name, "wo555");
    EXPECT_TRUE(player.suffix.empty());
    EXPECT_TRUE(entity_menu::splitRowLabel("odd #").suffix.empty());
    EXPECT_TRUE(entity_menu::splitRowLabel("tag #12a").suffix.empty());

    std::array<float, 2> const tags{30.0f, 20.0f};
    EXPECT_EQ(entity_menu::rowTagsShown(200.0f, 50.0f, 40.0f, tags), 2u);
    // 80 left: the name keeps 40, so only the first tag fits.
    EXPECT_EQ(entity_menu::rowTagsShown(80.0f, 50.0f, 40.0f, tags), 1u);
    EXPECT_EQ(entity_menu::rowTagsShown(60.0f, 50.0f, 40.0f, tags), 0u);
    // A short name only reserves its own width.
    EXPECT_EQ(entity_menu::rowTagsShown(60.0f, 10.0f, 40.0f, tags), 2u);
}

TEST(EntityMenuModelTest, DistributesFlowItemsEvenlyAcrossLines) {
    std::array<float, 6> const cells{20.0f, 20.0f, 20.0f, 20.0f, 20.0f, 20.0f};
    // Five fit on the first line; balancing puts three on each.
    auto const             lines = entity_menu::balancedFlowLines(cells, 4.0f, 116.0f);
    std::vector<int> const expected{0, 0, 0, 1, 1, 1};
    EXPECT_EQ(lines, expected);
    EXPECT_EQ(entity_menu::balancedFlowLines(cells, 4.0f, 200.0f), std::vector<int>(6, 0));
    EXPECT_TRUE(entity_menu::balancedFlowLines(std::span<float const>{}, 4.0f, 100.0f).empty());
}

} // namespace
} // namespace playback
