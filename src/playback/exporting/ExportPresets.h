#pragma once

#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/ExportEstimate.h"
#include "playback/exporting/ExportTypes.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::exporting {

// Only the settings that make sense on another project: no range, clips, output folder or file name.
struct ExportPreset {
    std::string id;
    // A lang key under playback.refactorEditor.export for built-ins, the user's text otherwise.
    std::string          name;
    bool                 builtIn{false};
    ExportContainer      container{ExportContainer::Mp4};
    ExportVideoCodec     videoCodec{ExportVideoCodec::H264};
    ExportEncoderBackend encoder{ExportEncoderBackend::Auto};
    ExportQuality        quality{ExportQuality::High};
    uint32_t             resolutionX{1920};
    uint32_t             resolutionY{1080};
    FrameRate            frameRate{};
    uint32_t             ssaa{1};
    bool                 transparentBackground{false};
    bool                 audio{true};
    AudioCodec           audioCodec{AudioCodec::Aac};
    uint32_t             audioBitrateKbps{192};
    bool                 audioStereo{true};
};

[[nodiscard]] std::vector<ExportPreset> const& builtInExportPresets();

void                       applyPreset(ExportSettings& settings, ExportPreset const& preset);
[[nodiscard]] ExportPreset capturePreset(ExportSettings const& settings, std::string name);
// Compares the portable fields only; false means the settings were edited after the preset was applied.
[[nodiscard]] bool presetMatches(ExportSettings const& settings, ExportPreset const& preset);

enum class BackendAdaptation : uint8_t {
    None,
    // The named hardware encoder is missing here, or cannot keep the alpha channel.
    SwitchedToAuto,
    SwitchedToSoftware,
};

struct MachineAdaptation {
    BackendAdaptation    backend{BackendAdaptation::None};
    ExportEncoderBackend previousBackend{ExportEncoderBackend::Auto};
    // transparentBackground was on for a container and codec that cannot store alpha.
    bool alphaDropped{false};

    [[nodiscard]] bool changed() const { return backend != BackendAdaptation::None || alphaDropped; }
};

// Run after applyPreset so a preset made on another machine still resolves to an installed encoder.
MachineAdaptation adaptToMachine(ExportSettings& settings, EncoderCapabilities const& caps);
// Lang keys under playback.refactorEditor.export; empty when nothing changed.
[[nodiscard]] char const* backendAdaptationLangKey(BackendAdaptation adaptation);
[[nodiscard]] char const* alphaDroppedLangKey();

enum class PresetLoadStatus : uint8_t { NotLoaded, NotFound, Loaded, LoadFailed };

// User presets and the measured export throughput, kept in one JSON file.
class ExportPresetStore {
public:
    using WarnSink = std::function<void(std::string const&)>;

    static constexpr int SchemaVersion = 1;

    explicit ExportPresetStore(std::filesystem::path file, WarnSink warn = {});

    // mods/playback/export-presets.json
    [[nodiscard]] static std::filesystem::path defaultPath();

    // A missing file starts an empty store. After a failure, only a successful read re-enables saving.
    bool                           load();
    [[nodiscard]] PresetLoadStatus loadStatus() const { return mLoadStatus; }
    // Writes <file>.tmp and renames it over the file.
    bool save() const;

    [[nodiscard]] std::filesystem::path const&     path() const { return mFile; }
    [[nodiscard]] std::vector<ExportPreset> const& presets() const { return mPresets; }
    [[nodiscard]] ExportStats const&               stats() const { return mStats; }
    [[nodiscard]] ExportPreset const*              find(std::string_view id) const;

    // base, or "base (2)", "base (3)" ... when a user preset already has that name.
    [[nodiscard]] std::string uniqueName(std::string_view base) const;
    // Assigns a fresh id and a unique name; the stored copy is never a built-in.
    ExportPreset const& add(ExportPreset preset);
    bool                rename(std::string_view id, std::string_view newName);
    // Replaces the settings of a user preset with those of `settings`, keeping its id and name.
    bool overwrite(std::string_view id, ExportPreset const& settings);
    // Accepts a built-in id too; built-in names are lang keys, so the caller passes the displayed name.
    ExportPreset const* duplicate(std::string_view id, std::string_view displayName = {});
    bool                remove(std::string_view id);

    // Blends one finished export into the stored throughput. Does not save.
    void recordThroughput(double pixelsPerSecond);
    // Blends actual / estimated video bytes of one finished export into the codec's size correction. Does not save.
    void recordSize(std::string const& key, uint64_t actualBytes, uint64_t estimatedMidpointBytes);

private:
    void warn(std::string const& message) const;

    std::filesystem::path     mFile;
    WarnSink                  mWarn;
    std::vector<ExportPreset> mPresets;
    ExportStats               mStats;
    uint64_t                  mNextId{1};
    PresetLoadStatus          mLoadStatus{PresetLoadStatus::NotLoaded};
};

class LockedUserExportPresets {
public:
    LockedUserExportPresets(ExportPresetStore& store, std::unique_lock<std::mutex> lock)
    : mStore(&store),
      mLock(std::move(lock)) {}

    [[nodiscard]] ExportPresetStore&       operator*() noexcept { return *mStore; }
    [[nodiscard]] ExportPresetStore const& operator*() const noexcept { return *mStore; }
    [[nodiscard]] ExportPresetStore*       operator->() noexcept { return mStore; }
    [[nodiscard]] ExportPresetStore const* operator->() const noexcept { return mStore; }

private:
    ExportPresetStore*           mStore;
    std::unique_lock<std::mutex> mLock;
};

// Locks and returns the game's store at defaultPath(), loaded on first use and logging through the mod logger.
[[nodiscard]] LockedUserExportPresets lockUserExportPresets();

// Runs `fn(ExportPresetStore&)` while holding the store lock. Keep `fn` short and non-reentrant.
template <class Fn>
decltype(auto) withUserExportPresets(Fn&& fn) {
    auto locked = lockUserExportPresets();
    return std::forward<Fn>(fn)(*locked);
}

// Snapshot of the measured export throughput and size corrections, safe to read without holding the store lock.
[[nodiscard]] ExportStats userExportStats();
// Records and saves the throughput of a finished export; workPixels comes from exportWorkPixels().
void recordExportThroughput(uint64_t workPixels, double wallSeconds);
// Records and saves how far the video size estimate was off; the midpoint comes from estimateVideoMidpointBytes().
void recordExportSize(std::string const& key, uint64_t actualVideoBytes, uint64_t estimatedMidpointBytes);

} // namespace playback::exporting
