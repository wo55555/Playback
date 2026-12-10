#pragma once

// Fault-safe replica of the DimensionTypeComponent getter's entt lookup.
//
// The real thunk (int(EntityContext*), 1.26.66.1 0xfd8344c / same body on 1.26.60.4) calls
// std::terminate when the type is unregistered, the entity is not alive, the pool is null, the
// page is missing, the sparse slot version mismatches, or the dense array is null. This probe
// walks the same layout through an injected reader and reports the first failing stage, so the
// caller can skip the frame instead of aborting the game thread.
//
// x0 is the EntityContext address itself (the object embedded at Actor+8, not a pointer stored
// there). The final dense load is `ldr w0, [x8, x9, lsl #2]` (0xB8697900).

#include <cstddef>
#include <cstdint>
#include <limits>

namespace playback::platform::android {

// Type hash the getter materialises with `mov w10, #0x3816; movk w10, #0xaf99, lsl #16`.
inline constexpr uint32_t kDimensionTypeComponentId = 0xAF993816u;

// The getter's tombstone: an unlinked sparse-set node compares equal to all-bits-one.
inline constexpr uint64_t kEnttNullNode = ~uint64_t{0};

// Hard cap so a corrupt bucket chain cannot spin the game thread. A healthy chain is one node.
inline constexpr uint32_t kMaxComponentProbeNodes = 64u;

// First point the replica diverges from a present component. `ok` is the only stage that means
// the real getter can be called.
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
};

// Reader(address, byteCount, out) -> true only when every requested byte was copied.
template <typename Reader>
[[nodiscard]] ProbeResult probeDimensionTypeComponent(Reader&& reader, uintptr_t entityContextAddress) noexcept {
    ProbeResult result;
    auto const  fail = [&](ProbeStage stage) noexcept -> ProbeResult {
        result.stage = stage;
        return result;
    };
    auto const read = [&](uintptr_t address, void* out, size_t bytes) noexcept -> bool {
        if (address == 0 || bytes == 0 || out == nullptr) return false;
        if (address > std::numeric_limits<uintptr_t>::max() - bytes) return false;
        return static_cast<bool>(reader(address, bytes, out));
    };
    auto const load64 = [&](uintptr_t address, uint64_t& out) noexcept -> bool {
        return read(address, &out, sizeof(out));
    };
    auto const load32 = [&](uintptr_t address, uint32_t& out) noexcept -> bool {
        return read(address, &out, sizeof(out));
    };

    if (!load64(entityContextAddress + 0x10u, result.registry)
        || !load32(entityContextAddress + 0x18u, result.entityId)) {
        return fail(ProbeStage::readCtxFailed);
    }
    if (result.registry == 0) return fail(ProbeStage::registryNull);

    uint64_t buckets    = 0;
    uint64_t bucketsEnd = 0;
    if (!load64(result.registry + 0x38u, buckets) || !load64(result.registry + 0x40u, bucketsEnd)) {
        return fail(ProbeStage::readFailed);
    }
    // e >= b, and (e - b) / 8 is a non-zero power of two (the sparse-set bucket mask needs that).
    if (buckets == 0 || bucketsEnd < buckets) return fail(ProbeStage::typeMapEmpty);
    uint64_t const span = bucketsEnd - buckets;
    if ((span & 7u) != 0) return fail(ProbeStage::typeMapEmpty);
    result.bucketCount = span >> 3;
    if (result.bucketCount < 2u || (result.bucketCount & (result.bucketCount - 1u)) != 0) {
        return fail(ProbeStage::typeMapEmpty);
    }

    uint64_t const mask = (result.bucketCount - 1u) & static_cast<uint64_t>(kDimensionTypeComponentId);
    uint64_t       node = 0;
    if (!load64(buckets + mask * 8u, node)) return fail(ProbeStage::readFailed);

    uint64_t entities = 0;
    if (!load64(result.registry + 0x50u, entities)) return fail(ProbeStage::readFailed);
    if (entities == 0) return fail(ProbeStage::typeMapEmpty);

    bool     found = false;
    uint64_t entry = 0;
    for (uint32_t steps = 0; steps < kMaxComponentProbeNodes && node != kEnttNullNode; ++steps) {
        result.nodeIndex = node;
        if (node > (std::numeric_limits<uint64_t>::max() / 32u)) return fail(ProbeStage::readFailed);
        entry = 0;
        if (!load64(entities + node * 32u, entry)) return fail(ProbeStage::readFailed);
        uint32_t typeId = 0;
        if (!load32(entry + 8u, typeId)) return fail(ProbeStage::readFailed);
        if (typeId == kDimensionTypeComponentId) {
            found = true;
            break;
        }
        uint64_t const nextAddress = buckets + node * 8u;
        if (!load64(nextAddress, node)) return fail(ProbeStage::readFailed);
    }
    if (!found) return fail(ProbeStage::typeNotRegistered);

    uint64_t tombstone = 0;
    if (!load64(result.registry + 0x58u, tombstone)) return fail(ProbeStage::readFailed);
    if (entry == 0 || entry == tombstone) return fail(ProbeStage::poolNull);

    uint64_t pool = 0;
    if (!load64(entry + 0x10u, pool)) return fail(ProbeStage::readFailed);
    if (pool == 0) return fail(ProbeStage::poolNull);

    uint64_t pages    = 0;
    uint64_t pagesEnd = 0;
    if (!load64(pool + 8u, pages) || !load64(pool + 0x10u, pagesEnd)) return fail(ProbeStage::readFailed);
    if (pages == 0 || pagesEnd < pages || ((pagesEnd - pages) & 7u) != 0) return fail(ProbeStage::pageOutOfRange);
    result.pageCount = (pagesEnd - pages) >> 3;
    result.pageIndex = static_cast<uint64_t>(result.entityId) >> 11;
    if (result.pageIndex >= result.pageCount) return fail(ProbeStage::pageOutOfRange);

    uint64_t page = 0;
    if (!load64(pages + result.pageIndex * 8u, page)) return fail(ProbeStage::readFailed);
    if (page == 0) return fail(ProbeStage::pageNull);

    if (!load32(page + static_cast<uint64_t>(result.entityId & 0x7FFu) * 4u, result.raw)) {
        return fail(ProbeStage::readFailed);
    }
    // Version lives in the top 14 bits. A mismatch (or a free slot) aborts in the real getter.
    uint32_t const versionDelta = result.raw ^ (result.entityId & 0xFFFC0000u);
    if (versionDelta > 0x3FFFEu) return fail(ProbeStage::versionMismatch);

    uint64_t dense = 0;
    if (!load64(pool + 0x50u, dense)) return fail(ProbeStage::readFailed);
    if (dense == 0) return fail(ProbeStage::denseNull);

    // `ldr w0, [x8, x9, lsl #2]`: x9 = ((raw >> 4) & 0x3FF8) + (raw & 0x7F), then index * 4.
    uint64_t const element =
        (static_cast<uint64_t>(result.raw >> 4) & 0x3FF8u) + static_cast<uint64_t>(result.raw & 0x7Fu);
    uint32_t       value   = 0;
    if (!load32(dense + element * 4u, value)) return fail(ProbeStage::readFailed);
    return fail(ProbeStage::ok);
}

template <typename Reader>
[[nodiscard]] bool hasDimensionTypeComponent(Reader&& reader, uintptr_t entityContextAddress) noexcept {
    return probeDimensionTypeComponent(std::forward<Reader>(reader), entityContextAddress).stage == ProbeStage::ok;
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
    case ProbeStage::readFailed:
        return "readFailed";
    }
    return "readFailed";
}

} // namespace playback::platform::android
