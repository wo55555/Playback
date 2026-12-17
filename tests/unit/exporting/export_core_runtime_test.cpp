#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/EncoderDetection.h"
#include "playback/exporting/ExportNaming.h"
#include "playback/exporting/ExportPlanCompiler.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/exporting/FrameWorkerPool.h"
#include "playback/exporting/TransparentBackground.h"
#include "playback/ports/PlatformHost.h"
#include "playback/state/editing/models/EditorStateExt.h"
#include "playback/visuals/FramePixelBufferPool.h"
#include "playback/visuals/FrameTap.h"
#include "playback/visuals/ReplayWorldEnvState.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <semaphore>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "testing/fakes/fake_platform_host.h"
#include "testing/test_framework.h"

namespace playback::exporting {
namespace {

std::filesystem::path androidTestExportRoot() {
#ifdef _WIN32
    return std::filesystem::path("D:\\") / "android" / "data" / "exports";
#else
    return std::filesystem::path("/android/data/exports");
#endif
}

EncoderCapabilities softwareH264Capabilities() {
    EncoderCapabilities caps;
    caps.encoders.insert("libx264");
    caps.encoders.insert("png");
    return caps;
}

std::optional<EncoderCapabilities> probeDetectedSoftwareH264() { return softwareH264Capabilities(); }

EncoderCapabilities probeOrSoftwareH264() { return softwareH264Capabilities(); }

class EncoderProbeGuard {
public:
    EncoderProbeGuard(DetectedEncoderCapabilitiesFn detectedFn, EncoderCapabilitiesOrSoftwareFn orSoftwareFn) noexcept {
        setEncoderDetectionProbes(detectedFn, orSoftwareFn);
    }

    ~EncoderProbeGuard() noexcept { setEncoderDetectionProbes(nullptr, nullptr); }

    EncoderProbeGuard(EncoderProbeGuard const&)            = delete;
    EncoderProbeGuard& operator=(EncoderProbeGuard const&) = delete;
};

bool probeSolidSkySupported() noexcept { return true; }

bool probeSolidSkyUnsupported() noexcept { return false; }

class SolidSkyProbeGuard {
public:
    SolidSkyProbeGuard() noexcept = default;

    ~SolidSkyProbeGuard() noexcept {
        visuals::setReplaySolidSkySupportProbe(nullptr);
        visuals::setReplaySolidSky(false, DefaultTransparentKeyColor);
        visuals::recordReplaySolidSkyEvaluation(false, visuals::ReplaySkyInactiveReason::None);
    }

