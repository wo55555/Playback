#include "playback/core/exporting/ExportAudioLedger.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace playback::core::exporting {

void downmixInterleavedToStereo(float const* in, std::size_t frames, int inChannels, std::vector<float>& outStereo) {
    if (frames == 0) return;
    std::size_t const base = outStereo.size();
    outStereo.resize(base + frames * 2);
    float* out = outStereo.data() + base;
    if (!in || inChannels <= 0) {
        std::memset(out, 0, frames * 2 * sizeof(float));
        return;
    }
    constexpr float k = 0.7071f;
    for (std::size_t i = 0; i < frames; ++i) {
        float const* f = in + i * static_cast<std::size_t>(inChannels);
        float        l = 0.0f;
        float        r = 0.0f;
        switch (inChannels) {
        case 1:
            l = r = f[0];
            break;
        case 2:
            l = f[0];
            r = f[1];
            break;
        case 6:
            l = f[0] + k * (f[2] + f[4]);
            r = f[1] + k * (f[2] + f[5]);
            break;
        case 8:
            l = f[0] + k * (f[2] + f[4] + f[6]);
            r = f[1] + k * (f[2] + f[5] + f[7]);
            break;
        default:
            l = f[0];
            r = f[1];
            break;
        }
        out[i * 2 + 0] = l;
        out[i * 2 + 1] = r;
    }
}

void foldStereoToMono(std::span<float const> stereoInterleaved, std::vector<float>& outMono) {
    std::size_t const frames = stereoInterleaved.size() / 2;
    if (outMono.size() < frames) outMono.resize(frames);
    for (std::size_t i = 0; i < frames; ++i) {
        outMono[i] = 0.5f * (stereoInterleaved[i * 2] + stereoInterleaved[i * 2 + 1]);
    }
    outMono.resize(frames);
}

void ExportAudioLedger::reset(int64_t frameNum, int64_t frameDen, bool stereo, int64_t sampleRate) noexcept {
    mFrameNum       = frameNum > 0 ? frameNum : 60;
    mFrameDen       = frameDen > 0 ? frameDen : 1;
    mSampleRate     = sampleRate > 0 ? sampleRate : kDefaultAudioSampleRate;
    mStereo         = stereo;
    mFirstFrame     = true;
    mLastFrameIndex = 0;
    mAcceptedFrames = 0;
    mWritten        = 0;
    mPadDebt        = 0;
    clearQueuedPcm();
}

void ExportAudioLedger::pushCapturedBlock(float const* in, std::size_t frames, int inChannels) {
    std::lock_guard lock(mPcmMutex);
    downmixInterleavedToStereo(in, frames, inChannels, mPcm);
}

void ExportAudioLedger::clearQueuedPcm() noexcept {
    std::lock_guard lock(mPcmMutex);
    mPcm.clear();
}

void ExportAudioLedger::resetPadDebt() noexcept { mPadDebt = 0; }

void ExportAudioLedger::resetTimelineAfterFirstFrameFlush() noexcept {
    clearQueuedPcm();
    mWritten        = 0;
    mPadDebt        = 0;
    mAcceptedFrames = 0;
}

int64_t ExportAudioLedger::queuedFrames() const noexcept {
    std::lock_guard lock(mPcmMutex);
    return static_cast<int64_t>(mPcm.size() / 2);
}

int64_t ExportAudioLedger::idealSamples(int64_t acceptedFrames) const noexcept {
    return (acceptedFrames * mSampleRate * mFrameDen + mFrameNum / 2) / mFrameNum;
}

AudioFrameTransition ExportAudioLedger::beginFrame(uint64_t frameIndex, bool hardCut) noexcept {
    if (mFirstFrame) {
        mFirstFrame = false;
        return AudioFrameTransition::FirstFrame;
    }
    if (frameIndex <= mLastFrameIndex) {
        return AudioFrameTransition::DuplicateIgnored;
    }
    if (hardCut) {
        return AudioFrameTransition::HardCut;
    }
    return AudioFrameTransition::Normal;
}

void ExportAudioLedger::commitFrameAccepted(uint64_t frameIndex) noexcept {
    mLastFrameIndex = frameIndex;
    ++mAcceptedFrames;
}

int64_t ExportAudioLedger::samplesNeededForCurrentFrame() const noexcept {
    return idealSamples(mAcceptedFrames) - mWritten;
}

bool ExportAudioLedger::needsMoreSamples(int64_t need) const noexcept { return queuedFrames() - mPadDebt < need; }

int ExportAudioLedger::maxExtraMixesFor(int64_t need, int blockFrames, int extraUpdatesPerFrame) noexcept {
    if (blockFrames <= 0) return std::max(0, extraUpdatesPerFrame);
    return static_cast<int>(std::max<int64_t>(0, need) / blockFrames) + extraUpdatesPerFrame;
}

uint64_t ExportAudioLedger::consumeMutedFrame(int64_t need) noexcept {
    clearQueuedPcm();
    mPadDebt = 0;
    if (need <= 0) return 0;
    mWritten += need;
    return static_cast<uint64_t>(mWritten);
}

AudioConsumedSlice ExportAudioLedger::consumeCapturedFrame(int64_t need, std::vector<float>& outSamples) {
    AudioConsumedSlice slice;
    outSamples.clear();
    if (need <= 0) return slice;

    {
        std::lock_guard lock(mPcmMutex);
        int64_t const   avail  = static_cast<int64_t>(mPcm.size() / 2);
        int64_t const   drop   = std::min(mPadDebt, avail);
        mPadDebt              -= drop;
        slice.gotSamples       = std::min(need, avail - drop);
        auto const begin       = mPcm.begin() + drop * 2;
        auto const end         = mPcm.begin() + (drop + slice.gotSamples) * 2;
        outSamples.assign(begin, end);
        mPcm.erase(mPcm.begin(), end);
    }

    for (float const v : outSamples) {
        float const a = std::fabs(v);
        if (a > slice.peak) slice.peak = a;
        slice.sumSq += static_cast<double>(v) * static_cast<double>(v);
    }
    slice.sqCount = static_cast<int64_t>(outSamples.size());

    if (!mStereo && slice.gotSamples > 0) {
        foldStereoToMono(std::span<float const>(outSamples), outSamples);
    }

    mWritten += need;
    if (slice.gotSamples < need) {
        slice.paddedSamples          = need - slice.gotSamples;
        mPadDebt                    += slice.paddedSamples;
        slice.padTargetTotalSamples  = static_cast<uint64_t>(mWritten);
    }
    return slice;
}

uint64_t ExportAudioLedger::tailPadTarget() const noexcept {
    int64_t const target = idealSamples(mAcceptedFrames);
    return target > mWritten ? static_cast<uint64_t>(target) : 0;
}

} // namespace playback::core::exporting
