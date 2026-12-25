#include "playback/platform/android/mc/anchors/Arm64Decode.h"

namespace playback::platform::android::anchors_detail {

bool isSmallLdrX(uint32_t w, uint8_t rt) noexcept {
    uint32_t const top   = w / 4194304u;
    uint32_t const reg   = w % 32u;
    uint32_t const quot  = w / 1024u;
    uint32_t const field = quot - (quot / 4096u) * 4096u;
    if (top != 997u || reg != rt) return false;
    return field <= 0x10u;
}

std::optional<BranchTarget> decBBl(uint32_t w, uintptr_t pc) noexcept {
    uint32_t const op = w & 0xFC000000u;
    if (op == 0x14000000u || op == 0x94000000u) {
        int64_t const disp = signExt(w & 0x03FFFFFFu, 26) * 4;
        return BranchTarget{op == 0x94000000u, static_cast<uintptr_t>(static_cast<int64_t>(pc) + disp)};
    }
    return std::nullopt;
}

std::optional<RegBranch> decBrBlr(uint32_t w) noexcept {
    if ((w & 0xFFFFFC1Fu) == 0xD61F0000u) {
        return RegBranch{false, static_cast<uint8_t>((w >> 5) & 0x1Fu)};
    }
    if ((w & 0xFFFFFC1Fu) == 0xD63F0000u) {
        return RegBranch{true, static_cast<uint8_t>((w >> 5) & 0x1Fu)};
    }
    return std::nullopt;
}

std::optional<MemOp> decLdrXUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0xF9400000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(((w >> 10) & 0xFFFu) * 8u),
        };
    }
    return std::nullopt;
}

std::optional<MemOp> decStrXUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0xF9000000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(((w >> 10) & 0xFFFu) * 8u),
        };
    }
    return std::nullopt;
}

std::optional<MemOp> decStrXPreIndex(uint32_t w) noexcept {
    if ((w & 0xFFE00C00u) == 0xF8000C00u) {
        int32_t imm9 = static_cast<int32_t>((w >> 12) & 0x1FFu);
        if (imm9 & 0x100) imm9 -= 0x200;
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            imm9,
        };
    }
    return std::nullopt;
}

std::optional<PairMemOp> decStpXPreIndex(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0xA9800000u) {
        int32_t imm7 = static_cast<int32_t>((w >> 15) & 0x7Fu);
        if (imm7 & 0x40) imm7 -= 0x80;
        return PairMemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 10) & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            imm7 * 8,
        };
    }
    return std::nullopt;
}

std::optional<PairMemOp> decStpXSigned(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0xA9000000u) {
        int32_t imm7 = static_cast<int32_t>((w >> 15) & 0x7Fu);
        if (imm7 & 0x40) imm7 -= 0x80;
        return PairMemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 10) & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            imm7 * 8,
        };
    }
    return std::nullopt;
}

std::optional<PairMemOp> decLdpXSigned(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0xA9400000u) {
        int32_t imm7 = static_cast<int32_t>((w >> 15) & 0x7Fu);
        if (imm7 & 0x40) imm7 -= 0x80;
        return PairMemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 10) & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            imm7 * 8,
        };
    }
    return std::nullopt;
}

std::optional<MemOp> decLdrbUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0x39400000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>((w >> 10) & 0xFFFu),
        };
    }
    return std::nullopt;
}

std::optional<MemOp> decStrbUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0x39000000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>((w >> 10) & 0xFFFu),
        };
    }
    return std::nullopt;
}

std::optional<MemOp> decLdrSUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0xBD400000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(((w >> 10) & 0xFFFu) * 4u),
        };
    }
    return std::nullopt;
}

std::optional<MemOp> decStrSUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0xBD000000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(((w >> 10) & 0xFFFu) * 4u),
        };
    }
    return std::nullopt;
}

std::optional<MemOp> decLdrDUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0xFD400000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(((w >> 10) & 0xFFFu) * 8u),
        };
    }
    return std::nullopt;
}

std::optional<MemOp> decStrDUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0xFD000000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(((w >> 10) & 0xFFFu) * 8u),
        };
    }
    return std::nullopt;
}

std::optional<LdpSOp> decLdpS(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0x2D400000u) {
        return LdpSOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 10) & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(signExt((w >> 15) & 0x7Fu, 7) * 4),
        };
    }
    return std::nullopt;
}

