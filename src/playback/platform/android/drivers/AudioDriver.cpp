#include "playback/audio/AudioHooks.h"
#include "playback/audio/FmodMinimal.h"
#include "playback/core/replay/ReplayMemorySoundCache.h"
#include "playback/platform/android/audio/AndroidAudioHooks.h"
#include "playback/platform/android/audio/AndroidFmodGainStage.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/utils/Log.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <dlfcn.h>
#include <optional>
#include <utility>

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
    std::atomic_uint64_t              head{}, tail{}, droppedBlocks{};
    std::array<Block, 1024>           queue;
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
    if (count > block.data.size()) {
        session.overflow.store(true);
        session.stopping.store(true);
        return FMOD_OK;
    }
    if (index - session.tail.load(std::memory_order_acquire) >= session.queue.size()) {
        session.overflow.store(true);
        session.droppedBlocks.fetch_add(1, std::memory_order_relaxed);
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
using GetListener = int (*)(void*, int, Vector*, Vector*, Vector*, Vector*);
using SetListener = int (*)(void*, int, Vector const*, Vector const*, Vector const*, Vector const*);
struct ListenerBaseline {
    void*    system;
    uint64_t generation;
    Vector   position{}, velocity{}, forward{}, up{};
};
SetListener listenerApi() {
    return reinterpret_cast<SetListener>(dlsym(RTLD_DEFAULT, "FMOD_System_Set3DListenerAttributes"));
}
Error busy() { return failure(ErrorCode::Busy, "audio", "Audio callbacks or native release pending"); }
Error invalid(char const* name) { return failure(ErrorCode::InvalidArgument, name, "Invalid audio request"); }
} // namespace
struct AudioState {
    std::shared_ptr<Capture>                capture;
    platform::android::AndroidFmodGainStage gain;
    bool                                    gainActive{};
    std::vector<Voice>                      voices;
    std::optional<ListenerBaseline>          listener;
};
namespace {
AudioState& state(Context& c) {
    if (!c.audio) c.audio = std::make_shared<AudioState>();
    return *c.audio;
}
Status restoreListenerLocked(Context& c) {
    if (!c.audio || !c.audio->listener) return okStatus();
    auto const& saved = *c.audio->listener;
    if (!hooks::hasConfirmedSystemRelease(saved.system, saved.generation)) {
        hooks::FmodCallScope call;
        if (!call) return busy();
        auto lease = hooks::acquireSystemLease(saved.system, saved.generation);
        auto set   = listenerApi();
        if (!lease || !set
            || set(saved.system, 0, &saved.position, &saved.velocity, &saved.forward, &saved.up) != FMOD_OK)
            return busy();
    }
    c.audio->listener.reset();
    return okStatus();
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
    // Memory events lack emitter coordinates. Use WorldDriver's recorder-relative gain, as on Windows.
    return false;
}
namespace audio {
namespace {
class AndroidAudioDriver final : public game::IAudioCap {
    Context& mContext;

public:
    explicit AndroidAudioDriver(Context& c) noexcept : mContext(c) {}
    Status setListener(AudioListenerData const&) override;
    Status playMemorySound(MemorySoundPlayRequest const&) override;
    Result<Ticket> startCapture(std::function<void(AudioChunk)>, std::function<void(AudioReceipt)>) override;
    Status stopCapture() override;
    Status setMasterGain(std::optional<float>) override;
    Status drainReceipts() override;
    Status releaseAudioResources() override;
};

Status AndroidAudioDriver::setListener(AudioListenerData const& listener) {
    auto& c = mContext;
    std::lock_guard lock(c.audioMutex);
    if (!listener.valid) return restoreListenerLocked(c);
    if (!core::replay::isValidAudioListenerPos(listener.x, listener.y, listener.z)) return invalid("setListener");
    hooks::FmodCallScope call;
    if (!call) return unavailable("setListener");
    auto lease = hooks::acquireCurrentSystemLease();
    auto get   = reinterpret_cast<GetListener>(dlsym(RTLD_DEFAULT, "FMOD_System_Get3DListenerAttributes"));
    auto set   = listenerApi();
    if (!lease || !get || !set) return unavailable("setListener");
    auto& saved = state(c).listener;
    if (saved && (saved->system != lease.system() || saved->generation != lease.generation())) {
        if (!hooks::hasConfirmedSystemRelease(saved->system, saved->generation)) return busy();
        saved.reset();
    }
    ListenerBaseline current{lease.system(), lease.generation()};
    Vector const     pos{listener.x, listener.y, listener.z};
    if (get(current.system, 0, &current.position, &current.velocity, &current.forward, &current.up) != FMOD_OK
        || set(current.system, 0, &pos, &current.velocity, &current.forward, &current.up) != FMOD_OK)
        return unavailable("setListener");
    if (!saved) saved = current;
    return okStatus();
}
Status AndroidAudioDriver::playMemorySound(MemorySoundPlayRequest const& sound) {
    auto& c = mContext;
    if (!core::replay::isValidMemorySoundRequest({
            sound.bytes.size(), sound.volume, sound.pitch, sound.minDistance, sound.maxDistance
        }))
        return invalid("playMemorySound");
    if (!memoryAudioAvailable()) return unavailable("playMemorySound");
    std::lock_guard      lock(c.audioMutex);
    auto&                voices = state(c).voices;
    hooks::FmodCallScope call;
    if (!call) return unavailable("playMemorySound");
    if (core::replay::shouldEvictMemorySoundVoice(voices.size())) {
        if (!retire(voices.front())) return busy();
        voices.erase(voices.begin());
    }
    auto lease = hooks::acquireCurrentSystemLease();
    if (!lease) return unavailable("playMemorySound");
    auto const&            api = hooks::fmodApi();
    FMOD_CREATESOUNDEXINFO info{};
    info.length = uint32_t(sound.bytes.size());
    // WorldDriver preserves is3D but already supplies the effective volume. Avoid a second FMOD rolloff.
    auto mode = FMOD_OPENMEMORY | FMOD_CREATESAMPLE | FMOD_LOOP_OFF | FMOD_IGNORETAGS | FMOD_2D;
    Voice v{lease.system(), lease.generation(), nullptr, nullptr};
    if (api.createSound(v.system, reinterpret_cast<char const*>(sound.bytes.data()), mode, &info, &v.sound) || !v.sound)
        return unavailable("createSound");
    if (api.playSound(v.system, v.sound, nullptr, 1, &v.channel) || !v.channel
        || api.channelSetVolume(v.channel, sound.volume) || api.channelSetPitch(v.channel, sound.pitch)
        || api.channelSetPaused(v.channel, 0)) {
        if (v.channel) api.channelStop(v.channel);
        if (api.soundRelease(v.sound)) voices.push_back(v);
        return unavailable("playMemorySound");
    }
    voices.push_back(v);
    return okStatus();
}
Result<Ticket> AndroidAudioDriver::startCapture(
    std::function<void(AudioChunk)> chunk, std::function<void(AudioReceipt)> done
) {
    auto& c = mContext;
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
Status AndroidAudioDriver::stopCapture() {
    auto& c = mContext;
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
Status AndroidAudioDriver::setMasterGain(std::optional<float> gain) {
    auto& c = mContext;
    if (!core::replay::isValidMasterGain(gain)) return invalid("setMasterGain");
    std::lock_guard lock(c.audioMutex);
    auto&           a = state(c);
    if (!gain && !a.gainActive) return okStatus();
    if (gain ? !a.gain.apply(*gain, true) : !a.gain.reset()) return unavailable("setMasterGain");
    a.gainActive = gain.has_value();
    return okStatus();
}
Status AndroidAudioDriver::drainReceipts() {
    auto& c = mContext;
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
    if (s->stopping && !s->released) (void)stopCapture();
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
    if (auto dropped = s->droppedBlocks.load(std::memory_order_relaxed))
        playback::log::warn(c, "Audio capture dropped {} blocks due to render backpressure", dropped);
    if (s->done) try {
            s->done(std::move(s->receipt));
        } catch (...) {}
    lock.lock();
    c.audio->capture.reset();
    return okStatus();
}
Status AndroidAudioDriver::releaseAudioResources() {
    auto& c = mContext;
    auto stop    = stopCapture();
    auto drained = drainReceipts();
    auto gain    = setMasterGain({});
    std::lock_guard lock(c.audioMutex);
    auto listener = restoreListenerLocked(c);
    if (!isOk(stop) || !isOk(drained) || !isOk(gain) || !isOk(listener)) return busy();
    if (c.audio) {
        hooks::FmodCallScope call;
        if (!c.audio->voices.empty() && !call) return busy();
        std::erase_if(c.audio->voices, retire);
        if (!c.audio->voices.empty()) return busy();
        c.audio.reset();
    }
    return okStatus();
}
} // namespace
} // namespace audio
} // namespace playback::game

namespace playback::platform::android::drivers {
std::unique_ptr<game::IAudioCap> makeAudioDriver(game::Context& c) {
    return std::make_unique<game::audio::AndroidAudioDriver>(c);
}
} // namespace playback::platform::android::drivers
