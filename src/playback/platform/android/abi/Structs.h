#pragma once

#include "playback/platform/android/mc/RuntimeInternal.h"

#include <cstddef>
#include <cstdint>

namespace playback::platform::android::abi {

inline constexpr uint32_t kRenderPositionComponentId       = 0xE53C7221u;
inline constexpr uint32_t kRenderRotationComponentId       = 0xD15944E2u;
inline constexpr uint32_t kActorHeadRotationComponentId    = 0xBABE7211u;
inline constexpr uint32_t kMovementInterpolatorComponentId = 0x02BC1330u;

struct MovementInterpolatorData {
    detail::Vec3Data pos;
    detail::Vec2Data rot;
    float            headYaw;
    int32_t          posSteps, rotSteps, headYawSteps;
    uint8_t          isActive, pad[3];
};
static_assert(sizeof(detail::Vec3Data) == 12 && sizeof(detail::Vec2Data) == 8);
static_assert(sizeof(MovementInterpolatorData) == 40 && offsetof(MovementInterpolatorData, isActive) == 36);

namespace HitResult {
inline constexpr int Type        = 0x18;
inline constexpr int BlockX      = 0x20;
inline constexpr int BlockY      = 0x24;
inline constexpr int BlockZ      = 0x28;
inline constexpr int Position    = 0x2c;
inline constexpr int WeakControl = 0x40;
} // namespace HitResult

namespace ChangeContext {
inline constexpr int      Alignment     = 16;
inline constexpr int      Size          = 0x40;
inline constexpr int      StructureOff  = 0x20;
inline constexpr int      FlagOff       = 0x24;
inline constexpr uint32_t Structure     = 0x37;
} // namespace ChangeContext

} // namespace playback::platform::android::abi