    SolidSkyProbeGuard(SolidSkyProbeGuard const&)            = delete;
    SolidSkyProbeGuard& operator=(SolidSkyProbeGuard const&) = delete;
};

state::editing::model::EditorStateExt makeExportProject(bool withSpeedAndFreeze) {
    state::editing::model::EditorStateExt project;
    project.totalTicks = 40;

    state::editing::model::CameraEntity camera;
    camera.id   = "cam-1";
    camera.name = "Main";

    state::editing::model::Clip clip;
    clip.id            = "clip-1";
    clip.inTick        = 0;
    clip.outTick       = 40;
    clip.exportEnabled = true;
    camera.clips.push_back(std::move(clip));
    project.cameras.push_back(std::move(camera));

    if (withSpeedAndFreeze) {
        project.speedTrack.present       = true;
        project.speedTrack.enabled       = true;
        project.speedTrack.keysByTick[0] = state::editing::model::SpeedKeyframe{.speed = 2.0f};

        project.freezeTrack.present        = true;
        project.freezeTrack.enabled        = true;
        project.freezeTrack.keysByTick[10] = state::editing::model::FreezeKeyframe{.frozen = true};
        project.freezeTrack.keysByTick[20] = state::editing::model::FreezeKeyframe{.frozen = false};
    }
    return project;
}

TEST(FramePixelBufferPoolTest, ReusesBuffersAndRespectsCapacity) {
    visuals::FramePixelBufferPool pool;

    auto first = pool.acquire(1024);
    EXPECT_EQ(first.size(), 1024u);
    auto const*       firstPtr = first.data();
    std::size_t const firstCap = first.capacity();
    EXPECT_GE(firstCap, 1024u);
    pool.release(std::move(first));

    // Acquiring a smaller size should reuse the pooled buffer without reallocating.
    auto reused = pool.acquire(512);
    EXPECT_EQ(reused.size(), 512u);
    EXPECT_EQ(reused.data(), firstPtr);
    EXPECT_EQ(reused.capacity(), firstCap);
    pool.release(std::move(reused));

    // Releasing beyond MaxPooledBuffers (12) must drop excess buffers cleanly without leaking.
    std::vector<std::vector<std::byte>> held;
    held.reserve(14);
    for (int i = 0; i < 14; ++i) {
        held.push_back(pool.acquire(256));
    }
    for (auto& buf : held) {
        pool.release(std::move(buf));
    }
    held.clear();

    for (int i = 0; i < 14; ++i) {
        auto buf = pool.acquire(256);
        EXPECT_EQ(buf.size(), 256u);
    }
    pool.clear();
}

TEST(FrameTapTest, ArmsSubmitsCollectsAndTracksDrops) {
    visuals::FrameTap        tap;
    visuals::FrameTapSession session;

    EXPECT_EQ(tap.open(visuals::FrameTapConfig{.capacity = 0}, session), visuals::FrameTapOpenResult::InvalidConfig);
    EXPECT_EQ(
        tap.open(
            visuals::FrameTapConfig{.capacity = 2, .downsample = 1, .oneShot = false, .alphaKey = 0x00FF00u},
            session
        ),
        visuals::FrameTapOpenResult::Opened
    );
    EXPECT_TRUE(static_cast<bool>(session));

    visuals::FrameTapSession busySession;
    EXPECT_EQ(tap.open(visuals::FrameTapConfig{.capacity = 1}, busySession), visuals::FrameTapOpenResult::Busy);

    visuals::FrameTicket const invalidTicket{.frameIndex = 0, .ptsNumerator = 0, .ptsDenominator = 0};
    EXPECT_EQ(tap.tryArm(session, invalidTicket), visuals::FrameTapArmResult::InvalidTicket);

    visuals::FrameTicket const ticket{.frameIndex = 7, .ptsNumerator = 7, .ptsDenominator = 60};
    EXPECT_EQ(tap.tryArm(session, ticket), visuals::FrameTapArmResult::Armed);
    EXPECT_EQ(tap.tryArm(session, ticket), visuals::FrameTapArmResult::Busy);
    EXPECT_TRUE(tap.hasArmedCapture());
    EXPECT_TRUE(tap.requiresRenderPass());

    auto const armedStatus = tap.status(session);
    EXPECT_EQ(armedStatus.state, visuals::FrameTapState::Active);
    EXPECT_TRUE(armedStatus.armed);
    EXPECT_EQ(armedStatus.bufferedFrames, 0u);
    EXPECT_EQ(armedStatus.inFlightFrames, 0u);

    auto capture = tap.beginCapture();
    ASSERT_TRUE(capture.has_value());
    EXPECT_EQ(capture->ticket.frameIndex, 7u);
    EXPECT_FALSE(tap.hasArmedCapture());
    EXPECT_TRUE(tap.requiresRenderPass());

    auto const inFlightStatus = tap.status(session);
    EXPECT_FALSE(inFlightStatus.armed);
    EXPECT_EQ(inFlightStatus.inFlightFrames, 1u);

    auto started = tap.tryPopStarted(session);
    ASSERT_TRUE(started.has_value());
    EXPECT_EQ(started->captureId, capture->captureId);

    visuals::CapturedFrame frame;
    frame.width    = 2;
    frame.height   = 2;
    frame.rowPitch = 8;
    frame.pixels   = {std::byte{0x10}, std::byte{0x20}, std::byte{0x30}, std::byte{0xFF}};
    tap.complete(*capture, std::move(frame));

    auto const bufferedStatus = tap.status(session);
    EXPECT_EQ(bufferedStatus.bufferedFrames, 1u);
    EXPECT_EQ(bufferedStatus.inFlightFrames, 0u);

    auto collected = tap.waitPop(session, std::chrono::milliseconds(20));
    ASSERT_TRUE(collected.has_value());
    EXPECT_EQ(collected->ticket.frameIndex, 7u);
    EXPECT_EQ(collected->ticket.ptsNumerator, 7);
    EXPECT_EQ(collected->ticket.ptsDenominator, 60);
    EXPECT_EQ(collected->width, 2u);
    EXPECT_EQ(collected->height, 2u);
    ASSERT_TRUE(collected->alphaKey.has_value());
    EXPECT_EQ(*collected->alphaKey, 0x00FF00u);
    ASSERT_EQ(collected->pixels.size(), 4u);
    EXPECT_EQ(collected->pixels[0], std::byte{0x10});
    EXPECT_EQ(collected->pixels[3], std::byte{0xFF});

    visuals::FrameTapSession const wrongSession{session.id + 99};
    EXPECT_EQ(tap.tryArm(wrongSession, ticket), visuals::FrameTapArmResult::Inactive);
    EXPECT_FALSE(tap.tryPop(wrongSession).has_value());

    tap.close(session);
    auto const closedStatus = tap.status(session);
    EXPECT_EQ(closedStatus.state, visuals::FrameTapState::Idle);
    EXPECT_EQ(closedStatus.bufferedFrames, 0u);
    EXPECT_EQ(closedStatus.inFlightFrames, 0u);
    EXPECT_EQ(tap.tryArm(session, ticket), visuals::FrameTapArmResult::Inactive);
}

TEST(FrameTapTest, UndrainedStartsKeepOnlyLatestCapacityWithoutBlockingCapture) {
    constexpr uint32_t       capacity = 4;
    constexpr uint32_t       count    = 50;
    visuals::FrameTap        tap;
    visuals::FrameTapSession session;
    ASSERT_EQ(tap.open(visuals::FrameTapConfig{.capacity = capacity}, session), visuals::FrameTapOpenResult::Opened);

    for (uint32_t i = 0; i < count; ++i) {
        visuals::FrameTicket const ticket{.frameIndex = i, .ptsNumerator = i, .ptsDenominator = 60};
        ASSERT_EQ(tap.tryArm(session, ticket), visuals::FrameTapArmResult::Armed);
        auto const capture = tap.beginCapture();
        ASSERT_TRUE(capture.has_value());
        tap.complete(*capture, {});
        auto const frame = tap.tryPop(session);
        ASSERT_TRUE(frame.has_value());
        EXPECT_EQ(frame->ticket.frameIndex, i);
    }

    for (uint32_t i = count - capacity; i < count; ++i) {
        auto const started = tap.tryPopStarted(session);
        ASSERT_TRUE(started.has_value());
        EXPECT_EQ(started->ticket.frameIndex, i);
    }
    EXPECT_FALSE(tap.tryPopStarted(session).has_value());
    EXPECT_EQ(tap.status(session).inFlightFrames, 0u);
    EXPECT_EQ(tap.status(session).bufferedFrames, 0u);
    tap.close(session);
    EXPECT_EQ(tap.status(session).state, visuals::FrameTapState::Idle);
}

TEST(FrameWorkerPoolTest, ExecutesConcurrentJobsAndDrainsCleanly) {
    std::atomic<uint32_t> completedJobs{0};
    std::atomic<uint32_t> completedRows{0};

    {
        FrameWorkerPool pool(2);
        EXPECT_EQ(pool.workerCount(), 2u);

        for (uint32_t job = 0; job < 16; ++job) {
            pool.runRows(64, [&completedRows](uint32_t begin, uint32_t end) {
                for (uint32_t row = begin; row < end; ++row) {
                    completedRows.fetch_add(1, std::memory_order_relaxed);
                }
            });
            completedJobs.fetch_add(1, std::memory_order_relaxed);
        }
    }

    EXPECT_EQ(completedJobs.load(std::memory_order_acquire), 16u);
    EXPECT_EQ(completedRows.load(std::memory_order_acquire), 16u * 64u);
}

TEST(FrameWorkerPoolTest, RepeatedShutdownAllowsLazyWorkerRestart) {
    FrameWorkerPool pool(2);
    auto const      caller = std::this_thread::get_id();
    for (int cycle = 0; cycle < 2; ++cycle) {
        std::atomic<uint32_t>      rows{};
        std::counting_semaphore<2> workerRan(0);
        // Give the second chunk to a worker even if the caller wins the first one.
        pool.runRows(64, [&](uint32_t begin, uint32_t end) {
            if (std::this_thread::get_id() != caller) {
                workerRan.release();
            } else if (begin == 0) {
                EXPECT_TRUE(workerRan.try_acquire_for(std::chrono::seconds(2)));
            }
            rows.fetch_add(end - begin);
        });
        EXPECT_EQ(rows.load(), 64u);
        pool.shutdown();
        pool.shutdown();
    }
}

TEST(ExportPlanCompilerTest, CompilesPngAndVideoPlansWithCapabilityProbes) {
    auto const project = makeExportProject(false);

    ExportSettings pngSettings;
    pngSettings.outputDirectory = "exports";
    pngSettings.outputName      = "png-seq";
    pngSettings.container       = ExportContainer::PngSequence;
    pngSettings.videoCodec      = ExportVideoCodec::Png;
    pngSettings.encoder         = ExportEncoderBackend::Software;
    pngSettings.frameRate       = {30, 1};
    pngSettings.resolutionX     = 1280;
    pngSettings.resolutionY     = 720;

    auto const pngResult = ExportPlanCompiler::compile(pngSettings, project);
    ASSERT_TRUE(static_cast<bool>(pngResult));
    EXPECT_EQ(pngResult.plan->outputPath, buildExportOutputPath(pngSettings));
    EXPECT_EQ(pngResult.plan->settings.frameRate, (FrameRate{30, 1}));

    ExportSettings absoluteSettings  = pngSettings;
    absoluteSettings.outputDirectory = androidTestExportRoot();
    absoluteSettings.outputName      = "android-seq";
    EXPECT_EQ(
        buildExportOutputPath(absoluteSettings),
        absoluteSettings.outputDirectory / utf8Path(absoluteSettings.outputName)
    );
    EXPECT_TRUE(buildExportOutputPath(absoluteSettings).is_absolute());
    EXPECT_EQ(pngResult.plan->frameCount, 60u);
    EXPECT_EQ(pngResult.plan->segments.size(), 1u);

    EncoderProbeGuard const probeGuard(&probeDetectedSoftwareH264, &probeOrSoftwareH264);
    auto const              caps = detectedEncoderCapabilities();
    ASSERT_TRUE(caps.has_value());
    EXPECT_EQ(resolveEncoder(ExportVideoCodec::H264, ExportEncoderBackend::Software, *caps), "libx264");

    auto const     rampedProject = makeExportProject(true);
    ExportSettings h264Settings;
    h264Settings.outputDirectory = "exports";
    h264Settings.outputName      = "h264-ramp";
    h264Settings.container       = ExportContainer::Mp4;
    h264Settings.videoCodec      = ExportVideoCodec::H264;
    h264Settings.encoder         = ExportEncoderBackend::Software;
    h264Settings.frameRate       = {30, 1};
    h264Settings.resolutionX     = 1920;
    h264Settings.resolutionY     = 1080;

    auto const h264Result = ExportPlanCompiler::compile(h264Settings, rampedProject);
    ASSERT_TRUE(static_cast<bool>(h264Result));
    EXPECT_EQ(h264Result.plan->outputPath, buildExportOutputPath(h264Settings));
    EXPECT_EQ(h264Result.plan->segments.size(), 1u);
    EXPECT_GT(h264Result.plan->frameCount, 0u);
    EXPECT_EQ(h264Result.plan->precomputedFrames.size(), h264Result.plan->frameCount);
    bool const anyFrozen = std::any_of(
        h264Result.plan->precomputedFrames.begin(),
        h264Result.plan->precomputedFrames.end(),
        [](ExportFramePlan const& framePlan) { return framePlan.worldFrozen; }
    );
    EXPECT_TRUE(anyFrozen);
}

TEST(ExportPlanCompilerTest, NativeSizeCompilesAndSupersampleIsRejected) {
    auto const     project = makeExportProject(false);
    ExportSettings settings;
    settings.outputDirectory = "exports";
    settings.outputName      = "native-seq";
    settings.container       = ExportContainer::PngSequence;
    settings.videoCodec      = ExportVideoCodec::Png;
    settings.encoder         = ExportEncoderBackend::Software;
    settings.frameRate       = {30, 1};
    settings.resolutionX     = 0;
    settings.resolutionY     = 0;
    settings.ssaa            = 1;

    auto const nativeResult = ExportPlanCompiler::compile(settings, project);
    ASSERT_TRUE(static_cast<bool>(nativeResult));
    EXPECT_EQ(nativeResult.plan->settings.resolutionX, 0u);
    EXPECT_EQ(nativeResult.plan->settings.resolutionY, 0u);
    EXPECT_EQ(nativeResult.plan->settings.ssaa, 1u);
    EXPECT_GT(nativeResult.plan->frameCount, 0u);

    settings.ssaa       = 2;
    auto const rejected = ExportPlanCompiler::compile(settings, project);
    EXPECT_FALSE(static_cast<bool>(rejected));
    EXPECT_EQ(rejected.error, ExportError::InvalidSettings);
}

TEST(ExportPlanCompilerTest, NativeSurfaceTraitForcesSavedResolutionToZero) {
    testing::fakes::FakePlatformHost host;
    host.hostTraits.exportsAtNativeSurfaceSize = true;
    testing::fakes::ScopedFakePlatformHost scopedHost(host);

    auto const     project = makeExportProject(false);
    ExportSettings settings;
    settings.outputDirectory = "exports";
    settings.outputName      = "saved-1080p";
    settings.container       = ExportContainer::PngSequence;
    settings.videoCodec      = ExportVideoCodec::Png;
    settings.encoder         = ExportEncoderBackend::Software;
    settings.frameRate       = {30, 1};
    settings.resolutionX     = 1920;
    settings.resolutionY     = 1080;
    settings.ssaa            = 2;

    auto const compiled = ExportPlanCompiler::compile(settings, project);
    ASSERT_TRUE(static_cast<bool>(compiled));
    EXPECT_EQ(compiled.plan->settings.resolutionX, 0u);
    EXPECT_EQ(compiled.plan->settings.resolutionY, 0u);
    EXPECT_EQ(compiled.plan->settings.ssaa, 1u);
    EXPECT_EQ(settings.resolutionX, 1920u);
}

TEST(TransparentBackgroundQueryTest, ReflectsSolidSkyBlockerAndCodecAlpha) {
    SolidSkyProbeGuard const guard;

    ExportSettings pngSettings;
    pngSettings.container  = ExportContainer::PngSequence;
    pngSettings.videoCodec = ExportVideoCodec::Png;

    ExportSettings h264Settings;
    h264Settings.container  = ExportContainer::Mp4;
    h264Settings.videoCodec = ExportVideoCodec::H264;

    visuals::setReplaySolidSkySupportProbe(&probeSolidSkyUnsupported);
    visuals::setReplaySolidSky(true, 0x112233u);
    visuals::recordReplaySolidSkyEvaluation(false, visuals::ReplaySkyInactiveReason::None);
    EXPECT_EQ(queryTransparentBackground(pngSettings), TransparentBackgroundBlock::Renderer);

    visuals::setReplaySolidSkySupportProbe(&probeSolidSkySupported);
    visuals::recordReplaySolidSkyEvaluation(false, visuals::ReplaySkyInactiveReason::UnderLiquid);
    EXPECT_EQ(queryTransparentBackground(pngSettings), TransparentBackgroundBlock::SkyInactive);

    visuals::recordReplaySolidSkyEvaluation(true, visuals::ReplaySkyInactiveReason::None);
    EXPECT_EQ(queryTransparentBackground(h264Settings), TransparentBackgroundBlock::FormatWithoutAlpha);
    EXPECT_EQ(queryTransparentBackground(pngSettings), TransparentBackgroundBlock::None);

    auto const skyStatus = visuals::getReplaySkyStatus();
    EXPECT_TRUE(skyStatus.solid);
    EXPECT_EQ(skyStatus.color, 0x112233u);
    EXPECT_EQ(skyStatus.reason, visuals::ReplaySkyInactiveReason::None);
}

TEST(ExportPlanCompilerTest, ComputesRangeCoverageAndGapDiagnostics) {
    auto makeRangeProject = [](int64_t totalTicks, std::vector<std::pair<int64_t, int64_t>> const& ranges) {
        state::editing::model::EditorStateExt project;
        project.totalTicks = totalTicks;

        state::editing::model::CameraEntity camera;
        camera.id   = "cam-1";
        camera.name = "Main";
        for (std::size_t i = 0; i < ranges.size(); ++i) {
            state::editing::model::Clip clip;
            clip.id            = "clip-" + std::to_string(i);
            clip.inTick        = ranges[i].first;
            clip.outTick       = ranges[i].second;
            clip.exportEnabled = true;
            camera.clips.push_back(std::move(clip));
        }
        project.cameras.push_back(std::move(camera));
        return project;
    };

    ExportSettings settings;
    settings.outputDirectory = "exports";
    settings.outputName      = "range-gap";
    settings.container       = ExportContainer::PngSequence;
    settings.videoCodec      = ExportVideoCodec::Png;
    settings.encoder         = ExportEncoderBackend::Software;
    settings.frameRate       = {30, 1};
    settings.resolutionX     = 1280;
    settings.resolutionY     = 720;
    settings.rangeMode       = ExportRangeMode::SequenceInOut;

    // Full coverage: requested 90..199 matches clip 90..199 with zero gaps.
    settings.startTick = 90;
    settings.endTick   = 199;
    auto const fullRes = ExportPlanCompiler::compile(
        settings,
        makeRangeProject(
            250,
            {
                {90, 199}
    }
        )
    );
    ASSERT_TRUE(static_cast<bool>(fullRes));
    EXPECT_EQ(fullRes.plan->requestedStartTick, 90);
    EXPECT_EQ(fullRes.plan->requestedEndTick, 199);
    EXPECT_EQ(fullRes.plan->effectiveStartTick, 90);
    EXPECT_EQ(fullRes.plan->effectiveEndTick, 199);
    EXPECT_EQ(fullRes.plan->leadingGapTicks, 0);
    EXPECT_EQ(fullRes.plan->trailingGapTicks, 0);
    EXPECT_EQ(fullRes.plan->interiorGapTicks, 0);
    EXPECT_FALSE(fullRes.plan->hasRangeGap());

    // Leading gap: requested 2175..2233 with first clip starting at 2202 yields 27 leading gap ticks.
    settings.startTick    = 2175;
    settings.endTick      = 2233;
    auto const leadingRes = ExportPlanCompiler::compile(
        settings,
        makeRangeProject(
            2300,
            {
                {2202, 2233}
    }
        )
    );
    ASSERT_TRUE(static_cast<bool>(leadingRes));
    EXPECT_EQ(leadingRes.plan->requestedStartTick, 2175);
    EXPECT_EQ(leadingRes.plan->requestedEndTick, 2233);
    EXPECT_EQ(leadingRes.plan->effectiveStartTick, 2202);
    EXPECT_EQ(leadingRes.plan->effectiveEndTick, 2233);
    EXPECT_EQ(leadingRes.plan->leadingGapTicks, 27);
    EXPECT_EQ(leadingRes.plan->trailingGapTicks, 0);
    EXPECT_EQ(leadingRes.plan->interiorGapTicks, 0);
    EXPECT_TRUE(leadingRes.plan->hasRangeGap());

    // Multi-clip interior and trailing gaps: requested 100..250 with clips 110..150 and 180..220.
    settings.startTick  = 100;
    settings.endTick    = 250;
    auto const multiRes = ExportPlanCompiler::compile(
        settings,
        makeRangeProject(
            300,
            {
                {110, 150},
                {180, 220}
    }
        )
    );
    ASSERT_TRUE(static_cast<bool>(multiRes));
    EXPECT_EQ(multiRes.plan->requestedStartTick, 100);
    EXPECT_EQ(multiRes.plan->requestedEndTick, 250);
    EXPECT_EQ(multiRes.plan->effectiveStartTick, 110);
    EXPECT_EQ(multiRes.plan->effectiveEndTick, 220);
    EXPECT_EQ(multiRes.plan->leadingGapTicks, 10);
    EXPECT_EQ(multiRes.plan->interiorGapTicks, 30);
    EXPECT_EQ(multiRes.plan->trailingGapTicks, 30);
    EXPECT_EQ(multiRes.plan->totalGapTicks(), 70);
    EXPECT_TRUE(multiRes.plan->hasRangeGap());
}

} // namespace
} // namespace playback::exporting
