#pragma once

#include <cstdint>
#include <optional>

namespace playback::platform::android::anchors_detail {

// `ldr xRt, [xRn, #imm]` with a field of at most 0x80 bytes. The immediate is taken by division: a
// shift-and-mask of the same bits compiles to the wrong value with this toolchain.
[[nodiscard]] bool isSmallLdrX(uint32_t w, uint8_t rt) noexcept;

inline constexpr uint32_t kInsnRet      = 0xD65F03C0u;
inline constexpr uint32_t kInsnFmovS8S0 = 0x1E204008u;
inline constexpr uint32_t kInsnMovW0_1  = 0x52800020u;
inline constexpr uint32_t kInsnCmpX0_0  = 0xF100001Fu;
inline constexpr uint32_t kInsnCsetW0Ne = 0x1A9F07E0u;

inline int64_t signExt(uint32_t val, int bits) noexcept {
    uint64_t const sign = 1ULL << (bits - 1);
    return static_cast<int64_t>((static_cast<uint64_t>(val) ^ sign) - sign);
}

struct BranchTarget {
    bool      isBl   = false;
    uintptr_t target = 0;
};

[[nodiscard]] std::optional<BranchTarget> decBBl(uint32_t w, uintptr_t pc) noexcept;

struct RegBranch {
    bool    isBlr = false;
    uint8_t rn    = 0;
};

[[nodiscard]] std::optional<RegBranch> decBrBlr(uint32_t w) noexcept;

struct MemOp {
    uint8_t rt  = 0;
    uint8_t rn  = 0;
    int32_t off = 0;
};

[[nodiscard]] std::optional<MemOp> decLdrXUimm(uint32_t w) noexcept;

[[nodiscard]] std::optional<MemOp> decStrXUimm(uint32_t w) noexcept;

[[nodiscard]] std::optional<MemOp> decStrXPreIndex(uint32_t w) noexcept;

struct PairMemOp {
    uint8_t rt1 = 0;
    uint8_t rt2 = 0;
    uint8_t rn  = 0;
    int32_t off = 0;
};

// stp Xt1, Xt2, [Xn, #imm]! — pre-index (opc=10, V=0, L=0). decStpXSigned only matches the
// signed-offset form, which the packet-handler scan relies on, so this stays separate.
[[nodiscard]] std::optional<PairMemOp> decStpXPreIndex(uint32_t w) noexcept;

[[nodiscard]] std::optional<PairMemOp> decStpXSigned(uint32_t w) noexcept;

[[nodiscard]] std::optional<PairMemOp> decLdpXSigned(uint32_t w) noexcept;

[[nodiscard]] std::optional<MemOp> decLdrbUimm(uint32_t w) noexcept;

[[nodiscard]] std::optional<MemOp> decStrbUimm(uint32_t w) noexcept;

[[nodiscard]] std::optional<MemOp> decLdrSUimm(uint32_t w) noexcept;

[[nodiscard]] std::optional<MemOp> decStrSUimm(uint32_t w) noexcept;

[[nodiscard]] std::optional<MemOp> decLdrDUimm(uint32_t w) noexcept;

[[nodiscard]] std::optional<MemOp> decStrDUimm(uint32_t w) noexcept;

struct LdpSOp {
    uint8_t rt1 = 0;
    uint8_t rt2 = 0;
    uint8_t rn  = 0;
    int32_t off = 0;
};

[[nodiscard]] std::optional<LdpSOp> decLdpS(uint32_t w) noexcept;

struct RegPair {
    uint8_t dst = 0;
    uint8_t src = 0;
};

[[nodiscard]] std::optional<RegPair> decMovXReg(uint32_t w) noexcept;

struct MovzImm {
    uint8_t  rd    = 0;
    uint16_t imm16 = 0;
};

[[nodiscard]] std::optional<MovzImm> decMovzW(uint32_t w) noexcept;

struct AdrpOp {
    uint8_t   rd   = 0;
    uintptr_t page = 0;
};

[[nodiscard]] std::optional<AdrpOp> decAdrp(uint32_t w, uintptr_t pc) noexcept;

struct AddImmOp {
    uint8_t rd  = 0;
    uint8_t rn  = 0;
    int32_t imm = 0;
};

[[nodiscard]] std::optional<AddImmOp> decAddXUimm(uint32_t w) noexcept;

// 64-bit `add Xd, Xn, #imm12, lsl #12` (`sf=1, op=0, S=0, bits[28:24]=10001, sh=1`); returns unshifted imm12.
[[nodiscard]] std::optional<AddImmOp> decAddXUimmLsl12(uint32_t w) noexcept;

// sub Xd, Xn, #imm12 (unshifted). The this-adjust thunk in front of ClientInstance::onTick is
// `sub x0, x0, #0x60`.
[[nodiscard]] std::optional<AddImmOp> decSubXUimm(uint32_t w) noexcept;

// stp Wt1, Wt2, [Xn, #imm] — signed offset. ClientInstance::onTick opens with `stp w2, w1`.
[[nodiscard]] std::optional<PairMemOp> decStpWSigned(uint32_t w) noexcept;

// ldp Wt1, Wt2, [Xn, #imm] — signed offset (32-bit pair load).
[[nodiscard]] std::optional<PairMemOp> decLdpWSigned(uint32_t w) noexcept;

[[nodiscard]] std::optional<uint8_t> isFmovS1_0(uint32_t w) noexcept;

[[nodiscard]] std::optional<uint8_t> isFmovS0_25(uint32_t w) noexcept;

[[nodiscard]] bool isFdivS(uint32_t w) noexcept;

[[nodiscard]] bool isFcmpSZero(uint32_t w) noexcept;

[[nodiscard]] bool isFmulS(uint32_t w) noexcept;

[[nodiscard]] std::optional<uint8_t> decMovWWzr(uint32_t w) noexcept;

[[nodiscard]] std::optional<RegPair> isEorWImm1(uint32_t w) noexcept;

[[nodiscard]] bool isTbzW1Bit0(uint32_t w) noexcept;

struct CondBranchTarget {
    uint8_t   reg    = 0;
    uintptr_t target = 0;
};

[[nodiscard]] std::optional<CondBranchTarget> decCbzX(uint32_t w, uintptr_t pc) noexcept;

[[nodiscard]] std::optional<CondBranchTarget> decTbzBit0W(uint32_t w, uintptr_t pc, bool isTbnz) noexcept;

[[nodiscard]] bool isMovz70f(uint32_t w) noexcept;

[[nodiscard]] std::optional<MemOp> decLdrWUimm(uint32_t w) noexcept;

[[nodiscard]] std::optional<MemOp> decStrWUimm(uint32_t w) noexcept;

[[nodiscard]] bool isAndW0x30(uint32_t w) noexcept;

[[nodiscard]] bool isOrrWReg(uint32_t w) noexcept;

[[nodiscard]] bool isEorWReg(uint32_t w) noexcept;

[[nodiscard]] bool isUaddlv(uint32_t w) noexcept;

[[nodiscard]] bool isTbzW2Bit0(uint32_t w) noexcept;

[[nodiscard]] std::optional<MemOp> decLdrQUimm(uint32_t w) noexcept;

[[nodiscard]] std::optional<MemOp> decStrQUimm(uint32_t w) noexcept;

[[nodiscard]] std::optional<MemOp> decSturQ(uint32_t w) noexcept;

[[nodiscard]] std::optional<MemOp> decSturX(uint32_t w) noexcept;

[[nodiscard]] std::optional<RegPair> decMovWReg(uint32_t w) noexcept;

[[nodiscard]] std::optional<uint8_t> decMovWImm1(uint32_t w) noexcept;

[[nodiscard]] std::optional<RegPair> decFcvtzsWS(uint32_t w) noexcept;

[[nodiscard]] std::optional<uint8_t> decCmpWImm(uint32_t w, uint16_t imm12) noexcept;

struct CselOp {
    uint8_t rd = 0;
    uint8_t rn = 0;
    uint8_t rm = 0;
};

[[nodiscard]] std::optional<CselOp> decCselW(uint32_t w) noexcept;

} // namespace playback::platform::android::anchors_detail
