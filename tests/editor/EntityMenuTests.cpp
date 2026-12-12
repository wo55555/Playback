#include "playback/editor/ui/panels/EntityMenuModel.h"

#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace {

using namespace playback::editor::ui::entity_menu;
using playback::keyframe::CameraRenderState;

int gFailureCount = 0;

void check(bool condition, char const* expr, int line) {
    if (condition) return;
    std::cerr << "FAIL line " << line << ": " << expr << '\n';
    ++gFailureCount;
}

#define CHECK(cond) check((cond), #cond, __LINE__)

bool near(float a, float b, float eps = 1e-3f) { return std::abs(a - b) <= eps; }

bool sameDirection(Vec3 const& a, ::glm::dvec3 b) {
    b = ::glm::normalize(b);
    return near(a.x, static_cast<float>(b.x)) && near(a.y, static_cast<float>(b.y))
        && near(a.z, static_cast<float>(b.z));
}

void testScreenToNdc() {
    auto const [cx, cy] = screenToNdc(150.0f, 100.0f, 100.0f, 50.0f, 100.0f, 100.0f);
    CHECK(std::abs(cx) < 1e-9 && std::abs(cy) < 1e-9);
    auto const [lx, ty] = screenToNdc(100.0f, 50.0f, 100.0f, 50.0f, 100.0f, 100.0f);
    CHECK(lx == -1.0 && ty == 1.0);
    auto const [rx, by] = screenToNdc(200.0f, 150.0f, 100.0f, 50.0f, 100.0f, 100.0f);
    CHECK(rx == 1.0 && by == -1.0);
}

void testUnprojectRoundTrip() {
    ::glm::dvec3 const eye{10.0, 70.0, -5.0};
    ::glm::dvec3 const centre{14.0, 66.0, 3.0};
    ::glm::dmat4 const view = ::glm::lookAt(eye, centre, ::glm::dvec3{0.0, 1.0, 0.0});
    ::glm::dmat4 const proj = ::glm::perspective(::glm::radians(70.0), 16.0 / 9.0, 0.05, 1000.0);
    ::glm::dmat4 const vp   = proj * view;

    auto const forward = unprojectDirection(vp, 0.0, 0.0);
    CHECK(forward && sameDirection(*forward, centre - eye));

    // A world point projected to the screen and back gives the ray through it.
    ::glm::dvec3 const point{3.0, 72.0, 20.0};
    ::glm::dvec4 const clip = vp * ::glm::dvec4{point, 1.0};
    auto const         dir  = unprojectDirection(vp, clip.x / clip.w, clip.y / clip.w);
    CHECK(dir && sameDirection(*dir, point - eye));

    // Reversed depth (far plane at 0) must still point away from the camera.
    ::glm::dmat4 reverse{1.0};
    reverse[2][2]                = -1.0;
    reverse[3][2]                = 1.0;
    auto const reversedDirection = unprojectDirection(reverse * vp, clip.x / clip.w, clip.y / clip.w);
    CHECK(reversedDirection && sameDirection(*reversedDirection, point - eye));

    CHECK(!unprojectDirection(::glm::dmat4{0.0}, 0.0, 0.0));

    auto const vpEye = eyeFromViewProjection(vp);
    CHECK(vpEye && near(vpEye->x, 10.0f) && near(vpEye->y, 70.0f) && near(vpEye->z, -5.0f));
    CHECK(!eyeFromViewProjection(::glm::dmat4{0.0}));

    // The view looks along (4, -4, 8) with a 70 degree vertical FOV.
    auto const pose = poseFromViewProjection(vp);
    CHECK(pose && near(pose->x, 10.0f) && near(pose->y, 70.0f) && near(pose->z, -5.0f));
    CHECK(pose && near(pose->yaw, static_cast<float>(std::atan2(-4.0, 8.0) * 180.0 / 3.14159265358979323846), 0.01f));
    CHECK(
        pose
        && near(
            pose->pitch,
            static_cast<float>(std::asin(4.0 / std::sqrt(96.0)) * 180.0 / 3.14159265358979323846),
            0.01f
        )
    );
    CHECK(pose && near(pose->fov, 70.0f, 0.01f));
    CHECK(!poseFromViewProjection(::glm::dmat4{0.0}));

    ::glm::mat4 const wideProj = ::glm::perspective(::glm::radians(96.68f), 16.0f / 9.0f, 0.05f, 4096.0f);
    auto const        wideFov  = fovYFromProjection(wideProj);
    CHECK(wideFov && near(*wideFov, 96.68f, 0.01f));
    CHECK(!fovYFromProjection(::glm::ortho(-1.0f, 1.0f, -1.0f, 1.0f, 0.1f, 100.0f)));
    CHECK(!fovYFromProjection(::glm::mat4{0.0f}));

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
        auto const         ray   = unprojectDirection(game, at.x / at.w, at.y / at.w);
        CHECK(ray && sameDirection(*ray, stone - gameEye));
        // World-space matrices give the world eye, camera-relative ones the origin.
        auto const         eye      = eyeFromViewProjection(game);
        ::glm::dvec3 const expected = relative ? ::glm::dvec3{0.0} : gameEye;
        CHECK(
            eye && near(eye->x, static_cast<float>(expected.x), 0.02f)
            && near(eye->y, static_cast<float>(expected.y), 0.02f)
            && near(eye->z, static_cast<float>(expected.z), 0.02f)
        );
    }
}

