// Included inside AndroidGameAnchors.cpp's anonymous namespace.
namespace chunk_move {
struct Trace {
    std::set<int> bytes, halves, words, longs, addresses, stores, steps, initialized, floats;
    std::vector<std::tuple<uintptr_t, int, int>> loads; // pc, destination, offset
    std::set<uintptr_t> targets, vtables;
    int stride = 0, cursor = -1, bias = 0;
    std::array<int, 32> initialBias{};
    std::set<int> guarded;

    bool has(int off) const {
        return bytes.count(off) || halves.count(off) || words.count(off) || longs.count(off)
            || addresses.count(off) || stores.count(off);
    }
    std::vector<int> vectorBegins() const {
        std::vector<int> result;
        for (auto next : {&stores, &longs}) {
            for (int off : longs) {
                if (off <= 0 || !next->count(off + 8)) continue;
                if (result.empty() || off >= result.back() + 24) result.push_back(off);
            }
            if (!result.empty()) break;
        }
        return result;
    }
    int vectorBegin() const {
        auto const vecs = vectorBegins();
        return vecs.empty() ? -1 : vecs.front();
    }
};

// Follow only aliases of the supplied object. Keep the address of each load so a
// second pass can switch origin to a vector element or a referenced packet.
void scan(RuntimeImage const& img, Trace& t, uintptr_t fn, int arg = 0, int base = 0, bool loop = false,
          bool cold = false) {
    if (!fn || !img.isText(fn)) return;
    int constexpr unknown = -65536;
    struct Block { uintptr_t start; std::array<int, 32> regs; std::array<uintptr_t, 32> pages;
                   std::array<bool, 32> savedBase{}; };
    std::vector<Block> blocks(1);
    blocks.front().start = fn;
    blocks.front().regs.fill(unknown);
    blocks.front().regs[arg] = base;
    std::set<uintptr_t> seen{fn};
    while (!blocks.empty()) {
      auto [start, regs, pages, savedBase] = blocks.back();
      blocks.pop_back();
      auto [begin, bound] = img.funcBounds(start);
      auto end = std::min(bound, start + std::min(img.funcSize(start), size_t(32768)));
      for (auto pc = start; pc < end && img.isText(pc); pc += 4) {
        auto w = img.readRelroU32(pc);
        int rd = w & 31, rn = (w >> 5) & 31, src = regs[rn], next = unknown;
        uintptr_t page = 0;
        if (auto m = decMovXReg(w)) {
            next = regs[m->src]; page = pages[m->src];
            if (m->src == arg && rd >= 19 && rd <= 28 && next == base) savedBase[rd] = true;
        }
        if (auto a = decAdrp(w, pc)) page = a->page;
        if ((w & 0x9f000000u) == 0x10000000u) {
            page = pc + signExt((((w >> 5) & 0x7ffffu) << 2) | ((w >> 29) & 3u), 21);
            if (img.isText(page)) t.targets.insert(page);
        }
        if (auto a = decAddXUimm(w)) {
            if (pages[rn]) {
                page = pages[rn] + a->imm;
                if (img.isText(page)) t.targets.insert(page);
            }
            if (src != unknown) {
                next = src + a->imm;
                if (rd == rn && loop) {
                    t.steps.insert(a->imm);
                    next = src; // retain the loop origin across a back edge
                } else if (a->imm) t.addresses.insert(next);
            }
        }
        auto branch = decBBl(w, pc);
        if (cold && seen.size() < 32) {
            uintptr_t dest = 0;
            if (branch && !branch->isBl) dest = branch->target;
            if ((w & 0xff000010u) == 0x54000000u || (w & 0x7e000000u) == 0x34000000u)
                dest = pc + signExt((w >> 5) & 0x7ffffu, 19) * 4;
            if ((dest < begin || dest >= bound) && img.isText(dest) && seen.insert(dest).second)
                blocks.push_back({dest, regs, pages, savedBase});
        }
        if (auto s = decSubXUimm(w); s && rd != 31) {
            if (rd == rn && s->imm > t.stride) {
                t.stride = s->imm;
                t.cursor = rd;
                t.bias = t.initialBias[rd];
            } else if (rd != rn) t.initialBias[rd] = s->imm;
        }
        bool pair = (w & 0x3a000000u) == 0x28000000u && (w & 0x01800000u);
        bool scaled = (w & 0x3b000000u) == 0x39000000u;
        bool unscaled = (w & 0x3b200000u) == 0x38000000u;
        int indexing = pair ? (w >> 23) & 3 : unscaled ? (w >> 10) & 3 : 0;
        int writeback = unknown;
        if (src != unknown && (pair || scaled || unscaled)) {
            bool fp = w & (1u << 26);
            int size = pair ? (fp ? 4 << (w >> 30) : (w >> 31 ? 8 : 4)) : 1 << (w >> 30);
            if (!pair && fp && (w & (1u << 23))) size = 16;
            bool ldrsw = (w & 0xffc00000u) == 0xb9800000u;
            bool load = ldrsw || (w & (1u << 22)) || (!pair && !fp && (w & (1u << 23)));
            int disp = scaled ? int((w >> 10) & 4095) * size
                     : pair ? (int(((w >> 15) & 127) ^ 64) - 64) * size : int(((w >> 12) & 511) ^ 256) - 256;
            if (indexing & 1) writeback = src + disp;
            if (indexing == 1) disp = 0; // post-index
            for (int i = 0; i <= int(pair); ++i) {
                int off = src + disp + i * size, reg = i ? int((w >> 10) & 31) : rd;
                if (!load) {
                    t.stores.insert(off);
                    if (!fp && size == 8 && off == 0 && pages[reg]) t.vtables.insert(pages[reg]);
                    for (int j = 0; j < size; ++j) t.initialized.insert(off + j);
                }
                else if (size == 1) {
                    t.bytes.insert(off);
                    if (pc + 4 < end) {
                        auto test = img.readRelroU32(pc + 4);
                        if ((test & 0x7e00001fu) == (0x34000000u | unsigned(reg))) t.guarded.insert(off);
                    }
                } else if (size == 2) t.halves.insert(off);
                else if (size == 4) {
                    t.words.insert(off);
                    if (fp) t.floats.insert(off);
                }
                else if (size == 8) {
                    t.longs.insert(off);
                    if (!fp && reg != 31) t.loads.emplace_back(pc, reg, off);
                }
            }
        }
        auto mask = overwrittenGpRegMask(w);
        for (int r = 0; r < 31; ++r) if (mask & (1u << r)) {
            if (r >= 19 && (rn == 29 || rn == 31) && (w & 0x0a000000u) == 0x08000000u) continue;
            regs[r] = unknown;
            pages[r] = 0;
        }
        if (writeback != unknown && rn != 31) regs[rn] = writeback;
        if (rd != 31 && (next != unknown || page)) {
            regs[rd] = next;
            pages[rd] = page;
        }
        if (w == kInsnRet || (branch && !branch->isBl)) {
            for (int r = 19; r <= 28; ++r) if (savedBase[r]) { regs[r] = base; pages[r] = 0; }
        }
      }
    }
}

void dereference(RuntimeImage const& img, Trace& io, uintptr_t fn, int arg, bool secondCapture = false) {
    Trace refs;
    scan(img, refs, fn, arg);
    for (auto [pc, reg, off] : refs.loads)
        if (!off || (secondCapture && off == int(sizeof(uintptr_t)))) scan(img, io, pc + 4, reg);
}

int alignTo(int n, int alignment) { return (n + alignment - 1) & -alignment; }

// Reverse iterators may point at the embedded libc++ string instead of the entry.
void entries(RuntimeImage const& img, AndroidGameAnchors& out, Trace const& d, Trace const& io,
             std::vector<uintptr_t> const& slots) {
    auto& p = out.packets;
    int stride = d.stride, vec = d.vectorBegin();
    if (stride <= 0 || vec < 0 || d.cursor < 0) return;
    Trace free;
    auto end = img.funcBounds(slots.front()).second;
    for (auto pc = slots.front(); pc < end && img.isText(pc); pc += 4) {
        auto sub = decSubXUimm(img.readRelroU32(pc));
        if (sub && sub->rd == d.cursor && sub->imm == stride) {
            scan(img, free, pc + 4, d.cursor, d.bias ? stride - d.bias : 0, true);
            break;
        }
    }
    for (auto fn : slots) {
        Trace valid;
        scan(img, valid, fn);
        if (!valid.longs.count(vec + 8)) continue;
        for (auto [pc, reg, off] : valid.loads) {
            if (off != vec) continue;
            Trace e;
            scan(img, e, pc + 4, reg, 0, true);
            if (!e.steps.count(stride) || free.guarded.empty() || valid.bytes.empty()) continue;
            for (int hm : e.bytes) {
                int data = hm + 1, flag = data + 16 * 16, rhm = flag + 1;
                int rflag = rhm + (flag - hm), blob = alignTo(rflag + 1, 8);
                if (!e.bytes.count(flag) || !e.bytes.count(rhm) || !e.bytes.count(rflag)
                    || !e.bytes.count(blob + 8) || alignTo(blob + 9, 8) != stride) continue;
                for (int str : free.bytes) {
                    int engaged = str + 3 * 8; // libc++ basic_string occupies three words
                    if (!free.bytes.count(engaged) || !e.bytes.count(engaged) || engaged >= hm) continue;
                    for (int result : e.bytes) {
                        if (result < 3 || alignTo(result + 1, 8) != str) continue;
                        p.subChunkIsCerealLayout = true;
                        p.subChunkEntryStride = stride;
                        p.subChunkEntryPosOff = result - 3;
                        p.subChunkEntryResultOff = result;
                        p.subChunkEntryDataStrOff = str;
                        p.subChunkEntryDataEngagedOff = engaged;
                        p.subChunkEntryHmTypeOff = hm;
                        p.subChunkEntryHmDataOff = data;
                        p.subChunkEntryHmEngagedOff = flag;
                        p.subChunkEntryRhmTypeOff = rhm;
                        p.subChunkEntryRhmDataOff = rhm + 1;
                        p.subChunkEntryRhmEngagedOff = rflag;
                        p.subChunkEntryBlobIdOff = blob;
                        p.subChunkEntryBlobEngagedOff = blob + 8;
                        for (int cache : valid.bytes) {
                            int dim = alignTo(cache + 1, 4);
                            if (io.addresses.count(cache) && alignTo(dim + 4, 8) == vec)
                                p.subChunkCacheEnabledOff = cache;
                        }
                        return;
                    }
                }
            }
        }
    }
    int str = stride - d.bias, blob = stride - 8;
    if (str <= 0 || str >= blob) return;
    for (auto target : io.targets) {
        Trace e, captured;
        scan(img, e, target, 2);
        dereference(img, captured, target, 0);
        for (auto nested : e.targets) dereference(img, captured, nested, 0);
        if (!(captured.has(str) || e.has(str)) || !(captured.has(blob) || e.has(blob))) continue;
        for (int pos : e.bytes) {
            int result = str + 3 * 8, hm = result + 1, rhm = hm + 1 + 16 * 16;
            if (alignTo(pos + 3, 8) != str || alignTo(rhm + 1 + 16 * 16, 8) != blob
                || !e.bytes.count(result) || !e.bytes.count(hm) || !e.bytes.count(rhm)) continue;
            p.subChunkEntryStride = stride;
            p.subChunkEntryPosOff = pos;
            p.subChunkEntryResultOff = result;
            p.subChunkEntryDataStrOff = str;
            p.subChunkEntryHmTypeOff = hm;
            p.subChunkEntryHmDataOff = hm + 1;
            p.subChunkEntryRhmTypeOff = rhm;
            p.subChunkEntryRhmDataOff = rhm + 1;
            p.subChunkEntryBlobIdOff = blob;
            return;
        }
    }
}
} // namespace chunk_move

