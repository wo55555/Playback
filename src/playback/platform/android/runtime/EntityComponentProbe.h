#pragma once

// Fault-safe replica of the DimensionTypeComponent getter's entt lookup.
//
// The real thunk (int(EntityContext*), 1.26.66.1 0xfd8344c / same body on 1.26.60.4) calls
// std::terminate when the type is unregistered, the entity is not alive, the pool is null, the
// page is missing, the sparse slot version mismatches, or the dense array is null. This probe
// walks the same layout through an injected reader and returns false on any failure, so the
// caller can skip the frame instead of aborting the game thread.
//
// x0 is EntityContext* (Actor+8). The final dense load is `ldr w0, [x8, x9, lsl #2]` (0xB8697900).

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

// Reader(address, byteCount, out) -> true only when every requested byte was copied.
template <typename Reader>
[[nodiscard]] bool hasDimensionTypeComponent(Reader&& reader, uintptr_t entityContextAddress) noexcept {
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

    uint64_t registry = 0;
    uint32_t entityId = 0;
    if (!load64(entityContextAddress + 0x10u, registry) || !load32(entityContextAddress + 0x18u, entityId)) {
        return false;
    }
    if (registry == 0) return false;

    uint64_t buckets    = 0;
    uint64_t bucketsEnd = 0;
    if (!load64(registry + 0x38u, buckets) || !load64(registry + 0x40u, bucketsEnd)) return false;
    // e >= b, and (e - b) / 8 is a non-zero power of two (the sparse-set bucket mask needs that).
    if (buckets == 0 || bucketsEnd < buckets) return false;
    uint64_t const span = bucketsEnd - buckets;
    if ((span & 7u) != 0) return false;
    uint64_t const bucketCount = span >> 3;
    if (bucketCount < 2u || (bucketCount & (bucketCount - 1u)) != 0) return false;

    uint64_t const mask = (bucketCount - 1u) & static_cast<uint64_t>(kDimensionTypeComponentId);
    uint64_t       node = 0;
    if (!load64(buckets + mask * 8u, node)) return false;

    uint64_t entities = 0;
    if (!load64(registry + 0x50u, entities) || entities == 0) return false;

    bool     found = false;
    uint64_t entry = 0;
    for (uint32_t steps = 0; steps < kMaxComponentProbeNodes && node != kEnttNullNode; ++steps) {
        if (node > (std::numeric_limits<uint64_t>::max() / 32u)) return false;
        entry = 0;
        if (!load64(entities + node * 32u, entry)) return false;
        uint32_t typeId = 0;
        if (!load32(entry + 8u, typeId)) return false;
        if (typeId == kDimensionTypeComponentId) {
            found = true;
            break;
        }
        uint64_t const nextAddress = buckets + node * 8u;
        if (!load64(nextAddress, node)) return false;
    }
    if (!found) return false;

    uint64_t tombstone = 0;
    if (!load64(registry + 0x58u, tombstone)) return false;
    if (entry == 0 || entry == tombstone) return false;

    uint64_t pool = 0;
    if (!load64(entry + 0x10u, pool) || pool == 0) return false;

    uint64_t pages    = 0;
    uint64_t pagesEnd = 0;
    if (!load64(pool + 8u, pages) || !load64(pool + 0x10u, pagesEnd)) return false;
    if (pages == 0 || pagesEnd < pages || ((pagesEnd - pages) & 7u) != 0) return false;
    uint64_t const pageCount = (pagesEnd - pages) >> 3;
    uint64_t const pageIndex = static_cast<uint64_t>(entityId) >> 11;
    if (pageIndex >= pageCount) return false;

    uint64_t page = 0;
    if (!load64(pages + pageIndex * 8u, page) || page == 0) return false;

    uint32_t raw = 0;
    if (!load32(page + static_cast<uint64_t>(entityId & 0x7FFu) * 4u, raw)) return false;
    // Version lives in the top 14 bits. A mismatch (or a free slot) aborts in the real getter.
    uint32_t const versionDelta = raw ^ (entityId & 0xFFFC0000u);
    if (versionDelta > 0x3FFFEu) return false;

    uint64_t dense = 0;
    if (!load64(pool + 0x50u, dense) || dense == 0) return false;

    // `ldr w0, [x8, x9, lsl #2]`: x9 = ((raw >> 4) & 0x3FF8) + (raw & 0x7F), then index * 4.
    uint64_t const element = (static_cast<uint64_t>(raw >> 4) & 0x3FF8u) + static_cast<uint64_t>(raw & 0x7Fu);
    uint32_t       value   = 0;
    return load32(dense + element * 4u, value);
}

} // namespace playback::platform::android
