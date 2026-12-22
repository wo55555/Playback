#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace playback::game {
struct Context;
[[nodiscard]] Context& activeContext();
[[nodiscard]] Context* createContext();
void destroyContext(Context*);

enum class ErrorCode : std::uint8_t {
    None, Unavailable, InvalidArgument, WrongThread, Busy, Rejected,
    Cancelled, Evicted, StaleSession, Failed
};
struct Error {
    ErrorCode code{ErrorCode::None};
    std::string version, primitive, reason;
};
template<class T> using Result = std::variant<T, Error>;
using Status = Result<std::monostate>;
template<class T> [[nodiscard]] inline bool isOk(Result<T> const& r) noexcept { return r.index() == 0; }
template<class T> [[nodiscard]] inline Error const* errorOf(Result<T> const& r) noexcept {
    return std::get_if<1>(&r);
}
[[nodiscard]] inline Status okStatus() { return std::monostate{}; }
[[nodiscard]] inline Error makeError(ErrorCode code, std::string version, std::string primitive, std::string reason) {
    return {code, std::move(version), std::move(primitive), std::move(reason)};
}
struct WorldGuard {
    std::uint64_t generation{}, sessionId{};
    std::int32_t dimensionId{};
    bool operator==(WorldGuard const&) const = default;
};
struct Ticket {
    std::uint64_t generation{}, sequence{};
    bool operator==(Ticket const&) const = default;
};
using UuidBytes = std::array<std::uint8_t, 16>;
enum class TaskOutcome : std::uint8_t { Executed, Rejected, Cancelled, Evicted, Shutdown };
enum class LogLevel : std::uint8_t { Trace, Debug, Info, Warn, Error, Fatal };
struct CapabilityState {
    bool available{};
    std::string version, primitive, reason;
};
struct CapabilitySnapshot {
    std::uint64_t revision{};
    std::string gameVersion;
    CapabilityState clientTick, packetCapture, packetCodec, packetReplay;
    CapabilityState worldLaunch, dimensionChange, worldSnapshot, chunkInjection;
    CapabilityState readColumnState, serializeItemRegistry, installDimensionDefinition, registerDimension;
    CapabilityState readDimensionDefinitions, columnRetention, inventoryAndHud, serverObserverFeet;
    CapabilityState persistentChunks, persistentBlocks, persistentItems;
    CapabilityState observerPose, cameraRoll, hideParticles, solidSky, seekFreeze;
    CapabilityState subjectHidden, entityInterpolation, observerSkinHud, firstPersonHands;
    CapabilityState resourcePacks, packEmbedding, fmodCapture, exportClock, frameCapture, offlineRender;
    CapabilityState screenPreview, blockRaycast, asyncExport, memoryAudio, nativeSpatialAudio, particleAging;
};
using CapabilityReport = CapabilitySnapshot;

enum class CapBit : std::uint8_t {
    ClientTick = 0, PacketCapture, PacketCodec, PacketReplay,
    WorldLaunch, DimensionChange, WorldSnapshot, ChunkInjection,
    ReadColumnState, SerializeItemRegistry, InstallDimensionDefinition, RegisterDimension,
    ReadDimensionDefinitions, ColumnRetention, InventoryAndHud, ServerObserverFeet,
    PersistentChunks, PersistentBlocks, PersistentItems,
    ObserverPose, CameraRoll, HideParticles, SolidSky, SeekFreeze,
    SubjectHidden, EntityInterpolation, ObserverSkinHud, FirstPersonHands,
    ResourcePacks, PackEmbedding, FmodCapture, ExportClock, FrameCapture, OfflineRender,
    ScreenPreview, BlockRaycast, AsyncExport, MemoryAudio, NativeSpatialAudio, ParticleAging,
    Count
};
static_assert(static_cast<std::uint8_t>(CapBit::Count) <= 64);

struct CapabilityBits {
    std::uint64_t readyMask{};
    std::uint64_t revision{};

    [[nodiscard]] constexpr bool has(CapBit bit) const noexcept {
        auto const idx = static_cast<std::uint8_t>(bit);
        return idx < static_cast<std::uint8_t>(CapBit::Count) && ((readyMask & (std::uint64_t{1} << idx)) != 0);
    }
    constexpr void set(CapBit bit, bool available) noexcept {
        auto const idx = static_cast<std::uint8_t>(bit);
        if (idx >= static_cast<std::uint8_t>(CapBit::Count)) return;
        auto const mask = std::uint64_t{1} << idx;
        if (available) readyMask |= mask;
        else readyMask &= ~mask;
    }
    [[nodiscard]] constexpr bool operator==(CapabilityBits const&) const noexcept = default;
};
static_assert(sizeof(CapabilityBits) == 16);