void testCoordinateText() {
    CHECK(formatBlockCoords(-12, 64, 305) == "-12 64 305");
    CHECK(
        formatCameraCoords(1.25f, -64.0f, 0.04f) == "1.2 -64.0 0.0"
        || formatCameraCoords(1.25f, -64.0f, 0.04f) == "1.3 -64.0 0.0"
    );
    CHECK(
        formatCameraCoords(10.5f, 70.0f, -3.75f) == "10.5 70.0 -3.8"
        || formatCameraCoords(10.5f, 70.0f, -3.75f) == "10.5 70.0 -3.7"
    );
}

void testTeleportPlacement() {
    CameraRenderState const facingZ{10.0f, 64.0f, 10.0f, 0.0f, 30.0f, 0.0f, 70.0f};
    auto const              placed = playback::keyframe::placeBesideEntity(facingZ);
    CHECK(near(placed.x, 10.0f) && near(placed.y, 65.0f) && near(placed.z, 7.0f));
    CHECK(near(placed.yaw, 0.0f));
    CHECK(near(placed.pitch, std::atan2(1.0f, 3.0f) * playback::keyframe::kRadToDeg));

    CameraRenderState const facingNegX{0.0f, 0.0f, 0.0f, 90.0f, 0.0f, 0.0f, 70.0f};
    auto const              side = playback::keyframe::placeBesideEntity(facingNegX, 2.0f, 0.0f);
    CHECK(near(side.x, 2.0f) && near(side.y, 0.0f) && near(side.z, 0.0f));
    CHECK(near(side.yaw, 90.0f) && near(side.pitch, 0.0f));

    // A clipped position is re-aimed at the eye; a position on the eye keeps the fallback angles.
    auto const pulled = playback::keyframe::cameraAimedAt({10.0f, 65.0f, 9.0f}, {10.0f, 64.0f, 10.0f}, placed);
    CHECK(near(pulled.yaw, 0.0f) && near(pulled.pitch, 45.0f));
    auto const same = playback::keyframe::cameraAimedAt({10.0f, 64.0f, 10.0f}, {10.0f, 64.0f, 10.0f}, placed);
    CHECK(near(same.yaw, placed.yaw) && near(same.pitch, placed.pitch));
}

void testCopyId() {
    auto const player = resolveCopyId("8d3a-uuid", true, std::nullopt);
    CHECK(player.kind == CopyIdKind::PlayerUuid && player.text == "8d3a-uuid");
    auto const recorder = resolveCopyId("", true, std::string{"rec-uuid"});
    CHECK(recorder.kind == CopyIdKind::PlayerUuid && recorder.text == "rec-uuid");
    auto const unknownRecorder = resolveCopyId("", true, std::nullopt);
    CHECK(unknownRecorder.kind == CopyIdKind::None && !copyIdState(unknownRecorder).enabled);
    CHECK(unknownRecorder.reasonKey == "playback.refactorEditor.viewport.whyUuidUnknown");
    auto const mob = resolveCopyId("entity:-4294967291", false, std::nullopt);
    CHECK(mob.kind == CopyIdKind::EntityId && mob.text == "-4294967291" && copyIdState(mob).enabled);
    auto const broken = resolveCopyId("entity:", false, std::nullopt);
    CHECK(broken.kind == CopyIdKind::None);
    CHECK(broken.reasonKey == "playback.refactorEditor.viewport.whyOnlyPlayersHaveUuid");
}