std::optional<RegPair> decMovXReg(uint32_t w) noexcept {
    if ((w & 0xFFE0FFE0u) == 0xAA0003E0u) {
        return RegPair{static_cast<uint8_t>(w & 0x1Fu), static_cast<uint8_t>((w >> 16) & 0x1Fu)};
    }
    return std::nullopt;
}

std::optional<MovzImm> decMovzW(uint32_t w) noexcept {
    if ((w & 0xFFE00000u) == 0x52800000u) {
        return MovzImm{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint16_t>((w >> 5) & 0xFFFFu),
        };
    }
    return std::nullopt;
}

std::optional<AdrpOp> decAdrp(uint32_t w, uintptr_t pc) noexcept {
    if ((w & 0x9F000000u) == 0x90000000u) {
        uint32_t const  immlo = (w >> 29) & 0x3u;
        uint32_t const  immhi = (w >> 5) & 0x7FFFFu;
        int64_t const   imm21 = signExt((immhi << 2) | immlo, 21);
        uintptr_t const page  = static_cast<uintptr_t>(static_cast<int64_t>(pc & ~uintptr_t{0xFFFu}) + (imm21 << 12));
        return AdrpOp{static_cast<uint8_t>(w & 0x1Fu), page};
    }
    return std::nullopt;
}

std::optional<AddImmOp> decAddXUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0x91000000u) {
        return AddImmOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>((w >> 10) & 0xFFFu),
        };
    }
    return std::nullopt;
}

std::optional<AddImmOp> decAddXUimmLsl12(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0x91400000u) {
        return AddImmOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>((w >> 10) & 0xFFFu),
        };
    }
    return std::nullopt;
}

std::optional<AddImmOp> decSubXUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0xD1000000u) {
        return AddImmOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>((w >> 10) & 0xFFFu),
        };
    }
    return std::nullopt;
}

std::optional<PairMemOp> decStpWSigned(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0x29000000u) {
        int32_t imm7 = static_cast<int32_t>((w >> 15) & 0x7Fu);
        if (imm7 & 0x40) imm7 -= 0x80;
        return PairMemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 10) & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            imm7 * 4,
        };
    }
    return std::nullopt;
}

std::optional<PairMemOp> decLdpWSigned(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0x29400000u) {
        int32_t imm7 = static_cast<int32_t>((w >> 15) & 0x7Fu);
        if (imm7 & 0x40) imm7 -= 0x80;
        return PairMemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 10) & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            imm7 * 4,
        };
    }
    return std::nullopt;
}

std::optional<uint8_t> isFmovS1_0(uint32_t w) noexcept {
    if ((w & 0xFFFFFFE0u) == 0x1E2E1000u) {
        return static_cast<uint8_t>(w & 0x1Fu);
    }
    return std::nullopt;
}

std::optional<uint8_t> isFmovS0_25(uint32_t w) noexcept {
    if ((w & 0xFFFFFFE0u) == 0x1E2A1000u) {
        return static_cast<uint8_t>(w & 0x1Fu);
    }
    return std::nullopt;
}

bool isFdivS(uint32_t w) noexcept { return (w & 0xFFE0FC00u) == 0x1E201800u; }

bool isFcmpSZero(uint32_t w) noexcept { return (w & 0xFFFFFC0Fu) == 0x1E202008u; }

bool isFmulS(uint32_t w) noexcept { return (w & 0xFFE0FC00u) == 0x1E200800u; }

std::optional<uint8_t> decMovWWzr(uint32_t w) noexcept {
    if ((w & 0xFFFFFFE0u) == 0x2A1F03E0u) {
        return static_cast<uint8_t>(w & 0x1Fu);
    }
    return std::nullopt;
}

std::optional<RegPair> isEorWImm1(uint32_t w) noexcept {
    if ((w & 0xFFFFFC00u) == 0x52000000u) {
        return RegPair{static_cast<uint8_t>(w & 0x1Fu), static_cast<uint8_t>((w >> 5) & 0x1Fu)};
    }
    return std::nullopt;
}

bool isTbzW1Bit0(uint32_t w) noexcept { return (w & 0xFFF8001Fu) == 0x36000001u; }

std::optional<CondBranchTarget> decCbzX(uint32_t w, uintptr_t pc) noexcept {
    if ((w & 0xFF000000u) == 0xB4000000u) {
        int64_t const disp = signExt((w >> 5) & 0x7FFFFu, 19) * 4;
        return CondBranchTarget{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uintptr_t>(static_cast<int64_t>(pc) + disp),
        };
    }
    return std::nullopt;
}