void resolvePhase1ChunkMovePacketAnchors(RuntimeImage const& img, AndroidGameAnchors& out) {
    using namespace chunk_move;
    auto& p = out.packets;
    std::vector<std::string_view> const keys = {
        "14SubChunkPacket", "21SubChunkRequestPacket", "16LevelChunkPacket", "16MovePlayerPacket",
        "23MoveActorAbsolutePacket"
    };
    auto const strings = img.findRodataCstrExactBatch(keys);
    std::vector<VtableCandidate> tables(keys.size());
    std::vector<uintptr_t> points;
    for (size_t i = 0; i < keys.size(); ++i) {
        auto candidates = img.resolvePrimaryVtable(keys[i], &strings);
        if (candidates.size() != 1) continue;
        tables[i] = std::move(candidates.front());
        points.push_back(tables[i].vtable);
    }
    auto const refs = img.findAdrpAddXrefsBatch(points);
    for (size_t kind = 0; kind < tables.size(); ++kind) {
        auto& vt = tables[kind];
        if (vt.slots.empty()) continue;
        for (auto& fn : vt.slots) fn = img.resolveVeneer(fn);
        auto slot = [&](int n) { return size_t(n) < vt.slots.size() ? vt.slots[n] : uintptr_t{}; };
        Trace d, io, modeWrite, ctor;
        scan(img, d, slot(0));
        auto write = slot(out.packetWriteSlot), withMode = slot(out.packetWriteWithModeSlot);
        bool writeThunk = img.funcSize(write) <= 0x20;
        if (!writeThunk) scan(img, io, write, 0, 0, false, kind == 3);
        if (kind == 4) {
            for (auto fn : {withMode, slot(out.packetWriteWithCtxSlot)})
                if (fn && img.funcSize(fn) > 0x20) scan(img, io, fn);
        } else {
            if (img.funcSize(withMode) > 0x20) scan(img, modeWrite, withMode);
            if (writeThunk) io = modeWrite;
        }
        std::set<uintptr_t> checked{slot(0), slot(1)};
        if (auto it = refs.find(vt.vtable); it != refs.end()) for (auto pc : it->second) {
            auto fn = img.funcBounds(pc).first;
            if (!checked.insert(fn).second) continue;
            Trace init;
            scan(img, init, fn);
            if (init.vtables.count(vt.vtable))
                ctor.initialized.insert(init.initialized.begin(), init.initialized.end());
        }
        auto initialized = [&](int off, int size) {
            for (int i = 0; i < size; ++i) if (!ctor.initialized.count(off + i)) return false;
            return true;
        };
        if (kind <= 1) {
            scan(img, io, slot(out.packetReadImplSlot));
            if (kind == 1) {
                auto const vecs = d.vectorBegins();
                if (vecs.empty()) continue;
                int offsetsVec = vecs.front();
                int center = offsetsVec + 24;
                auto dimensions = modeWrite.addresses;
                bool payload = dimensions.count(offsetsVec - 8) || dimensions.count(offsetsVec - 4);
                if (!payload) {
                    std::vector<int> matches;
                    for (auto refs : {&io.addresses, &io.longs}) {
                        for (int v : vecs) if (refs->count(v)) matches.push_back(v);
                        if (!matches.empty()) break;
                    }
                    if (vecs.size() > 1 && matches.size() != 1) continue;
                    if (!matches.empty()) offsetsVec = matches.front();

                    // A request count may separate the offsets vector from the three coordinates.
                    center = -1;
                    for (int c : {offsetsVec + 28, offsetsVec + 24}) {
                        if (io.words.count(c) && io.words.count(c + 4) && io.words.count(c + 8)) {
                            center = c;
                            break;
                        }
                    }
                    if (center < 0 && vecs.size() == 1 && (io.has(offsetsVec + 24) || initialized(offsetsVec + 24, 12)))
                        center = offsetsVec + 24;
                    if (center < 0) continue;
                    dimensions = io.words;
                    dimensions.insert(io.stores.begin(), io.stores.end());
                    for (int off : io.addresses) if (initialized(off, 4)) dimensions.insert(off);
                }
                for (int dim : dimensions) {
                    if (dim <= 0 || dim % 4) continue;
                    int next = alignTo(dim + 4, 8);
                    if (next != vecs.front() && next != offsetsVec) continue;
                    if (payload) {
                        if (ctor.initialized.empty() ? offsetsVec != dim + 8 : !initialized(dim, 4) || !initialized(center, 12))
                            continue;
                    }
                    p.subChunkReqDimOff = dim;
                    p.subChunkReqOffsetsVecOff = offsetsVec;
                    p.subChunkReqCenterPosOff = center;
                    break;
                }
            } else {
                int vec = d.vectorBegin();
                if (vec < 0) continue;
                int center = vec + 3 * 8; // vector begin/end/capacity
                io.addresses.insert(modeWrite.addresses.begin(), modeWrite.addresses.end());
                io.targets.insert(modeWrite.targets.begin(), modeWrite.targets.end());
                entries(img, out, d, io, vt.slots);
                auto flags = io.bytes;
                flags.insert(io.addresses.begin(), io.addresses.end());
                for (int cache : flags) {
                    int dim = alignTo(cache + 1, 4);
                    if (cache <= 0 || alignTo(dim + 4, 8) != vec) continue;
                    if (p.subChunkIsCerealLayout) {
                        if (cache != p.subChunkCacheEnabledOff || !modeWrite.addresses.count(cache)
                            || !initialized(cache, 1) || !initialized(dim, 4) || !initialized(center, 12)) continue;
                    } else if ((!io.has(dim) && !initialized(dim, 4)) || (!io.has(center) && !initialized(center, 12))) continue;
                    p.subChunkDataVecOff = vec;
                    p.subChunkCacheEnabledOff = cache;
                    p.subChunkDimOff = dim;
                    p.subChunkCenterPosOff = center;
                    break;
                }
            }
            continue;
        }
        if (kind == 2) {
            int meta = d.vectorBegin();
            for (int str : d.bytes) {
                if (meta < 0 || str == meta || !d.longs.count(str + 2 * 8)) continue;
                if (str < meta) {
                    Trace callbacks;
                    for (auto fn : io.targets) {
                        dereference(img, callbacks, fn, 0);
                        scan(img, callbacks, fn, 0);
                        scan(img, callbacks, fn, 2);
                    }
                    for (int dim : io.words) {
                        int pos = dim - 2 * 4, cache = dim + 4;
                        if (pos <= 0 || !io.has(pos) || !io.bytes.count(cache) || alignTo(cache + 1, 8) != str) continue;
                        int gate = -1;
                        for (int off : io.guarded) if (off > str + 3 * 8 && off < meta) gate = off;
                        for (int needs : io.bytes) {
                            if (gate >= 0 && needs != gate) continue;
                            if (needs <= str + 3 * 8 || needs >= meta) continue;
                            int count = -1, limit = -1;
                            for (int off = str + 3 * 8; off < needs; off += 4)
                                if (callbacks.words.count(off) || callbacks.longs.count(off) || callbacks.halves.count(off)) {
                                    count = off;
                                    break;
                                }
                            for (int off : callbacks.words) if (off > needs && off + 4 <= meta) limit = off;
                            if (count < 0 || limit < 0) continue;
                            p.levelChunkSerializedOff = str;
                            p.levelChunkPosXOff = pos;
                            p.levelChunkDimOff = dim;
                            p.levelChunkSubChunksCountOff = count;
                            p.levelChunkClientNeedsSubchunksOff = needs;
                            p.levelChunkClientReqLimitOff = limit;
                            p.levelChunkClientReqLimitWidth = 4;
                            p.levelChunkCacheEnabledOff = cache;
                            break;
                        }
                    }
                    continue;
                }
                dereference(img, io, out.cnhHandleLevelChunkVa, 2);
                for (int dim : io.words) {
                    int pos = dim - 2 * 4, count = dim + 4, limit = count + 4;
                    if (pos <= 0 || !io.has(pos) || !initialized(count, 4) || limit >= meta) continue;
                    int width = io.halves.count(limit) ? 2 : io.words.count(limit) ? 4 : 0;
                    if (!width || !io.bytes.count(limit + width)) continue;
                    int cache = alignTo(limit + width + 1, width);
                    if (!initialized(cache, 1) || alignTo(cache + 1, 8) != meta) continue;
                    p.levelChunkSerializedOff = str;
                    p.levelChunkPosXOff = pos;
                    p.levelChunkDimOff = dim;
                    p.levelChunkSubChunksCountOff = count;
                    p.levelChunkCacheEnabledOff = cache;
                    p.levelChunkClientReqLimitOff = limit;
                    p.levelChunkClientReqLimitWidth = width;
                    p.levelChunkClientReqLimitHasValOff = limit + width;
                    break;
                }
            }
        } else if (kind == 3) {
            bool cereal = !modeWrite.addresses.empty() && (writeThunk || io.longs.upper_bound(0) == io.longs.end());
            if (cereal) {
                io = modeWrite;
                scan(img, io, out.cnhHandleMovePlayerVa, 2);
                for (auto fn : vt.slots) {
                    Trace v;
                    scan(img, v, fn);
                    if (v.bytes.size() < 2 && v.floats.size() < 3) continue;
                    io.bytes.insert(v.bytes.begin(), v.bytes.end());
                    io.words.insert(v.words.begin(), v.words.end());
                    io.longs.insert(v.longs.begin(), v.longs.end());
                    io.addresses.insert(v.addresses.begin(), v.addresses.end());
                }
            } else {
                for (auto targets = io.targets; auto fn : targets) dereference(img, io, fn, 0, true);
            }
            for (int mode : io.bytes) {
                int yaw = mode - 4, rot = yaw - 2 * 4, pos = rot - 3 * 4, id = pos - 8;
                int riding = alignTo(mode + 2, 8), cause = riding + 8, type = cause + 4, flag = type + 4;
                if (id <= 0 || !io.has(id) || !io.has(pos) || !io.has(rot) || !io.has(yaw)) continue;
                int tick = alignTo(flag + int(cereal), 8);
                if (cereal) {
                    if (!modeWrite.addresses.count(id) || !io.bytes.count(flag) || !initialized(tick, 8)
                        || initialized(tick + 8, 8)
                        || (!io.bytes.count(mode + 1) && !initialized(mode + 1, 1))
                        || (!io.has(cause) && !initialized(cause, 8))) continue;
                } else if (!io.bytes.count(mode + 1) || !io.has(cause) || !(io.has(type) || io.longs.count(cause))
                           || !io.longs.count(tick)) continue;
                p.movePlayerRuntimeIdOff = id;
                p.movePlayerPosOff = pos;
                p.movePlayerRotOff = rot;
                p.movePlayerHeadYawOff = yaw;
                p.movePlayerModeOff = mode;
                p.movePlayerOnGroundOff = mode + 1;
                p.movePlayerTeleportCauseOff = cause;
                p.movePlayerTeleportEntityTypeOff = type;
                if (cereal) p.movePlayerTeleportHasValueOff = flag;
                p.movePlayerTickOff = tick;
                break;
            }
        } else {
            for (int header : io.bytes) {
                int id = header - 8, pos = alignTo(header + 1, 4), rot = pos + 3 * 4;
                if (id <= 0 || !io.longs.count(id) || !io.floats.count(pos) || !io.floats.count(pos + 4)
                    || !io.floats.count(pos + 8) || !io.bytes.count(rot)
                    || !io.bytes.count(rot + 1) || !io.bytes.count(rot + 2)) continue;
                p.moveActorAbsRuntimeIdOff = id;
                p.moveActorAbsHeaderOff = header;
                p.moveActorAbsPosOff = pos;
                p.moveActorAbsRotXOff = rot;
                p.moveActorAbsRotYOff = rot + 1;
                p.moveActorAbsRotHeadYOff = rot + 2;
                if (io.bytes.count(rot + 3)) p.moveActorAbsRotBodyYOff = rot + 3;
                break;
            }
        }
    }
}
