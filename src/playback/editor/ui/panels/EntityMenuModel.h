#pragma once

#include "playback/keyframe/CameraFollowMath.h"

#include <glm/mat4x4.hpp>
#include <glm/matrix.hpp>
#include <glm/vec4.hpp>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

// Pure parts of the preview's right-click menu: screen-to-world rays, coordinate text and which items are enabled.
namespace playback::editor::ui::entity_menu {

using Vec3 = state::editing::model::Vec3;

// Screen point inside a video rectangle to normalised device coordinates (y up).
[[nodiscard]] inline std::pair<double, double>
screenToNdc(float mouseX, float mouseY, float rectMinX, float rectMinY, float rectWidth, float rectHeight) noexcept {
    double const w = rectWidth > 0.0f ? rectWidth : 1.0f;
    double const h = rectHeight > 0.0f ? rectHeight : 1.0f;
    return {(mouseX - rectMinX) / w * 2.0 - 1.0, 1.0 - (mouseY - rectMinY) / h * 2.0};
}

// World-space direction through an NDC point, pointing away from the camera. Two points on the pixel's line are
// un-projected; the one with the larger clip w is the farther one, which works for both normal and reversed depth.
[[nodiscard]] inline std::optional<Vec3>
unprojectDirection(::glm::dmat4 const& viewProjection, double ndcX, double ndcY) noexcept {
    ::glm::dmat4 const inverse = ::glm::inverse(viewProjection);
    auto const         point   = [&](double depth) -> std::optional<::glm::dvec4> {
        ::glm::dvec4 p = inverse * ::glm::dvec4{ndcX, ndcY, depth, 1.0};
        if (!std::isfinite(p.w) || std::abs(p.w) < 1e-12) return std::nullopt;
        p /= p.w;
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) return std::nullopt;
        return p;
    };
    auto const a = point(0.25);
    auto const b = point(0.75);
    if (!a || !b) return std::nullopt;
    double const wa = (viewProjection * *a).w;
    double const wb = (viewProjection * *b).w;
    ::glm::dvec3 dir{b->x - a->x, b->y - a->y, b->z - a->z};
    if (wb < wa) dir = -dir;
    double const length = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
    if (!std::isfinite(length) || length < 1e-12) return std::nullopt;
    dir /= length;
    return Vec3{static_cast<float>(dir.x), static_cast<float>(dir.y), static_cast<float>(dir.z)};
}

// Camera position of a perspective view-projection in its own space: the point where clip x, y and w are all zero.
[[nodiscard]] inline std::optional<Vec3> eyeFromViewProjection(::glm::dmat4 const& viewProjection) noexcept {
    constexpr int rows[3]{0, 1, 3};
    ::glm::dmat3  system{0.0};
    ::glm::dvec3  rhs{0.0};
    for (int i = 0; i < 3; ++i) {
        for (int column = 0; column < 3; ++column) system[column][i] = viewProjection[column][rows[i]];
        rhs[i] = -viewProjection[3][rows[i]];
    }
    double const determinant = ::glm::determinant(system);
    if (!std::isfinite(determinant) || std::abs(determinant) < 1e-12) return std::nullopt;
    ::glm::dvec3 const eye = ::glm::inverse(system) * rhs;
    if (!std::isfinite(eye.x) || !std::isfinite(eye.y) || !std::isfinite(eye.z)) return std::nullopt;
    return Vec3{static_cast<float>(eye.x), static_cast<float>(eye.y), static_cast<float>(eye.z)};
}

// Pose of a perspective view-projection: eye, the facing through the screen centre, and the vertical FOV.
[[nodiscard]] inline std::optional<keyframe::CameraRenderState>
poseFromViewProjection(::glm::dmat4 const& viewProjection) noexcept {
    auto const eye     = eyeFromViewProjection(viewProjection);
    auto const forward = unprojectDirection(viewProjection, 0.0, 0.0);
    if (!eye || !forward) return std::nullopt;
    // A rigid view keeps the clip-y row at the projection's y scale.
    double const yScale = std::hypot(viewProjection[0][1], viewProjection[1][1], viewProjection[2][1]);
    if (!std::isfinite(yScale) || yScale <= 1e-6) return std::nullopt;
    constexpr double degrees = 180.0 / 3.14159265358979323846;
    return keyframe::CameraRenderState{
        eye->x,
        eye->y,
        eye->z,
        static_cast<float>(std::atan2(-forward->x, forward->z) * degrees),
        static_cast<float>(std::asin(std::clamp(-static_cast<double>(forward->y), -1.0, 1.0)) * degrees),
        0.0f,
        static_cast<float>(2.0 * std::atan(1.0 / yScale) * degrees),
    };
}

