#include "playback/platform/android/runtime/AndroidGameRuntimePort.h"

#include "playback/audio/FmodMinimal.h"
#include "playback/platform/android/audio/AndroidAudioHooks.h"
#include "playback/platform/android/renderer/AndroidEglOverlay.h"
#include "playback/platform/android/runtime/AndroidGameRuntime.h"
#include "playback/visuals/ReplayHudVisibility.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"

#include <algorithm>
#include <utility>

namespace playback::platform::android {

namespace {
bool hasFmodMemoryPlaybackApi(audio::fmod::CApi const& api) noexcept {
    return api.createSound && api.playSound && api.soundRelease && api.channelSetVolume && api.channelSetPitch
        && api.channelSetPaused;
}

bool sameSystem(audio::hooks::FmodSystemSnapshot a, audio::hooks::FmodSystemSnapshot b) noexcept {
    return a.system == b.system && a.generation == b.generation;
}

bool memoryAudioAvailable() noexcept {
    audio::hooks::FmodCallScope call;
    return call && audio::hooks::currentSystem() && hasFmodMemoryPlaybackApi(audio::hooks::fmodApi());
}
} // namespace

struct AndroidGameRuntimePort::DeferredSoundReleases {
    using SoundReleaseFn = decltype(audio::fmod::CApi::soundRelease);
    struct Item {
        void*          system;
        uint64_t       generation;
        void*          sound;
        SoundReleaseFn release;
    };

    std::mutex        mutex;
    std::vector<Item> pending;

    void defer(Item item) {
        std::lock_guard lock(mutex);
        pending.push_back(item);
    }

