#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace playback::profiles {

enum class ModuleId : uint8_t {
    Game,   // Minecraft.Windows.exe / libminecraftpe.so
    Loader, // LeviLamina.dll / libLeviLamina.so
    Fmod,   // fmod.dll / libfmod.so
};

enum class StreamPauseLookup : uint8_t {
    None,
    VtableSlot,     // SoundSystemFMOD vtable slot (26.40+)
    JumpThunk,      // 5-byte `add rcx,18h; jmp rel32` thunk (26.20)
    DirectCallSite, // 8-byte `add rcx,18h; mov rdx,[rbx]; call rel32` call site (26.10)
};

enum class MemorySoundLookup : uint8_t {
    None,
    PlayFromMemory4Arg,  // 4-arg SoundEngine::playFromMemory + SoundSystemFMOD vtable replay (26.10)
    PlayFromMemory11Arg, // 11-arg SoundEngine::playFromMemory verified by FMOD vtable slot / prologue (26.20)
};

struct AudioHooksProfile {
    struct LegacyMemorySoundProfile {
        MemorySoundLookup       memorySoundLookup{MemorySoundLookup::None};
        uintptr_t               playFromMemoryRva{0};
        std::array<uint8_t, 16> playFromMemoryPrologue{};
        size_t                  playFromMemoryPrologueSize{0};
        size_t                  loadFromMemorySlot{0};
        uintptr_t               loadFromMemoryRva{0};
        size_t                  playAtSlot{0};
        uintptr_t               playAtRva{0};
        size_t                  nextSoundHandleSlot{0};
        uintptr_t               nextSoundHandleRva{0};
        uintptr_t               soundEngineMutedOffset{0};
        uintptr_t               soundEngineSystemOffset{0};
    };

    uintptr_t                soundSystemFmodVtableRva{0};
    size_t                   updateFloatSlot{0};
    uintptr_t                updateFloatRva{0};
    size_t                   setOutputDeviceSlot{0};
    uintptr_t                setOutputDeviceRva{0};
    size_t                   enableSlot{0};
    uintptr_t                enableRva{0};
    StreamPauseLookup        streamPauseLookup{StreamPauseLookup::None};
    size_t                   streamPauseSlot{0};
    uintptr_t                streamPauseSiteRva{0};
    uintptr_t                streamPauseRva{0};
    LegacyMemorySoundProfile memorySound{};
};

struct BinaryFingerprint {
    uint32_t         peTimeDateStamp{0};
    uint32_t         peSizeOfCode{0};
    uint32_t         peMinSizeOfImage{0};
    std::string_view elfBuildIdHex{};
    std::string_view expectedBuildLabel{};
};

struct SymbolBinding {
    std::string_view key{};
    ModuleId         module{ModuleId::Game};
    uintptr_t        rva{0};
    std::string_view exportName{};
    int              vtableSlot{-1};
};

struct FieldBinding {
    std::string_view key{};
    std::size_t      offset{static_cast<std::size_t>(-1)};
};

struct SignatureBinding {
    std::string_view key{};
    std::string_view pattern{};
};

struct ProfileQuirks {
    bool bgfxFrameLayoutTrusted{true};
    bool inBlockOverlayInlined{false};
    bool useRenderClockAdvanceTimeHook{false};
    bool useVtablePacketReadCapture{false};
    bool weatherShouldSnowExported{false};
    bool actorRenderEffectsExported{true};
    bool useDimensionChunkLoadedHook{false};
    bool sceneClearPassFiveArg{false};
    bool sceneClearColorInTaskContext{false};
};

struct TargetProfile {
    std::string_view                  targetId{};
    std::string_view                  osName{};
    std::string_view                  archName{};
    std::string_view                  mcVersion{};
    int                               mcCode{0};
    int                               networkProtocolVersion{0};
    std::string_view                  fmodLibraryName{};
    BinaryFingerprint                 fingerprint{};
    ProfileQuirks                     quirks{};
    AudioHooksProfile                 audioHooks{};
    std::span<SymbolBinding const>    symbols{};
    std::span<FieldBinding const>     fields{};
    std::span<SignatureBinding const> signatures{};

    [[nodiscard]] constexpr SymbolBinding const* findSymbol(std::string_view key) const noexcept {
        for (auto const& entry : symbols) {
            if (entry.key == key) return &entry;
        }
        return nullptr;
    }

    [[nodiscard]] constexpr FieldBinding const* findField(std::string_view key) const noexcept {
        for (auto const& entry : fields) {
            if (entry.key == key) return &entry;
        }
        return nullptr;
    }

    [[nodiscard]] constexpr SignatureBinding const* findSignature(std::string_view key) const noexcept {
        for (auto const& entry : signatures) {
            if (entry.key == key) return &entry;
        }
        return nullptr;
    }

    [[nodiscard]] constexpr bool hasSymbol(std::string_view key) const noexcept { return findSymbol(key) != nullptr; }

    [[nodiscard]] constexpr bool hasField(std::string_view key) const noexcept { return findField(key) != nullptr; }

    [[nodiscard]] constexpr bool hasSignature(std::string_view key) const noexcept {
        return findSignature(key) != nullptr;
    }
};

[[nodiscard]] constexpr int
resolveNetworkProtocolVersionForGameVersion(std::string_view gameVersion, int fallbackProtocol = 0) noexcept {
    if (!gameVersion.empty() && (gameVersion.front() == 'v' || gameVersion.front() == 'V')) {
        gameVersion.remove_prefix(1);
    }
    if (gameVersion.starts_with("1.")) {
        gameVersion.remove_prefix(2);
    }
    if (gameVersion.starts_with("26.1")) {
        return 944;
    }
    if (gameVersion.starts_with("26.2")) {
        return 975;
    }
    if (gameVersion.starts_with("26.3")) {
        return 1001;
    }
    if (gameVersion.starts_with("26.4")) {
        return 2168;
    }
    if (gameVersion.starts_with("26.5")) {
        return 2193;
    }
    if (gameVersion.starts_with("26.6")) {
        return 2225;
    }
    return fallbackProtocol;
}

// Provided by ActiveProfile.cpp compiled with the active target profile header.
[[nodiscard]] TargetProfile const& activeTargetProfile() noexcept;

} // namespace playback::profiles