std::optional<CondBranchTarget> decTbzBit0W(uint32_t w, uintptr_t pc, bool isTbnz) noexcept {
    uint32_t const expected = isTbnz ? 0x37000000u : 0x36000000u;
    if ((w & 0xFFF80000u) == expected) {
        int64_t const disp = signExt((w >> 5) & 0x3FFFu, 14) * 4;
        return CondBranchTarget{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uintptr_t>(static_cast<int64_t>(pc) + disp),
        };
    }
    return std::nullopt;
}

bool isMovz70f(uint32_t w) noexcept { return (w & 0xFFFFFFE0u) == 0x52A85180u; }

std::optional<MemOp> decLdrWUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0xB9400000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(((w >> 10) & 0xFFFu) * 4u),
        };
    }
    return std::nullopt;
}

std::optional<MemOp> decStrWUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0xB9000000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(((w >> 10) & 0xFFFu) * 4u),
        };
    }
    return std::nullopt;
}

bool isAndW0x30(uint32_t w) noexcept {
    return (w & 0xFFC00000u) == 0x12000000u && ((w >> 16) & 0x3Fu) == 28u && ((w >> 10) & 0x3Fu) == 1u;
}

bool isOrrWReg(uint32_t w) noexcept { return (w & 0xFFE0FC00u) == 0x2A000000u && ((w >> 5) & 0x1Fu) != 31u; }

bool isEorWReg(uint32_t w) noexcept { return (w & 0xFF200000u) == 0x4A000000u; }

bool isUaddlv(uint32_t w) noexcept { return (w & 0xBF3FFC00u) == 0x2E303800u; }

bool isTbzW2Bit0(uint32_t w) noexcept { return (w & 0xFFF8001Fu) == 0x36000002u; }

std::optional<MemOp> decLdrQUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0x3DC00000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(((w >> 10) & 0xFFFu) * 16u),
        };
    }
    return std::nullopt;
}

std::optional<MemOp> decStrQUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0x3D800000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(((w >> 10) & 0xFFFu) * 16u),
        };
    }
    return std::nullopt;
}

std::optional<MemOp> decSturQ(uint32_t w) noexcept {
    if ((w & 0xFFE00C00u) == 0x3C800000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(signExt((w >> 12) & 0x1FFu, 9)),
        };
    }
    return std::nullopt;
}

std::optional<MemOp> decSturX(uint32_t w) noexcept {
    if ((w & 0xFFE00C00u) == 0xF8000000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(signExt((w >> 12) & 0x1FFu, 9)),
        };
    }
    return std::nullopt;
}

std::optional<RegPair> decMovWReg(uint32_t w) noexcept {
    if ((w & 0xFFE0FFE0u) == 0x2A0003E0u) {
        return RegPair{static_cast<uint8_t>(w & 0x1Fu), static_cast<uint8_t>((w >> 16) & 0x1Fu)};
    }
    return std::nullopt;
}

std::optional<uint8_t> decMovWImm1(uint32_t w) noexcept {
    if (auto const mz = decMovzW(w); mz && mz->imm16 == 1u && mz->rd < 31u) {
        return mz->rd;
    }
    if ((w & 0xFFFFFFE0u) == 0x320003E0u && (w & 0x1Fu) < 31u) {
        return static_cast<uint8_t>(w & 0x1Fu);
    }
    return std::nullopt;
}

std::optional<RegPair> decFcvtzsWS(uint32_t w) noexcept {
    if ((w & 0xFFFFFC00u) == 0x1E380000u) {
        return RegPair{static_cast<uint8_t>(w & 0x1Fu), static_cast<uint8_t>((w >> 5) & 0x1Fu)};
    }
    return std::nullopt;
}

std::optional<uint8_t> decCmpWImm(uint32_t w, uint16_t imm12) noexcept {
    if ((w & 0xFFFFFC1Fu) == (0x7100001Fu | (static_cast<uint32_t>(imm12 & 0xFFFu) << 10))) {
        return static_cast<uint8_t>((w >> 5) & 0x1Fu);
    }
    return std::nullopt;
}

std::optional<CselOp> decCselW(uint32_t w) noexcept {
    if ((w & 0xFFE00C00u) == 0x1A800000u) {
        return CselOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<uint8_t>((w >> 16) & 0x1Fu),
        };
    }
    return std::nullopt;
}

} // namespace playback::platform::android::anchors_detail