    void releaseOrDefer(Item item) {
        using audio::hooks::SystemStatus;
        audio::hooks::FmodCallScope call;
        auto                        ownerLease = audio::hooks::acquireSystemLease(item.system, item.generation);
        if (call && ownerLease) {
            (void)item.release(item.sound);
            return;
        }
        // A failed System::release may already have rolled back between the lease attempt and this check.
        auto const status = audio::hooks::systemStatus(item.system, item.generation);
        if (status == SystemStatus::Releasing || status == SystemStatus::Live) defer(item);
    }
};

AndroidGameRuntimePort::AndroidGameRuntimePort() : mDeferredSoundReleases(std::make_shared<DeferredSoundReleases>()) {}

AndroidGameRuntimePort::~AndroidGameRuntimePort() { clearMemorySoundCache(); }

void AndroidGameRuntimePort::drainDeferredSoundReleases() {
    using audio::hooks::SystemStatus;
    std::vector<DeferredSoundReleases::Item> pending;
    {
        std::lock_guard lock(mDeferredSoundReleases->mutex);
        pending.swap(mDeferredSoundReleases->pending);
    }
    for (auto const& item : pending) {
        auto const status = audio::hooks::systemStatus(item.system, item.generation);
        if (status == SystemStatus::Live) mDeferredSoundReleases->releaseOrDefer(item);
        else if (status == SystemStatus::Releasing) mDeferredSoundReleases->defer(item);
    }
}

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
    caps.memoryAudio                    = memoryAudioAvailable();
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

bool AndroidGameRuntimePort::playMemorySound(ports::RuntimeMemorySoundRequest const& request) {
    using namespace audio::fmod;
    drainDeferredSoundReleases();
    audio::hooks::FmodCallScope playbackCall;
    if (!playbackCall || !request.data || request.size == 0 || request.size > 16u * 1024u * 1024u) return false;
    auto const api = audio::hooks::fmodApi();
    if (!hasFmodMemoryPlaybackApi(api)) return false;

    auto lease = audio::hooks::acquireCurrentSystemLease();
    if (!lease) return false;
    audio::hooks::FmodSystemSnapshot const live{lease.system(), lease.generation()};
    auto                  current = [live] { return sameSystem(live, audio::hooks::currentSystemSnapshot()); };
    uint64_t              epoch;
    MemorySounds          stale;
    std::shared_ptr<void> sound;
    {
        std::lock_guard lock(mMemorySoundMutex);
        if (!current()) return false;
        if (!sameSystem(live, mMemorySoundSystem)) {
            stale.swap(mMemorySounds);
            mMemorySoundOrder.clear();
            mMemorySoundSystem = live;
            ++mMemorySoundEpoch;
        }
        epoch = mMemorySoundEpoch;
        if (auto it = mMemorySounds.find(request.contentHash); it != mMemorySounds.end()) sound = it->second;
    }
    if (!sound) {
        void*                  raw{};
        FMOD_CREATESOUNDEXINFO exinfo{};
        exinfo.cbsize       = sizeof(FMOD_CREATESOUNDEXINFO);
        exinfo.length       = static_cast<unsigned int>(request.size);
        constexpr auto mode = FMOD_OPENMEMORY | FMOD_CREATESAMPLE | FMOD_LOOP_OFF | FMOD_2D | FMOD_IGNORETAGS;
        if (!current()
            || api.createSound(live.system, reinterpret_cast<char const*>(request.data), mode, &exinfo, &raw) != FMOD_OK
            || !raw) {
            return false;
        }
        // The sound can outlive the port or remain owned by a system that is no longer current.
        sound = std::shared_ptr<void>(
            raw,
            [live, release = api.soundRelease, deferred = mDeferredSoundReleases](void* handle) {
                deferred->releaseOrDefer({live.system, live.generation, handle, release});
            }
        );
        std::shared_ptr<void> retired;
        {
            std::lock_guard lock(mMemorySoundMutex);
            if (epoch != mMemorySoundEpoch || !current()) return false;
            auto [it, inserted] = mMemorySounds.try_emplace(request.contentHash, sound);
            if (!inserted) {
                retired = std::move(sound);
                sound   = it->second;
            } else {
                mMemorySoundOrder.push_back(request.contentHash);
                if (mMemorySounds.size() > 64) {
                    auto oldest = mMemorySounds.find(mMemorySoundOrder.front());
                    retired     = std::move(oldest->second);
                    mMemorySounds.erase(oldest);
                    mMemorySoundOrder.pop_front();
                }
            }
        }
    }

    void* channel = nullptr;
    if (!current() || api.playSound(live.system, sound.get(), nullptr, 1, &channel) != FMOD_OK || !channel)
        return false;
    if (!current() || api.channelSetVolume(channel, std::clamp(request.volume, 0.0f, 1.0f)) != FMOD_OK || !current()
        || api.channelSetPitch(channel, std::clamp(request.pitch, 0.25f, 4.0f)) != FMOD_OK || !current()
        || api.channelSetPaused(channel, 0) != FMOD_OK) {
        if (api.channelStop) (void)api.channelStop(channel);
        return false;
    }
    return true;
}

void AndroidGameRuntimePort::clearMemorySoundCache() {
    audio::hooks::FmodCallScope call;
    MemorySounds                retired;
    {
        std::lock_guard lock(mMemorySoundMutex);
        retired.swap(mMemorySounds);
        mMemorySoundOrder.clear();
        mMemorySoundSystem = {};
        ++mMemorySoundEpoch;
    }
    retired.clear();
    drainDeferredSoundReleases();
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

void AndroidGameRuntimePort::setLevelSimPaused(bool paused) {
    AndroidGameRuntime::instance().setLevelSimPaused(paused);
}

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
    bool                          writeFog,
    EnvApplyCallback              onComplete,
    ports::WorldWriteGuard const& guard
) {
    AndroidGameRuntime::instance().pinWeatherAsync(rain, lightning, fog, writeFog, std::move(onComplete), guard);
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

bool AndroidGameRuntimePort::unmountReplayResourcePacks() {
    return AndroidGameRuntime::instance().unmountReplayResourcePacks();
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
