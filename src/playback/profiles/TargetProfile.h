#pragma once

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

enum class AudioDriverStrategy : uint8_t {
    AutoOrWavWriter,
    NoSoundCallback,
};

enum class OfflineClockStrategy : uint8_t {
    VanillaClock,
    RenderClockOverride,
};

enum class PacketHookStrategy : uint8_t {
    VtableSlotPatch,
    DirectHandlerHook,
};

struct BinaryFingerprint {
    uint32_t         peTimeDateStamp{0};
    uint32_t         peSizeOfImage{0};
    std::string_view elfBuildIdHex{};
};

struct SymbolBinding {
    std::string_view key{};
    ModuleId         module{ModuleId::Game};
    uintptr_t        rva{0};
    std::string_view exportName{};
    std::string_view signature{};
    int              vtableSlot{-1};
};

struct FieldBinding {
    std::string_view key{};
    std::size_t      offset{static_cast<std::size_t>(-1)};
};

struct ProfileQuirks {
    bool                 bgfxFrameLayoutTrusted{true};
    bool                 requiresGuiScaleSync{false};
    bool                 usesGameAddressTable{false};
    AudioDriverStrategy  audioDriver{AudioDriverStrategy::AutoOrWavWriter};
    OfflineClockStrategy offlineClock{OfflineClockStrategy::VanillaClock};
    PacketHookStrategy   packetHook{PacketHookStrategy::VtableSlotPatch};
};

struct TargetProfile {
    std::string_view               targetId{};
    std::string_view               osName{};
    std::string_view               archName{};
    std::string_view               mcVersion{};
    int                            mcCode{0};
    std::string_view               fmodLibraryName{};
    BinaryFingerprint              fingerprint{};
    ProfileQuirks                  quirks{};
    std::span<SymbolBinding const> symbols{};
    std::span<FieldBinding const>  fields{};

    [[nodiscard]] SymbolBinding const* findSymbol(std::string_view key) const noexcept {
        for (auto const& entry : symbols) {
            if (entry.key == key) return &entry;
        }
        return nullptr;
    }

    [[nodiscard]] FieldBinding const* findField(std::string_view key) const noexcept {
        for (auto const& entry : fields) {
            if (entry.key == key) return &entry;
        }
        return nullptr;
    }
};

// Provided by the single active profile TU selected by xmake for --target_id.
[[nodiscard]] TargetProfile const& activeTargetProfile() noexcept;

} // namespace playback::profiles
