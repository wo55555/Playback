#include "playback/platform/windows/mc/Context.h"
#include "mc/client/sound/SoundEngine.h"
#include "mc/deps/core/file/Path.h"
#include "playback/audio/AudioHooks.h"
#include "playback/audio/FmodMinimal.h"
#include "playback/core/replay/ReplayMemorySoundCache.h"
#include "playback/platform/windows/WindowsFmodGainStage.h"
#include "playback/platform/windows/audio/MemorySoundHooks.h"
#include <Windows.h>
#include <chrono>
#include <format>

namespace playback::game {
namespace hooks = playback::audio::hooks;
using namespace playback::audio::fmod;
struct MixerCapture {
    hooks::FmodSystemSnapshot         owner;
    void*                             master{};
    void*                             dsp{};
    bool                              attached{}, releasePending{};
    std::atomic_bool                  accepting{}, released{}, fault{};
    std::atomic_uint32_t              active{};
    uint32_t                          rate{};
    uint64_t                          sequence{}, frames{};
    Ticket                            ticket;
    std::function<void(AudioChunk)>   chunk;
    std::function<void(AudioReceipt)> done;
};
namespace {
using Mixer = std::shared_ptr<MixerCapture>;
struct DspFunctions {
    void* reserved[11];
    FMOD_RESULT(PB_F_CALLBACK* getUserData)(FMOD_DSP_STATE*, void**);
};
int PB_F_CALLBACK createMixer(FMOD_DSP_STATE* s) {
    auto* api  = static_cast<DspFunctions*>(s->functions);
    void* data = nullptr;
    if (!api || !api->getUserData || api->getUserData(s, &data) || !data) return 31;
    s->plugindata = new (std::nothrow) Mixer(*static_cast<Mixer*>(data));
    return s->plugindata ? FMOD_OK : 38;
}
int PB_F_CALLBACK releaseMixer(FMOD_DSP_STATE* s) {
    auto* box = static_cast<Mixer*>(s->plugindata);
    if (box) (*box)->released.store(true);
    delete box;
    s->plugindata = nullptr;
    return FMOD_OK;
}
int PB_F_CALLBACK readMixer(FMOD_DSP_STATE* s, float* in, float* out, unsigned length, int channels, int* outChannels) {
    if (!in || !out || !outChannels || channels <= 0 || channels > UINT16_MAX) return 31;
    *outChannels = channels;
    auto count   = size_t(length) * channels;
    if (in != out) std::memcpy(out, in, count * sizeof(float));
    auto* box = static_cast<Mixer*>(s->plugindata);
    if (!box || !length) return FMOD_OK;
    auto state = *box;
    ++state->active;
    if (state->accepting.load()) try {
            using namespace std::chrono;
            AudioChunk chunk;
            chunk.sequence    = state->sequence++;
            chunk.timestampNs = duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
            chunk.format      = {state->rate, static_cast<uint16_t>(channels)};
            chunk.interleavedPcm.assign(in, in + count);
            state->chunk(std::move(chunk));
            state->frames += length;
        } catch (...) {
            state->fault     = true;
            state->accepting = false;
        }
    --state->active;
    return FMOD_OK;
}
template <class Fn>
Fn fmodFunction(char const* name) {
    auto dll = GetModuleHandleW(L"fmod.dll");
    return dll ? reinterpret_cast<Fn>(GetProcAddress(dll, name)) : nullptr;
}
using GetFormat = int (*)(void*, int*, int*, int*);
struct Position {
    float x, y, z;
};
using ListenerFn = int (*)(void*, int, Position*, Position*, Position*, Position*);
struct ListenerBaseline {
    void*      system;
    uint64_t   generation;
    ListenerFn set;
    Position   position{}, velocity{}, forward{}, up{};

