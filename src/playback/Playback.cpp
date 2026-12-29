#include "playback/Playback.h"

#include "playback/configuration/ConfigStore.h"
#include "playback/core/recording/Recorder.h"
#include "playback/core/replay/Replayer.h"
#include "playback/editor/EditorRuntimeHost.h"
#include "playback/exporting/ExportSession.h"
#include "playback/integration/CompatClock.h"
#include "playback/state/EditorContext.h"
#include "playback/state/RecordingViewModel.h"
#include "playback/utils/Log.h"
#include "playback/utils/PathUtf8.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ratio>
#include <string_view>

namespace playback {
namespace {
game::Status busy(char const* reason) {
    return game::makeError(game::ErrorCode::Busy, {}, "Playback.stop", reason);
}

bool parseControlPort(std::string_view text, int& outPort) noexcept {
    if (text.empty() || text.size() > 5) return false;
    int value = 0;
    for (unsigned char ch : text) {
        if (ch < '0' || ch > '9') return false;
        value = value * 10 + static_cast<int>(ch - '0');
    }
    if (value < 1024 || value > 65535) return false;
    outPort = value;
    return true;
}

std::string formatUtcIso8601(std::chrono::system_clock::time_point tp) {
    using namespace std::chrono;
    using Days          = duration<std::int64_t, std::ratio<86400>>;
    auto const secs     = floor<seconds>(tp);
    auto const dayPoint = floor<Days>(secs);
    auto const tod      = secs - dayPoint;

    auto const z   = static_cast<std::int64_t>(dayPoint.time_since_epoch().count()) + 719468;
    auto const era = (z >= 0 ? z : z - 146096) / 146097;
    auto const doe = static_cast<std::uint64_t>(z - era * 146097);
    auto const yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    auto       y   = static_cast<std::int64_t>(yoe) + era * 400;
    auto const doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    auto const mp  = (5 * doy + 2) / 153;
    auto const d   = doy - (153 * mp + 2) / 5 + 1;
    auto const m   = mp < 10 ? mp + 3 : mp - 9;
    y += (m <= 2) ? 1 : 0;

    auto const hh = duration_cast<hours>(tod).count();
    auto const mm = duration_cast<minutes>(tod - hours(hh)).count();
    auto const ss = duration_cast<seconds>(tod - hours(hh) - minutes(mm)).count();

    char buf[32]{};
    std::snprintf(
        buf,
        sizeof(buf),
        "%04lld-%02llu-%02lluT%02lld:%02lld:%02lldZ",
        static_cast<long long>(y),
        static_cast<unsigned long long>(m),
        static_cast<unsigned long long>(d),
        static_cast<long long>(hh),
        static_cast<long long>(mm),
        static_cast<long long>(ss)
    );
    return std::string(buf);
}

void persistAgentControlConfig(std::filesystem::path const& configPath, state::ControlConfig const& cfg) {
    if (configPath.empty()) return;
    configuration::Config full{};
    (void)configuration::loadConfigFile(configPath, full);
    full.agentControl.enabled      = cfg.enabled;
    full.agentControl.debugEnabled = cfg.debugEnabled;
    full.agentControl.port         = (cfg.port >= 1024 && cfg.port <= 65535) ? cfg.port : state::kDefaultControlPort;
    (void)configuration::saveConfigFile(configPath, full);
}
} // namespace

// Keep the adapter stable across stops: a caller may already have loaded the source.
class Playback::CompatRecorderAdapter final : public integration::ICompatRecorderSource {
public:
    void bind(core::recording::Recorder* recorder) noexcept {
        std::lock_guard lock(mMutex);
        mRecorder = recorder;
    }
    bool isRecordingActive() const noexcept override {
        std::lock_guard lock(mMutex);
        return mRecorder && mRecorder->isRecording();
    }
    bool isRecordingPaused() const noexcept override {
        std::lock_guard lock(mMutex);
        return mRecorder && mRecorder->isPaused();
    }
    int64_t recordingCurrentTick() const noexcept override {
        std::lock_guard lock(mMutex);
        return mRecorder ? mRecorder->getCurrentTick() : 0;
    }
    bool recordModData(
        std::string_view channelName, uint32_t kind, uint32_t version, int64_t actorRuntimeId,
        std::span<uint8_t const> payload
    ) override {
        std::lock_guard lock(mMutex);
        return mRecorder && mRecorder->recordModData(channelName, kind, version, actorRuntimeId, payload);
    }

private:
    mutable std::mutex mMutex;
    core::recording::Recorder* mRecorder{};
};

Playback::Playback(game::Context& context) : Playback(game::host(context)) {}

Playback::Playback(game::IPlatformHost& host)
: mHost(host), mCompatRecorderAdapter(std::make_unique<CompatRecorderAdapter>()) {}

Playback::~Playback() {
    bool abrupt;
    {
        std::lock_guard lock(mMutex);
        abrupt = mAbruptExit;
        if (!abrupt && mState == LifecycleState::Stopped) return;
    }
    try {
        if (!abrupt && game::isOk(stop())) return;
    } catch (...) {}
    // A process-exit destructor cannot wait for another owner or tear down live workers.
    releaseForAbruptExit();
    (void)mControlHost.release();
    (void)mEditor.release();
    (void)mExport.release();
    (void)mReplayer.release();
    (void)mCompatRecorderAdapter.release();
    (void)mRecorder.release();
}

void Playback::destroyOwners() noexcept {
    decltype(mEventSubscriptions) subscriptions;
    {
        std::lock_guard lock(mMutex);
        if (mAbruptExit) return;
        if (mAccepting) mAccepting->store(false);
        if (mOwnersAlive) mOwnersAlive->store(false, std::memory_order_release);
        subscriptions.swap(mEventSubscriptions);
    }
    subscriptions.clear();
    // Clear UI hooks before stopping ControlHost or tearing down owners.
    try {
        if (mEditor) {
            mEditor->setAgentControlHooks({});
            mEditor->setUiSemanticTreeEnabled(false);
        }
    } catch (...) {}
    // Stop and destroy ControlHost BEFORE tearing down mEditor/mExport/mReplayer/mRecorder.
    stopControlHost();
    mCapabilityTracker.reset();
    {
        std::lock_guard lock(mMutex);
        if (mAbruptExit) {
            mCapabilityTracker.invalidate();
            return;
        }
    }
    if (integration::compatRecorderSource() == mCompatRecorderAdapter.get()) {
        integration::setCompatRecorderSource(nullptr);
    }
    mCompatRecorderAdapter->bind(nullptr);
    mEditor.reset();
    mExport.reset();
    mReplayer.reset();
    mRecorder.reset();
    mFeatureHost.reset();
}

LifecycleState Playback::state() const noexcept {
    std::lock_guard lock(mMutex);
    return mState;
}
bool Playback::isRunning() const noexcept { return state() == LifecycleState::Running; }
std::optional<LiveEditorBinding> Playback::editorBinding() noexcept {
    std::lock_guard lock(mMutex);
    if (mState != LifecycleState::Running) return std::nullopt;
    return LiveEditorBinding{mEditor->binding(), *mReplayer};
}
bool Playback::isStopping() const noexcept {
    std::lock_guard lock(mMutex);
    return mAbruptExit || mState == LifecycleState::Stopping || mState == LifecycleState::StoppingDeferred;
}
bool Playback::isSettled() const {
    // Abrupt exit stops admission without draining or destroying the owners.
    std::lock_guard lock(mMutex);
    return !mAbruptExit && mState == LifecycleState::Stopped;
}
std::uint64_t Playback::generation() const noexcept {
    std::lock_guard lock(mMutex);
    return mGeneration;
}

void Playback::subscribeEvents() {
    auto guarded = [ownersAlive = mOwnersAlive](auto handler) {
        return [ownersAlive, handler](auto const& value) {
            if (!ownersAlive->load(std::memory_order_acquire)) return;
            handler(value);
        };
    };
    auto& subscriptions = mEventSubscriptions;
    subscriptions.reserve(8);
    subscriptions.push_back(mGameBus.subscribeTick(guarded([this](auto const& v) { onTick(v); })));
    subscriptions.push_back(mGameBus.subscribeClientUpdate(guarded([this](auto const& v) { onClientUpdate(v); })));
    subscriptions.push_back(mGameBus.subscribePacket(guarded([this](auto const& v) { onPacket(v); })));
    subscriptions.push_back(
        mLifecycleBus.subscribeSessionChanged(guarded([this](auto const& v) { onSessionChanged(v); }))
    );
    subscriptions.push_back(
        mLifecycleBus.subscribeCapabilitiesChanged(guarded([this](auto const& v) { onCapabilitiesChanged(v); }))
    );
    subscriptions.push_back(
        mLifecycleBus.subscribeDimensionPending(guarded([this](std::int32_t v) { mRecorder->onDimensionPending(v); }))
    );
    subscriptions.push_back(
        mGameBus.subscribeLocalViewSample(guarded([this](float v) { mRecorder->onLocalViewSample(v); }))
    );
    subscriptions.push_back(
        mGameBus.subscribeMemorySound(guarded([this](auto const& v) { mRecorder->onMemorySound(v); }))
    );
}

game::Status Playback::start() {
    // A retained event from an earlier installation must never enter a later generation.
    auto gate = std::make_shared<std::atomic<bool>>(false);
    {
        std::lock_guard lock(mMutex);
        if (mAbruptExit || mState != LifecycleState::Stopped) {
            auto code = !mAbruptExit && (mState == LifecycleState::Running || mState == LifecycleState::Starting)
                            ? game::ErrorCode::Busy : game::ErrorCode::Rejected;
            return game::makeError(code, {}, "Playback.start", "active or stopping");
        }
        mAccepting = gate;
        mState = LifecycleState::Starting;
        mDriving = true;
        mStopStep = 1;
    }

    bool installed = false;
    auto unwind = [&] {
        // An unsuccessful install may mean another host owns this context. Leave its events alone.
        if (!installed) destroyOwners();
        {
            std::lock_guard lock(mMutex);
            mDriving = false;
            if (mAbruptExit) return;
            mState = installed ? LifecycleState::Stopping : LifecycleState::Stopped;
        }
        if (installed) (void)stop();
    };
    game::Status status;
    try {
        mRecorder = std::make_unique<core::recording::Recorder>(mHost);
        mReplayer = std::make_unique<core::replay::Replayer>(mHost);
        mExport = std::make_unique<exporting::ExportSession>(mHost, *mReplayer);
        mEditor = std::make_unique<editor::EditorRuntimeHost>(mHost, *mRecorder, *mReplayer, *mExport);
        auto queryAgent = [this]() -> state::editor::AgentControlUiState {
            auto const st           = agentControlStatus();
            bool       enabled      = false;
            bool       debugEnabled = st.debugEnabled;
            int        cfgPort      = state::kDefaultControlPort;
            {
                std::lock_guard lock(mControlMutex);
                enabled      = mPersistedControlConfig.enabled;
                debugEnabled = st.running ? st.debugEnabled : mControlConfig.debugEnabled;
                cfgPort      = mPersistedControlConfig.port;
            }
            int const port = (cfgPort >= 1024 && cfgPort <= 65535) ? cfgPort : state::kDefaultControlPort;
            return state::editor::AgentControlUiState{
                .available    = true,
                .enabled      = enabled,
                .running      = st.running,
                .debugEnabled = debugEnabled,
                .port         = port,
                .address      = st.address,
                .maskedToken  = st.maskedToken,
                .lastError    = st.lastError,
            };
        };
        mEditor->setAgentControlHooks({
            .query = queryAgent,
            .apply = [this, queryAgent](bool enabled, int port) -> state::editor::AgentControlUiState {
                int const clampedPort = std::clamp(port, 1024, 65535);
                {
                    std::lock_guard opLock(mControlOpMutex);
                    state::ControlConfig persisted{};
                    state::ControlConfig effective{};
                    {
                        std::lock_guard lock(mControlMutex);
                        persisted              = mPersistedControlConfig;
                        persisted.enabled      = enabled;
                        persisted.port         = clampedPort;
                        effective              = persisted;
                        effective.debugEnabled = mControlEnvOverrides.debugEnabled.value_or(persisted.debugEnabled);
                    }
                    std::string error;
                    (void)applyAgentControlConfigLocked(persisted, effective, error);
                }
                return queryAgent();
            },
            .copyAiInstructions = [this]() { return agentControlAiInstructions(); },
            .copyMcpCommand     = [this]() { return agentControlMcpRegistrationCommand(); },
        });
        {
            std::lock_guard lock(mMutex);
            if (mAbruptExit) {
                mDriving = false;
                return game::makeError(game::ErrorCode::Rejected, {}, "Playback.start", "process exit");
            }
            // Startup broadcasts reach owners before native event admission opens.
            mOwnersAlive = std::make_shared<std::atomic<bool>>(true);
            subscribeEvents();
        }
        game::Events events{
            .tick = [this, gate](auto const& v) { if (*gate) mGameBus.publishTick(v); },
            .update = [this, gate](auto const& v) { if (*gate) mGameBus.publishClientUpdate(v); },
            .packet = [this, gate](auto const& v) { if (*gate) mGameBus.publishPacket(v); },
            .sessionChanged = [this, gate](auto const& v) { if (*gate) mLifecycleBus.publishSessionChanged(v); },
            .capabilitiesChanged = [this, gate](auto const& v) {
                if (!gate->load(std::memory_order_acquire)) return;
                (void)mCapabilityTracker.update(mHost.clientSession().capabilityBits());
                if (!gate->load(std::memory_order_acquire)) return;
                mLifecycleBus.publishCapabilitiesChanged(v);
            },
            .dimensionPending = [this, gate](std::int32_t v) { if (*gate) mLifecycleBus.publishDimensionPending(v); },
            .localViewSample = [this, gate](float v) { if (*gate) mGameBus.publishLocalViewSample(v); },
            .memorySound = [this, gate](auto const& v) { if (*gate) mGameBus.publishMemorySound(v); },
        };
        status = mHost.clientPackets().installEvents(std::move(events));
        installed = game::isOk(status);
        if (installed) {
            mCompatRecorderAdapter->bind(mRecorder.get());
            integration::setCompatRecorderSource(mCompatRecorderAdapter.get());
            (void)mCapabilityTracker.update(mHost.clientSession().capabilityBits());
            mLifecycleBus.publishCapabilitiesChanged(mHost.clientSession().capabilities());
            mLifecycleBus.publishSessionChanged(mHost.clientSession().sessionState());
            status = updateCaptureMode(mRecorder->captureMode());
            if (game::isOk(status)) initAgentControlOnStart();
        }
    } catch (...) {
        unwind();
        throw;
    }
    if (game::isOk(status)) {
        std::lock_guard lock(mMutex);
        if (mState == LifecycleState::Starting) {
            ++mGeneration;
            mDriving = false;
            mState = LifecycleState::Running;
            gate->store(true);
            return status;
        }
        status = game::makeError(game::ErrorCode::Rejected, {}, "Playback.start", "stop requested during startup");
    }
    unwind();
    return status;
}

void Playback::onTick(game::TickSample const& sample) {
    if (!mReplayer->isActive()) {
        mRecorder->onTick(sample);
        return;
    }
    if (!mExport->beforeTick(sample, mReplayer->appliedTick())) return;
    mReplayer->onTick(sample);
    mExport->afterTick(sample, mReplayer->appliedTick());
}

game::Status Playback::updateCaptureMode(game::PacketCaptureMode mode) {
    if (!mCaptureAvailable) mode = game::PacketCaptureMode::Off;
    if (mMode == mode) return game::okStatus();
    auto status = mHost.clientPackets().setPacketCaptureMode(mode);
    if (game::isOk(status)) mMode = mode;
    return status;
}

void Playback::onClientUpdate(game::ClientUpdateSample const& sample) {
    mEditor->applyCommands();
    mReplayer->onClientUpdate(sample);
    mExport->onClientUpdate(sample);
    mEditor->publish();
    publishControlSnapshot();
    auto status = updateCaptureMode(mReplayer->isActive() ? game::PacketCaptureMode::ReplayRequests
                                                         : mRecorder->captureMode());
    if (auto error = game::errorOf(status)) log::warn(mHost.context(), "Packet capture: {}", error->reason);
}

void Playback::onPacket(game::PacketView const& packet) {
    if (mReplayer->isActive()) mReplayer->onPacket(packet);
    else mRecorder->onPacket(packet);
}
void Playback::onSessionChanged(game::SessionState const& session) {
    mRecorder->onSessionChanged(session);
    mReplayer->onSessionChanged(session);
}
void Playback::onCapabilitiesChanged(game::CapabilitySnapshot const& caps) {
    mFeatureHost.reconcile(mHost.context(), caps);
    mCaptureAvailable = caps.packetCapture.available;
    mEditor->onCapabilitiesChanged(caps);
}

void Playback::draw(game::SurfaceMetrics const& surface, float dtSeconds) {
    {
        std::lock_guard lock(mMutex);
        if (mState != LifecycleState::Running) return;
        ++mDraws;
    }
    struct Draw {
        Playback& host;
        ~Draw() {
            std::lock_guard lock(host.mMutex);
            --host.mDraws;
        }
    } draw{*this};
    mEditor->draw(surface, dtSeconds);
}

bool Playback::requestStop() noexcept {
    std::lock_guard lock(mMutex);
    if (mState == LifecycleState::Stopped) return false;
    mAccepting->store(false);
    if (mState != LifecycleState::StoppingDeferred) mState = LifecycleState::Stopping;
    return true;
}

void Playback::releaseForAbruptExit() noexcept {
    std::lock_guard lock(mMutex);
    mAbruptExit = true;
    mState = LifecycleState::Stopped;
    if (mAccepting) mAccepting->store(false, std::memory_order_release);
    if (mOwnersAlive) mOwnersAlive->store(false, std::memory_order_release);
    mControlActive.store(false, std::memory_order_release);
    mCapabilityTracker.invalidate();
    for (auto& sub : mEventSubscriptions) sub.detach();
    mEventSubscriptions.clear();
    if (integration::compatRecorderSource() == mCompatRecorderAdapter.get()) {
        integration::setCompatRecorderSource(nullptr);
    }
}

game::Status Playback::stop() {
    {
        std::lock_guard lock(mMutex);
        if (mAbruptExit) return game::makeError(game::ErrorCode::Rejected, {}, "Playback.stop", "process exit");
        if (mState == LifecycleState::Stopped) return game::okStatus();
        mAccepting->store(false);
        mState = LifecycleState::Stopping;
        if (mDriving) return busy("lifecycle transition in progress");
        mDriving = true;
    }
    game::Status status;
    try {
        status = advanceShutdown();
    } catch (...) {
        std::lock_guard lock(mMutex);
        mDriving = false;
        if (!mAbruptExit) mState = LifecycleState::StoppingDeferred;
        throw;
    }
    std::lock_guard lock(mMutex);
    mDriving = false;
    if (mAbruptExit) return game::makeError(game::ErrorCode::Rejected, {}, "Playback.stop", "process exit");
    if (auto error = std::get_if<game::Error>(&status)) {
        if (error->code == game::ErrorCode::WrongThread) error->code = game::ErrorCode::Busy;
        mState = LifecycleState::StoppingDeferred;
    } else {
        mState = LifecycleState::Stopped;
    }
    return status;
}

bool Playback::renderReleaseRequested() const noexcept {
    std::lock_guard lock(mMutex);
    return !mAbruptExit && mRenderRequested && !mRenderRelease;
}
void Playback::renderReleased(game::Status status) {
    std::lock_guard lock(mMutex);
    if (mRenderRequested && !mRenderRelease) mRenderRelease = std::move(status);
}

game::Status Playback::advanceShutdown() {
    // uninstallEvents fences native callbacks, posted tasks and server work. Draws have a separate admission count.
    if (mStopStep == 1) {
        stopControlHost();
        if (auto s = updateCaptureMode(game::PacketCaptureMode::Off); !game::isOk(s)) return s;
        if (auto s = mHost.clientPackets().uninstallEvents(); !game::isOk(s)) return s;
        ++mStopStep;
    }
    if (mStopStep == 2) {
        {
            std::lock_guard lock(mMutex);
            if (mDraws) return busy("draw in progress");
        }
        if (mEditor) mEditor->setAgentControlHooks({});
        mEditor->flushProject();
        ++mStopStep;
    }
    if (mStopStep == 3) {
        if (auto s = mExport->shutdown(); !game::isOk(s)) return s;
        ++mStopStep;
    }
    if (mStopStep == 4) {
        if (auto s = mHost.audio().stopCapture(); !game::isOk(s)) return s;
        if (auto s = mHost.audio().drainReceipts(); !game::isOk(s)) return s;
        if (auto s = mHost.audio().setMasterGain(std::nullopt); !game::isOk(s)) return s;
        ++mStopStep;
    }
    if (mStopStep == 5) {
        if (auto s = mRecorder->shutdown(); !game::isOk(s)) return s;
        ++mStopStep;
    }
    if (mStopStep == 6) {
        if (auto s = mReplayer->shutdown(); !game::isOk(s)) return s;
        ++mStopStep;
    }
    if (mStopStep == 7) {
        {
            std::lock_guard lock(mMutex);
            mRenderRequested = true;
            if (!mRenderRelease) return busy("awaiting render owner release");
            if (!game::isOk(*mRenderRelease)) {
                auto status = std::move(*mRenderRelease);
                mRenderRelease.reset();
                return status;
            }
        }
        if (auto s = mHost.audio().releaseAudioResources(); !game::isOk(s)) return s;
        destroyOwners();
        std::lock_guard lock(mMutex);
        mRenderRequested = false;
        mRenderRelease.reset();
    }
    return game::okStatus();
}

Playback::ControlEnvOverrides Playback::readAgentControlEnvOverrides() noexcept {
    ControlEnvOverrides overrides{};
    if (char const* val = std::getenv("PLAYBACK_AGENT_CONTROL"); val && std::string_view{val} == "1") {
        overrides.enabled = true;
    }
    if (char const* val = std::getenv("PLAYBACK_AGENT_DEBUG"); val && std::string_view{val} == "1") {
        overrides.debugEnabled = true;
    }
    if (char const* val = std::getenv("PLAYBACK_AGENT_PORT")) {
        int port = 0;
        if (parseControlPort(val, port)) overrides.port = port;
    }
    return overrides;
}

state::ControlConfig Playback::resolveEffectiveControlConfig(
    state::ControlConfig const& persisted,
    ControlEnvOverrides const&  overrides
) noexcept {
    state::ControlConfig effective = persisted;
    if (overrides.enabled.has_value()) effective.enabled = *overrides.enabled;
    if (overrides.debugEnabled.has_value()) effective.debugEnabled = *overrides.debugEnabled;
    if (overrides.port.has_value()) effective.port = *overrides.port;
    return effective;
}

void Playback::initAgentControlOnStart() {
    std::lock_guard opLock(mControlOpMutex);
    state::ControlConfig  persisted{};
    std::filesystem::path configPath;
    std::filesystem::path endpointPath;
    auto pathsResult = mHost.system().storagePaths();
    if (auto const* paths = std::get_if<game::StoragePaths>(&pathsResult)) {
        if (!paths->config.empty()) {
            configPath = core::util::utf8ToPath(paths->config) / "config.json";
            configuration::Config fileConfig{};
            if (configuration::loadConfigFile(configPath, fileConfig)) {
                persisted.enabled      = fileConfig.agentControl.enabled;
                persisted.debugEnabled = fileConfig.agentControl.debugEnabled;
                persisted.port         = (fileConfig.agentControl.port >= 1024 && fileConfig.agentControl.port <= 65535)
                                             ? fileConfig.agentControl.port
                                             : state::kDefaultControlPort;
            }
        }
        if (!paths->root.empty()) {
            endpointPath = core::util::utf8ToPath(paths->root) / "control-endpoint.json";
        }
    }
    auto const overrides = readAgentControlEnvOverrides();
    auto const cfg       = resolveEffectiveControlConfig(persisted, overrides);

    control::ControlHost::ReadUiTreeFn uiTreeReader;
    {
        std::lock_guard lock(mControlMutex);
        mPersistedControlConfig = persisted;
        mControlEnvOverrides    = overrides;
        mControlConfig          = cfg;
        mControlConfigPath      = configPath;
        mControlEndpointPath    = endpointPath;
        mControlLastError.clear();
        uiTreeReader = mAgentUiTreeReader;
    }

    std::weak_ptr<std::atomic<bool>> weakAlive;
    editor::EditorRuntimeHost*       editorPtr = nullptr;
    state::EditorContext*            editorCtx = nullptr;
    {
        std::lock_guard lock(mMutex);
        if (!mAbruptExit && mEditor) {
            weakAlive = mOwnersAlive;
            editorPtr = mEditor.get();
            editorCtx = &mEditor->editorContext();
        }
    }
    if (!cfg.enabled) {
        if (editorPtr) editorPtr->setUiSemanticTreeEnabled(false);
        return;
    }

    if (endpointPath.empty()) {
        if (editorPtr) editorPtr->setUiSemanticTreeEnabled(false);
        std::string const err = "Control endpoint path unavailable.";
        {
            std::lock_guard lock(mControlMutex);
            mControlLastError = err;
        }
        log::warn(mHost.context(), "Agent control: {}", err);
        return;
    }

    if (!editorPtr || !editorCtx) return;

    if (!uiTreeReader) {
        uiTreeReader = [weakAlive, editorPtr]() -> std::string {
            auto alive = weakAlive.lock();
            if (!alive || !alive->load(std::memory_order_acquire)) return {};
            return editorPtr->uiSemanticTreeJson();
        };
    }

    auto host = std::make_unique<control::ControlHost>(
        endpointPath,
        [weakAlive, editorCtx](state::CommandEnvelope env) {
            auto alive = weakAlive.lock();
            if (!alive || !alive->load(std::memory_order_acquire)) return;
            editorCtx->submitCommand(std::move(env));
        },
        [weakAlive, editorCtx](std::string_view reqId) -> std::optional<state::CommandReceipt> {
            auto alive = weakAlive.lock();
            if (!alive || !alive->load(std::memory_order_acquire)) return std::nullopt;
            return editorCtx->findReceipt(reqId);
        },
        std::move(uiTreeReader)
    );
    auto* hostPtr = host.get();
    {
        std::lock_guard lock(mControlMutex);
        mControlHost = std::move(host);
    }

    editorPtr->setUiSemanticTreeEnabled(cfg.enabled && cfg.debugEnabled);
    std::string error;
    if (hostPtr->applyConfig(cfg, error)) {
        mControlSnapshotDirty.store(true, std::memory_order_release);
        mControlActive.store(true, std::memory_order_release);
        log::info(mHost.context(), "Agent control listening on 127.0.0.1:{}", hostPtr->boundPort());
        return;
    }

    editorPtr->setUiSemanticTreeEnabled(false);
    std::unique_ptr<control::ControlHost> failed;
    {
        std::lock_guard lock(mControlMutex);
        failed            = std::move(mControlHost);
        mControlLastError = error;
    }
    mControlActive.store(false, std::memory_order_release);
    if (failed) {
        failed->setUiTreeReader({});
        failed->stop();
    }
    log::warn(mHost.context(), "Agent control failed to start: {}", error);
}

void Playback::stopControlHost() noexcept {
    try {
        std::lock_guard opLock(mControlOpMutex);
        mControlActive.store(false, std::memory_order_release);
        std::unique_ptr<control::ControlHost> host;
        {
            std::lock_guard lock(mControlMutex);
            host = std::move(mControlHost);
        }
        if (host) {
            host->setUiTreeReader({});
            host->stop();
            host.reset();
        }
        editor::EditorRuntimeHost* editorPtr = nullptr;
        {
            std::lock_guard lock(mMutex);
            if (!mAbruptExit) editorPtr = mEditor.get();
        }
        if (editorPtr) editorPtr->setUiSemanticTreeEnabled(false);
    } catch (...) {
        mControlActive.store(false, std::memory_order_release);
    }
}

bool Playback::setAgentControlConfig(state::ControlConfig const& config, std::string& outError) {
    outError.clear();
    if (config.port < 0 || config.port > 65535) {
        outError = "Control port must be 0 (ephemeral) or in range 1..65535.";
        std::lock_guard lock(mControlMutex);
        mControlLastError = outError;
        return false;
    }

    std::lock_guard opLock(mControlOpMutex);
    return applyAgentControlConfigLocked(config, config, outError);
}

bool Playback::applyAgentControlConfigLocked(
    state::ControlConfig const& persistedConfig,
    state::ControlConfig const& effectiveConfig,
    std::string&                outError
) {
    outError.clear();
    std::filesystem::path              configPath;
    std::filesystem::path              endpointPath;
    control::ControlHost::ReadUiTreeFn uiTreeReader;
    {
        std::lock_guard lock(mControlMutex);
        configPath   = mControlConfigPath;
        endpointPath = mControlEndpointPath;
        uiTreeReader = mAgentUiTreeReader;
    }
    if (configPath.empty() || endpointPath.empty()) {
        auto pathsResult = mHost.system().storagePaths();
        if (auto const* paths = std::get_if<game::StoragePaths>(&pathsResult)) {
            if (configPath.empty() && !paths->config.empty()) {
                configPath = core::util::utf8ToPath(paths->config) / "config.json";
            }
            if (endpointPath.empty() && !paths->root.empty()) {
                endpointPath = core::util::utf8ToPath(paths->root) / "control-endpoint.json";
            }
        }
    }
    persistAgentControlConfig(configPath, persistedConfig);

    if (!effectiveConfig.enabled) {
        mControlActive.store(false, std::memory_order_release);
        std::unique_ptr<control::ControlHost> host;
        {
            std::lock_guard lock(mControlMutex);
            mPersistedControlConfig = persistedConfig;
            mControlConfig          = effectiveConfig;
            mControlConfigPath      = configPath;
            mControlEndpointPath    = endpointPath;
            mControlLastError.clear();
            host = std::move(mControlHost);
        }
        if (host) {
            host->setUiTreeReader({});
            host->stop();
            host.reset();
        }
        editor::EditorRuntimeHost* editorPtr = nullptr;
        {
            std::lock_guard lock(mMutex);
            if (!mAbruptExit) editorPtr = mEditor.get();
        }
        if (editorPtr) editorPtr->setUiSemanticTreeEnabled(false);
        return true;
    }

    std::weak_ptr<std::atomic<bool>> weakAlive;
    editor::EditorRuntimeHost*       editorPtr = nullptr;
    state::EditorContext*            editorCtx = nullptr;
    {
        std::lock_guard lock(mMutex);
        if (!mAbruptExit && mState == LifecycleState::Running && mEditor) {
            weakAlive = mOwnersAlive;
            editorPtr = mEditor.get();
            editorCtx = &mEditor->editorContext();
        }
    }
    {
        std::lock_guard lock(mControlMutex);
        mPersistedControlConfig = persistedConfig;
        mControlConfig          = effectiveConfig;
        mControlConfigPath      = configPath;
        mControlEndpointPath    = endpointPath;
    }
    if (!editorPtr || !editorCtx) {
        outError = "Playback is not running.";
        std::lock_guard lock(mControlMutex);
        mControlLastError = outError;
        return false;
    }
    if (endpointPath.empty()) {
        editorPtr->setUiSemanticTreeEnabled(false);
        outError = "Control endpoint path unavailable.";
        std::lock_guard lock(mControlMutex);
        mControlLastError = outError;
        return false;
    }

    if (!uiTreeReader) {
        uiTreeReader = [weakAlive, editorPtr]() -> std::string {
            auto alive = weakAlive.lock();
            if (!alive || !alive->load(std::memory_order_acquire)) return {};
            return editorPtr->uiSemanticTreeJson();
        };
    }

    control::ControlHost* hostPtr = nullptr;
    {
        std::lock_guard lock(mControlMutex);
        if (!mControlHost) {
            mControlHost = std::make_unique<control::ControlHost>(
                endpointPath,
                [weakAlive, editorCtx](state::CommandEnvelope env) {
                    auto alive = weakAlive.lock();
                    if (!alive || !alive->load(std::memory_order_acquire)) return;
                    editorCtx->submitCommand(std::move(env));
                },
                [weakAlive, editorCtx](std::string_view reqId) -> std::optional<state::CommandReceipt> {
                    auto alive = weakAlive.lock();
                    if (!alive || !alive->load(std::memory_order_acquire)) return std::nullopt;
                    return editorCtx->findReceipt(reqId);
                },
                std::move(uiTreeReader)
            );
        } else {
            mControlHost->setUiTreeReader(std::move(uiTreeReader));
        }
        hostPtr = mControlHost.get();
    }

    editorPtr->setUiSemanticTreeEnabled(effectiveConfig.enabled && effectiveConfig.debugEnabled);
    if (hostPtr->applyConfig(effectiveConfig, outError)) {
        mControlSnapshotDirty.store(true, std::memory_order_release);
        mControlActive.store(true, std::memory_order_release);
        std::lock_guard lock(mControlMutex);
        mControlLastError.clear();
        return true;
    }

    std::unique_ptr<control::ControlHost> failed;
    bool                                  stillDebug = false;
    {
        std::lock_guard lock(mControlMutex);
        mControlLastError = outError;
        if (mControlHost && !mControlHost->isRunning()) {
            failed = std::move(mControlHost);
            mControlActive.store(false, std::memory_order_release);
        } else if (mControlHost) {
            stillDebug = mControlHost->isDebugEnabled();
        }
    }
    editorPtr->setUiSemanticTreeEnabled(stillDebug);
    if (failed) {
        failed->setUiTreeReader({});
        failed->stop();
    }
    return false;
}

control::ControlHost::Status Playback::agentControlStatus() const {
    std::lock_guard lock(mControlMutex);
    if (mControlHost) {
        auto st = mControlHost->status();
        if (st.lastError.empty()) st.lastError = mControlLastError;
        return st;
    }
    return control::ControlHost::Status{
        .running      = false,
        .debugEnabled = mControlConfig.debugEnabled,
        .port         = 0,
        .address      = {},
        .maskedToken  = {},
        .lastError    = mControlLastError,
    };
}

std::string Playback::agentControlAiInstructions() const {
    std::lock_guard lock(mControlMutex);
    return mControlHost ? mControlHost->buildAiInstructions() : std::string{};
}

std::string Playback::agentControlMcpRegistrationCommand() const {
    std::lock_guard lock(mControlMutex);
    return mControlHost ? mControlHost->buildMcpRegistrationCommand() : std::string{};
}

void Playback::setAgentUiTreeReader(control::ControlHost::ReadUiTreeFn reader) {
    std::lock_guard lock(mControlMutex);
    mAgentUiTreeReader = reader;
    if (mControlHost) mControlHost->setUiTreeReader(std::move(reader));
}

void Playback::publishControlSnapshot() {
    if (!mControlActive.load(std::memory_order_acquire)) return;

    struct LastControlMeta {
        Playback const* owner         = nullptr;
        bool            replayActive  = false;
        bool            replayPaused  = false;
        bool            exportActive  = false;
        bool            editorVisible = false;
        bool            seekPending   = false;
        char const*     loadPhase     = "idle";
    };
    static LastControlMeta sLastMeta{};

    bool            debugEnabled = false;
    LastControlMeta lastMeta{};
    {
        std::lock_guard lock(mControlMutex);
        if (!mControlHost || !mControlHost->isRunning()) return;
        debugEnabled = mControlHost->isDebugEnabled();
        lastMeta     = sLastMeta;
    }

    auto&             editorCtx     = mEditor->editorContext();
    auto const        rev           = editorCtx.revision();
    auto const        telemetry     = mReplayer->worldDriverTelemetry();
    bool const        replayActive  = mReplayer->isActive();
    bool const        replayPaused  = telemetry.paused;
    bool const        exportActive  = mExport->isExportActive();
    bool const        editorVisible = editorCtx.editorVisible();
    bool const        seekPending   = editorCtx.previewFlags().seekPending;
    auto const        syncPhase     = mReplayer->worldSyncPhase();
    char const* const loadPhase     = [&]() -> char const* {
        if (telemetry.sessionFailed) return "failed";
        switch (syncPhase) {
        case core::replay::WorldSync::Phase::Leaving:
        case core::replay::WorldSync::Phase::CleaningUp:
            return "closing";
        case core::replay::WorldSync::Phase::Launching:
            return "loading";
        case core::replay::WorldSync::Phase::Active:
            return mReplayer->isReplayWorldReady() ? "ready" : "loading";
        case core::replay::WorldSync::Phase::Failed:
            return "failed";
        case core::replay::WorldSync::Phase::Idle:
            return !replayActive ? "idle" : (mReplayer->isReplayWorldReady() ? "ready" : "loading");
        }
        return "idle";
    }();
    auto const        now           = std::chrono::steady_clock::now();
    bool const        force         = mControlSnapshotDirty.exchange(false, std::memory_order_acq_rel);
    bool const        firstPublish =
        (mLastControlPublish.time_since_epoch().count() == 0) || (lastMeta.owner != this);
    bool const stateChanged = (rev != mLastControlRevision) || (replayActive != lastMeta.replayActive)
                           || (exportActive != lastMeta.exportActive)
                           || (std::string_view(loadPhase) != std::string_view(lastMeta.loadPhase))
                           || (replayPaused != lastMeta.replayPaused) || (editorVisible != lastMeta.editorVisible)
                           || (seekPending != lastMeta.seekPending);
    bool const tickChanged = replayActive && !replayPaused && (telemetry.currentTick != mLastControlTick);
    bool const elapsed     = firstPublish || ((now - mLastControlPublish) >= std::chrono::milliseconds(100));
    if (!force && !stateChanged && !tickChanged && !elapsed) return;

    auto snap              = std::make_shared<state::ControlSnapshot>();
    snap->revision         = rev;
    snap->frameSeq         = editorCtx.frameSeq();
    snap->seekGeneration   = mReplayer->seekFinishCount();
    snap->pid              = control::currentProcessId();
    snap->platform         = control::currentPlatformName();
    snap->loadPhase        = loadPhase;
    snap->replayActive     = replayActive;
    snap->replayPaused     = replayPaused;
    snap->exportActive     = exportActive;
    snap->recordingVisible = mEditor->binding().recordingVm.isDialogVisible();
    snap->editor           = editorCtx.snapshot();
    snap->editorVisible    = snap->editor.editorVisible;
    snap->browserVisible   = snap->editor.browser.visible;
    if (snap->editor.followingRecordedPlayer) {
        snap->cameraMode = snap->editor.followThirdPerson ? "3p" : "1p";
    } else if (!snap->editor.previewFreeView && snap->editor.timelinePreviewActive) {
        snap->cameraMode = "timeline";
    } else {
        snap->cameraMode = "free";
    }
    snap->telemetry = telemetry;
    snap->scopes    = {"read", "edit", "export"};
    if (debugEnabled) snap->scopes.emplace_back("debug");
    snap->capturedAt = formatUtcIso8601(std::chrono::system_clock::now());

    mLastControlRevision = rev;
    mLastControlTick     = telemetry.currentTick;
    mLastControlPublish  = now;

    std::lock_guard lock(mControlMutex);
    sLastMeta = LastControlMeta{
        .owner         = this,
        .replayActive  = replayActive,
        .replayPaused  = replayPaused,
        .exportActive  = exportActive,
        .editorVisible = editorVisible,
        .seekPending   = seekPending,
        .loadPhase     = loadPhase,
    };
    if (mControlHost && mControlHost->isRunning()) {
        mControlHost->publishSnapshot(std::move(snap));
    }
}
} // namespace playback
