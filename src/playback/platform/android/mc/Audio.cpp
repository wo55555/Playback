#include "playback/audio/AudioHooks.h"
#include "playback/audio/FmodMinimal.h"
#include "playback/platform/android/audio/AndroidAudioHooks.h"
#include "playback/platform/android/audio/AndroidFmodGainStage.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/platform/android/mc/RuntimeInternal.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <dlfcn.h>

namespace playback::game {
namespace hooks = playback::audio::hooks;
namespace fmod  = playback::audio::fmod;
namespace {
using namespace fmod;
// FMOD 2.02 DSP_STATE_FUNCTIONS prefix, as used by AndroidFmodGainStage.
struct DspFunctions {
    void *alloc, *realloc, *free;
    int(PB_F_CALLBACK* sampleRate)(FMOD_DSP_STATE*, int*);
    void *blockSize, *dft, *pan, *speakerMode, *clock, *listenerAttributes, *log;
    int(PB_F_CALLBACK* userData)(FMOD_DSP_STATE*, void**);
};
struct Block {
    std::array<float, 16384> data;
    uint32_t                 count{};
    uint16_t                 channels{};
    int64_t                  time{};
};
struct Capture {
    void *                            system{}, *master{}, *dsp{};
    uint64_t                          generation{};
    bool                              attached{}, submitted{}, draining{};
    std::atomic_bool                  stopping{}, released{}, overflow{};
    std::atomic_uint64_t              head{}, tail{};
    std::array<Block, 64>             queue;
    uint32_t                          rate{};
    AudioReceipt                      receipt;
    std::function<void(AudioChunk)>   chunk;
    std::function<void(AudioReceipt)> done;
};
int PB_F_CALLBACK create(FMOD_DSP_STATE* state) {
    if (!state || !state->functions) return 1;
    auto  api = static_cast<DspFunctions*>(state->functions);
    void* ptr{};
    int   rate{};
    if (!api->userData || !api->sampleRate || api->userData(state, &ptr) || !ptr || api->sampleRate(state, &rate)
        || rate <= 0)
        return 1;
    auto holder = static_cast<std::shared_ptr<Capture>*>(ptr);
    auto owned  = new (std::nothrow) std::shared_ptr<Capture>(*holder);
    if (!owned) return 1;
    (*owned)->rate    = uint32_t(rate);
    state->plugindata = owned;
    return FMOD_OK;
}
int PB_F_CALLBACK release(FMOD_DSP_STATE* state) {
    auto holder = static_cast<std::shared_ptr<Capture>*>(std::exchange(state->plugindata, nullptr));
    if (holder) {
        (*holder)->released.store(true);
        delete holder;
    }
    return FMOD_OK;
}
int PB_F_CALLBACK
read(FMOD_DSP_STATE* state, float* input, float* output, unsigned frames, int channels, int* outChannels) {
    if (!input || !output || channels <= 0 || channels > 32) return 1;
    if (outChannels) *outChannels = channels;
    auto count = size_t(frames) * channels;
    if (input != output) std::memmove(output, input, count * sizeof(float));
    if (!state || !state->plugindata || !frames) return FMOD_OK;
    auto& session = **static_cast<std::shared_ptr<Capture>*>(state->plugindata);
    if (session.stopping.load()) return FMOD_OK;
    auto  index = session.head.load(std::memory_order_relaxed);
    auto& block = session.queue[index % session.queue.size()];
    if (index - session.tail.load(std::memory_order_acquire) >= session.queue.size() || count > block.data.size()) {
        session.overflow.store(true);
        session.stopping.store(true);
        return FMOD_OK;
    }
    using namespace std::chrono;
    block.time     = duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
    block.channels = uint16_t(channels);
    block.count    = uint32_t(count);
    std::copy_n(input, count, block.data.begin());
    session.head.store(index + 1, std::memory_order_release);
    return FMOD_OK;
}
struct Voice {
    void*    system;
    uint64_t generation;
    void*    sound;
    void*    channel;
};
struct Vector {
    float x, y, z;
};
constexpr unsigned FMOD_3D               = 0x10u;
constexpr unsigned FMOD_3D_LINEARROLLOFF = 0x00200000u;
using Set3DAttributes     = int (*)(void*, Vector const*, Vector const*);
using Set3DMinMaxDistance = int (*)(void*, float, float);
template <class Fn>
Fn spatialFunction(char const* name, uintptr_t platform::android::AndroidGameAnchors::*stub) {
    if (auto symbol = dlsym(RTLD_DEFAULT, name)) return reinterpret_cast<Fn>(symbol);
    auto const& anchors = runtime().anchors();
    auto const  va      = anchors.*stub;
    if (!anchors.textStart || anchors.textEnd <= anchors.textStart || (va & 3u)
        || !platform::android::detail::isCodePtrInImage(va, anchors))
        return nullptr;
    return reinterpret_cast<Fn>(va);
}
using Listener = int (*)(void*, int, Vector const*, Vector const*, Vector const*, Vector const*);
Listener listenerApi() {
    return reinterpret_cast<Listener>(dlsym(RTLD_DEFAULT, "FMOD_System_Set3DListenerAttributes"));
}
Error busy() { return failure(ErrorCode::Busy, "audio", "Audio callbacks or native release pending"); }
Error invalid(char const* name) { return failure(ErrorCode::InvalidArgument, name, "Invalid audio request"); }
} // namespace
struct AudioState {
    std::shared_ptr<Capture>                capture;
    platform::android::AndroidFmodGainStage gain;
    bool                                    gainActive{};
    std::vector<Voice>                      voices;
    AudioListenerData                       listener;
};
namespace {
AudioState& state(Context& c) {
    if (!c.audio) c.audio = std::make_shared<AudioState>();
    return *c.audio;
}
bool retire(Voice const& v) {
    if (hooks::hasConfirmedSystemRelease(v.system, v.generation)) return true;
    auto lease = hooks::acquireSystemLease(v.system, v.generation);
    if (!lease) return false;
    auto const& api = hooks::fmodApi();
    if (v.channel && api.channelStop) (void)api.channelStop(v.channel);
    return api.soundRelease && api.soundRelease(v.sound) == FMOD_OK;
}
} // namespace
bool memoryAudioAvailable() {
    hooks::FmodCallScope call;
    if (!call || !hooks::currentSystem()) return false;
    auto const& a = hooks::fmodApi();
    return a.createSound && a.playSound && a.channelSetVolume && a.channelSetPitch && a.channelSetPaused
        && a.soundRelease && a.channelStop;
}
bool audioCaptureAvailable() {
    hooks::FmodCallScope call;
    if (!call || !hooks::currentSystem()) return false;
    auto const& a = hooks::fmodApi();
    return a.createDSP && a.groupAddDSP && a.groupRemoveDSP && a.dspRelease && a.getMasterChannelGroup;
}
bool spatialAudioAvailable() {
    hooks::FmodCallScope call;
    return call && listenerApi() && hooks::currentSystem();
}
namespace audio {
Status setListener(Context& c, AudioListenerData const& listener) {
    std::lock_guard lock(c.audioMutex);
    auto&           a = state(c);
    if (!listener.valid) {
        a.listener = {};
        return okStatus();
    }
    if (!std::isfinite(listener.x) || !std::isfinite(listener.y) || !std::isfinite(listener.z))
        return invalid("setListener");
    hooks::FmodCallScope call;
    auto                 set = listenerApi();
    if (!call || !set) return unavailable("setListener");
    auto   lease = hooks::acquireCurrentSystemLease();
    Vector pos{listener.x, listener.y, listener.z};
    if (!lease || set(lease.system(), 0, &pos, nullptr, nullptr, nullptr) != FMOD_OK) return unavailable("setListener");
    a.listener = listener;
    return okStatus();
}
Status playMemorySound(Context& c, MemorySoundPlayRequest const& sound) {
    if (sound.bytes.empty() || sound.bytes.size() > 16u * 1024 * 1024 || !std::isfinite(sound.volume)
        || !std::isfinite(sound.pitch) || sound.volume < 0 || sound.pitch <= 0)
        return invalid("playMemorySound");
    if (!memoryAudioAvailable()) return unavailable("playMemorySound");
    std::lock_guard      lock(c.audioMutex);
    auto&                audioState = state(c);
    auto&                voices     = audioState.voices;
    hooks::FmodCallScope call;
    if (!call) return unavailable("playMemorySound");
    Set3DAttributes     setAttributes{};
    Set3DMinMaxDistance setDistance{};
    Vector              position{}, velocity{};
    float               minDistance{}, maxDistance{};
    if (sound.is3D) {
        using platform::android::AndroidGameAnchors;
        setAttributes = spatialFunction<Set3DAttributes>(
            "_ZN4FMOD14ChannelControl15set3DAttributesEPK11FMOD_VECTORS3_",
            &AndroidGameAnchors::fmodChannelSet3DAttributesPltVa
        );
        setDistance = spatialFunction<Set3DMinMaxDistance>(
            "_ZN4FMOD5Sound19set3DMinMaxDistanceEff",
            &AndroidGameAnchors::fmodSoundSet3DMinMaxDistancePltVa
        );
        if (!setAttributes || !setDistance) return unavailable("playMemorySound");
        if (!std::isfinite(sound.minDistance) || !std::isfinite(sound.maxDistance)) return invalid("playMemorySound");
        minDistance = std::max(0.01f, sound.minDistance);
        maxDistance = std::max(minDistance + 0.01f, sound.maxDistance);
        if (maxDistance <= minDistance) return invalid("playMemorySound");
        // Memory sound events carry no emitter coordinates. Start at the last known listener position.
        auto const& listener = audioState.listener;
        if (listener.valid) position = {listener.x, listener.y, listener.z};
    }
    if (voices.size() >= 64) {
        if (!retire(voices.front())) return busy();
        voices.erase(voices.begin());
    }
    auto lease = hooks::acquireCurrentSystemLease();
    if (!lease) return unavailable("playMemorySound");
    auto const&            api = hooks::fmodApi();
    FMOD_CREATESOUNDEXINFO info{};
    info.length = uint32_t(sound.bytes.size());
    auto mode = FMOD_OPENMEMORY | FMOD_CREATESAMPLE | FMOD_LOOP_OFF | FMOD_IGNORETAGS
              | (sound.is3D ? FMOD_3D | FMOD_3D_LINEARROLLOFF : FMOD_2D);
    Voice v{lease.system(), lease.generation(), nullptr, nullptr};
    if (api.createSound(v.system, reinterpret_cast<char const*>(sound.bytes.data()), mode, &info, &v.sound) || !v.sound)
        return unavailable("createSound");
    if ((sound.is3D && setDistance(v.sound, minDistance, maxDistance))
        || api.playSound(v.system, v.sound, nullptr, 1, &v.channel) || !v.channel
        || api.channelSetVolume(v.channel, sound.volume) || api.channelSetPitch(v.channel, sound.pitch)
        || (sound.is3D && setAttributes(v.channel, &position, &velocity))
        || api.channelSetPaused(v.channel, 0)) {
        if (v.channel) api.channelStop(v.channel);
        if (api.soundRelease(v.sound)) voices.push_back(v);
        return unavailable("playMemorySound");
    }
    voices.push_back(v);
    return okStatus();
}
Result<Ticket> startCapture(Context& c, std::function<void(AudioChunk)> chunk, std::function<void(AudioReceipt)> done) {
    if (!chunk || !done) return invalid("startCapture");
    if (!audioCaptureAvailable()) return unavailable("startCapture");
    std::lock_guard lock(c.audioMutex);
    auto&           a = state(c);
    if (a.capture) return busy();
    hooks::FmodCallScope call;
    if (!call) return unavailable("startCapture");
    auto lease = hooks::acquireCurrentSystemLease();
    if (!lease) return unavailable("startCapture");
    auto const& api     = hooks::fmodApi();
    auto        session = std::make_shared<Capture>();
    session->system     = lease.system();
    session->generation = lease.generation();
    FMOD_DSP_DESCRIPTION desc{};
    desc.pluginsdkversion = FMOD_PLUGIN_SDK_VERSION;
    std::strcpy(desc.name, "Playback PCM");
    desc.version         = 1;
    desc.numinputbuffers = desc.numoutputbuffers = 1;
    desc.create                                  = create;
    desc.release                                 = release;
    desc.read                                    = read;
    desc.userdata                                = &session;
    if (api.getMasterChannelGroup(session->system, &session->master) || !session->master
        || api.createDSP(session->system, &desc, &session->dsp) || !session->dsp)
        return unavailable("startCapture", "Master DSP unavailable");
    if (api.groupAddDSP(session->master, FMOD_CHANNELCONTROL_DSP_TAIL, session->dsp)) {
        session->stopping  = true;
        session->submitted = api.dspRelease(session->dsp) == FMOD_OK;
        if (!session->released) a.capture = session;
        return unavailable("startCapture", "Cannot attach DSP");
    }
    session->attached       = true;
    session->chunk          = std::move(chunk);
    session->done           = std::move(done);
    session->receipt.ticket = c.ticket();
    a.capture               = session;
    return session->receipt.ticket;
}
Status stopCapture(Context& c) {
    std::lock_guard lock(c.audioMutex);
    if (!c.audio || !c.audio->capture) return okStatus();
    auto& s    = *c.audio->capture;
    s.stopping = true;
    if (s.released || s.submitted) return okStatus();
    if (hooks::hasConfirmedSystemRelease(s.system, s.generation)) {
        s.released = true;
        return okStatus();
    }
    hooks::FmodCallScope call;
    if (!call) return busy();
    auto lease = hooks::acquireSystemLease(s.system, s.generation);
    if (!lease) return busy();
    auto const& api = hooks::fmodApi();
    if (s.attached && api.groupRemoveDSP(s.master, s.dsp) != FMOD_OK) return busy();
    s.attached = false;
    if (api.dspRelease(s.dsp) != FMOD_OK) return busy();
    s.submitted = true;
    return okStatus();
}
Status setMasterGain(Context& c, std::optional<float> gain) {
    if (gain && (!std::isfinite(*gain) || *gain < 0)) return invalid("setMasterGain");
    std::lock_guard lock(c.audioMutex);
    auto&           a = state(c);
    if (!gain && !a.gainActive) return okStatus();
    if (gain ? !a.gain.apply(*gain, true) : !a.gain.reset()) return unavailable("setMasterGain");
    a.gainActive = gain.has_value();
    return okStatus();
}
Status drainReceipts(Context& c) {
    std::unique_lock lock(c.audioMutex);
    if (!c.audio || !c.audio->capture) return okStatus();
    auto s = c.audio->capture;
    if (s->draining) return busy();
    s->draining = true;
    lock.unlock();
    auto end = s->head.load(std::memory_order_acquire);
    while (s->tail.load() < end) {
        auto  i     = s->tail.load();
        auto& block = s->queue[i % s->queue.size()];
        try {
            AudioChunk chunk{
                i,
                block.time,
                {s->rate,            block.channels                  },
                {block.data.begin(), block.data.begin() + block.count}
            };
            if (s->chunk) s->chunk(std::move(chunk));
            s->receipt.framesDelivered += block.count / block.channels;
        } catch (...) {
            s->overflow = true;
            s->stopping = true;
        }
        s->tail.store(i + 1, std::memory_order_release);
    }
    if (s->stopping && !s->released) (void)stopCapture(c);
    lock.lock();
    if (!s->released || s->tail.load() != s->head.load()) {
        s->draining = false;
        return busy();
    }
    if (s->overflow) {
        s->receipt.outcome = TaskOutcome::Evicted;
        s->receipt.error   = failure(ErrorCode::Evicted, "startCapture", "PCM buffer or consumer failed");
    }
    lock.unlock();
    if (s->done) try {
            s->done(std::move(s->receipt));
        } catch (...) {}
    lock.lock();
    c.audio->capture.reset();
    return okStatus();
}
Status releaseAudioResources(Context& c) {
    auto stop    = stopCapture(c);
    auto drained = drainReceipts(c);
    auto gain    = setMasterGain(c, {});
    if (!isOk(stop) || !isOk(drained) || !isOk(gain)) return busy();
    std::lock_guard lock(c.audioMutex);
    if (c.audio) {
        hooks::FmodCallScope call;
        if (!c.audio->voices.empty() && !call) return busy();
        std::erase_if(c.audio->voices, retire);
        if (!c.audio->voices.empty()) return busy();
        c.audio.reset();
    }
    return okStatus();
}
} // namespace audio
} // namespace playback::game
