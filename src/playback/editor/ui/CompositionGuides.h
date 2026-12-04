#pragma once

#include <algorithm>
#include <vector>

// Composition guide geometry for the preview, kept free of ImGui so it can be unit-tested.
namespace playback::editor::ui::guides {

struct Point {
    float x{};
    float y{};
};

struct Box {
    Point min;
    Point max;

    [[nodiscard]] float width() const { return max.x - min.x; }
    [[nodiscard]] float height() const { return max.y - min.y; }
};

struct Segment {
    Point a;
    Point b;
};

struct GuideSet {
    bool thirds{};
    bool centre{};
    bool safe{};

    [[nodiscard]] bool any() const { return thirds || centre || safe; }
    bool               operator==(GuideSet const&) const = default;
};

struct GuideGeometry {
    std::vector<Segment> lines;
    std::vector<Box>     frames;
};

constexpr float kActionSafe = 0.90f;
constexpr float kTitleSafe  = 0.80f;
// Half length of each centre cross arm, as a share of the frame's shorter side.
constexpr float kCentreArm = 0.04f;

// The largest box of `aspect` (width / height) centred in `area`: letterboxed or pillarboxed.
[[nodiscard]] inline Box fitAspect(Box const& area, float aspect) {
    aspect                 = std::max(0.1f, aspect);
    float const areaW      = std::max(0.0f, area.width());
    float const areaH      = std::max(0.0f, area.height());
    float const areaAspect = areaW / std::max(1.0f, areaH);
    float const w          = areaAspect > aspect ? areaH * aspect : areaW;
    float const h          = areaAspect > aspect ? areaH : areaW / aspect;
    Point const origin{area.min.x + (areaW - w) * 0.5f, area.min.y + (areaH - h) * 0.5f};
    return {
        origin,
        {origin.x + w, origin.y + h}
    };
}

// A box `fraction` of the frame's size on each axis, sharing its centre.
[[nodiscard]] inline Box insetBox(Box const& frame, float fraction) {
    float const dx = frame.width() * (1.0f - fraction) * 0.5f;
    float const dy = frame.height() * (1.0f - fraction) * 0.5f;
    return {
        {frame.min.x + dx, frame.min.y + dy},
        {frame.max.x - dx, frame.max.y - dy}
    };
}

// Lines and rectangles for the enabled guides, all inside `frame` (the export aspect area of the preview).
[[nodiscard]] inline GuideGeometry buildGuides(Box const& frame, GuideSet const& set) {
    GuideGeometry out;
    if (frame.width() <= 0.0f || frame.height() <= 0.0f) return out;
    if (set.thirds) {
        for (float const t : {1.0f / 3.0f, 2.0f / 3.0f}) {
            float const x = frame.min.x + frame.width() * t;
            float const y = frame.min.y + frame.height() * t;
            out.lines.push_back({
                {x, frame.min.y},
                {x, frame.max.y}
            });
            out.lines.push_back({
                {frame.min.x, y},
                {frame.max.x, y}
            });
        }
    }
    if (set.centre) {
        Point const c{(frame.min.x + frame.max.x) * 0.5f, (frame.min.y + frame.max.y) * 0.5f};
        float const arm = std::min(frame.width(), frame.height()) * kCentreArm;
        out.lines.push_back({
            {c.x - arm, c.y},
            {c.x + arm, c.y}
        });
        out.lines.push_back({
            {c.x, c.y - arm},
            {c.x, c.y + arm}
        });
    }
    if (set.safe) {
        out.frames.push_back(insetBox(frame, kActionSafe));
        out.frames.push_back(insetBox(frame, kTitleSafe));
    }
    return out;
}

} // namespace playback::editor::ui::guides
