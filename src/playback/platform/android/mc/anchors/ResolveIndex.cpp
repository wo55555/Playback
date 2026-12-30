#include "playback/platform/android/mc/anchors/ResolveInternal.h"

#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/anchors/Arm64Decode.h"

#include <algorithm>
#include <array>
#include <initializer_list>
#include <thread>
#include <utility>

namespace playback::platform::android::anchors_detail {

bool savesSret(uint32_t w) {
    if (auto mv = decMovXReg(w)) return mv->src == 8 && mv->dst >= 19 && mv->dst <= 28;
    if (auto st = decStrXUimm(w)) return st->rt == 8 && st->rn == 31;
    if (auto st = decStpXSigned(w)) return st->rn == 31 && (st->rt1 == 8 || st->rt2 == 8);
    return false;
}

static void resolveViewport(RuntimeImage const& img, AndroidGameAnchors& out, std::vector<uintptr_t> const& slots) {
    int     found  = -1;
    int32_t offset = -1;
    for (size_t s = 0; s + 1 < std::min<size_t>(slots.size(), 256); ++s) {
        auto const [getter, n] = img.getInsns(slots[s], 2);
        if (n != 2 || getter[1] != kInsnRet) continue;
        auto const add = decAddXUimm(getter[0]);
        if (!add || add->rn || add->rd || !add->imm) continue;
        auto const [setter, m] = img.getInsns(slots[s + 1], 11);
        if (m != 11 || setter[10] != kInsnRet) continue;
        // Four scalar coordinates followed by the final eight bytes.
        bool copy = true;
        for (int i = 0; i <= 4; ++i) {
            auto const ld = i == 4 ? decLdrXUimm(setter[i * 2]) : decLdrSUimm(setter[i * 2]);
            auto const st = i == 4 ? decStrXUimm(setter[i * 2 + 1]) : decStrSUimm(setter[i * 2 + 1]);
            if (!ld || !st || ld->rn != 1 || st->rn || ld->rt != st->rt || ld->off != 4 * i
                || st->off != add->imm + 4 * i) {
                copy = false;
                break;
            }
        }
        if (!copy) continue;
        if (found >= 0) return;
        found  = static_cast<int>(s);
        offset = add->imm;
    }
    if (found < 0) return;
    out.ciGetViewportInfoSlot = found;
    out.ciGetViewportInfoVa   = slots[found];
    out.ciSetViewportInfoSlot = found + 1;
    out.ciSetViewportInfoVa   = slots[found + 1];
    out.ciViewportInfoOff     = offset;
}

// Xrefs point at ADRP. Follow the matching ADD to the actual vptr store, including paired stores.
static uintptr_t vptrStore(RuntimeImage const& img, uintptr_t pc, uintptr_t vtable) {
    auto const [sz, ins, n] = img.getFuncInsns(pc, 40);
    if (!n) return 0;
    auto const page = decAdrp(ins[0], pc);
    if (!page) return 0;
    for (size_t i = 1; i < n && i <= 16; ++i) {
        auto const add = decAddXUimm(ins[i]);
        if (!add || add->rn != page->rd || page->page + add->imm != vtable) continue;
        for (size_t j = i + 1; j < n; ++j) {
            auto const w = ins[j];
            if (auto st = decStrXUimm(w); st && st->rt == add->rd) return pc + j * 4;
            if (auto st = decSturX(w); st && st->rt == add->rd) return pc + j * 4;
            if (auto st = decStpXSigned(w); st && (st->rt1 == add->rd || st->rt2 == add->rd)) return pc + j * 4;
            if (w == kInsnRet || (arm64decode::isBl(w) && add->rd < 19)) break;
        }
        break;
    }
    return 0;
}

static uintptr_t resolveNbtRead(RuntimeImage const& img, uintptr_t vtable, std::vector<uintptr_t> const& refs) {
    std::unordered_map<uintptr_t, size_t> votes;
    for (auto pc : refs) {
        auto const store = vptrStore(img, pc, vtable);
        if (!store) continue;
        auto const [sz, ins, n] = img.getFuncInsns(store);
        for (size_t i = 1; i < n && ins[i] != kInsnRet; ++i) {
            auto const b = decBBl(ins[i], store + i * 4);
            if (!b || !b->isBl) continue;
            auto const target = img.resolveVeneer(b->target);
            if (img.isText(target)) ++votes[target];
            break;
        }
    }
    size_t    best   = 0;
    uintptr_t result = 0;
    for (auto const& [target, hits] : votes) {
        if (hits > best) {
            best   = hits;
            result = target;
        } else if (hits == best) result = 0;
    }
    return result;
}

static uintptr_t resolveItemFromTag(
    RuntimeImage const&                 img,
    uintptr_t                           vtable,
    std::vector<uintptr_t> const&       refs,
    std::vector<BranchCallerHit> const& callers
) {
    std::unordered_map<uintptr_t, uintptr_t> loads;
    for (auto const& call : callers) {
        if (call.isBl) loads.emplace(img.funcBounds(call.pc).first, call.pc);
    }
    std::set<uintptr_t> matches;
    for (auto pc : refs) {
        auto const fn = img.funcBounds(pc).first;
        auto const it = loads.find(fn);
        if (it == loads.end() || pc >= it->second) continue;
        auto const store = vptrStore(img, pc, vtable);
        if (!store || store >= it->second) continue;
        auto const [ins, n] = img.getInsns(fn, (it->second - fn) / 4);
        bool sret = false, usesX1 = false;
        for (size_t i = 0; i < n; ++i) {
            auto const w = ins[i];
            if (arm64decode::isBl(w) || decBrBlr(w)) break;
            sret |= savesSret(w);
            if (auto mv = decMovXReg(w)) {
                if (mv->src == 1) usesX1 = true;
                if (mv->dst == 1) break;
            }
            if (auto st = decStpXSigned(w); st && (st->rt1 == 1 || st->rt2 == 1)) usesX1 = true;
            if (auto st = decStrXUimm(w); st && st->rt == 1) usesX1 = true;
            if (auto ld = decLdrXUimm(w); ld && ld->rn == 1) usesX1 = true;
            if ((w & 0x7e00001fu) == 0x34000001u || (w & 0x7e00001fu) == 0x36000001u) usesX1 = true;
        }
        if (sret && !usesX1) matches.insert(fn);
    }
    return matches.size() == 1 ? *matches.begin() : 0;
}

void ResolveContext::addErr(std::string msg) { out.errors.push_back(std::move(msg)); }

ResolveContext::Addresses const& ResolveContext::getSlots(char const* key) const {
    static std::vector<uintptr_t> const kEmptySlots;
    auto                                it = vtables.find(key);
    return (it != vtables.end()) ? it->second.slots : kEmptySlots;
}

ResolveContext::Addresses ResolveContext::lookupExact(std::string_view key) const {
    if (auto it = exactCache.find(key); it != exactCache.end()) {
        return it->second;
    }
    return {};
}

ResolveContext::Addresses ResolveContext::collectLambdaVtablesFromHits(StringHits const& hits) const {
    std::vector<uintptr_t> vts;
    for (auto const& [va, ztsStr] : hits) {
        (void)va;
        for (auto const& cand : img.resolvePrimaryVtable(ztsStr, &lambdaExactCache)) {
            vts.push_back(cand.vtable);
        }
    }
    return vts;
}

ResolveContext::Addresses ResolveContext::collectLambdaSlot6FromHits(StringHits const& hits) const {
    std::vector<uintptr_t> fns;
    for (auto const& [va, ztsStr] : hits) {
        (void)va;
        for (auto const& cand : img.resolvePrimaryVtable(ztsStr, &lambdaExactCache)) {
            if (cand.slots.size() > 6u && img.isText(cand.slots[6])) {
                fns.push_back(cand.slots[6]);
            }
        }
    }
    return fns;
}

ResolveContext::Addresses ResolveContext::collectXrefs(Addresses const& vas) const {
    std::vector<uintptr_t> pcs;
    for (uintptr_t va : vas) {
        auto it = xrefMap.find(va);
        if (it != xrefMap.end()) {
            pcs.insert(pcs.end(), it->second.begin(), it->second.end());
        }
    }
    return pcs;
}

std::vector<int> ResolveContext::slotsFromXrefs(Addresses const& pcs, FunctionSlots const& fnToSlot) const {
    std::set<int> slots;
    for (uintptr_t pc : pcs) {
        uintptr_t const fst = img.funcBounds(pc).first;
        auto            it  = fnToSlot.find(fst);
        if (it != fnToSlot.end()) slots.insert(it->second);
    }
    return std::vector<int>(slots.begin(), slots.end());
}

ResolveContext::Addresses ResolveContext::xrefsViaStrOrScope(Addresses const& strVas, Addresses const& scopeVas) const {
    auto pcs = collectXrefs(strVas);
    if (pcs.empty()) {
        pcs = collectXrefs(scopeVas);
    }
    return pcs;
}

// RTTI slot vectors end at the first non-code sentinel. Exclude pure virtuals,
// import stubs and interior addresses when accepting concrete overrides.
bool ResolveContext::concreteEntry(uintptr_t fn) const {
    return img.isText(fn) && !img.isPltStub(fn) && img.funcBounds(fn).first == fn;
}

bool resolveIndexAndPreCandidates(ResolveContext& ctx) {
    auto& img = ctx.img;
    auto& out = ctx.out;

    if (!img.found) {
        out.errors.push_back("libminecraftpe.so not loaded");
        return false;
    }

    std::thread relroThread([&img]() { img.buildRelroIndex(); });
    img.parseEhFrameHdr();
    if (!img.ehStarts.empty() && img.ehStarts.front() >= img.rxMain.start && img.ehStarts.front() < img.rxMain.end) {
        img.textRange.start = img.ehStarts.front();
        img.textRange.end   = img.rxMain.end;
    } else {
        img.textRange = img.rxMain;
    }
    relroThread.join();

    out.mcpeFound  = true;
    out.mcpePath   = img.path;
    out.buildIdHex = img.buildIdHex;
    out.loadBias   = img.loadBias;
    out.imageSize  = img.imageSize;
    out.textStart  = img.textRange.start;
    out.textEnd    = img.textRange.end;

    // -------------------------------------------------------------------------
    // 1. Primary RTTI Vtables
    // -------------------------------------------------------------------------
    static constexpr std::array<char const*, 4> kEmplaceZts = {
        "NSt6__ndk120__shared_ptr_emplaceI16MovePlayerPacketNS_9allocatorIS1_EEEE",
        "NSt6__ndk120__shared_ptr_emplaceI15StartGamePacketNS_9allocatorIS1_EEEE",
        "NSt6__ndk120__shared_ptr_emplaceI13SetTimePacketNS_9allocatorIS1_EEEE",
        "NSt6__ndk120__shared_ptr_emplaceI16LevelChunkPacketNS_9allocatorIS1_EEEE",
    };
    static constexpr std::string_view kStrPtr            = "textures/ui/pointer";
    static constexpr std::string_view kStrReqLeave       = "virtual void ClientInstance::requestLeaveGame(bool, bool)";
    static constexpr std::string_view kStrReqLeaveAsy    = "requestLeaveGameAsync";
    static constexpr std::string_view kStrPauseScreen    = "pause_screen";
    static constexpr std::string_view kStrNoBlockSource  = "CommandOrigin did not have a BlockSource";
    static constexpr std::string_view kPopEventZts       = "N10SceneStack14PopScreenEventE";
    static constexpr std::string_view kStrProgressScreen = "progress_screen";
    static constexpr std::string_view kStrWorldLoadingProgressScreen = "world_loading_progress_screen";
    static constexpr std::string_view kStrLvTick                     = "virtual void Level::tick()";
    static constexpr std::string_view kStrHideHud                    = "options.hidehud";
    static constexpr std::string_view kStrIgpsRender =
        "virtual void InGamePlayScreen::_renderLevel(ScreenContext &, const FrameRenderObject &)";
    static constexpr std::string_view kStrMcFrameUpdate        = "Minecraft Game - Frame update";
    static constexpr std::string_view kStrMcFrameUpdateLower   = "Minecraft Game - frame update";
    static constexpr std::string_view kStrMcOuterUpdate        = "Main app outer update";
    static constexpr std::string_view kStrUpdateGraphics       = "Update Graphics";
    static constexpr std::string_view kStrClearColorDepthScene = "[ClearColorDepth][Scene]";
    static constexpr std::string_view kStrRenderChunkBuild     = "Render Chunk Build";
    static constexpr std::string_view kStrNoRendererFound =
        "No renderer found - have you set the entity's description:identifier correctly?";
    static constexpr std::string_view kStrRprBindZts =
        "NSt6__ndk110__function6__funcINS_6__bindIM13MinecraftGameKFR23IResourcePackRepositoryvEJPS3_EEENS_"
        "9allocatorIS9_EEFS5_vEEE";

    ctx.exactCache = img.findRodataCstrExactBatch({
        "14ClientInstance",
        "13MinecraftGame",
        "14IMinecraftGame",
        "18IGameServerStartup",
        "9Minecraft",
        "5Level",
        "11ServerLevel",
        "11ClientLevel",
        "16MultiPlayerLevel",
        "9Dimension",
        "11BlockSource",
        kPopEventZts,
        kStrNoBlockSource,
        "15TheEndDimension",
        "21TickTimeManagerClient",
        "24WorldClockRegistryClient",
        "11LocalPlayer",
        "12ServerPlayer",
        "6Player",
        "5Actor",
        "10SceneStack",
        "14OptionRegistry",
        "7Options",
        "13LevelRenderer",
        "19LevelRendererPlayer",
        "19LevelRendererCamera",
        "20LoopbackPacketSender",
        "20ReadOnlyBinaryStream",
        "12BinaryStream",
        "16NetEventCallback",
        "26LegacyClientNetworkHandler",
        "15StringByteInput",
        "11CompoundTag",
        "9ItemStack",
        "13ItemStackBase",
        "9Inventory",
        "31PacketHandlerDispatcherInstanceI18PlayerHotbarPacketLb0EE",
        "31PacketHandlerDispatcherInstanceI18PlayerHotbarPacketLb1EE",
        "31PacketHandlerDispatcherInstanceI23SetPlayerGameTypePacketLb0EE",
        "31PacketHandlerDispatcherInstanceI23SetPlayerGameTypePacketLb1EE",
        "31PacketHandlerDispatcherInstanceI16PlayerSkinPacketLb0EE",
        "31PacketHandlerDispatcherInstanceI16PlayerSkinPacketLb1EE",
        "name",
        "version",
        "states",
        "Damage",
        "Name",
        "Count",
        "tag",
        "31PacketHandlerDispatcherInstanceI18MobEquipmentPacketLb1EE",
        "31PacketHandlerDispatcherInstanceI18MobEquipmentPacketLb0EE",
        "31PacketHandlerDispatcherInstanceI23MobArmorEquipmentPacketLb0EE",
        "31PacketHandlerDispatcherInstanceI23MobArmorEquipmentPacketLb1EE",
        "22ClientNetworkHandler",
        "19ClientPacketHandler",
        "15SoundSystemFMOD",
        "6Packet",
        "7GuiData",
        "25MinecraftScreenController",
        "25StartMenuScreenController",
        "16ScreenController",
        "21PauseScreenController",
        "19HudScreenController",
        "25ContainerScreenController",
        "12RemotePlayer",
        "21ActorRenderDispatcher",
        "14ParticleEngine",
        "20ParticleSystemEngine",
        "20MinecraftScreenModel",
        "14LevelListCache",
        "22ResourcePackRepository",
        "N4bgfx2gl17RendererContextGLE",
        kStrRprBindZts,
        "16MovePlayerPacket",
        "15StartGamePacket",
        "16LevelChunkPacket",
        "13SetTimePacket",
        "14AddActorPacket",
        "15AddPlayerPacket",
        "21PlayerAuthInputPacket",
        "31PacketHandlerDispatcherInstanceI16MovePlayerPacketLb0EE",
        "31PacketHandlerDispatcherInstanceI15StartGamePacketLb0EE",
        "31PacketHandlerDispatcherInstanceI16LevelChunkPacketLb1EE",
        "31PacketHandlerDispatcherInstanceI16LevelChunkPacketLb0EE",
        "31PacketHandlerDispatcherInstanceI13SetTimePacketLb0EE",
        "31PacketHandlerDispatcherInstanceI14AddActorPacketLb0EE",
        "31PacketHandlerDispatcherInstanceI15AddPlayerPacketLb0EE",
        "31PacketHandlerDispatcherInstanceI18AddItemActorPacketLb0EE",
        "31PacketHandlerDispatcherInstanceI21PlayerAuthInputPacketLb0EE",
        kEmplaceZts[0],
        kEmplaceZts[1],
        kEmplaceZts[2],
        kEmplaceZts[3],
        kStrPtr,
        kStrReqLeave,
        kStrReqLeaveAsy,
        kStrPauseScreen,
        kStrProgressScreen,
        kStrWorldLoadingProgressScreen,
        kStrLvTick,
        kStrHideHud,
        kStrIgpsRender,
        kStrMcFrameUpdate,
        kStrMcFrameUpdateLower,
        kStrMcOuterUpdate,
        kStrUpdateGraphics,
        kStrClearColorDepthScene,
        kStrLrcRenderSky,
        kStrLrcRenderClouds,
        kStrRenderChunkBuild,
        kStrNoRendererFound,
        "DragonFight",
        "ambient.weather.rain",
        "minecraft",
        "_spawn_egg",
        "ItemIdentifier",
    });

    auto resolveRequired = [&](std::string const& key, std::initializer_list<char const*> names, bool required) {
        auto [matched, cand] = img.resolvePrimaryFromAlternates(names, &ctx.exactCache);
        if (cand) {
            ctx.vtables.emplace(key, std::move(*cand));
            return matched;
        }
        if (required) {
            ctx.addErr("RTTI " + key + ": primary vtable not found");
        } else {
            out.notes.push_back("RTTI " + key + ": absent in this build");
        }
        return std::string{};
    };

    resolveRequired("ClientInstance", {"14ClientInstance"}, true);
    resolveRequired("MinecraftGame", {"13MinecraftGame"}, true);
    resolveRequired("Minecraft", {"9Minecraft"}, true);
    resolveRequired("Level", {"5Level"}, true);
    resolveRequired("ServerLevel", {"11ServerLevel"}, true);
    out.clientLevelRttiClass = resolveRequired("ClientLevel", {"11ClientLevel", "16MultiPlayerLevel"}, true);
    resolveRequired("Dimension", {"9Dimension"}, true);
    resolveRequired("BlockSource", {"11BlockSource"}, false);
    resolveRequired("StringByteInput", {"15StringByteInput"}, false);
    resolveRequired("CompoundTag", {"11CompoundTag"}, false);
    resolveRequired("ItemStack", {"9ItemStack"}, false);
    resolveRequired("ItemStackBase", {"13ItemStackBase"}, false);
    resolveRequired("Inventory", {"9Inventory"}, false);
    resolveRequired(
        "Dispatcher_PlayerHotbarPacket",
        {"31PacketHandlerDispatcherInstanceI18PlayerHotbarPacketLb0EE",
         "31PacketHandlerDispatcherInstanceI18PlayerHotbarPacketLb1EE"},
        false
    );
    resolveRequired(
        "Dispatcher_SetPlayerGameTypePacket",
        {"31PacketHandlerDispatcherInstanceI23SetPlayerGameTypePacketLb0EE",
         "31PacketHandlerDispatcherInstanceI23SetPlayerGameTypePacketLb1EE"},
        false
    );
    resolveRequired(
        "Dispatcher_PlayerSkinPacket",
        {"31PacketHandlerDispatcherInstanceI16PlayerSkinPacketLb0EE",
         "31PacketHandlerDispatcherInstanceI16PlayerSkinPacketLb1EE"},
        false
    );
    resolveRequired(
        "Dispatcher_MobEquipmentPacket",
        {"31PacketHandlerDispatcherInstanceI18MobEquipmentPacketLb1EE",
         "31PacketHandlerDispatcherInstanceI18MobEquipmentPacketLb0EE"},
        false
    );
    resolveRequired(
        "Dispatcher_MobArmorEquipmentPacket",
        {"31PacketHandlerDispatcherInstanceI23MobArmorEquipmentPacketLb0EE",
         "31PacketHandlerDispatcherInstanceI23MobArmorEquipmentPacketLb1EE"},
        false
    );
    resolveRequired(
        "Dispatcher_ContainerOpenPacket",
        {"31PacketHandlerDispatcherInstanceI19ContainerOpenPacketLb0EE"},
        false
    );
    resolveRequired("TheEndDimension", {"15TheEndDimension"}, false);
    resolveRequired("TickTimeManagerClient", {"21TickTimeManagerClient"}, false);
    resolveRequired("WorldClockRegistryClient", {"24WorldClockRegistryClient"}, false);
    resolveRequired("LocalPlayer", {"11LocalPlayer"}, true);
    resolveRequired("Player", {"6Player"}, true);
    resolveRequired("ServerPlayer", {"12ServerPlayer"}, false);
    resolveRequired("Actor", {"5Actor"}, true);
    resolveRequired("SceneStack", {"10SceneStack"}, true);
    out.optionsRttiClass = resolveRequired("Options", {"14OptionRegistry", "7Options"}, true);
    resolveRequired("LevelRenderer", {"13LevelRenderer"}, true);
    resolveRequired("LevelRendererPlayer", {"19LevelRendererPlayer"}, true);
    resolveRequired("LevelRendererCamera", {"19LevelRendererCamera"}, false);
    resolveRequired("LoopbackPacketSender", {"20LoopbackPacketSender"}, true);
    resolveRequired("ReadOnlyBinaryStream", {"20ReadOnlyBinaryStream"}, true);
    resolveRequired("BinaryStream", {"12BinaryStream"}, true);
    resolveRequired("NetEventCallback", {"16NetEventCallback"}, true);
    out.clientNetworkHandlerRttiClass = resolveRequired(
        "ClientNetworkHandler",
        {"26LegacyClientNetworkHandler", "22ClientNetworkHandler", "19ClientPacketHandler"},
        true
    );
    resolveRequired("SoundSystemFMOD", {"15SoundSystemFMOD"}, true);
    resolveRequired("Packet", {"6Packet"}, false);
    resolveRequired("GuiData", {"7GuiData"}, false);
    resolveRequired("MinecraftScreenController", {"25MinecraftScreenController"}, true);
    resolveRequired("StartMenuScreenController", {"25StartMenuScreenController"}, true);
    resolveRequired("ScreenController", {"16ScreenController"}, false);
    resolveRequired("PauseScreenController", {"21PauseScreenController"}, false);
    resolveRequired("HudScreenController", {"19HudScreenController"}, false);
    resolveRequired("ContainerScreenController", {"25ContainerScreenController"}, false);
    resolveRequired("RemotePlayer", {"12RemotePlayer"}, false);
    resolveRequired("ActorRenderDispatcher", {"21ActorRenderDispatcher"}, false);
    resolveRequired("UIScene", {"7UIScene"}, false);
    resolveRequired("ParticleEngine", {"14ParticleEngine"}, false);
    resolveRequired("ParticleSystemEngine", {"20ParticleSystemEngine"}, false);
    resolveRequired("MinecraftScreenModel", {"20MinecraftScreenModel"}, true);
    resolveRequired("LevelListCache", {"14LevelListCache"}, true);
    resolveRequired("ResourcePackRepository", {"22ResourcePackRepository"}, false);
    resolveRequired("RendererContextGL", {"N4bgfx2gl17RendererContextGLE"}, false);

    // Concrete packets & dispatchers
    resolveRequired("MovePlayerPacket", {"16MovePlayerPacket"}, true);
    resolveRequired("StartGamePacket", {"15StartGamePacket"}, true);
    resolveRequired("LevelChunkPacket", {"16LevelChunkPacket"}, true);
    resolveRequired("SetTimePacket", {"13SetTimePacket"}, true);
    resolveRequired("AddActorPacket", {"14AddActorPacket"}, false);
    resolveRequired("AddPlayerPacket", {"15AddPlayerPacket"}, false);
    resolveRequired("PlayerAuthInputPacket", {"21PlayerAuthInputPacket"}, false);

    resolveRequired("Dispatcher_MovePlayerPacket", {"31PacketHandlerDispatcherInstanceI16MovePlayerPacketLb0EE"}, true);
    resolveRequired("Dispatcher_StartGamePacket", {"31PacketHandlerDispatcherInstanceI15StartGamePacketLb0EE"}, true);
    resolveRequired(
        "Dispatcher_LevelChunkPacket",
        {"31PacketHandlerDispatcherInstanceI16LevelChunkPacketLb1EE",
         "31PacketHandlerDispatcherInstanceI16LevelChunkPacketLb0EE"},
        true
    );
    resolveRequired("Dispatcher_SetTimePacket", {"31PacketHandlerDispatcherInstanceI13SetTimePacketLb0EE"}, true);
    resolveRequired("Dispatcher_AddActorPacket", {"31PacketHandlerDispatcherInstanceI14AddActorPacketLb0EE"}, true);
    resolveRequired("Dispatcher_AddPlayerPacket", {"31PacketHandlerDispatcherInstanceI15AddPlayerPacketLb0EE"}, true);
    resolveRequired(
        "Dispatcher_AddItemActorPacket",
        {"31PacketHandlerDispatcherInstanceI18AddItemActorPacketLb0EE"},
        false
    );
    resolveRequired(
        "Dispatcher_PlayerAuthInputPacket",
        {"31PacketHandlerDispatcherInstanceI21PlayerAuthInputPacketLb0EE"},
        false
    );

    auto assignVt = [&](char const* key, uintptr_t& vtField, int* countField = nullptr) {
        auto it = ctx.vtables.find(key);
        if (it != ctx.vtables.end()) {
            vtField = it->second.vtable;
            if (countField) *countField = static_cast<int>(it->second.slots.size());
        }
    };

    assignVt("ClientInstance", out.vtableClientInstance, &out.ciSlotCount);
    assignVt("MinecraftGame", out.vtableMinecraftGame, &out.mgSlotCount);
    assignVt("Minecraft", out.vtableMinecraft, &out.mcSlotCount);
    assignVt("Level", out.vtableLevel, &out.levelSlotCount);
    assignVt("ServerLevel", out.vtableServerLevel, &out.serverLevelSlotCount);
    assignVt("ClientLevel", out.vtableMultiPlayerLevel, &out.clientLevelSlotCount);
    assignVt("Dimension", out.vtableDimension, &out.dimensionSlotCount);
    assignVt("BlockSource", out.vtableBlockSource, &out.blockSourceSlotCount);
    assignVt("StringByteInput", out.vtableStringByteInput);
    assignVt("CompoundTag", out.vtableCompoundTag);
    assignVt("ItemStack", out.vtableItemStack);
    assignVt("ItemStackBase", out.vtableItemStackBase);
    assignVt("Inventory", out.vtableInventory);
    assignVt("TheEndDimension", out.vtableTheEndDimension, &out.theEndDimensionSlotCount);
    assignVt("LocalPlayer", out.vtableLocalPlayer, &out.lpSlotCount);
    assignVt("Player", out.vtablePlayer, &out.playerSlotCount);
    assignVt("ServerPlayer", out.vtableServerPlayer, &out.serverPlayerSlotCount);
    assignVt("Actor", out.vtableActor, &out.actorSlotCount);
    assignVt("SceneStack", out.vtableSceneStack, &out.sceneStackSlotCount);
    assignVt("Options", out.vtableOptions, &out.optionsSlotCount);
    assignVt("LevelRenderer", out.vtableLevelRenderer, &out.lrSlotCount);
    assignVt("LevelRendererPlayer", out.vtableLevelRendererPlayer, &out.lrpSlotCount);
    assignVt("LevelRendererCamera", out.vtableLevelRendererCamera, &out.lrcSlotCount);
    assignVt("LoopbackPacketSender", out.vtableLoopbackPacketSender, &out.lpsSlotCount);
    assignVt("ReadOnlyBinaryStream", out.vtableReadOnlyBinaryStream);
    assignVt("BinaryStream", out.vtableBinaryStream);
    assignVt("NetEventCallback", out.vtableNetEventCallback, &out.necSlotCount);
    assignVt("ClientNetworkHandler", out.vtableClientNetworkHandler, &out.cnhSlotCount);
    assignVt("SoundSystemFMOD", out.vtableSoundSystemFMOD, &out.ssfSlotCount);
    assignVt("Packet", out.vtablePacket);
    assignVt("GuiData", out.vtableGuiData);
    assignVt("MinecraftScreenController", out.vtableMinecraftScreenController, &out.mscSlotCount);
    assignVt("StartMenuScreenController", out.vtableStartMenuScreenController, &out.smscSlotCount);
    if (auto it = ctx.vtables.find("ScreenController"); it != ctx.vtables.end()) {
        out.vtableScreenController = it->second.vtable;
        out.scSlotCount            = it->second.slots.size();
    }
    if (auto it = ctx.vtables.find("PauseScreenController"); it != ctx.vtables.end()) {
        out.vtablePauseScreenController = it->second.vtable;
        out.pscSlotCount                = it->second.slots.size();
    }
    if (auto it = ctx.vtables.find("HudScreenController"); it != ctx.vtables.end()) {
        out.vtableHudScreenController = it->second.vtable;
        out.hscSlotCount              = it->second.slots.size();
    }
    assignVt("RemotePlayer", out.vtableRemotePlayer);
    assignVt("ActorRenderDispatcher", out.vtableActorRenderDispatcher);
    assignVt("ContainerScreenController", out.vtableContainerScreenController);
    assignVt("UIScene", out.vtableUIScene);
    assignVt("ParticleEngine", out.vtableParticleEngine);
    assignVt("ParticleSystemEngine", out.vtableParticleSystemEngine);
    assignVt("MinecraftScreenModel", out.vtableMinecraftScreenModel, &out.msmSlotCount);
    assignVt("LevelListCache", out.vtableLevelListCache, &out.llcSlotCount);
    assignVt("ResourcePackRepository", out.vtableResourcePackRepository);
    assignVt("RendererContextGL", out.vtableBgfxRendererContextGL, &out.bgfxGlSlotCount);

    auto const& ciSlots  = ctx.getSlots("ClientInstance");
    auto const& mgSlots  = ctx.getSlots("MinecraftGame");
    auto const& lvSlots  = ctx.getSlots("Level");
    auto const& lrpSlots = ctx.getSlots("LevelRendererPlayer");
    auto const& lrcSlots = ctx.getSlots("LevelRendererCamera");
    if (auto const& tag = ctx.getSlots("CompoundTag"); tag.size() > 1 && img.isText(tag[1])) {
        out.compoundTagDeletingDtorVa = tag[1]; // Itanium D0.
    }
    if (auto const& stack = ctx.getSlots("ItemStack"); !stack.empty() && img.isText(stack.front())) {
        out.itemStackDtorVa = stack.front(); // Itanium D1.
    }
    auto const& peSlots  = ctx.getSlots("ParticleEngine");
    auto const& pseSlots = ctx.getSlots("ParticleSystemEngine");

    auto buildFnMap = [&](std::vector<uintptr_t> const& slots) {
        std::unordered_map<uintptr_t, int> m;
        m.reserve(slots.size());
        for (size_t i = 0; i < slots.size(); ++i) {
            if (img.isText(slots[i])) {
                m.try_emplace(slots[i], static_cast<int>(i));
            }
        }
        return m;
    };

    ctx.ciMap  = buildFnMap(ciSlots);
    ctx.lvMap  = buildFnMap(lvSlots);
    ctx.lrpMap = buildFnMap(lrpSlots);
    ctx.lrcMap = buildFnMap(lrcSlots);

    // -------------------------------------------------------------------------
    // 2. Collect Lambda RTTIs & Batch ADRP+ADD Xref Scan (1 pass over .text)
    // -------------------------------------------------------------------------

    ctx.hitsIgpsRender                                         = ctx.lookupExact(kStrIgpsRender);
    std::vector<RuntimeImage::RodataSubstrQuery> substrQueries = {
        {"ZN5Level15isLeaveGameDone",                          16u },
        {"FP11LocalPlayerv",                                   16u },
        {"ZN13MinecraftGame23onGameEventNotification",         16u },
        {"virtual void LevelRendererPlayer::preRenderUpdate(", 5u  },
        {"virtual void LevelRendererCamera::render(",          5u  },
        {"ZN16InGamePlayScreen5_pickEfE3$_0",                  32u },
        {"BlockActorDataPacket",                               512u},
        {"UpdateSubChunkBlocksPacket",                         512u},
        {"MinecraftGame16setRenderingSizeEii",                 32u },
        {"MinecraftGame9setUISizeEii",                         32u },
        {"MinecraftGame17setUISizeAndScaleEiif",               32u },
    };
    bool const needIgpsSubstr = ctx.hitsIgpsRender.empty();
    if (needIgpsSubstr) {
        substrQueries.push_back({"InGamePlayScreen::_renderLevel(", 5u});
    }
    ctx.substrResults = img.findRodataCstrSubstrBatch(substrQueries);

    auto const& subHitsLvIlgd    = ctx.substrResults[0];
    auto const& subHitsLp        = ctx.substrResults[1];
    auto const& subHitsGev       = ctx.substrResults[2];
    auto const& subHitsPreRender = ctx.substrResults[3];
    auto const& subHitsLrcRender = ctx.substrResults[4];
    ctx.pickHits                 = std::move(ctx.substrResults[5]);
    ctx.blockHits                = std::move(ctx.substrResults[6]);
    std::erase_if(ctx.blockHits, [](auto const& hit) {
        return hit.second.find("LegacyClientNetworkHandler") == std::string::npos
            || hit.second.find("R11BlockSource") == std::string::npos;
    });
    ctx.updateHits = std::move(ctx.substrResults[7]);
    std::erase_if(ctx.updateHits, [](auto const& hit) {
        return hit.second.find("ClientNetworkHandler") == std::string::npos
            || hit.second.find("R11BlockSource") == std::string::npos;
    });
    if (needIgpsSubstr) {
        for (auto const& [va, txt] : ctx.substrResults.back()) {
            (void)txt;
            ctx.hitsIgpsRender.push_back(va);
        }
    }
    auto appendZtsQueries = [&ctx](auto const& hits) {
        for (auto const& [va, ztsStr] : hits) {
            (void)va;
            ctx.lambdaZtsStrings.push_back(ztsStr);
        }
    };
    appendZtsQueries(subHitsLvIlgd);
    appendZtsQueries(subHitsLp);
    appendZtsQueries(subHitsGev);
    appendZtsQueries(ctx.pickHits);
    appendZtsQueries(ctx.blockHits);
    appendZtsQueries(ctx.updateHits);
    appendZtsQueries(ctx.substrResults[8]);
    appendZtsQueries(ctx.substrResults[9]);
    appendZtsQueries(ctx.substrResults[10]);
    ctx.lambdaExactCache = img.findRodataCstrExactBatch(ctx.lambdaZtsStrings);

    ctx.lvIlgdLamVts   = ctx.collectLambdaVtablesFromHits(subHitsLvIlgd);
    ctx.lpLamSlot6Fns  = ctx.collectLambdaSlot6FromHits(subHitsLp);
    ctx.gevLamSlot6Fns = ctx.collectLambdaSlot6FromHits(subHitsGev);

    ctx.hitsPtr                        = ctx.lookupExact(kStrPtr);
    ctx.hitsReqLeave                   = ctx.lookupExact(kStrReqLeave);
    ctx.hitsReqLeaveAsy                = ctx.lookupExact(kStrReqLeaveAsy);
    ctx.hitsPauseScreen                = ctx.lookupExact(kStrPauseScreen);
    ctx.hitsNoBlockSource              = ctx.lookupExact(kStrNoBlockSource);
    ctx.hitsProgressScreen             = ctx.lookupExact(kStrProgressScreen);
    ctx.hitsWorldLoadingProgressScreen = ctx.lookupExact(kStrWorldLoadingProgressScreen);
    ctx.hitsLvTick                     = ctx.lookupExact(kStrLvTick);
    ctx.hitsHideHud                    = ctx.lookupExact(kStrHideHud);

    ctx.hitsMcFrameUpdateUpper = ctx.lookupExact(kStrMcFrameUpdate);
    ctx.hitsMcFrameUpdateLower = ctx.lookupExact(kStrMcFrameUpdateLower);
    ctx.hitsMcFrameUpdate =
        ctx.hitsMcFrameUpdateUpper.empty() ? ctx.hitsMcFrameUpdateLower : ctx.hitsMcFrameUpdateUpper;
    ctx.hitsMcOuterUpdate        = ctx.lookupExact(kStrMcOuterUpdate);
    ctx.hitsUpdateGraphics       = ctx.lookupExact(kStrUpdateGraphics);
    ctx.hitsClearColorDepthScene = ctx.lookupExact(kStrClearColorDepthScene);
    ctx.hitsLrcRenderSky         = ctx.lookupExact(kStrLrcRenderSky);
    ctx.hitsLrcRenderClouds      = ctx.lookupExact(kStrLrcRenderClouds);
    ctx.hitsRenderChunkBuild     = ctx.lookupExact(kStrRenderChunkBuild);
    ctx.hitsNoRendererFound      = ctx.lookupExact(kStrNoRendererFound);

    for (auto const& [va, txt] : subHitsPreRender) {
        (void)txt;
        ctx.hitsPreRenderUpdate.push_back(va);
    }
    for (auto const& [va, txt] : subHitsLrcRender) {
        (void)txt;
        ctx.hitsLrcRender.push_back(va);
    }

    // Also include RELRO profiler-scope indirections for Level::tick, preRenderUpdate, and LRC::render
    auto collectScopeStructTargets = [&](std::vector<uintptr_t> const& strVas) {
        std::vector<uintptr_t> extra;
        for (uintptr_t va : strVas) {
            for (uintptr_t rr : img.findRelroRefs(va)) {
                extra.push_back(rr);
                if (rr >= 8u) extra.push_back(rr - 8u);
                if (rr >= 16u) extra.push_back(rr - 16u);
            }
        }
        return extra;
    };

    ctx.extraLvTickScope = collectScopeStructTargets(ctx.hitsLvTick);
    ctx.extraIgpsScope   = collectScopeStructTargets(ctx.hitsIgpsRender);
    ctx.extraPreScope    = collectScopeStructTargets(ctx.hitsPreRenderUpdate);
    ctx.extraRenScope    = collectScopeStructTargets(ctx.hitsLrcRender);

    // Emplace helpers for MinecraftPackets::createPacket
    for (char const* ez : kEmplaceZts) {
        auto cands = img.resolvePrimaryVtable(ez, &ctx.exactCache);
        if (cands.size() == 1u) {
            ctx.emplaceVts.push_back(cands[0].vtable);
        }
    }

    std::vector<uintptr_t> allXrefTargets;
    auto                   appendVec = [&allXrefTargets](std::vector<uintptr_t> const& v) {
        allXrefTargets.insert(allXrefTargets.end(), v.begin(), v.end());
    };
    appendVec(ctx.lvIlgdLamVts);
    appendVec(ctx.hitsPtr);
    appendVec(ctx.hitsReqLeave);
    appendVec(ctx.hitsReqLeaveAsy);
    appendVec(ctx.hitsPauseScreen);
    appendVec(ctx.hitsNoBlockSource);
    ctx.pickVts = ctx.collectLambdaVtablesFromHits(ctx.pickHits);
    appendVec(ctx.pickVts);
    ctx.sizeVts = ctx.collectLambdaVtablesFromHits(ctx.substrResults[8]);
    appendVec(ctx.sizeVts);
    ctx.uiSizeVts = ctx.collectLambdaVtablesFromHits(ctx.substrResults[9]);
    appendVec(ctx.uiSizeVts);
    ctx.uiSizeAndScaleVts = ctx.collectLambdaVtablesFromHits(ctx.substrResults[10]);
    appendVec(ctx.uiSizeAndScaleVts);
    for (auto const& cand : img.resolvePrimaryVtable(kPopEventZts, &ctx.exactCache)) {
        ctx.popEventVts.push_back(cand.vtable);
    }
    appendVec(ctx.popEventVts);
    appendVec(ctx.hitsProgressScreen);
    appendVec(ctx.hitsWorldLoadingProgressScreen);
    appendVec(ctx.hitsLvTick);
    appendVec(ctx.hitsHideHud);
    appendVec(ctx.hitsMcFrameUpdateUpper);
    appendVec(ctx.hitsMcFrameUpdateLower);
    appendVec(ctx.hitsMcOuterUpdate);
    appendVec(ctx.hitsUpdateGraphics);
    appendVec(ctx.hitsClearColorDepthScene);
    appendVec(ctx.hitsLrcRenderSky);
    appendVec(ctx.hitsLrcRenderClouds);
    appendVec(ctx.hitsRenderChunkBuild);
    appendVec(ctx.hitsNoRendererFound);
    appendVec(ctx.extraLvTickScope);
    appendVec(ctx.hitsIgpsRender);
    appendVec(ctx.extraIgpsScope);
    appendVec(ctx.hitsPreRenderUpdate);
    appendVec(ctx.extraPreScope);
    appendVec(ctx.hitsLrcRender);
    appendVec(ctx.extraRenScope);
    for (auto const& cand : img.resolvePrimaryVtable(kStrRprBindZts, &ctx.exactCache)) {
        ctx.rprBindVts.push_back(cand.vtable);
    }

    appendVec(ctx.emplaceVts);
    appendVec(ctx.rprBindVts);
    if (out.vtableGuiData != 0) allXrefTargets.push_back(out.vtableGuiData);
    allXrefTargets.push_back(out.vtableStringByteInput);
    allXrefTargets.push_back(out.vtableItemStack);
    static constexpr std::array<std::string_view, 10> kNbtKeyNames = {
        "name",
        "version",
        "states",
        "minecraft",
        "Damage",
        "Name",
        "Count",
        "tag",
        "_spawn_egg",
        "ItemIdentifier",
    };
    std::vector<std::string_view> nbtTailQueries;
    for (std::string_view key : kNbtKeyNames) {
        auto& vas = ctx.nbtKeys[key];
        vas       = ctx.lookupExact(key);
        if (vas.empty()) nbtTailQueries.push_back(key);
    }
    if (!nbtTailQueries.empty()) {
        auto tailCache = img.findRodataCstrTailBatch(nbtTailQueries);
        for (std::string_view key : nbtTailQueries) {
            ctx.nbtKeys[key] = std::move(tailCache[key]);
        }
    }
    for (std::string_view key : kNbtKeyNames) {
        appendVec(ctx.nbtKeys[key]);
    }

    ctx.xrefMap = img.findAdrpAddXrefsBatch(allXrefTargets, 16u);

    auto nbtKeyCandidates = [&](std::initializer_list<std::string_view> keys) -> std::vector<uintptr_t> {
        std::unordered_map<uintptr_t, size_t> hits;
        for (auto key : keys) {
            std::set<uintptr_t> functions;
            for (auto pc : ctx.collectXrefs(ctx.nbtKeys.at(key))) functions.insert(img.funcBounds(pc).first);
            for (auto fn : functions) ++hits[fn];
        }
        std::vector<uintptr_t> result;
        for (auto const& [fn, count] : hits) {
            if (count == keys.size()) result.push_back(fn);
        }
        std::sort(result.begin(), result.end());
        return result;
    };
    if (auto const blockCands = nbtKeyCandidates({"name", "version", "states"}); blockCands.size() == 1u) {
        out.tryGetBlockFromNbtVa = blockCands[0];
    } else if (blockCands.size() > 1u) {
        auto const mcCands = nbtKeyCandidates({"name", "version", "states", "minecraft"});
        if (mcCands.size() == 1u) {
            out.tryGetBlockFromNbtVa = mcCands[0];
        } else {
            auto const&            pool = mcCands.size() > 1u ? mcCands : blockCands;
            std::vector<uintptr_t> largeCands;
            for (uintptr_t fn : pool) {
                auto const bounds = img.funcBounds(fn);
                if (bounds.second > bounds.first && (bounds.second - bounds.first) >= 0x500u) {
                    largeCands.push_back(fn);
                }
            }
            if (largeCands.size() == 1u) {
                out.tryGetBlockFromNbtVa = largeCands[0];
            }
        }
    }
    for (std::initializer_list<std::string_view> const keys : {
             std::initializer_list<std::string_view>{"Damage", "Name", "Count", "tag", "_spawn_egg"},
             std::initializer_list<std::string_view>{"Damage", "Name", "Count", "tag", "ItemIdentifier"},
             std::initializer_list<std::string_view>{"Damage", "Name", "Count", "tag"},
    }) {
        if (auto const cands = nbtKeyCandidates(keys); cands.size() == 1u) {
            out.itemStackBaseLoadVa = cands[0];
            break;
        }
    }
    out.nbtIoReadVa = resolveNbtRead(img, out.vtableStringByteInput, ctx.collectXrefs({out.vtableStringByteInput}));

    resolveViewport(img, out, ciSlots);
    auto resolveSize = [&](std::vector<uintptr_t> const& vts, int& slot, uintptr_t& va) {
        std::set<uintptr_t> functions;
        for (auto pc : ctx.collectXrefs(vts)) functions.insert(img.funcBounds(pc).first);
        std::vector<int> matches;
        for (size_t i = 0; i < std::min<size_t>(256, mgSlots.size()); ++i) {
            if (functions.count(mgSlots[i])) matches.push_back(static_cast<int>(i));
        }
        if (matches.size() != 1) return false;
        slot = matches.front();
        va   = mgSlots[slot];
        return true;
    };
    resolveSize(ctx.sizeVts, out.mgSetRenderingSizeSlot, out.mgSetRenderingSizeVa);
    if (!resolveSize(ctx.uiSizeVts, out.mgSetUiSizeSlot, out.mgSetUiSizeVa)) {
        out.mgSetUiSizeTakesScale = resolveSize(ctx.uiSizeAndScaleVts, out.mgSetUiSizeSlot, out.mgSetUiSizeVa);
    }

    // -------------------------------------------------------------------------
    // 3. Batch B/BL Caller Scan (1 pass over .text)
    // -------------------------------------------------------------------------
    // Collect candidate targets for:
    // - LevelRendererPlayer::getFov
    // - GuiData ctors
    // - MinecraftPackets::createPacket emplace helpers
    // - Level::tick structural fallback candidates
    std::vector<uintptr_t> lrTextSlots;
    for (uintptr_t fn : lrpSlots) {
        if (img.isText(fn)) lrTextSlots.push_back(fn);
    }
    std::sort(lrTextSlots.begin(), lrTextSlots.end());
    uintptr_t const lrMed = lrTextSlots.empty() ? 0 : lrTextSlots[lrTextSlots.size() / 2u];
    ctx.lrLo              = (lrMed > 0x80000u) ? (lrMed - 0x80000u) : 0u;
    ctx.lrHi              = (lrMed > 0) ? (lrMed + 0x80000u) : 0u;

    ctx.lrpFovVa = 0;
    if (ctx.lrLo > 0 && ctx.lrHi > ctx.lrLo && ctx.lrLo >= img.textRange.start && ctx.lrHi <= img.textRange.end) {
        std::set<uintptr_t> fovFns;
        auto const*         insns = reinterpret_cast<uint32_t const*>(ctx.lrLo);
        size_t const        n     = static_cast<size_t>((ctx.lrHi - ctx.lrLo) / 4u);
        for (size_t i = 0; i < n; ++i) {
            if (isMovz70f(insns[i])) {
                fovFns.insert(img.funcBounds(ctx.lrLo + i * 4u).first);
            }
        }
        std::vector<uintptr_t> fovCands;
        for (uintptr_t f : fovFns) {
            auto const [sz, fins, cnt] = img.getFuncInsns(f, 24u);
            (void)sz;
            size_t const checkN = std::min<size_t>(16u, cnt);
            for (size_t j = 0; j < checkN; ++j) {
                if (isTbzW1Bit0(fins[j])) {
                    fovCands.push_back(f);
                    break;
                }
            }
        }
        if (fovCands.size() == 1u) {
            ctx.lrpFovVa    = fovCands[0];
            out.lrpGetFovVa = ctx.lrpFovVa;
        } else {
            ctx.addErr("LevelRendererPlayer::getFov: expected 1 candidate, got " + std::to_string(fovCands.size()));
        }
    }

    if (out.vtableGuiData != 0) {
        auto it = ctx.xrefMap.find(out.vtableGuiData);
        if (it != ctx.xrefMap.end()) {
            for (uintptr_t pc : it->second) {
                ctx.guiDataCtorFns.insert(img.funcBounds(pc).first);
            }
        }
    }

    ctx.emplaceHelperSets.resize(ctx.emplaceVts.size());
    for (size_t ei = 0; ei < ctx.emplaceVts.size(); ++ei) {
        auto it = ctx.xrefMap.find(ctx.emplaceVts[ei]);
        if (it != ctx.xrefMap.end()) {
            for (uintptr_t pc : it->second) {
                ctx.emplaceHelperSets[ei].insert(img.funcBounds(pc).first);
            }
        }
    }

    // Level::tick structural candidates (computed early so we can check callers in the same batch scan)
    if (lvSlots.size() > 150u) {
        size_t const maxSlot = std::min<size_t>(150u, lvSlots.size());
        for (size_t i = 95u; i < maxSlot; ++i) {
            uintptr_t const fn = lvSlots[i];
            if (!img.isText(fn)) continue;
            auto const [sz, insns, cnt] = img.getFuncInsns(fn, 256u);
            if (sz >= 0x200u && sz <= 0x600u) {
                size_t blrCnt = 0;
                for (size_t j = 0; j < cnt; ++j) {
                    auto const br = decBrBlr(insns[j]);
                    if (br && br->isBlr) ++blrCnt;
                }
                if (blrCnt >= 5u) {
                    ctx.lvTickStructCands.push_back(LvTickCand{static_cast<int>(i), fn, sz, blrCnt});
                }
            }
        }
    }

    // Export frame: MinecraftGame::updateGraphics ("Update Graphics" profiler scope) ->
    // MG+mGameRenderer & GameRenderer::renderCurrentFrame. Resolved before findBranchCallersBatch
    // so renderCurrentFrame rides on the existing single-pass branch caller scan.
    ctx.mgUpdateGraphicsBodyVa = 0;
    {
        auto soleFnFromStr = [&](std::vector<uintptr_t> const& strVas) -> uintptr_t {
            std::set<uintptr_t> fns;
            for (uintptr_t pc : ctx.collectXrefs(strVas)) {
                uintptr_t const fst = img.funcBounds(pc).first;
                if (img.isText(fst)) fns.insert(fst);
            }
            return fns.size() == 1u ? *fns.begin() : 0;
        };
        auto findRenderCurrentFrameIn = [&](uintptr_t fnVa) {
            std::set<std::pair<int32_t, uintptr_t>> hits;
            if (!img.isText(fnVa) || img.isPltStub(fnVa)) return hits;
            auto const [sz, insns, cnt] = img.getFuncInsns(fnVa, 2048u);
            (void)sz;
            if (!insns || cnt < 4u) return hits;

            uint8_t      thisReg     = 31u;
            size_t const prologueEnd = std::min(cnt, size_t{24u});
            for (size_t j = 0u; j < prologueEnd; ++j) {
                if (decBBl(insns[j], fnVa + j * 4u) || decBrBlr(insns[j]) || insns[j] == 0xD65F03C0u) break;
                if (auto const mv = decMovXReg(insns[j]); mv && mv->src == 0u && mv->dst >= 19u && mv->dst <= 28u) {
                    thisReg = mv->dst;
                    break;
                }
            }
            if (thisReg == 31u) return hits;

            for (size_t i = 0u; i + 1u < cnt; ++i) {
                auto const ld = decLdrXUimm(insns[i]);
                if (!ld || ld->rt != 0u || ld->rn != thisReg || ld->off <= 0) continue;
                size_t const winEnd = std::min(cnt, i + 5u);
                for (size_t k = i + 1u; k < winEnd; ++k) {
                    if (auto const br = decBBl(insns[k], fnVa + k * 4u)) {
                        if (br->isBl) {
                            uintptr_t const tgt = img.resolveVeneer(br->target);
                            if (img.isText(tgt) && !img.isPltStub(tgt)) {
                                auto const [tSz, tIns, tCnt] = img.getFuncInsns(tgt, 24u);
                                (void)tSz;
                                for (size_t m = 0u; tIns && m < tCnt; ++m) {
                                    // `fmov sD, s0`
                                    if ((tIns[m] & 0xFFFFFFE0u) == 0x1E204000u) {
                                        hits.emplace(ld->off, tgt);
                                        break;
                                    }
                                }
                            }
                        }
                        break;
                    }
                    if (decBrBlr(insns[k]) || insns[k] == 0xD65F03C0u) break;
                }
            }
            return hits;
        };

        ctx.mgUpdateGraphicsBodyVa = soleFnFromStr(ctx.hitsUpdateGraphics);
        std::set<std::pair<int32_t, uintptr_t>> rcfHits;
        if (ctx.mgUpdateGraphicsBodyVa != 0) {
            rcfHits = findRenderCurrentFrameIn(ctx.mgUpdateGraphicsBodyVa);
        }
        if (rcfHits.empty()) {
            uintptr_t const frameUpdateFn = soleFnFromStr(ctx.hitsMcFrameUpdate);
            if (frameUpdateFn != 0) {
                rcfHits = findRenderCurrentFrameIn(frameUpdateFn);
            }
        }
        if (rcfHits.size() == 1u) {
            out.mgGameRendererOff                = rcfHits.begin()->first;
            out.gameRendererRenderCurrentFrameVa = rcfHits.begin()->second;
        } else {
            out.notes.push_back(
                "GameRenderer::renderCurrentFrame: expected 1 candidate, got " + std::to_string(rcfHits.size())
            );
        }
    }

    // ParticleEngine::clear & ParticleSystemEngine::clear from vtable [0] destructors. Resolved
    // before findBranchCallersBatch so particleEngineClearVa rides on the existing branch scan.
    {
        auto firstBlTarget = [&](uintptr_t fnVa) noexcept -> uintptr_t {
            if (!img.isText(fnVa) || img.isPltStub(fnVa)) return 0;
            auto const [sz, insns, cnt] = img.getFuncInsns(fnVa, 128u);
            (void)sz;
            if (!insns) return 0;
            for (size_t i = 0u; i < cnt; ++i) {
                if (insns[i] == kInsnRet) break;
                auto const br = decBBl(insns[i], fnVa + i * 4u);
                if (!br || !br->isBl) continue;
                uintptr_t const tgt = img.resolveVeneer(br->target);
                if (img.isText(tgt) && !img.isPltStub(tgt)) {
                    return tgt;
                }
            }
            return 0;
        };
        if (!peSlots.empty()) {
            out.particleEngineClearVa = firstBlTarget(img.resolveVeneer(peSlots[0]));
        }
        if (!pseSlots.empty()) {
            out.particleSystemEngineClearVa = firstBlTarget(img.resolveVeneer(pseSlots[0]));
        }
    }

    std::vector<uintptr_t> branchTargets;
    if (out.itemStackBaseLoadVa) branchTargets.push_back(out.itemStackBaseLoadVa);
    if (ctx.lrpFovVa != 0) branchTargets.push_back(ctx.lrpFovVa);
    if (out.gameRendererRenderCurrentFrameVa != 0) branchTargets.push_back(out.gameRendererRenderCurrentFrameVa);
    if (out.particleEngineClearVa != 0) branchTargets.push_back(out.particleEngineClearVa);
    for (uintptr_t f : ctx.guiDataCtorFns) branchTargets.push_back(f);
    for (auto const& s : ctx.emplaceHelperSets) {
        for (uintptr_t f : s) branchTargets.push_back(f);
    }
    for (auto const& c : ctx.lvTickStructCands) branchTargets.push_back(c.fn);

    ctx.branchCallerMap = img.findBranchCallersBatch(branchTargets);
    if (auto it = ctx.branchCallerMap.find(out.itemStackBaseLoadVa); it != ctx.branchCallerMap.end()) {
        out.itemStackFromTagVa =
            resolveItemFromTag(img, out.vtableItemStack, ctx.collectXrefs({out.vtableItemStack}), it->second);
    }
    return true;
}

} // namespace playback::platform::android::anchors_detail
