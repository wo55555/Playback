#include "playback/platform/android/mc/anchors/PacketAnchors.h"
#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/anchors/Arm64Decode.h"
#include "playback/platform/android/mc/anchors/RuntimeImage.h"
#include "playback/platform/android/runtime/AndroidGameAnchors.h"
#include "playback/platform/android/runtime/AndroidPacketAnchors.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace playback::platform::android {

namespace {

using namespace playback::platform::android::anchors_detail;

// Later stages use helpers defined by earlier stages.
#include "playback/platform/android/mc/anchors/AndroidPacketAnchorsChunkMove.inl"

#include "playback/platform/android/mc/anchors/AndroidPacketAnchorsPlayerGame.inl"

#include "playback/platform/android/mc/anchors/AndroidPacketAnchorsEnvActor.inl"

#include "playback/platform/android/mc/anchors/AndroidPacketAnchorsUiContainer.inl"

#include "playback/platform/android/mc/anchors/AndroidPacketAnchorsRemapCore.inl"

#include "playback/platform/android/mc/anchors/AndroidPacketAnchorsRemapExt.inl"

} // namespace

void anchors_detail::resolveAllPacketAnchors(RuntimeImage const& img, AndroidGameAnchors& out) {
    resolvePhase1ChunkMovePacketAnchors(img, out);
    resolvePhase1PlayerGamePacketAnchors(img, out);
    resolvePhase2EnvActorPacketAnchors(img, out);
    resolvePhase2UiContainerPacketAnchors(img, out);
    resolveRemapCorePacketAnchors(img, out);
    resolveRemapExtPacketAnchors(img, out);
}

} // namespace playback::platform::android