// Command-ready block coordinates: "x y z".
[[nodiscard]] inline std::string formatBlockCoords(int x, int y, int z) {
    return std::to_string(x) + " " + std::to_string(y) + " " + std::to_string(z);
}

// Camera coordinates with one decimal: "x.x y.y z.z".
[[nodiscard]] inline std::string formatCameraCoords(float x, float y, float z) {
    char buffer[96];
    std::snprintf(buffer, sizeof(buffer), "%.1f %.1f %.1f", x, y, z);
    return buffer;
}

// What the copy item of an entity copies.
enum class CopyIdKind { PlayerUuid, EntityId, None };

struct CopyIdChoice {
    CopyIdKind       kind{CopyIdKind::None};
    std::string      text;
    std::string_view reasonKey; // set when kind is None
};

// `choice` is the follow choice: empty for the recorder, a player's UUID, or "entity:<rawId>". `recorderUuid` is the
// recorder's UUID when the session knows it.
[[nodiscard]] inline CopyIdChoice
resolveCopyId(std::string_view choice, bool player, std::optional<std::string> const& recorderUuid) {
    constexpr std::string_view prefix = "entity:";
    if (choice.empty()) {
        if (recorderUuid && !recorderUuid->empty()) return {CopyIdKind::PlayerUuid, *recorderUuid, {}};
        return {CopyIdKind::None, {}, "playback.refactorEditor.viewport.whyUuidUnknown"};
    }
    if (choice.starts_with(prefix)) {
        std::string_view const id      = choice.substr(prefix.size());
        bool const             numeric = !id.empty() && id.find_first_not_of("-0123456789") == std::string_view::npos;
        if (numeric) return {CopyIdKind::EntityId, std::string{id}, {}};
        return {CopyIdKind::None, {}, "playback.refactorEditor.viewport.whyOnlyPlayersHaveUuid"};
    }
    if (player) return {CopyIdKind::PlayerUuid, std::string{choice}, {}};
    return {CopyIdKind::None, {}, "playback.refactorEditor.viewport.whyOnlyPlayersHaveUuid"};
}

struct ItemState {
    bool             enabled{true};
    std::string_view reasonKey; // lang key shown as the tooltip of a disabled item
};

// Selected keyframes an entity item would change.
struct KeyframeTarget {
    std::size_t count{};
    bool        anyUnlocked{};
};

[[nodiscard]] inline ItemState followState(bool exporting) {
    if (exporting) return {false, "playback.refactorEditor.timeline.whyExporting"};
    return {};
}

[[nodiscard]] inline ItemState setSubjectState(KeyframeTarget const& person, bool exporting) {
    if (exporting) return {false, "playback.refactorEditor.timeline.whyExporting"};
    if (person.count == 0) return {false, "playback.refactorEditor.viewport.whyNeedPersonKeyframe"};
    if (!person.anyUnlocked) return {false, "playback.refactorEditor.timeline.whyTrackLocked"};
    return {};
}

[[nodiscard]] inline ItemState lookAtState(KeyframeTarget const& free, bool exporting) {
    if (exporting) return {false, "playback.refactorEditor.timeline.whyExporting"};
    if (free.count == 0) return {false, "playback.refactorEditor.viewport.whyNeedFreeKeyframe"};
    if (!free.anyUnlocked) return {false, "playback.refactorEditor.timeline.whyTrackLocked"};
    return {};
}

[[nodiscard]] inline ItemState hideState(bool exporting) {
    if (exporting) return {false, "playback.refactorEditor.timeline.whyExporting"};
    return {};
}

[[nodiscard]] inline ItemState copyIdState(CopyIdChoice const& id) {
    if (id.kind == CopyIdKind::None) return {false, id.reasonKey};
    return {};
}

// Width left for a row's name between its left edge and the buttons once its tags are placed.
[[nodiscard]] inline float rowLabelWidth(float textLeft, float textRight, float tagsWidth) noexcept {
    return std::max(0.0f, textRight - textLeft - tagsWidth);
}

// Row buttons on the world page: an absent entity has no pose to follow or move to.
[[nodiscard]] inline ItemState rowButtonState(bool present, bool exporting) {
    if (exporting) return {false, "playback.refactorEditor.timeline.whyExporting"};
    if (!present) return {false, "playback.refactorEditor.world.whyAbsent"};
    return {};
}

} // namespace playback::editor::ui::entity_menu
