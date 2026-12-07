#include "playback/editor/ui/CompositionGuides.h"

#include <cmath>
#include <cstdlib>
#include <iostream>

namespace {

using namespace playback::editor::ui::guides;

int gFailureCount = 0;

void check(bool condition, char const* expr, int line) {
    if (condition) return;
    std::cerr << "FAIL line " << line << ": " << expr << '\n';
    ++gFailureCount;
}

#define CHECK(cond) check((cond), #cond, __LINE__)

bool near(float a, float b) { return std::abs(a - b) <= 1e-3f; }

bool boxNear(Box const& box, float x0, float y0, float x1, float y1) {
    return near(box.min.x, x0) && near(box.min.y, y0) && near(box.max.x, x1) && near(box.max.y, y1);
}

void testFitAspectLetterboxAndPillarbox() {
    // A 16:9 frame in a tall area sits in a letterbox.
    Box const tall{
        {0.0f,   0.0f  },
        {320.0f, 400.0f}
    };
    CHECK(boxNear(fitAspect(tall, 16.0f / 9.0f), 0.0f, 110.0f, 320.0f, 290.0f));
    // A 1:1 frame in a wide area sits in a pillarbox, offset by the area origin.
    Box const wide{
        {100.0f, 50.0f },
        {500.0f, 250.0f}
    };
    CHECK(boxNear(fitAspect(wide, 1.0f), 200.0f, 50.0f, 400.0f, 250.0f));
    // A matching aspect fills the area exactly.
    CHECK(boxNear(fitAspect(wide, 2.0f), 100.0f, 50.0f, 500.0f, 250.0f));
}

void testNothingEnabled() {
    Box const frame{
        {0.0f,   0.0f  },
        {300.0f, 150.0f}
    };
    auto const geometry = buildGuides(frame, {});
    CHECK(geometry.lines.empty());
    CHECK(geometry.frames.empty());
    CHECK(!GuideSet{}.any());
    CHECK(buildGuides(Box{}, {true, true, true}).lines.empty());
}

void testThirdsInLetterboxedFrame() {
    Box const area{
        {0.0f,   0.0f  },
        {320.0f, 400.0f}
    };
    Box const  frame    = fitAspect(area, 16.0f / 9.0f);
    auto const geometry = buildGuides(frame, {.thirds = true});
    CHECK(geometry.lines.size() == 4);
    CHECK(geometry.frames.empty());
    if (geometry.lines.size() != 4) return;
    // Verticals span the frame height, not the letterbox bars.
    CHECK(near(geometry.lines[0].a.x, 320.0f / 3.0f));
    CHECK(near(geometry.lines[0].a.y, 110.0f));
    CHECK(near(geometry.lines[0].b.y, 290.0f));
    CHECK(near(geometry.lines[1].a.y, 110.0f + 60.0f));
    CHECK(near(geometry.lines[1].a.x, 0.0f));
    CHECK(near(geometry.lines[1].b.x, 320.0f));
    CHECK(near(geometry.lines[2].a.x, 640.0f / 3.0f));
    CHECK(near(geometry.lines[3].a.y, 110.0f + 120.0f));
}

void testCentreCrossInPillarboxedFrame() {
    Box const area{
        {100.0f, 50.0f },
        {500.0f, 250.0f}
    };
    Box const  frame    = fitAspect(area, 1.0f);
    auto const geometry = buildGuides(frame, {.centre = true});
    CHECK(geometry.lines.size() == 2);
    if (geometry.lines.size() != 2) return;
    float const arm = 200.0f * kCentreArm;
    CHECK(near(geometry.lines[0].a.x, 300.0f - arm));
    CHECK(near(geometry.lines[0].b.x, 300.0f + arm));
    CHECK(near(geometry.lines[0].a.y, 150.0f));
    CHECK(near(geometry.lines[1].a.x, 300.0f));
    CHECK(near(geometry.lines[1].a.y, 150.0f - arm));
    CHECK(near(geometry.lines[1].b.y, 150.0f + arm));
}

void testSafeFrames() {
    Box const frame{
        {10.0f,  20.0f },
        {210.0f, 120.0f}
    };
    auto const geometry = buildGuides(frame, {.safe = true});
    CHECK(geometry.lines.empty());
    CHECK(geometry.frames.size() == 2);
    if (geometry.frames.size() != 2) return;
    CHECK(boxNear(geometry.frames[0], 20.0f, 25.0f, 200.0f, 115.0f));
    CHECK(boxNear(geometry.frames[1], 30.0f, 30.0f, 190.0f, 110.0f));
}

void testAllGuidesTogether() {
    Box const frame{
        {0.0f,   0.0f },
        {160.0f, 90.0f}
    };
    auto const geometry = buildGuides(frame, {true, true, true});
    CHECK(geometry.lines.size() == 6);
    CHECK(geometry.frames.size() == 2);
    for (auto const& line : geometry.lines) {
        CHECK(line.a.x >= frame.min.x && line.b.x <= frame.max.x);
        CHECK(line.a.y >= frame.min.y && line.b.y <= frame.max.y);
    }
}

} // namespace

void runCompositionGuideTests() {
    gFailureCount = 0;
    testFitAspectLetterboxAndPillarbox();
    testNothingEnabled();
    testThirdsInLetterboxedFrame();
    testCentreCrossInPillarboxedFrame();
    testSafeFrames();
    testAllGuidesTogether();
    if (gFailureCount != 0) {
        std::cerr << gFailureCount << " composition guide test(s) failed\n";
        std::exit(1);
    }
}
