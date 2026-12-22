#pragma once

#if __has_include("mc/network/packet/PlayerListPacketPayload.h")
#include "mc/network/packet/PlayerListPacketPayload.h"
#endif
#include "mc/network/packet/PlayerListPacketType.h"
#include "mc/network/packet/PlayerLocationPacket.h"
#include "mc/network/packet/PlayerSkinPacket.h"
#include "mc/network/packet/PlayerUpdateEntityOverridesPacket.h"
#if __has_include("mc/network/packet/SetScorePacketPayload.h")
#include "mc/network/packet/SetScorePacketPayload.h"
#define PLAYBACK_WINDOWS_HAS_SET_SCORE_PAYLOAD 1
#else
#include "mc/network/packet/ScorePacketInfo.h"
#define PLAYBACK_WINDOWS_HAS_SET_SCORE_PAYLOAD 0
#endif
