// Included after the core remap resolver in AndroidGameAnchors.cpp.
namespace remapExt {
using namespace remapCore;
using Packet = AndroidPacketAnchors;
enum class Layout { Runtime, Unique, FirstRuntime, FirstUnique, Take, Emote, Vector, Abilities, Location };
struct Rule {
    std::string_view name;
    int32_t Packet::* field;
    Layout            layout = Layout::Runtime;
};

constexpr Rule rules[]{
    {"19TakeItemActorPacket", &Packet::takeItemActorItemIdOff, Layout::Take},
    {"16ActorEventPacket", &Packet::actorEventRuntimeIdOff},
    {"15MobEffectPacket", &Packet::mobEffectRuntimeIdOff},
    {"22UpdateAttributesPacket", &Packet::updateAttributesRuntimeIdOff},
    {"18MobEquipmentPacket", &Packet::mobEquipmentRuntimeIdOff, Layout::FirstRuntime},
    {"23MobArmorEquipmentPacket", &Packet::mobArmorEquipmentRuntimeIdOff},
    {"18SetActorDataPacket", &Packet::setActorDataRuntimeIdOff, Layout::FirstRuntime},
    {"20SetActorMotionPacket", &Packet::setActorMotionRuntimeIdOff},
    {"13AnimatePacket", &Packet::animateRuntimeIdOff, Layout::FirstRuntime},
    {"13RespawnPacket", &Packet::respawnRuntimeIdOff},
    {"15BossEventPacket", &Packet::bossEventBossIdOff, Layout::FirstUnique},
    {"25SpawnParticleEffectPacket", &Packet::spawnParticleEffectActorIdOff, Layout::Unique},
    {"21LevelSoundEventPacket", &Packet::levelSoundEventActorIdOff, Layout::Unique},
    {"11EmotePacket", &Packet::emoteRuntimeIdOff, Layout::Emote},
    {"26UpdatePlayerGameTypePacket", &Packet::updatePlayerGameTypeTargetOff, Layout::Unique},
    {"15EmoteListPacket", &Packet::emoteListRuntimeIdOff},
    {"27MotionPredictionHintsPacket", &Packet::motionPredictionHintsRuntimeIdOff},
    {"19AnimateEntityPacket", &Packet::animateEntityRuntimeIdsVecOff, Layout::Vector},
    {"21UpdateAbilitiesPacket", &Packet::updateAbilitiesTargetPlayerOff, Layout::Abilities},
    {"20MovementEffectPacket", &Packet::movementEffectRuntimeIdOff},
    {"33PlayerUpdateEntityOverridesPacket", &Packet::playerUpdateEntityOverridesIdOff, Layout::FirstUnique},
    {"20PlayerLocationPacket", &Packet::playerLocationIdOff, Layout::Location},
};

bool labeled(Writer const& w, std::string_view name) {
    return std::any_of(w.labels.begin(), w.labels.end(), [&](auto const& entry) { return entry.second == name; });
}

// Legacy location delegates both coordinates and hide to visitors capturing the packet.
// SerializedAbilitiesData receives the adjusted payload in x0, so a zero displacement is valid.
int nestedId(RuntimeImage const& img, uintptr_t fn, bool location, int base) {
    std::set<int> offsets;
    for (auto pc = fn, end = fn + img.funcSize(fn); pc < end; pc += 4) {
        auto target = materialized(img, fn, pc);
        if (auto branch = decBBl(word(img, pc), pc)) target = img.resolveCallTarget(branch->target);
        if (!img.isText(target) || img.funcBounds(target).first != target || target == fn) continue;
        Writer visitor(img, target);
        if (location) {
            if (!labeled(visitor, "Actor Unique ID")) continue;
            visitor.reads = fields(img, target);
            if (auto id = visitor.actor({}); id.pc) offsets.insert(id.off);
        } else if (labeled(visitor, "Target Player Raw Id")) {
            for (auto a : visitor.reads)
                if (a.kind == 'x' && a.reg == 1 && a.off >= 0) offsets.insert(base + a.off);
        }
    }
    return offsets.size() == 1 ? *offsets.begin() : -1;
}

int resolveField(RuntimeImage const& img, uintptr_t fn, Writer const& w, Layout layout, Packet& p) {
    int base = payload(img, w.reads);
    if (layout == Layout::Abilities) return base > 0 ? nestedId(img, fn, false, base) : -1;
    if (layout == Layout::Location && labeled(w, "PlayerLocationCoordinates")) return nestedId(img, fn, true, 0);
    if (layout == Layout::Vector) {
        // The vector is captured at the payload address before the first libc++ string.
        auto animation = w.nearLabel("mAnimation", "bn");
        return base > 0 && labeled(w, "mRuntimeIds") && animation.off == base + 3 * int(sizeof(uintptr_t)) ? base : -1;
    }
    if (layout == Layout::Take) {
        // A shared label address may be materialized only once for both writes.
        if (!labeled(w, "Actor Runtime ID")) return -1;
        int item = -1;
        for (auto a : w.reads) {
            if (a.kind != 'x' || a.off <= 0 || a.reg != 1) continue;
            if (item < 0) item = a.off;
            else if (a.off != item) {
                p.takeItemActorActorIdOff = a.off;
                return item;
            }
        }
        return -1;
    }
    if (layout == Layout::Emote) {
        auto id       = w.nearLabel("Actor Runtime ID", "x");
        auto xuid     = w.nearLabel("Xuid", "bn");
        auto platform = w.nearLabel("PlatformId", "bn", xuid);
        if (!id.pc || !xuid.pc || platform.off != xuid.off + stringSize) return -1;
        p.emoteXuidOff       = xuid.off;
        p.emotePlatformIdOff = platform.off;
        return id.off;
    }
    if (layout == Layout::Unique || layout == Layout::FirstUnique) {
        if (auto id = w.actor({}); id.pc) return id.off;
        if (auto id = w.nearLabel("Actor Unique Id", "x"); id.pc) return id.off;
    } else if (auto id = w.nearLabel("Actor Runtime ID", "x"); id.pc) return id.off;

    // Only these Cereal schemas begin with the ID. Require a forwarded payload
    // address and reject legacy writers with additional direct field accesses.
    if (layout != Layout::FirstRuntime && layout != Layout::FirstUnique && layout != Layout::Location) return -1;
    if (base <= 0 || !has(w.reads, "a", base)) return -1;
    for (auto a : w.reads)
        if (a.off > 0 && a.off != base) return -1;
    return base;
}
} // namespace remapExt

void resolveRemapExtPacketAnchors(RuntimeImage const& img, AndroidGameAnchors& out) {
    std::vector<std::string_view> names;
    for (auto const& rule : remapExt::rules) names.push_back(rule.name);
    auto          cache = img.findRodataCstrExactBatch(names);
    std::set<int> slots{out.packetWriteSlot, out.packetWriteWithCtxSlot, out.packetWriteWithModeSlot};
    for (auto const& rule : remapExt::rules) {
        auto tables = img.resolvePrimaryVtable(rule.name, &cache);
        if (tables.size() != 1) continue;
        auto const& entries = tables.front().slots;
        for (int slot : slots) {
            if (slot < 0 || size_t(slot) >= entries.size()) continue;
            auto              fn = img.resolveVeneer(entries[slot]);
            remapCore::Writer writer(img, fn);
            if (writer.reads.empty()) continue;
            int off = remapExt::resolveField(img, fn, writer, rule.layout, out.packets);
            if (off <= 0 || off % remapCore::idSize) continue;
            out.packets.*rule.field = off;
            break;
        }
    }
}