    bool operator()() {
        auto owner = hooks::acquireSystemLease(system, generation);
        return owner ? set(system, 0, &position, &velocity, &forward, &up) == FMOD_OK
                     : hooks::hasConfirmedSystemRelease(system, generation);
    }
};
} // namespace
bool native::audioReady() {
    auto& a = hooks::fmodApi();
    return hooks::currentSystem() && a.getMasterChannelGroup && a.createDSP && a.groupAddDSP && a.groupRemoveDSP
        && a.dspRelease && fmodFunction<GetFormat>("FMOD_System_GetSoftwareFormat");
}
namespace audio {
namespace {
using namespace native;

class WindowsAudioDriver final : public game::IAudioCap {
    game::Context& mContext;

public:
    explicit WindowsAudioDriver(game::Context& context) : mContext(context) {}
    Status setListener(AudioListenerData const&) override;
    Status playMemorySound(MemorySoundPlayRequest const&) override;
    Result<Ticket> startCapture(std::function<void(AudioChunk)>, std::function<void(AudioReceipt)>) override;
    Status stopCapture() override;
    Status setMasterGain(std::optional<float>) override;
    Status drainReceipts() override;
    Status releaseAudioResources() override;
};

Status WindowsAudioDriver::setListener(AudioListenerData const& listener) {
    auto& c = mContext;
    if (!c.onOwner()) return wrongThread(__func__);
    if (!listener.valid) {
        if (c.restoreListener && !c.restoreListener()) return busy(__func__);
        c.restoreListener = {};
        c.listener        = {};
        return okStatus();
    }
    if (!core::replay::isValidAudioListenerPos(listener.x, listener.y, listener.z)) return invalid(__func__);
    auto lease = hooks::acquireCurrentSystemLease();
    auto get   = fmodFunction<ListenerFn>("FMOD_System_Get3DListenerAttributes");
    auto set   = fmodFunction<ListenerFn>("FMOD_System_Set3DListenerAttributes");
    if (!lease || !get || !set) return unavailable(__func__);
    if (c.restoreListener) {
        auto const* saved = c.restoreListener.target<ListenerBaseline>();
        if (!saved) return busy(__func__);
        if (saved->system != lease.system() || saved->generation != lease.generation()) {
            if (!hooks::hasConfirmedSystemRelease(saved->system, saved->generation)) return busy(__func__);
            c.restoreListener = {};
            c.listener        = {};
        }
    }
    ListenerBaseline current{lease.system(), lease.generation(), set};
    if (get(current.system, 0, &current.position, &current.velocity, &current.forward, &current.up))
        return failed(__func__);
    Position position{listener.x, listener.y, listener.z};
    if (set(current.system, 0, &position, &current.velocity, &current.forward, &current.up)) return failed(__func__);
    if (!c.restoreListener) c.restoreListener = current;
    c.listener = listener;
    return okStatus();
}
Status WindowsAudioDriver::playMemorySound(MemorySoundPlayRequest const& r) try {
    auto& c = mContext;
    if (!c.onOwner()) return wrongThread(__func__);
    if (!core::replay::isValidMemorySoundRequest({r.bytes.size(), r.volume, r.pitch, r.minDistance, r.maxDistance}))
        return invalid(__func__);
    auto ci = clientInstance();
    if (!ci || !playback::audio::isMemorySoundHooked()) return unavailable(__func__);
    auto engine = ci->getSoundEngine().get();
    if (!engine) return unavailable(__func__);
    auto  slot                                    = c.nextSound++ % c.sounds.size();
    auto& bytes                                   = c.sounds[slot];
    bytes                                         = r.bytes;
    auto                                    alias = std::format("playback_mem/{:016x}#{}", r.contentHash, slot);
    playback::audio::MemorySoundReplayScope scope;
    auto                                    handle = playback::audio::playMemorySound(
        *engine,
        ::Core::Path(alias),
        reinterpret_cast<char const*>(bytes.data()),
        bytes.size(),
        r.is3D,
        r.minDistance,
        r.maxDistance,
        r.volume,
        r.pitch,
        r.useLegacyMaxDistance,
        r.isTTS
    );
    if (handle == UINT64_MAX) return failed(__func__);
    return okStatus();
} catch (...) {
    return failed(__func__);
}
Result<Ticket> WindowsAudioDriver::startCapture(
    std::function<void(AudioChunk)> chunk, std::function<void(AudioReceipt)> done
) {
    auto& c = mContext;
    if (!c.onOwner()) return wrongThread(__func__);
    if (!chunk || !done) return invalid(__func__);
    if (c.mixer || c.audioDispatch) return busy(__func__);
    auto lease = hooks::acquireCurrentSystemLease();
    if (!lease || !audioReady()) return unavailable(__func__);
    auto& api    = hooks::fmodApi();
    auto  state  = std::make_shared<MixerCapture>();
    state->owner = {lease.system(), lease.generation()};
    int  rate{}, mode{}, raw{};
    auto getFormat = fmodFunction<GetFormat>("FMOD_System_GetSoftwareFormat");
    if (!getFormat || getFormat(lease.system(), &rate, &mode, &raw) || rate <= 0
        || api.getMasterChannelGroup(lease.system(), &state->master) || !state->master)
        return unavailable(__func__);
    state->rate = rate;
    FMOD_DSP_DESCRIPTION desc{};
    desc.pluginsdkversion = FMOD_PLUGIN_SDK_VERSION;
    std::memcpy(desc.name, "Playback PCM", 13);
    desc.version          = 1;
    desc.numinputbuffers  = 1;
    desc.numoutputbuffers = 1;
    desc.create           = createMixer;
    desc.release          = releaseMixer;
    desc.read             = readMixer;
    desc.userdata         = &state;
    if (api.createDSP(lease.system(), &desc, &state->dsp) || !state->dsp) return failed(__func__);
    if (api.groupAddDSP(state->master, FMOD_CHANNELCONTROL_DSP_TAIL, state->dsp)) {
        state->releasePending = api.dspRelease(state->dsp) == FMOD_OK;
        if (!state->released) c.mixer = state;
        return failed(__func__);
    }
    state->attached  = true;
    state->ticket    = c.ticket();
    state->chunk     = std::move(chunk);
    state->done      = std::move(done);
    c.mixer          = state;
    state->accepting = true;
    return state->ticket;
}
Status WindowsAudioDriver::stopCapture() {
    auto& c = mContext;
    if (!c.onOwner()) return wrongThread(__func__);
    auto state = c.mixer;
    if (!state) return okStatus();
    state->accepting = false;
    if (state->active) return busy(__func__);
    auto [system, generation] = state->owner;
    if (state->released || hooks::hasConfirmedSystemRelease(system, generation)) return okStatus();
    auto lease = hooks::acquireSystemLease(system, generation);
    if (!lease) return busy(__func__);
    auto& api = hooks::fmodApi();
    if (state->attached) {
        if (api.groupRemoveDSP(state->master, state->dsp)) return busy(__func__);
        state->attached = false;
    }
    if (!state->releasePending) state->releasePending = api.dspRelease(state->dsp) == FMOD_OK;
    if (!state->releasePending) return busy(__func__);
    return okStatus();
}
Status WindowsAudioDriver::drainReceipts() {
    auto& c = mContext;
    if (!c.onOwner()) return wrongThread(__func__);
    if (c.audioDispatch) return busy(__func__);
    auto state = c.mixer;
    if (!state) return okStatus();
    bool lost = hooks::hasConfirmedSystemRelease(state->owner.system, state->owner.generation);
    if (lost || state->released) {
        if (state->accepting.exchange(false)) state->fault = true;
    }
    if (state->accepting) return busy(__func__);
    auto stopped = stopCapture();
    if (!isOk(stopped) || state->active || (!lost && !state->released)) return busy(__func__);
    c.mixer.reset();
    if (state->done) {
        AudioReceipt receipt{state->ticket, TaskOutcome::Executed, state->frames, {}};
        if (state->fault) {
            receipt.outcome = TaskOutcome::Cancelled;
            receipt.error   = failed("audio.capture");
        }
        c.audioDispatch = true;
        invokeSafe(state->done, std::move(receipt));
        c.audioDispatch = false;
    }
    return okStatus();
}
Status WindowsAudioDriver::setMasterGain(std::optional<float> gain) {
    auto& c = mContext;
    if (!c.onOwner()) return wrongThread(__func__);
    if (!core::replay::isValidMasterGain(gain)) return invalid(__func__);
    if (!gain && !c.gain) return okStatus();
    if (!c.gain) c.gain = std::make_shared<platform::windows::WindowsFmodGainStage>();
    if (!c.gain->apply(gain.value_or(1.f), gain.has_value())) return busy(__func__);
    if (!gain) c.gain.reset();
    return okStatus();
}
Status WindowsAudioDriver::releaseAudioResources() {
    auto& c = mContext;
    if (!c.onOwner()) return wrongThread(__func__);
    if (c.audioDispatch) return busy(__func__);
    auto stop     = stopCapture();
    auto drained  = drainReceipts();
    auto gain     = setMasterGain({});
    auto listener = setListener({});
    if (!isOk(stop) || !isOk(drained) || !isOk(gain) || !isOk(listener) || c.mixer) return busy(__func__);
    c.sounds    = {};
    c.nextSound = 0;
    return okStatus();
}
} // namespace
} // namespace audio
} // namespace playback::game

namespace playback::platform::windows::drivers {
std::unique_ptr<game::IAudioCap> makeAudioDriver(game::Context& c) {
    return std::make_unique<game::audio::WindowsAudioDriver>(c);
}
} // namespace playback::platform::windows::drivers
