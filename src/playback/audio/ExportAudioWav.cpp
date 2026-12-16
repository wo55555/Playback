#include "ExportAudioWav.h"

#include <cstring>

namespace playback::audio::exportcap {

namespace {

#pragma pack(push, 1)
struct WavHeader {
    char     riff[4]; // "RIFF"
    uint32_t riffSize;
    char     wave[4];     // "WAVE"
    char     fmt[4];      // "fmt "
    uint32_t fmtSize;     // 16
    uint16_t audioFormat; // 3 = IEEE float
    uint16_t numChannels;
    uint32_t sampleRate;
    uint32_t byteRate;
    uint16_t blockAlign;
    uint16_t bitsPerSample;
    char     data[4]; // "data"
    uint32_t dataSize;
};
#pragma pack(pop)

static_assert(sizeof(WavHeader) == 44, "WAV header must be 44 bytes");
constexpr uint64_t MaxDataBytes = uint64_t{UINT32_MAX} - 36;

} // namespace

WavWriter::~WavWriter() { (void)finalize(); }

bool WavWriter::open(std::filesystem::path const& path, uint16_t channels) {
    if (mFile.is_open() && !finalize()) return false;
    mFile.clear();
    mFailed            = false;
    mFinalized         = false;
    mSamplesPerChannel = 0;
    mDataBytes         = 0;
    mChannels          = channels <= 1 ? uint16_t{1} : MaxChannels;
    std::error_code ec;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
    if (!ec) mFile.open(path, std::ios::binary | std::ios::trunc);
    if (!mFile.is_open() || !mFile.good()) {
        mFailed = true;
        return false;
    }

    WavHeader header{};
    std::memcpy(header.riff, "RIFF", 4);
    std::memcpy(header.wave, "WAVE", 4);
    std::memcpy(header.fmt, "fmt ", 4);
    header.fmtSize       = 16;
    header.audioFormat   = 3; // IEEE float
    header.numChannels   = mChannels;
    header.sampleRate    = SampleRate;
    header.byteRate      = SampleRate * mChannels * (BitsPerSample / 8);
    header.blockAlign    = mChannels * (BitsPerSample / 8);
    header.bitsPerSample = BitsPerSample;
    std::memcpy(header.data, "data", 4);
    // riffSize/dataSize are backfilled in finalize().
    if (!mFile.write(reinterpret_cast<char const*>(&header), sizeof(header))) mFailed = true;
    return !mFailed;
}

bool WavWriter::append(float const* data, size_t count) {
    if (mFinalized || mFailed) return false;
    if (!mFile.is_open() || (!data && count) || count % mChannels != 0
        || count > (MaxDataBytes - mDataBytes) / sizeof(float)) {
        mFailed = true;
        return false;
    }
    if (!count) return true;
    uint64_t const bytes = static_cast<uint64_t>(count) * sizeof(float);
    if (!mFile.write(reinterpret_cast<char const*>(data), static_cast<std::streamsize>(bytes))) {
        mFailed = true;
        return false;
    }
    mDataBytes         += static_cast<uint32_t>(bytes);
    mSamplesPerChannel += count / mChannels;
    return true;
}

bool WavWriter::padTo(uint64_t totalSamplesPerChannel) {
    if (mFinalized || mFailed) return false;
    if (!mFile.is_open() || totalSamplesPerChannel > MaxDataBytes / sizeof(float) / mChannels) {
        mFailed = true;
        return false;
    }
    static constexpr float zeros[1024 * MaxChannels] = {};
    while (totalSamplesPerChannel > mSamplesPerChannel) {
        uint64_t const remaining   = totalSamplesPerChannel - mSamplesPerChannel;
        uint64_t const chunkFrames = remaining > 1024 ? 1024 : remaining;
        if (!append(zeros, static_cast<size_t>(chunkFrames * mChannels))) return false;
    }
    return true;
}

bool WavWriter::finalize() {
    if (mFinalized) return !mFailed;
    mFinalized = true;
    if (!mFile.is_open()) {
        mFailed = true;
        return false;
    }
    if (!mFailed) {
        uint32_t const riffSize = 36u + mDataBytes; // append enforces MaxDataBytes before each write.
        if (!mFile.seekp(4, std::ios::beg) || !mFile.write(reinterpret_cast<char const*>(&riffSize), sizeof(riffSize))
            || !mFile.seekp(40, std::ios::beg)
            || !mFile.write(reinterpret_cast<char const*>(&mDataBytes), sizeof(mDataBytes))) {
            mFailed = true;
        }
    }
    if (!mFile.flush()) mFailed = true;
    mFile.close();
    if (mFile.fail() || mFile.bad()) mFailed = true;
    return !mFailed;
}

} // namespace playback::audio::exportcap