void testItemStates() {
    CHECK(followState(false).enabled);
    CHECK(!followState(true).enabled && followState(true).reasonKey == "playback.refactorEditor.timeline.whyExporting");

    CHECK(!setSubjectState({0, false}, false).enabled);
    CHECK(setSubjectState({0, false}, false).reasonKey == "playback.refactorEditor.viewport.whyNeedPersonKeyframe");
    CHECK(setSubjectState({2, false}, false).reasonKey == "playback.refactorEditor.timeline.whyTrackLocked");
    CHECK(setSubjectState({1, true}, false).enabled);
    CHECK(!setSubjectState({1, true}, true).enabled);

    CHECK(lookAtState({0, false}, false).reasonKey == "playback.refactorEditor.viewport.whyNeedFreeKeyframe");
    CHECK(lookAtState({3, true}, false).enabled);
    CHECK(!lookAtState({3, false}, false).enabled);

    CHECK(hideState(false).enabled && !hideState(true).enabled);

    CHECK(rowButtonState(true, false).enabled);
    CHECK(!rowButtonState(false, false).enabled);
    CHECK(rowButtonState(false, false).reasonKey == "playback.refactorEditor.world.whyAbsent");
    CHECK(rowLabelWidth(10.0f, 100.0f, 30.0f) == 60.0f);
    CHECK(rowLabelWidth(10.0f, 30.0f, 30.0f) == 0.0f);
    CHECK(rowButtonState(true, true).reasonKey == "playback.refactorEditor.timeline.whyExporting");
}

void testWorldRowLabels() {
    CHECK(entityShortId("entity:12348015") == "8015");
    CHECK(entityShortId("entity:-12348015") == "8015");
    CHECK(entityShortId("entity:42") == "42");
    CHECK(entityShortId("entity:10005") == "0005");
    CHECK(entityShortId("entity:abc").empty());
    CHECK(entityShortId("entity:-").empty());
    CHECK(entityShortId("").empty());
    CHECK(entityShortId("0f8e-uuid").empty());

    CHECK(entityRowLabel("cow", "entity:-77778015") == "cow #8015");
    CHECK(entityRowLabel("Steve", "0f8e-uuid") == "Steve");
    CHECK(entityRowLabel("wo555", "") == "wo555");

    CHECK(entityRowMatches("cow #8015", "entity:-77778015", ""));
    CHECK(entityRowMatches("cow #8015", "entity:-77778015", "co"));
    CHECK(entityRowMatches("cow #8015", "entity:-77778015", "7777"));
    CHECK(entityRowMatches("cow #8015", "entity:-77778015", "#7777"));
    CHECK(!entityRowMatches("cow #8015", "entity:-77778015", "9999"));
    CHECK(!entityRowMatches("steve", "0f8e-uuid", "#"));
    CHECK(!entityRowMatches("steve", "0f8e-uuid", "0f8"));
}

void testWorldRowOrder() {
    using K = WorldEntityKind;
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
        return worldEntityRowBefore(a.kind, a.recorder, a.present, b.kind, b.recorder, b.present);
    });
    std::vector<int> ids;
    for (auto const& row : rows) ids.push_back(row.id);
    CHECK((ids == std::vector<int>{6, 3, 9, 8, 1, 7, 4, 5, 2}));
}

