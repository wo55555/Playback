#pragma once

// Fault-safe replica of the paged entt lookup shared by actor components.
//
// The real thunk (int(Actor*), 1.26.66.1 0xfd8344c..0xfd83514) calls std::terminate when the type is
// unregistered, the entity is not alive, the pool is null, the page is missing, the sparse slot
// version mismatches, or the dense group pointer is null. This probe walks the same layout through
// an injected reader and reports the first failing stage, so the caller can skip the frame instead
// of aborting the game thread. It never calls the game getter.
//
// The base pointer is the Actor itself, the same address the game passes the getter. The registry
// reference is at actor+0x10 and the entity id at actor+0x18 (the embedded context starts at
// actor+8, so those fields are not at base+0x10/+0x18 of that inner object). The value load is
// `ldr w0, [group, (raw & 0x7f), lsl #2]`, where group is the pointer the dense table holds at byte
// offset `(raw >> 4) & 0x3ff8`.

#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>

namespace playback::platform::android {

// Type hash the getter materialises with `mov w10, #0x3816; movk w10, #0xaf99, lsl #16`.
inline constexpr uint32_t kDimensionTypeComponentId = 0xAF993816u;
inline constexpr uint32_t kLocalPlayerDimensionWaitComponentId = 0xE115DC31u;
inline constexpr uint32_t kRuntimeIdComponentId                = 0xFC0DBBB5u;
inline constexpr uint32_t kUserEntityIdentifierComponentId     = 0x0B845379u;

// The getter's tombstone: an unlinked sparse-set node compares equal to all-bits-one (`cmn xN, #1`).
inline constexpr uint64_t kEnttNullNode = ~uint64_t{0};

// Hard cap so a corrupt bucket chain cannot spin the game thread. A healthy chain is one node.
inline constexpr uint32_t kMaxComponentProbeNodes = 64u;

// First point the replica diverges from a present component. `ok` is the only stage that means the
// component value was read.
enum class ProbeStage : uint8_t {
    ok = 0,
    readCtxFailed,
    registryNull,
    typeMapEmpty,
    typeNotRegistered,
    poolNull,
    pageOutOfRange,
    pageNull,
    versionMismatch,
    denseNull,
    groupNull,
    readFailed,
};

// Numbers captured up to the failing stage. Later fields stay zero.
struct ProbeResult {
    ProbeStage stage       = ProbeStage::readFailed;
    uint64_t   registry    = 0;
    uint32_t   entityId    = 0;
    uint64_t   bucketCount = 0;
    uint64_t   nodeIndex   = 0;
    uint64_t   pageIndex   = 0;
    uint64_t   pageCount   = 0;
    uint32_t   raw         = 0;
    uint32_t   value       = 0;
};

// Reader(address, byteCount, out) -> true only when every requested byte was copied.
template <typename Reader>
[[nodiscard]] ProbeResult probeEntityComponentBytes(
    Reader&&  reader,
    uintptr_t actor,
    uint32_t  componentId,
    size_t    elemStride,
    size_t    fieldOffset,
    void*     outBuf,
    size_t    readBytes
) noexcept {
    ProbeResult result;
    auto const  fail = [&](ProbeStage stage) noexcept -> ProbeResult {
        result.stage = stage;
        return result;
    };
    constexpr auto maxAddr = (std::numeric_limits<uintptr_t>::max)();
    if (!outBuf || !readBytes || fieldOffset > elemStride || readBytes > elemStride - fieldOffset)
        return fail(ProbeStage::readFailed);
    auto const read = [&](uint64_t base, uint64_t offset, void* out, size_t bytes) noexcept -> bool {
        if (!base || base > maxAddr - bytes || offset > maxAddr - bytes - base) return false;
        return static_cast<bool>(reader(static_cast<uintptr_t>(base + offset), bytes, out));
    };
    auto const load = [&](uint64_t base, uint64_t offset, auto& out) noexcept -> bool {
        return read(base, offset, &out, sizeof(out));
    };

    // reg = *(u64*)(actor+0x10); id = *(u32*)(actor+0x18)
    if (!load(actor, 0x10u, result.registry) || !load(actor, 0x18u, result.entityId)) {
        return fail(ProbeStage::readCtxFailed);
    }
    if (result.registry == 0) return fail(ProbeStage::registryNull);

    // begin = *(u64*)(reg+0x38); end = *(u64*)(reg+0x40)
    uint64_t buckets    = 0;
    uint64_t bucketsEnd = 0;
    if (!load(result.registry, 0x38u, buckets) || !load(result.registry, 0x40u, bucketsEnd)) {
        return fail(ProbeStage::readFailed);
    }
    if (buckets == 0 || bucketsEnd < buckets) return fail(ProbeStage::typeMapEmpty);
    uint64_t const span = bucketsEnd - buckets;
    if ((span & 7u) != 0 || (span >> 3) > UINT32_MAX) return fail(ProbeStage::typeMapEmpty);
    // count is a 32-bit quantity: the real mask is `(count - 1) & key` computed in w registers.
    result.bucketCount = static_cast<uint32_t>(span >> 3);
    if (result.bucketCount < 2u || (result.bucketCount & (result.bucketCount - 1u)) != 0) {
        return fail(ProbeStage::typeMapEmpty);
    }

    // mask = (count - 1) & key; idx = *(u64*)(begin + mask*8)
    uint64_t const mask = (result.bucketCount - 1u) & componentId;
    uint64_t       node = 0;
    if (!load(buckets, mask * 8u, node)) return fail(ProbeStage::readFailed);

    // ents = *(u64*)(reg+0x50)
    uint64_t entities = 0;
    if (!load(result.registry, 0x50u, entities)) return fail(ProbeStage::readFailed);
    if (entities == 0) return fail(ProbeStage::typeMapEmpty);

    // Walk the collision chain. The next index lives at node+0, not back in the bucket array.
    bool     found = false;
    uint64_t entry = 0;
    for (uint32_t steps = 0; steps < kMaxComponentProbeNodes && node != kEnttNullNode; ++steps) {
        result.nodeIndex = node;
        if (entities > maxAddr || node > (maxAddr - entities) / 32u) return fail(ProbeStage::readFailed);
        entry           = entities + node * 32u;
        uint32_t typeId = 0;
        if (!load(entry, 8u, typeId)) return fail(ProbeStage::readFailed);
        if (typeId == componentId) {
            found = true;
            break;
        }
        if (!load(entry, 0, node)) return fail(ProbeStage::readFailed);
    }
    if (!found) return fail(ProbeStage::typeNotRegistered);

    // The registry's end sentinel (reg+0x58) is a node the getter refuses to use.
    uint64_t tombstone = 0;
    if (!load(result.registry, 0x58u, tombstone)) return fail(ProbeStage::readFailed);
    if (entry == tombstone) return fail(ProbeStage::typeNotRegistered);

    // pool = *(u64*)(entry+0x10)
    uint64_t pool = 0;
    if (!load(entry, 0x10u, pool)) return fail(ProbeStage::readFailed);
    if (pool == 0) return fail(ProbeStage::poolNull);

    // pages = *(u64*)(pool+8); pagesEnd = *(u64*)(pool+0x10)
    uint64_t pages    = 0;
    uint64_t pagesEnd = 0;
    if (!load(pool, 8u, pages) || !load(pool, 0x10u, pagesEnd)) return fail(ProbeStage::readFailed);
    if (pages == 0 || pagesEnd < pages) return fail(ProbeStage::pageOutOfRange);
    uint64_t const pageSpan = pagesEnd - pages;
    if ((pageSpan & 7u) != 0) return fail(ProbeStage::pageOutOfRange);
    result.pageCount = pageSpan >> 3;
    // ubfx #11,#7: only seven bits of the page index, not the full id >> 11.
    result.pageIndex = (static_cast<uint64_t>(result.entityId) >> 11) & 0x7Fu;
    if (result.pageIndex >= result.pageCount) return fail(ProbeStage::pageOutOfRange);

    // pg = *(u64*)(pages + page*8)
    uint64_t page = 0;
    if (!load(pages, result.pageIndex * 8u, page)) return fail(ProbeStage::readFailed);
    if (page == 0) return fail(ProbeStage::pageNull);

    // raw = *(u32*)(pg + (id & 0x7ff)*4)
    if (!load(page, (result.entityId & 0x7FFu) * 4u, result.raw)) {
        return fail(ProbeStage::readFailed);
    }
    // Version lives in the top 14 bits. A mismatch (or a free slot) aborts in the real getter.
    uint32_t const versionDelta = result.raw ^ (result.entityId & 0xFFFC0000u);
    if (versionDelta > 0x3FFFEu) return fail(ProbeStage::versionMismatch);

    // dense = *(u64*)(pool+0x50); group = *(u64*)(dense + ((raw >> 4) & 0x3ff8))
    uint64_t dense = 0;
    if (!load(pool, 0x50u, dense)) return fail(ProbeStage::readFailed);
    if (dense == 0) return fail(ProbeStage::denseNull);

    uint64_t const groupOffset = static_cast<uint64_t>(result.raw >> 4) & 0x3FF8u;
    uint64_t group = 0;
    if (!load(dense, groupOffset, group)) return fail(ProbeStage::readFailed);
    if (group == 0) return fail(ProbeStage::groupNull);

    size_t const index = result.raw & 0x7Fu;
    if (index > (maxAddr - fieldOffset) / elemStride
        || !read(group, index * elemStride + fieldOffset, outBuf, readBytes)) {
        return fail(ProbeStage::readFailed);
    }
    return fail(ProbeStage::ok);
}

template <typename Reader>
[[nodiscard]] ProbeResult probeDimensionTypeComponent(Reader&& reader, uintptr_t actor) noexcept {
    uint32_t value  = 0;
    auto     result = probeEntityComponentBytes(
        std::forward<Reader>(reader),
        actor,
        kDimensionTypeComponentId,
        sizeof(value),
        0,
        &value,
        sizeof(value)
    );
    if (result.stage == ProbeStage::ok) result.value = value;
    return result;
}

template <typename Reader>
[[nodiscard]] bool hasDimensionTypeComponent(Reader&& reader, uintptr_t actor) noexcept {
    return probeDimensionTypeComponent(std::forward<Reader>(reader), actor).stage == ProbeStage::ok;
}

[[nodiscard]] inline char const* probeStageName(ProbeStage stage) noexcept {
    switch (stage) {
    case ProbeStage::ok:
        return "ok";
    case ProbeStage::readCtxFailed:
        return "readCtxFailed";
    case ProbeStage::registryNull:
        return "registryNull";
    case ProbeStage::typeMapEmpty:
        return "typeMapEmpty";
    case ProbeStage::typeNotRegistered:
        return "typeNotRegistered";
    case ProbeStage::poolNull:
        return "poolNull";
    case ProbeStage::pageOutOfRange:
        return "pageOutOfRange";
    case ProbeStage::pageNull:
        return "pageNull";
    case ProbeStage::versionMismatch:
        return "versionMismatch";
    case ProbeStage::denseNull:
        return "denseNull";
    case ProbeStage::groupNull:
        return "groupNull";
    case ProbeStage::readFailed:
        return "readFailed";
    }
    return "readFailed";
}

} // namespace playback::platform::android
