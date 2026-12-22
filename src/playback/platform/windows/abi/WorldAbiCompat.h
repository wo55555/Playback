// Guard each driver separately so both can select their original SDK include sequence.
#if defined(PLAYBACK_WINDOWS_WORLD_ACTOR)
#ifndef PLAYBACK_WINDOWS_WORLD_ACTOR_ABI_INCLUDED
#define PLAYBACK_WINDOWS_WORLD_ACTOR_ABI_INCLUDED

#if __has_include("mc/network/packet/InventorySlotPacketPayload.h")
#include "mc/network/packet/InventorySlotPacketPayload.h"
#define PLAYBACK_WINDOWS_HAS_INVENTORY_SLOT_PAYLOAD 1
#else
#define PLAYBACK_WINDOWS_HAS_INVENTORY_SLOT_PAYLOAD 0
#endif
#include "mc/network/packet/MobArmorEquipmentPacket.h"
#include "mc/network/packet/MobEquipmentPacket.h"
#include "mc/network/packet/PlayerHotbarPacket.h"
#include "mc/network/packet/PlayerInputTick.h"
#include "mc/network/packet/UpdateAttributesPacket.h"
#if __has_include("mc/network/packet/UpdateAttributesPacketPayload.h")
#include "mc/network/packet/UpdateAttributesPacketPayload.h"
#define PLAYBACK_WINDOWS_HAS_UPDATE_ATTRIBUTES_PAYLOAD 1
#else
#define PLAYBACK_WINDOWS_HAS_UPDATE_ATTRIBUTES_PAYLOAD 0
#endif

#if __has_include("mc/network/packet/MobEquipmentPacketPayload.h")
#define PLAYBACK_WINDOWS_HAS_MOB_EQUIPMENT_PAYLOAD 1
#else
#define PLAYBACK_WINDOWS_HAS_MOB_EQUIPMENT_PAYLOAD 0
#endif
#endif
#elif !defined(PLAYBACK_WINDOWS_WORLD_SESSION_ABI_INCLUDED)
#define PLAYBACK_WINDOWS_WORLD_SESSION_ABI_INCLUDED

#if __has_include("mc/world/level/dimension/DimensionIdType.h")
#include "mc/world/level/dimension/DimensionIdType.h"
#elif __has_include("mc/common/DimensionIdType.h")
#include "mc/common/DimensionIdType.h"
#endif
#endif