void testFilterChipLayout() {
    std::array<float, 4> const widths{50.0f, 40.0f, 40.0f, 45.0f};
    auto const                 one = layoutFilterChips(widths, 200.0f, 4.0f);
    CHECK(one[0].row == 0 && one[3].row == 0);
    CHECK(near(one[0].x, 0.0f) && near(one[1].x, 54.0f) && near(one[3].x, 142.0f) && near(one[3].width, 45.0f));

    // 3 + 1 would leave one chip alone, so the grid is 2 x 2 with equal widths.
    auto const grid = layoutFilterChips(widths, 170.0f, 4.0f);
    CHECK(grid[0].row == 0 && grid[1].row == 0 && grid[2].row == 1 && grid[3].row == 1);
    CHECK(near(grid[0].width, 83.0f) && near(grid[3].width, 83.0f) && near(grid[1].x, 87.0f) && near(grid[2].x, 0.0f));

    auto const column = layoutFilterChips(widths, 90.0f, 4.0f);
    CHECK(column[3].row == 3 && near(column[3].x, 0.0f) && near(column[3].width, 90.0f));

    std::array<float, 6> const six{30.0f, 30.0f, 30.0f, 30.0f, 30.0f, 30.0f};
    auto const                 sixLayout = layoutFilterChips(six, 110.0f, 4.0f);
    CHECK(sixLayout[2].row == 0 && sixLayout[3].row == 1 && sixLayout[5].row == 1);

    CHECK(layoutFilterChips(std::span<float const>{}, 100.0f, 4.0f).empty());
}

void testRowLabelParts() {
    auto const trader = splitRowLabel(entityRowLabel("wandering_trader", "entity:-1288490188801"));
    CHECK(trader.name == "wandering_trader" && trader.suffix == " #8801");
    auto const player = splitRowLabel("wo555");
    CHECK(player.name == "wo555" && player.suffix.empty());
    CHECK(splitRowLabel("odd #").suffix.empty());
    CHECK(splitRowLabel("tag #12a").suffix.empty());

    std::array<float, 2> const tags{30.0f, 20.0f};
    CHECK(rowTagsShown(200.0f, 50.0f, 40.0f, tags) == 2);
    // 80 left: the name keeps 40, so only the first tag fits.
    CHECK(rowTagsShown(80.0f, 50.0f, 40.0f, tags) == 1);
    CHECK(rowTagsShown(60.0f, 50.0f, 40.0f, tags) == 0);
    // A short name only reserves its own width.
    CHECK(rowTagsShown(60.0f, 10.0f, 40.0f, tags) == 2);
}

void testBalancedFlowLines() {
    std::array<float, 6> const cells{20.0f, 20.0f, 20.0f, 20.0f, 20.0f, 20.0f};
    // Five fit on the first line; balancing puts three on each.
    auto const lines = balancedFlowLines(cells, 4.0f, 116.0f);
    CHECK((lines == std::vector<int>{0, 0, 0, 1, 1, 1}));
    CHECK((balancedFlowLines(cells, 4.0f, 200.0f) == std::vector<int>(6, 0)));
    CHECK(balancedFlowLines(std::span<float const>{}, 4.0f, 100.0f).empty());
}

void testWeatherRowLayout() {
    std::array<float, 6> const labels{24.0f, 12.0f, 12.0f, 12.0f, 12.0f, 12.0f};
    // 84 of text plus 6 x 12 of padding and 5 x 2 of gaps needs 166.
    auto const row = segmentRowOrGrid(labels, 12.0f, 2.0f, 200.0f, 300.0f);
    CHECK(row.widths.size() == 6 && row.gridColumns == 0);
    CHECK(near(row.widths[0], 41.6667f, 1e-2f) && near(row.widths[5], 29.6667f, 1e-2f));

    auto const exact = segmentRowOrGrid(labels, 12.0f, 2.0f, 166.0f, 300.0f);
    CHECK(exact.widths.size() == 6);

    auto const two = segmentRowOrGrid(labels, 12.0f, 2.0f, 160.0f, 200.0f);
    CHECK(two.widths.empty() && two.gridColumns == 2);
    auto const three = segmentRowOrGrid(labels, 12.0f, 2.0f, 160.0f, 150.0f);
    CHECK(three.widths.empty() && three.gridColumns == 3);
}

} // namespace

void runEntityMenuTests() {
    gFailureCount = 0;
    testScreenToNdc();
    testUnprojectRoundTrip();
    testCoordinateText();
    testTeleportPlacement();
    testCopyId();
    testItemStates();
    testWorldRowLabels();
    testWorldRowOrder();
    testFilterChipLayout();
    testWeatherRowLayout();
    testRowLabelParts();
    testBalancedFlowLines();
    if (gFailureCount != 0) {
        std::cerr << gFailureCount << " EntityMenu test(s) failed\n";
        std::exit(EXIT_FAILURE);
    }
}
