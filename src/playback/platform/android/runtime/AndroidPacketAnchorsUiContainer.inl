// Included after AndroidPacketAnchorsPlayerGame.inl in AndroidGameAnchors.cpp.
namespace phase2UiContainer {
using namespace playerGame;

struct Member {
    uintptr_t pc = 0;
    int off = -1;
};

struct Writer {
    Fields reads;
    std::vector<std::pair<uintptr_t, std::string>> labels;

    Writer(RuntimeImage const& img, uintptr_t fn) : reads(fields(img, fn, 0)) {
        auto [p, n] = img.getInsns(fn, img.funcSize(fn) / 4);
        // A saved ADRP can supply several labels across stream calls.
        std::array<uintptr_t, 32> pages{};
        for (size_t i = 0; i < n; ++i) {
            auto pc = fn + i * 4;
            auto insn = p[i];
            if (auto page = decAdrp(insn, pc)) {
                pages[page->rd] = page->page;
                continue;
            }
            if (auto m = decMovXReg(insn)) {
                pages[m->dst] = pages[m->src];
                continue;
            }
            auto b = decBBl(insn, pc);
            auto br = decBrBlr(insn);
            if ((b && b->isBl) || (br && br->isBlr)) {
                std::fill_n(pages.begin(), 19, 0);
                continue;
            }
            uintptr_t va = 0;
            if (auto add = decAddXUimm(insn)) {
                if (add->rn != 31 && pages[add->rn]) va = pages[add->rn] + add->imm;
                pages[add->rd] = 0;
            } else if ((insn & 0x9f000000u) == 0x10000000u) {
                va = address(img, pc);
                pages[insn & 31] = 0;
            } else if (decLdrXUimm(insn) || decLdrWUimm(insn) || decMovzW(insn) || decMovWReg(insn)) {
                pages[insn & 31] = 0;
            }
            if (va) if (auto s = img.readRodataCstr(va)) labels.emplace_back(pc, *s);
        }
    }

    // The compiler can schedule the member load on either side of the label.
    Member nearLabel(std::string_view label, std::string_view kinds, Member after = {}) const {
        Member best;
        uintptr_t distance = 32 * 4;
        for (auto const& [pc, text] : labels) {
            if (text != label) continue;
            for (auto a : reads) {
                if (a.pc <= after.pc || a.off <= 0 || a.off == after.off || kinds.find(a.kind) == kinds.npos) continue;
                if (kinds == "abn" && a.off % 8) continue; // exclude the inline string data address
                auto delta = pc > a.pc ? pc - a.pc : a.pc - pc;
                if (delta < distance) {
                    best = {a.pc, a.off};
                    distance = delta;
                }
            }
        }
        return best;
    }

    Member actor(Member after) const {
        for (auto label : {"Actor Unique ID", "Target Actor ID", "Entity Unique ID"})
            if (auto a = nearLabel(label, "x", after); a.pc) return a;
        return {};
    }

    int position(RuntimeImage const& img, Member type, Member entity) const {
        auto x = nearLabel("X", "w", type), y = nearLabel("Y", "w", x), z = nearLabel("Z", "w", y);
        if (x.pc && y.off == x.off + 4 && z.off == y.off + 4 && z.pc < entity.pc) return x.off;

        for (auto a : reads) {
            if (a.pc <= type.pc || a.pc + 4 >= entity.pc || a.kind != 'a' || a.reg || a.off <= 0) continue;
            // The writer may set up the stream argument after the BlockPos address.
            auto pc = a.pc + 4;
            if (auto mov = decMovXReg(word(img, pc)); mov && mov->dst == 1) pc += 4;
            if (pc >= entity.pc) continue;
            auto call = decBBl(word(img, pc), pc);
            if (!call || !call->isBl) continue;
            auto fn = img.resolveCallTarget(call->target);
            if (!img.isText(fn)) continue;
            auto f = fields(img, fn, 0);
            if (has(f, "w", 0) && has(f, "w", 4) && has(f, "w", 8)) return a.off;
        }
        return -1;
    }

    std::pair<int, int> tradeIds(Member tier) const {
        // One saved label register can serve both writes. Follow wire order.
        Member first;
        for (auto a : reads) {
            if (a.pc <= tier.pc || a.kind != 'x' || a.off <= 0 || a.off == first.off) continue;
            if (first.pc) return {first.off, a.off};
            first = {a.pc, a.off};
        }
        return {-1, -1};
    }
};

void displayBindings(RuntimeImage const& img, AndroidGameAnchors& out) {
    auto strings = img.findRodataCstrTailBatch({"Display Slot Name", "Objective Name"});
    std::vector<uintptr_t> targets;
    for (auto const& entry : strings) for (auto va : entry.second) targets.push_back(va);
    auto refs = img.findAdrpAddXrefsBatch(targets);
    for (auto slot : strings["Display Slot Name"]) for (auto ref : refs[slot]) {
        auto end = img.funcBounds(ref).second;
        for (auto name : strings["Objective Name"]) for (auto next : refs[name]) {
            if (next <= ref || next >= end) continue;
            int a = callback(img, ref, 'a'), b = callback(img, next, 'a');
            if (a <= 0 || b <= a) continue;
            out.packets.setDisplayObjSlotOff = a;
            out.packets.setDisplayObjNameOff = b;
            return;
        }
    }
}
} // namespace phase2UiContainer

