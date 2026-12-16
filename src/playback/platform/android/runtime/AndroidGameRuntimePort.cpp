#include "playback/platform/android/runtime/AndroidGameRuntimePort.h"

#include "playback/audio/FmodMinimal.h"
#include "playback/platform/android/renderer/AndroidEglOverlay.h"
#include "playback/platform/android/runtime/AndroidGameRuntime.h"
#include "playback/visuals/ReplayHudVisibility.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"

#include <algorithm>
#include <utility>

namespace playback::platform::android {

namespace {
bool hasFmodMemoryPlaybackApi(audio::fmod::CApi const& api = audio::hooks::fmodApi()) noexcept {
    return api.createSound && api.playSound && api.soundRelease && api.channelSetVolume && api.channelSetPitch
        && api.channelSetPaused;
}
} // namespace

AndroidGameRuntimePort::~AndroidGameRuntimePort() { clearMemorySoundCache(); }

ports::RuntimeCapabilities AndroidGameRuntimePort::capabilities() const noexcept {
    ports::RuntimeCapabilities caps{};
    auto const&                rt       = AndroidGameRuntime::instance();
    bool const                 eglReady = AndroidEglOverlay::instance().isEglReady();
    caps.packetCapture                  = rt.isPacketCaptureReady();
    caps.clientTick                     = rt.isClientTickReady();
    caps.packetReplay                   = rt.isPacketReplayReady();
    caps.worldLaunch                    = rt.canLaunchReplayWorld();
    caps.nativeUi                       = eglReady && rt.isNativeUiHooked();
    caps.resourcePacks                  = rt.areResourcePacksReady();
    caps.packEmbedding                  = rt.isPackEmbeddingReady();
    caps.memoryAudio                    = audio::hooks::currentSystem() != nullptr && hasFmodMemoryPlaybackApi();
    caps.seekFreeze                     = eglReady && rt.isSeekFreezeHooked();
    caps.packetCodec                    = rt.isPacketCodecReady();
    caps.dimensionChange                = rt.canChangeDimension();
    caps.solidSky                       = rt.isSolidSkyHooked();
    caps.screenPreview                  = eglReady && rt.hasScreenPreviewHooks() && rt.isContainerKeepOpenAvailable();
    caps.subjectHiding                  = eglReady && rt.isSubjectHidingInstalled();
    caps.blockRaycast                   = rt.hasBlockRaycastHooks();
    caps.persistentBlocks               = rt.hasPersistentBlockHooks();
    caps.persistentItems                = rt.hasPersistentItemHooks();
    caps.cameraRoll                     = false;
    caps.hideParticles                  = false;
    return caps;
}

bool AndroidGameRuntimePort::syncMemorySoundSystemLocked() {
    auto const live = audio::hooks::currentSystemSnapshot();
    if (live.system && live.system == mMemorySoundSystem.system && live.generation == mMemorySoundSystem.generation) {
        return true;
    }

    // FMOD can reuse a system address. Handles from the previous generation are no longer safe to release.
    mMemorySounds.clear();
    mMemorySoundOrder.clear();
    mMemorySoundSystem = live;
    return false;
}

bool AndroidGameRuntimePort::playMemorySound(ports::RuntimeMemorySoundRequest const& request) {
    using namespace audio::fmod;
    std::lock_guard lock(mMemorySoundMutex);
    auto const&     api = audio::hooks::fmodApi();
    syncMemorySoundSystemLocked();
    auto* const sys = mMemorySoundSystem.system;
    if (!sys || !request.data || request.size == 0 || request.size > 16u * 1024u * 1024u
        || !hasFmodMemoryPlaybackApi(api)) {
        return false;
    }

    void* sound = nullptr;
    if (auto it = mMemorySounds.find(request.contentHash); it != mMemorySounds.end()) {
        sound = it->second;
    } else {
        FMOD_CREATESOUNDEXINFO exinfo{};
        exinfo.cbsize       = sizeof(FMOD_CREATESOUNDEXINFO);
        exinfo.length       = static_cast<unsigned int>(request.size);
        constexpr auto mode = FMOD_OPENMEMORY | FMOD_CREATESAMPLE | FMOD_LOOP_OFF | FMOD_2D | FMOD_IGNORETAGS;
        if (api.createSound(sys, reinterpret_cast<char const*>(request.data), mode, &exinfo, &sound) != FMOD_OK
            || !sound) {
            return false;
        }
        if (mMemorySounds.size() >= 64) {
            if (!syncMemorySoundSystemLocked()) return false;
            auto oldest = mMemorySounds.find(mMemorySoundOrder.front());
            api.soundRelease(oldest->second);
            mMemorySounds.erase(oldest);
            mMemorySoundOrder.pop_front();
        }
        if (!syncMemorySoundSystemLocked()) return false;
        mMemorySounds.emplace(request.contentHash, sound);
        mMemorySoundOrder.push_back(request.contentHash);
    }

    if (!syncMemorySoundSystemLocked()) return false;
    void* channel = nullptr;
    if (api.playSound(sys, sound, nullptr, 1, &channel) != FMOD_OK || !channel) return false;
    api.channelSetVolume(channel, std::clamp(request.volume, 0.0f, 1.0f));
    api.channelSetPitch(channel, std::clamp(request.pitch, 0.25f, 4.0f));
    api.channelSetPaused(channel, 0);
    return true;
}

void AndroidGameRuntimePort::clearMemorySoundCache() {
    std::lock_guard lock(mMemorySoundMutex);
    auto const&     api = audio::hooks::fmodApi();
    while (syncMemorySoundSystemLocked() && api.soundRelease && !mMemorySounds.empty()) {
        auto it = mMemorySounds.begin();
        api.soundRelease(it->second);
        mMemorySounds.erase(it);
    }
    mMemorySounds.clear();
    mMemorySoundOrder.clear();
    mMemorySoundSystem = {};
}

bool AndroidGameRuntimePort::isInWorld() const noexcept { return AndroidGameRuntime::instance().isInWorld(); }

bool AndroidGameRuntimePort::isOnGameThread() const noexcept { return AndroidGameRuntime::instance().isOnGameThread(); }

std::string AndroidGameRuntimePort::topScreenName() const { return AndroidGameRuntime::instance().currentTopScreen(); }

bool AndroidGameRuntimePort::popTopScreenIfExpected(std::string_view expected) {
    return AndroidGameRuntime::instance().popTopScreenIfExpected(expected);
}

bool AndroidGameRuntimePort::setContainerKeepOpen(bool enabled) {
    return AndroidGameRuntime::instance().setContainerKeepOpen(enabled);
}

uint64_t AndroidGameRuntimePort::containerKeepOpenOverrides() const noexcept {
    return AndroidGameRuntime::instance().containerKeepOpenOverrides();
}

bool AndroidGameRuntimePort::hasEntity(int64_t uniqueId) const {
    return AndroidGameRuntime::instance().hasEntity(uniqueId);
}

bool AndroidGameRuntimePort::hasBlockEntity(int32_t x, int32_t y, int32_t z) const {
    return AndroidGameRuntime::instance().hasBlockEntity(x, y, z);
}

std::optional<ports::RuntimeVec3>
AndroidGameRuntimePort::clipCameraRay(ports::RuntimeVec3 const& anchor, ports::RuntimeVec3 const& target) const {
    return AndroidGameRuntime::instance().clipCameraRay(anchor, target);
}

bool AndroidGameRuntimePort::isInServer() const noexcept { return AndroidGameRuntime::instance().isInServer(); }

bool AndroidGameRuntimePort::isLeaveWorldDone() const noexcept {
    return AndroidGameRuntime::instance().isLeaveGameDone();
}

std::filesystem::path AndroidGameRuntimePort::worldsRootPath() const {
    return AndroidGameRuntime::instance().worldsRootPath();
}

uint64_t AndroidGameRuntimePort::worldSessionId() const noexcept {
    return AndroidGameRuntime::instance().worldSessionId();
}

ports::ActiveWorldIdentity AndroidGameRuntimePort::activeWorldIdentity() const {
    return AndroidGameRuntime::instance().activeWorldIdentity();
}

ports::LocalIdentitySnapshot AndroidGameRuntimePort::readLocalIdentity() const {
    return AndroidGameRuntime::instance().readLocalIdentity();
}

ports::LivePose AndroidGameRuntimePort::readLivePose() const {
    auto const pose = AndroidGameRuntime::instance().readLivePose();
    return ports::LivePose{
        .x           = pose.x,
        .y           = pose.y,
        .z           = pose.z,
        .yaw         = pose.yaw,
        .pitch       = pose.pitch,
        .fov         = pose.fov,
        .valid       = pose.valid,
        .hasPosition = pose.hasPosition,
        .hasRotation = pose.hasRotation,
        .hasFov      = pose.hasFov,
        .hasGrounded = pose.hasGrounded,
        .onGround    = pose.onGround,
    };
}

std::vector<ports::WorldEntitySnapshot> AndroidGameRuntimePort::queryWorldEntities() const {
    auto                                    views = AndroidGameRuntime::instance().queryWorldEntities();
    std::vector<ports::WorldEntitySnapshot> out;
    out.reserve(views.size());
    for (auto& view : views) {
        out.push_back(
            ports::WorldEntitySnapshot{
                .choice   = std::move(view.choice),
                .label    = std::move(view.label),
                .filter   = view.filter,
                .x        = view.x,
                .y        = view.y,
                .z        = view.z,
                .height   = view.height,
                .distance = view.distance,
                .recorder = view.recorder,
                .player   = view.player,
                .mob      = view.mob,
            }
        );
    }
    return out;
}

void AndroidGameRuntimePort::applyCameraOverride(float x, float y, float z, float yaw, float pitch, float fov) {
    AndroidGameRuntime::instance().setCameraOverride(true, x, y, z, yaw, pitch, fov);
}

void AndroidGameRuntimePort::clearCameraOverride() { AndroidGameRuntime::instance().clearCameraOverride(); }

void AndroidGameRuntimePort::setThirdPerson(bool thirdPerson) {
    AndroidGameRuntime::instance().setThirdPerson(thirdPerson);
}

void AndroidGameRuntimePort::setSimulationPaused(bool paused) { AndroidGameRuntime::instance().setSimPaused(paused); }

void AndroidGameRuntimePort::setSimulationTimeScale(float speed) {
    AndroidGameRuntime::instance().setSimTimeScale(speed);
}

void AndroidGameRuntimePort::applyWorldTime(int32_t ticks) { applyWorldTimeAsync(ticks, {}); }

void AndroidGameRuntimePort::setLevelSimPaused(bool paused) {
    AndroidGameRuntime::instance().setLevelSimPaused(paused);
}

void AndroidGameRuntimePort::pinWeather(float rain, float lightning, float fog) {
    pinWeatherAsync(rain, lightning, fog, {});
}

void AndroidGameRuntimePort::setDaylightCycleStopped(bool stopped) { setDaylightCycleStoppedAsync(stopped, {}); }

void AndroidGameRuntimePort::applyWorldTimeAsync(
    int32_t                       ticks,
    EnvApplyCallback              onComplete,
    ports::WorldWriteGuard const& guard
) {
    AndroidGameRuntime::instance().applyWorldTimeAsync(ticks, std::move(onComplete), guard);
}

void AndroidGameRuntimePort::pinWeatherAsync(
    float                         rain,
    float                         lightning,
    float                         fog,
    EnvApplyCallback              onComplete,
    ports::WorldWriteGuard const& guard
) {
    AndroidGameRuntime::instance().pinWeatherAsync(rain, lightning, fog, std::move(onComplete), guard);
}

void AndroidGameRuntimePort::setDaylightCycleStoppedAsync(
    bool                          stopped,
    EnvApplyCallback              onComplete,
    ports::WorldWriteGuard const& guard
) {
    AndroidGameRuntime::instance().setDaylightCycleStoppedAsync(stopped, std::move(onComplete), guard);
}

void AndroidGameRuntimePort::setWorldEnvActive(bool active) { visuals::setReplayWorldEnvActive(active); }

void AndroidGameRuntimePort::publishWorldTimeState(int recordedTicks, bool daylightRunning, float partialTick) {
    visuals::setReplayWorldTimeState(recordedTicks, daylightRunning, partialTick);
}

void AndroidGameRuntimePort::publishWorldTimeOverride(std::optional<double> ticks) {
    visuals::setReplayWorldTimeOverride(ticks);
}

void AndroidGameRuntimePort::publishWeatherOverride(core::replay::ReplayWeatherMode mode) {
    visuals::setReplayWeatherOverride(mode);
}

void AndroidGameRuntimePort::setSolidSky(bool enabled, uint32_t color) { visuals::setReplaySolidSky(enabled, color); }

void AndroidGameRuntimePort::setEntityVisibility(core::replay::EntityVisibilityState const& state) {
    AndroidGameRuntime::instance().setEntityVisibility(state);
}

void AndroidGameRuntimePort::clearEntityVisibility() { AndroidGameRuntime::instance().clearEntityVisibility(); }

void AndroidGameRuntimePort::clearReplayParticles() { AndroidGameRuntime::instance().requestClearReplayParticles(); }

void AndroidGameRuntimePort::ageReplayParticles() {
    // Android advances particles in the engine tick and exposes no separate replay step.
}

void AndroidGameRuntimePort::setExportTimelineActive(bool /*active*/) {
    // The offline renderer owns native clock hooks and throttling for its entire session.
}

bool AndroidGameRuntimePort::mountReplayResourcePacks(std::filesystem::path const& replayFile) {
    return AndroidGameRuntime::instance().mountReplayResourcePacks(replayFile);
}

void AndroidGameRuntimePort::unmountReplayResourcePacks() {
    AndroidGameRuntime::instance().unmountReplayResourcePacks();
}

ports::IDimensionRuntime& AndroidGameRuntimePort::dimensionRuntime() noexcept { return mDimensionRuntime; }

void AndroidGameRuntimePort::DimensionRuntimeAdapter::requestDimensionTeleport(
    ports::DimensionTeleportRequest request,
    Completion                      completion
) {
    AndroidGameRuntime::instance().requestDimensionTeleport(std::move(request), std::move(completion));
}

ports::DimensionTransitionSnapshot
AndroidGameRuntimePort::DimensionRuntimeAdapter::readDimensionTransitionSnapshot() const noexcept {
    return AndroidGameRuntime::instance().readDimensionTransitionSnapshot();
}

bool AndroidGameRuntimePort::DimensionRuntimeAdapter::sendDimensionChangeAck() {
    return AndroidGameRuntime::instance().sendDimensionChangeAck();
}

void AndroidGameRuntimePort::setHudHidden(bool hidden) { visuals::setHudHiddenForExport(hidden); }

void AndroidGameRuntimePort::launchWorldAsync(
    std::string                   levelId,
    core::replay::ReplayWorldSpec spec,
    LaunchWorldCallback           onResult
) {
    AndroidGameRuntime::instance().launchReplayWorldAsync(std::move(levelId), std::move(spec), std::move(onResult));
}

void AndroidGameRuntimePort::cancelPendingWorldLaunch() { AndroidGameRuntime::instance().cancelPendingWorldLaunch(); }

void AndroidGameRuntimePort::requestLeaveWorldAsync() { AndroidGameRuntime::instance().requestLeaveGameAsync(); }

void AndroidGameRuntimePort::deleteWorldAsync(std::string levelId, std::filesystem::path worldsRoot) {
    AndroidGameRuntime::instance().deleteWorldAsync(std::move(levelId), std::move(worldsRoot));
}

void AndroidGameRuntimePort::setInboundPacketObserver(InboundPacketObserver observer) {
    AndroidGameRuntime::instance().setPacketRecordCallback(std::move(observer));
}

void AndroidGameRuntimePort::setPacketCaptureEnabled(bool active) {
    AndroidGameRuntime::instance().setRecordingPacketsActive(active);
}

void AndroidGameRuntimePort::setReplayIsolation(bool active, bool worldJoined, bool suppressServerSubTick) {
    AndroidGameRuntime::instance().setReplayIsolation(active, worldJoined, suppressServerSubTick);
}

void AndroidGameRuntimePort::enqueueGameThread(GameThreadTask task) {
    AndroidGameRuntime::instance().enqueueGameThreadCallback(std::move(task));
}

bool AndroidGameRuntimePort::injectPacketOnGameThread(uint16_t packetId, std::string_view payload) {
    return AndroidGameRuntime::instance().injectPacketOnGameThread(packetId, payload);
}

ports::PersistentBlockApplyResult
AndroidGameRuntimePort::applyPersistentBlockUpdatesOnGameThread(core::format::PersistentBlockUpdates const& batch) {
    return AndroidGameRuntime::instance().applyPersistentBlockUpdatesOnGameThread(batch);
}

bool AndroidGameRuntimePort::applyPersistentItemUpdateOnGameThread(
    core::format::PersistentItemUpdateEntry const& entry
) {
    return AndroidGameRuntime::instance().applyPersistentItemUpdateOnGameThread(entry);
}

uint64_t AndroidGameRuntimePort::subChunkRequestCount() const noexcept {
    return AndroidGameRuntime::instance().subChunkRequestCount();
}

std::vector<std::string> AndroidGameRuntimePort::takePendingSubChunkRequests() {
    return AndroidGameRuntime::instance().takePendingSubChunkRequests();
}

std::optional<std::array<int, 3>> AndroidGameRuntimePort::pickBlock(
    std::array<float, 3> const& origin,
    std::array<float, 3> const& direction,
    float                       maxDistance
) const {
    return AndroidGameRuntime::instance().pickBlock(origin, direction, maxDistance);
}

uint64_t AndroidGameRuntimePort::requestBlockPick(
    std::array<float, 3> const& origin,
    std::array<float, 3> const& direction,
    float                       maxDistance
) {
    return AndroidGameRuntime::instance().requestBlockPick(origin, direction, maxDistance);
}

ports::BlockPickResult AndroidGameRuntimePort::pollBlockPick(uint64_t token) const {
    return AndroidGameRuntime::instance().pollBlockPick(token);
}

} // namespace playback::platform::android
