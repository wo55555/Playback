#include "playback/exporting/ExportPresets.h"

#include "playback/ports/PlatformHost.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <system_error>

namespace playback::exporting {

namespace {

using nlohmann::json;

[[nodiscard]] ExportPreset makeBuiltIn(std::string id, std::string nameKey) {
    ExportPreset preset;
    preset.id      = std::move(id);
    preset.name    = std::move(nameKey);
    preset.builtIn = true;
    return preset;
}

[[nodiscard]] std::vector<ExportPreset> createBuiltIns() {
    std::vector<ExportPreset> presets;

    auto h264       = makeBuiltIn("builtin.1080p-h264", "presetBuiltIn1080pH264");
    h264.videoCodec = ExportVideoCodec::H264;
    presets.push_back(h264);

    auto h265        = makeBuiltIn("builtin.4k-h265", "presetBuiltIn4kH265");
    h265.videoCodec  = ExportVideoCodec::H265;
    h265.resolutionX = 3840;
    h265.resolutionY = 2160;
    presets.push_back(h265);

    auto keying                  = makeBuiltIn("builtin.keying-prores", "presetBuiltInKeyingProRes");
    keying.container             = ExportContainer::Mov;
    keying.videoCodec            = ExportVideoCodec::ProRes;
    keying.encoder               = ExportEncoderBackend::Software;
    keying.transparentBackground = true;
    presets.push_back(keying);

    auto gif        = makeBuiltIn("builtin.gif", "presetBuiltInGif");
    gif.container   = ExportContainer::Gif;
    gif.videoCodec  = ExportVideoCodec::Gif;
    gif.encoder     = ExportEncoderBackend::Software;
    gif.resolutionX = 960;
    gif.resolutionY = 540;
    gif.frameRate   = {30, 1};
    gif.audio       = false;
    presets.push_back(gif);
    return presets;
}

[[nodiscard]] bool sameRate(FrameRate a, FrameRate b) {
    return a.numerator * b.denominator == b.numerator * a.denominator;
}

template <class Enum, std::size_t Count>
[[nodiscard]] Enum parseEnum(json const& value, char const* (*nameOf)(Enum), Enum fallback) {
    if (!value.is_string()) return fallback;
    auto const& text = value.get_ref<std::string const&>();
    for (std::size_t i = 0; i < Count; ++i) {
        auto const candidate = static_cast<Enum>(i);
        if (text == nameOf(candidate)) return candidate;
    }
    return fallback;
}

[[nodiscard]] char const* audioCodecName(AudioCodec codec) { return ffmpegAudioEncoder(codec); }

template <class T>
[[nodiscard]] T readNumber(json const& object, char const* key, T fallback, T low, T high) {
    auto const it = object.find(key);
    if (it == object.end() || !it->is_number()) return fallback;
    auto const value = it->get<double>();
    if (!(value >= static_cast<double>(low) && value <= static_cast<double>(high))) return fallback;
    return static_cast<T>(value);
}

[[nodiscard]] bool readBool(json const& object, char const* key, bool fallback) {
    auto const it = object.find(key);
    return it != object.end() && it->is_boolean() ? it->get<bool>() : fallback;
}

[[nodiscard]] json const& field(json const& object, char const* key) {
    static json const null;
    auto const        it = object.find(key);
    return it == object.end() ? null : *it;
}

[[nodiscard]] json toJson(ExportPreset const& preset) {
    return json{
        {"id",                    preset.id                        },
        {"name",                  preset.name                      },
        {"container",             containerName(preset.container)  },
        {"videoCodec",            videoCodecName(preset.videoCodec)},
        {"encoder",               backendName(preset.encoder)      },
        {"quality",               qualityName(preset.quality)      },
        {"resolutionX",           preset.resolutionX               },
        {"resolutionY",           preset.resolutionY               },
        {"frameRateNumerator",    preset.frameRate.numerator       },
        {"frameRateDenominator",  preset.frameRate.denominator     },
        {"ssaa",                  preset.ssaa                      },
        {"transparentBackground", preset.transparentBackground     },
        {"audio",                 preset.audio                     },
        {"audioCodec",            audioCodecName(preset.audioCodec)},
        {"audioBitrateKbps",      preset.audioBitrateKbps          },
        {"audioStereo",           preset.audioStereo               },
    };
}

[[nodiscard]] std::optional<ExportPreset> fromJson(json const& object) {
    if (!object.is_object()) return std::nullopt;
    auto const& id   = field(object, "id");
    auto const& name = field(object, "name");
    if (!id.is_string() || !name.is_string() || id.get_ref<std::string const&>().empty()) return std::nullopt;

    ExportPreset const defaults;
    ExportPreset       preset;
    preset.id        = id.get<std::string>();
    preset.name      = name.get<std::string>();
    preset.container = parseEnum<ExportContainer, 6>(field(object, "container"), containerName, defaults.container);
    preset.videoCodec =
        parseEnum<ExportVideoCodec, 7>(field(object, "videoCodec"), videoCodecName, defaults.videoCodec);
    preset.encoder     = parseEnum<ExportEncoderBackend, 7>(field(object, "encoder"), backendName, defaults.encoder);
    preset.quality     = parseEnum<ExportQuality, 4>(field(object, "quality"), qualityName, defaults.quality);
    preset.resolutionX = readNumber<uint32_t>(object, "resolutionX", defaults.resolutionX, 1, MaxExportResolution);
    preset.resolutionY = readNumber<uint32_t>(object, "resolutionY", defaults.resolutionY, 1, MaxExportResolution);
    preset.frameRate.numerator =
        readNumber<int64_t>(object, "frameRateNumerator", defaults.frameRate.numerator, 1, 1'000'000);
    preset.frameRate.denominator =
        readNumber<int64_t>(object, "frameRateDenominator", defaults.frameRate.denominator, 1, 1'000'000);
    preset.ssaa                  = readNumber<uint32_t>(object, "ssaa", defaults.ssaa, 1, MaxExportSsaa);
    preset.transparentBackground = readBool(object, "transparentBackground", defaults.transparentBackground);
    preset.audio                 = readBool(object, "audio", defaults.audio);
    preset.audioCodec = parseEnum<AudioCodec, 3>(field(object, "audioCodec"), audioCodecName, defaults.audioCodec);
    preset.audioBitrateKbps = readNumber<uint32_t>(
        object,
        "audioBitrateKbps",
        defaults.audioBitrateKbps,
        MinExportAudioBitrateKbps,
        MaxExportAudioBitrateKbps
    );
    preset.audioStereo = readBool(object, "audioStereo", defaults.audioStereo);
    return preset;
}

[[nodiscard]] std::optional<uint64_t> userIdNumber(std::string_view id) {
    constexpr std::string_view Prefix = "user.";
    if (!id.starts_with(Prefix)) return std::nullopt;
    uint64_t value = 0;
    for (char c : id.substr(Prefix.size())) {
        if (c < '0' || c > '9') return std::nullopt;
        value = value * 10 + static_cast<uint64_t>(c - '0');
    }
    return value;
}

} // namespace

std::vector<ExportPreset> const& builtInExportPresets() {
    static std::vector<ExportPreset> const presets = createBuiltIns();
    return presets;
}

void applyPreset(ExportSettings& settings, ExportPreset const& preset) {
    settings.container             = preset.container;
    settings.format                = exportFormatForContainer(preset.container);
    settings.videoCodec            = preset.videoCodec;
    settings.encoder               = preset.encoder;
    settings.quality               = preset.quality;
    settings.resolutionX           = preset.resolutionX;
    settings.resolutionY           = preset.resolutionY;
    settings.frameRate             = preset.frameRate;
    settings.ssaa                  = preset.ssaa;
    settings.transparentBackground = preset.transparentBackground;
    settings.audio                 = preset.audio;
    settings.audioCodec            = preset.audioCodec;
    settings.audioBitrateKbps      = preset.audioBitrateKbps;
    settings.audioStereo           = preset.audioStereo;
    // A preset quality overrides the exact CRF kept from the legacy dialog.
    settings.videoCrf.reset();
}

ExportPreset capturePreset(ExportSettings const& settings, std::string name) {
    ExportPreset preset;
    preset.name                  = std::move(name);
    preset.container             = settings.container;
    preset.videoCodec            = settings.videoCodec;
    preset.encoder               = settings.encoder;
    preset.quality               = settings.quality;
    preset.resolutionX           = settings.resolutionX;
    preset.resolutionY           = settings.resolutionY;
    preset.frameRate             = settings.frameRate;
    preset.ssaa                  = settings.ssaa;
    preset.transparentBackground = settings.transparentBackground;
    preset.audio                 = settings.audio;
    preset.audioCodec            = settings.audioCodec;
    preset.audioBitrateKbps      = settings.audioBitrateKbps;
    preset.audioStereo           = settings.audioStereo;
    return preset;
}

bool presetMatches(ExportSettings const& settings, ExportPreset const& preset) {
    return settings.container == preset.container && settings.videoCodec == preset.videoCodec
        && settings.encoder == preset.encoder && settings.quality == preset.quality
        && settings.resolutionX == preset.resolutionX && settings.resolutionY == preset.resolutionY
        && sameRate(settings.frameRate, preset.frameRate) && settings.ssaa == preset.ssaa
        && settings.transparentBackground == preset.transparentBackground && settings.audio == preset.audio
        && settings.audioCodec == preset.audioCodec && settings.audioBitrateKbps == preset.audioBitrateKbps
        && settings.audioStereo == preset.audioStereo;
}

MachineAdaptation adaptToMachine(ExportSettings& settings, EncoderCapabilities const& caps) {
    MachineAdaptation result;
    result.previousBackend = settings.encoder;

    if (settings.transparentBackground && !supportsAlpha(settings.container, settings.videoCodec)) {
        settings.transparentBackground = false;
        result.alphaDropped            = true;
    }
    bool const alpha = settings.transparentBackground;
    bool const hardware =
        settings.encoder != ExportEncoderBackend::Auto && settings.encoder != ExportEncoderBackend::Software;

    if (hardware && resolveEncoder(settings.videoCodec, settings.encoder, caps, alpha).empty()) {
        if (!resolveEncoder(settings.videoCodec, ExportEncoderBackend::Auto, caps, alpha).empty()) {
            settings.encoder = ExportEncoderBackend::Auto;
            result.backend   = BackendAdaptation::SwitchedToAuto;
        } else {
            settings.encoder = ExportEncoderBackend::Software;
            result.backend   = BackendAdaptation::SwitchedToSoftware;
        }
    } else if (settings.encoder == ExportEncoderBackend::Auto
               && resolveEncoder(settings.videoCodec, ExportEncoderBackend::Auto, caps, alpha).empty()) {
        settings.encoder = ExportEncoderBackend::Software;
        result.backend   = BackendAdaptation::SwitchedToSoftware;
    }
    return result;
}

char const* backendAdaptationLangKey(BackendAdaptation adaptation) {
    switch (adaptation) {
    case BackendAdaptation::SwitchedToAuto:
        return "adaptBackendAuto";
    case BackendAdaptation::SwitchedToSoftware:
        return "adaptBackendSoftware";
    case BackendAdaptation::None:
    default:
        return "";
    }
}

char const* alphaDroppedLangKey() { return "adaptAlphaDropped"; }

ExportPresetStore::ExportPresetStore(std::filesystem::path file, WarnSink warn)
: mFile(std::move(file)),
  mWarn(std::move(warn)) {}

std::filesystem::path ExportPresetStore::defaultPath() { return "mods/playback/export-presets.json"; }

void ExportPresetStore::warn(std::string const& message) const {
    if (mWarn) mWarn(message);
}

bool ExportPresetStore::load() {
    bool const retry = mLoadStatus == PresetLoadStatus::LoadFailed;
    mLoadStatus      = PresetLoadStatus::LoadFailed;
    std::error_code ec;
    if (!std::filesystem::exists(mFile, ec)) {
        if (ec || retry) {
            warn("Export presets are unavailable; saving is blocked until reload succeeds");
            return false;
        }
        mPresets.clear();
        mStats      = {};
        mNextId     = 1;
        mLoadStatus = PresetLoadStatus::NotFound;
        return true;
    }

    // Check the entire read before treating any bytes as corrupt or making a .bad copy.
    auto const size = std::filesystem::file_size(mFile, ec);
    if (ec || !std::in_range<std::streamsize>(size) || !std::in_range<std::size_t>(size)) {
        warn("Export preset file size is unavailable or invalid; saving is blocked until reload succeeds");
        return false;
    }
    std::ifstream input(mFile, std::ios::binary);
    if (!input) {
        warn("Export presets could not be opened; saving is blocked until reload succeeds");
        return false;
    }
    std::string bytes(static_cast<std::size_t>(size), '\0');
    if (!input.read(bytes.data(), static_cast<std::streamsize>(size)) || input.peek() != EOF || input.bad()) {
        warn("Export presets could not be read; saving is blocked until reload succeeds");
        return false;
    }
    json root = json::parse(bytes, nullptr, false);
    if (root.is_discarded() || !root.is_object() || !field(root, "version").is_number_integer()) {
        auto bad  = mFile;
        bad      += ".bad";
        std::filesystem::copy_file(mFile, bad, std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) warn("Export presets are invalid and could not be backed up: " + ec.message());
        else warn("Export presets are invalid; a copy was kept as " + bad.string());
        return false;
    }

    mPresets.clear();
    mStats              = {};
    mNextId             = 1;
    auto const& presets = field(root, "presets");
    if (presets.is_array()) {
        for (auto const& entry : presets) {
            auto preset = fromJson(entry);
            if (!preset || find(preset->id)) continue;
            if (auto const number = userIdNumber(preset->id)) mNextId = std::max(mNextId, *number + 1);
            mPresets.push_back(std::move(*preset));
        }
    }
    auto const& stats = field(root, "stats");
    if (stats.is_object()) {
        auto const& pps = field(stats, "pixelsPerSecond");
        if (pps.is_number() && pps.get<double>() > 0.0) mStats.pixelsPerSecond = pps.get<double>();
        mStats.samples          = readNumber<uint32_t>(stats, "samples", 0, 0, 1'000'000);
        auto const& corrections = field(stats, "sizeCorrection");
        auto const& model       = field(stats, "estimateModel");
        bool const  sameModel   = model.is_number_integer() && model.get<int>() == ExportStats::EstimateModel;
        if (sameModel && corrections.is_object()) {
            for (auto const& [codec, value] : corrections.items()) {
                if (value.is_number() && value.get<double>() > 0.0) {
                    mStats.sizeCorrection[codec] = blendSizeCorrection(std::nullopt, value.get<double>());
                }
            }
        }
    }
    mLoadStatus = PresetLoadStatus::Loaded;
    return true;
}

bool ExportPresetStore::save() const {
    if (mLoadStatus == PresetLoadStatus::LoadFailed) return false;
    json presets = json::array();
    for (auto const& preset : mPresets) presets.push_back(toJson(preset));
    json root{
        {"version", SchemaVersion     },
        {"presets", std::move(presets)}
    };
    if (mStats.pixelsPerSecond || !mStats.sizeCorrection.empty()) {
        json stats = json::object();
        if (mStats.pixelsPerSecond) {
            stats["pixelsPerSecond"] = *mStats.pixelsPerSecond;
            stats["samples"]         = mStats.samples;
        }
        if (!mStats.sizeCorrection.empty()) {
            json corrections = json::object();
            for (auto const& [codec, value] : mStats.sizeCorrection) corrections[codec] = value;
            stats["sizeCorrection"] = std::move(corrections);
            stats["estimateModel"]  = ExportStats::EstimateModel;
        }
        root["stats"] = std::move(stats);
    }

    std::error_code ec;
    if (mFile.has_parent_path()) std::filesystem::create_directories(mFile.parent_path(), ec);
    if (ec) {
        warn("Export preset directory could not be created: " + ec.message());
        return false;
    }
    auto const                   bytes = root.dump(4);
    static std::atomic<uint64_t> counter{};
    auto const                   token = std::chrono::steady_clock::now().time_since_epoch().count();
    std::filesystem::path        temp;
    std::FILE*                   output = nullptr;
    for (int attempt = 0; attempt < 64; ++attempt) {
        auto const id  = counter.fetch_add(1, std::memory_order_relaxed);
        temp           = mFile;
        temp          += ".tmp-" + std::to_string(token) + "-" + std::to_string(id);
        output         = ports::openExclusiveBinaryFile(temp, ec);
        if (output || ec != std::errc::file_exists) break;
    }
    if (!output) {
        warn("Export presets could not be opened for writing at " + temp.string() + ": " + ec.message());
        return false;
    }
    bool const written = std::fwrite(bytes.data(), 1, bytes.size(), output) == bytes.size();
    bool const flushed = std::fflush(output) == 0 && !std::ferror(output);
    bool const closed  = std::fclose(output) == 0;
    if (!written || !flushed || !closed) {
        std::filesystem::remove(temp, ec);
        warn("Export presets could not be written to " + temp.string());
        return false;
    }
    std::filesystem::rename(temp, mFile, ec);
    if (ec) {
        std::error_code ignored;
        std::filesystem::remove(temp, ignored);
        warn("Export presets could not be saved to " + mFile.string() + ": " + ec.message());
        return false;
    }
    return true;
}

ExportPreset const* ExportPresetStore::find(std::string_view id) const {
    auto const it = std::find_if(mPresets.begin(), mPresets.end(), [&](ExportPreset const& p) { return p.id == id; });
    return it == mPresets.end() ? nullptr : &*it;
}

std::string ExportPresetStore::uniqueName(std::string_view base) const {
    auto taken = [&](std::string const& name) {
        return std::any_of(mPresets.begin(), mPresets.end(), [&](ExportPreset const& p) { return p.name == name; });
    };
    std::string name(base);
    if (!taken(name)) return name;
    for (int index = 2;; ++index) {
        auto candidate = std::string(base) + " (" + std::to_string(index) + ")";
        if (!taken(candidate)) return candidate;
    }
}

ExportPreset const& ExportPresetStore::add(ExportPreset preset) {
    preset.id      = "user." + std::to_string(mNextId++);
    preset.builtIn = false;
    preset.name    = uniqueName(preset.name);
    mPresets.push_back(std::move(preset));
    return mPresets.back();
}

bool ExportPresetStore::rename(std::string_view id, std::string_view newName) {
    auto const it = std::find_if(mPresets.begin(), mPresets.end(), [&](ExportPreset const& p) { return p.id == id; });
    if (it == mPresets.end() || newName.empty()) return false;
    if (it->name == newName) return true;
    it->name.clear();
    it->name = uniqueName(newName);
    return true;
}

bool ExportPresetStore::overwrite(std::string_view id, ExportPreset const& settings) {
    auto const it = std::find_if(mPresets.begin(), mPresets.end(), [&](ExportPreset const& p) { return p.id == id; });
    if (it == mPresets.end()) return false;
    ExportPreset replacement = settings;
    replacement.id           = it->id;
    replacement.name         = it->name;
    replacement.builtIn      = false;
    *it                      = std::move(replacement);
    return true;
}

ExportPreset const* ExportPresetStore::duplicate(std::string_view id, std::string_view displayName) {
    ExportPreset const* source = find(id);
    if (!source) {
        auto const& builtIns = builtInExportPresets();
        auto const  it =
            std::find_if(builtIns.begin(), builtIns.end(), [&](ExportPreset const& p) { return p.id == id; });
        if (it != builtIns.end()) source = &*it;
    }
    if (!source) return nullptr;
    ExportPreset copy = *source;
    if (!displayName.empty()) copy.name = std::string(displayName);
    return &add(std::move(copy));
}

bool ExportPresetStore::remove(std::string_view id) {
    auto const it = std::find_if(mPresets.begin(), mPresets.end(), [&](ExportPreset const& p) { return p.id == id; });
    if (it == mPresets.end()) return false;
    mPresets.erase(it);
    return true;
}

void ExportPresetStore::recordThroughput(double pixelsPerSecond) {
    if (!(pixelsPerSecond > 0.0)) return;
    // Recent exports count most, so a new GPU or shader pack shows up after a couple of runs.
    mStats.pixelsPerSecond =
        mStats.pixelsPerSecond ? *mStats.pixelsPerSecond * 0.5 + pixelsPerSecond * 0.5 : pixelsPerSecond;
    if (mStats.samples < 1'000'000) ++mStats.samples;
}

void ExportPresetStore::recordSize(std::string const& key, uint64_t actualBytes, uint64_t estimatedMidpointBytes) {
    if (actualBytes == 0 || estimatedMidpointBytes == 0) return;
    double const          ratio = static_cast<double>(actualBytes) / static_cast<double>(estimatedMidpointBytes);
    auto const            it    = mStats.sizeCorrection.find(key);
    std::optional<double> previous;
    if (it != mStats.sizeCorrection.end()) previous = it->second;
    mStats.sizeCorrection[key] = blendSizeCorrection(previous, ratio);
}

} // namespace playback::exporting