void resolvePhase2UiContainerPacketAnchors(RuntimeImage const& img, AndroidGameAnchors& out) {
    using namespace phase2UiContainer;
    auto& p = out.packets;
    std::vector<std::string_view> const names{
        "25SetDisplayObjectivePacket", "21RemoveObjectivePacket", "19ContainerOpenPacket",
        "20ContainerClosePacket", "17UpdateTradePacket", "17UpdateEquipPacket"
    };
    auto cache = img.findRodataCstrExactBatch(names);
    for (auto name : names) {
        auto tables = img.resolvePrimaryVtable(name, &cache);
        if (tables.size() != 1) continue;
        auto const& slots = tables.front().slots;
        auto slot = [&](int i) -> uintptr_t {
            return i >= 0 && size_t(i) < slots.size() ? img.resolveVeneer(slots[i]) : 0;
        };
        for (int i : {int(out.packetWriteWithModeSlot), int(out.packetWriteSlot)}) {
            auto fn = slot(i);
            if (!img.isText(fn)) continue;
            Writer w(img, fn);
            if (name == "25SetDisplayObjectivePacket") {
                auto display = w.nearLabel("Display Slot Name", "abn");
                auto objective = w.nearLabel("Objective Name", "abn", display);
                if (!display.pc || objective.off <= display.off) continue;
                p.setDisplayObjSlotOff = display.off;
                p.setDisplayObjNameOff = objective.off;
                break;
            }
            if (name == "21RemoveObjectivePacket") {
                int off = w.nearLabel("Objective Name", "abn").off;
                if (off < 0 || !img.isText(slot(0))) continue;
                auto dtor = fields(img, slot(0), 0);
                // libc++ long string data pointer follows capacity and length.
                if (!has(dtor, "bn", off) || !has(dtor, "x", off + 2 * 8)) continue;
                p.removeObjNameOff = off;
                break;
            }
            bool const update = name == "17UpdateTradePacket" || name == "17UpdateEquipPacket";
            auto id = w.nearLabel(update ? "Container Id" : "Container ID", "b");
            auto type = w.nearLabel(update ? "Type" : "Container Type", "b", id);
            if (!id.pc || !type.pc) continue;
            if (name == "19ContainerOpenPacket") {
                auto entity = w.actor(type);
                if (!entity.pc) continue;
                int pos = w.position(img, type, entity);
                if (pos < 0) continue;
                p.containerOpenIdOff = id.off;
                p.containerOpenTypeOff = type.off;
                p.containerOpenPosOff = pos;
                p.containerOpenEntityIdOff = entity.off;
                break;
            }
            if (name == "20ContainerClosePacket") {
                auto server = w.nearLabel("Server Initiated Close", "b", type);
                if (!server.pc || server.off == id.off) continue;
                p.containerCloseIdOff = id.off;
                p.containerCloseTypeOff = type.off;
                p.containerCloseServerInitiatedOff = server.off;
                break;
            }
            auto size = w.nearLabel("Size", "w", type);
            if (!size.pc) continue;
            if (name == "17UpdateTradePacket") {
                auto tier = w.nearLabel("Trader Tier", "w", size);
                if (!tier.pc) continue;
                auto [entity, player] = w.tradeIds(tier);
                if (player < 0) continue;
                p.updateTradeContainerIdOff = id.off;
                p.updateTradeContainerTypeOff = type.off;
                p.updateTradeSizeOff = size.off;
                p.updateTradeTraderTierOff = tier.off;
                p.updateTradeEntityIdOff = entity;
                p.updateTradeLastPlayerOff = player;
                break;
            }
            if (name == "17UpdateEquipPacket") {
                auto entity = w.actor(size);
                if (!entity.pc) continue;
                p.updateEquipContainerIdOff = id.off;
                p.updateEquipContainerTypeOff = type.off;
                p.updateEquipSizeOff = size.off;
                p.updateEquipEntityIdOff = entity.off;
                break;
            }
        }
        if (name == "25SetDisplayObjectivePacket" && !p.hasSetDisplayObjectivePacketLayout()) displayBindings(img, out);
    }
}