[[nodiscard]] inline CapabilityBits capabilityBitsOf(CapabilitySnapshot const& snap) noexcept {
    CapabilityBits bits{0, snap.revision};
    bits.set(CapBit::ClientTick, snap.clientTick.available);
    bits.set(CapBit::PacketCapture, snap.packetCapture.available);
    bits.set(CapBit::PacketCodec, snap.packetCodec.available);
    bits.set(CapBit::PacketReplay, snap.packetReplay.available);
    bits.set(CapBit::WorldLaunch, snap.worldLaunch.available);
    bits.set(CapBit::DimensionChange, snap.dimensionChange.available);
    bits.set(CapBit::WorldSnapshot, snap.worldSnapshot.available);
    bits.set(CapBit::ChunkInjection, snap.chunkInjection.available);
    bits.set(CapBit::ReadColumnState, snap.readColumnState.available);
    bits.set(CapBit::SerializeItemRegistry, snap.serializeItemRegistry.available);
    bits.set(CapBit::InstallDimensionDefinition, snap.installDimensionDefinition.available);
    bits.set(CapBit::RegisterDimension, snap.registerDimension.available);
    bits.set(CapBit::ReadDimensionDefinitions, snap.readDimensionDefinitions.available);
    bits.set(CapBit::ColumnRetention, snap.columnRetention.available);
    bits.set(CapBit::InventoryAndHud, snap.inventoryAndHud.available);
    bits.set(CapBit::ServerObserverFeet, snap.serverObserverFeet.available);
    bits.set(CapBit::PersistentChunks, snap.persistentChunks.available);
    bits.set(CapBit::PersistentBlocks, snap.persistentBlocks.available);
    bits.set(CapBit::PersistentItems, snap.persistentItems.available);
    bits.set(CapBit::ObserverPose, snap.observerPose.available);
    bits.set(CapBit::CameraRoll, snap.cameraRoll.available);
    bits.set(CapBit::HideParticles, snap.hideParticles.available);
    bits.set(CapBit::SolidSky, snap.solidSky.available);
    bits.set(CapBit::SeekFreeze, snap.seekFreeze.available);
    bits.set(CapBit::SubjectHidden, snap.subjectHidden.available);
    bits.set(CapBit::EntityInterpolation, snap.entityInterpolation.available);
    bits.set(CapBit::ObserverSkinHud, snap.observerSkinHud.available);
    bits.set(CapBit::FirstPersonHands, snap.firstPersonHands.available);
    bits.set(CapBit::ResourcePacks, snap.resourcePacks.available);
    bits.set(CapBit::PackEmbedding, snap.packEmbedding.available);
    bits.set(CapBit::FmodCapture, snap.fmodCapture.available);
    bits.set(CapBit::ExportClock, snap.exportClock.available);
    bits.set(CapBit::FrameCapture, snap.frameCapture.available);
    bits.set(CapBit::OfflineRender, snap.offlineRender.available);
    bits.set(CapBit::ScreenPreview, snap.screenPreview.available);
    bits.set(CapBit::BlockRaycast, snap.blockRaycast.available);
    bits.set(CapBit::AsyncExport, snap.asyncExport.available);
    bits.set(CapBit::MemoryAudio, snap.memoryAudio.available);
    bits.set(CapBit::NativeSpatialAudio, snap.nativeSpatialAudio.available);
    bits.set(CapBit::ParticleAging, snap.particleAging.available);
    return bits;
}
struct StoragePaths {
    std::string root, replays, cache, config, worldsRoot, exports;
};
enum class PreferenceFile : std::uint8_t { EditorLayout, RecordingIndicator, Replay, Config };
struct ResourcePackEntry {
    std::string uuid, version, path;
    std::uint32_t priority{};
};
struct ResourcePackMountReport {
    bool allMounted{};
    std::vector<std::string> mountedIds;
    std::vector<Error> failures;
};
namespace system {
[[nodiscard]] Result<StoragePaths> storagePaths(Context&);
[[nodiscard]] std::int64_t steadyNowNs(Context&);
[[nodiscard]] std::int64_t wallNowMs(Context&);
void log(Context&, LogLevel, std::string_view message);
[[nodiscard]] std::string gameVersion(Context&);
[[nodiscard]] std::int32_t protocolVersion(Context&);
[[nodiscard]] std::string platformName(Context&);
[[nodiscard]] std::string activeLocale(Context&);
[[nodiscard]] bool isTouchPrimary(Context&);
[[nodiscard]] Result<std::optional<std::string>> readPreference(Context&, PreferenceFile);
[[nodiscard]] Status writePreference(Context&, PreferenceFile, std::string_view utf8);
[[nodiscard]] Result<std::vector<ResourcePackEntry>> activeResourcePacks(Context&);
[[nodiscard]] Result<ResourcePackMountReport> mountResourcePacks(Context&, std::span<ResourcePackEntry const>);
[[nodiscard]] Status unmountResourcePacks(Context&);
}
}
