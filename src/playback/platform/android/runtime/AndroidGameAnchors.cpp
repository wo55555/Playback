#include "playback/platform/android/runtime/AndroidGameAnchors.h"
#include "playback/platform/android/runtime/EntityComponentProbe.h"

#include "playback/core/protocol/PacketIds.h"
#include "playback/ports/PlatformHost.h"

#ifndef PLAYBACK_OFFLINE_ELF_LOADER
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#else
#include <fstream>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

// `ldr xRt, [xRn, #imm]` with a field of at most 0x80 bytes. The immediate is taken by division: a
// shift-and-mask of the same bits compiles to the wrong value with this toolchain.
[[nodiscard]] bool isSmallLdrX(uint32_t w, uint8_t rt) noexcept {
    uint32_t const top   = w / 4194304u;
    uint32_t const reg   = w % 32u;
    uint32_t const quot  = w / 1024u;
    uint32_t const field = quot - (quot / 4096u) * 4096u;
    if (top != 997u || reg != rt) return false;
    return field <= 0x10u;
}

namespace playback::platform::android {

namespace {

#ifdef PLAYBACK_OFFLINE_ELF_LOADER

using Elf64_Addr   = uint64_t;
using Elf64_Off    = uint64_t;
using Elf64_Half   = uint16_t;
using Elf64_Word   = uint32_t;
using Elf64_Sword  = int32_t;
using Elf64_Xword  = uint64_t;
using Elf64_Sxword = int64_t;

struct Elf64_Ehdr {
    unsigned char e_ident[16];
    Elf64_Half    e_type;
    Elf64_Half    e_machine;
    Elf64_Word    e_version;
    Elf64_Addr    e_entry;
    Elf64_Off     e_phoff;
    Elf64_Off     e_shoff;
    Elf64_Word    e_flags;
    Elf64_Half    e_ehsize;
    Elf64_Half    e_phentsize;
    Elf64_Half    e_phnum;
    Elf64_Half    e_shentsize;
    Elf64_Half    e_shnum;
    Elf64_Half    e_shstrndx;
};

struct Elf64_Phdr {
    Elf64_Word  p_type;
    Elf64_Word  p_flags;
    Elf64_Off   p_offset;
    Elf64_Addr  p_vaddr;
    Elf64_Addr  p_paddr;
    Elf64_Xword p_filesz;
    Elf64_Xword p_memsz;
    Elf64_Xword p_align;
};

struct Elf64_Dyn {
    Elf64_Sxword d_tag;
    union {
        Elf64_Xword d_val;
        Elf64_Addr  d_ptr;
    } d_un;
};

struct Elf64_Rela {
    Elf64_Addr   r_offset;
    Elf64_Xword  r_info;
    Elf64_Sxword r_addend;
};

struct Elf64_Sym {
    Elf64_Word    st_name;
    unsigned char st_info;
    unsigned char st_other;
    Elf64_Half    st_shndx;
    Elf64_Addr    st_value;
    Elf64_Xword   st_size;
};

static_assert(sizeof(Elf64_Ehdr) == 64);
static_assert(sizeof(Elf64_Phdr) == 56);
static_assert(sizeof(Elf64_Dyn) == 16);
static_assert(sizeof(Elf64_Rela) == 24);
static_assert(sizeof(Elf64_Sym) == 24);

constexpr uint32_t PT_LOAD         = 1u;
constexpr uint32_t PT_DYNAMIC      = 2u;
constexpr uint32_t PT_NOTE         = 4u;
constexpr uint32_t PT_GNU_EH_FRAME = 0x6474e550u;
constexpr uint32_t PT_GNU_RELRO    = 0x6474e552u;

constexpr uint32_t PF_X = 1u;
constexpr uint32_t PF_W = 2u;
constexpr uint32_t PF_R = 4u;

constexpr int64_t DT_NULL           = 0;
constexpr int64_t DT_PLTRELSZ       = 2;
constexpr int64_t DT_STRTAB         = 5;
constexpr int64_t DT_SYMTAB         = 6;
constexpr int64_t DT_RELA           = 7;
constexpr int64_t DT_RELASZ         = 8;
constexpr int64_t DT_RELAENT        = 9;
constexpr int64_t DT_STRSZ          = 10;
constexpr int64_t DT_SYMENT         = 11;
constexpr int64_t DT_JMPREL         = 23;
constexpr int64_t DT_RELRSZ         = 35;
constexpr int64_t DT_RELR           = 36;
constexpr int64_t DT_RELRENT        = 37;
constexpr int64_t DT_ANDROID_RELA   = 0x60000011;
constexpr int64_t DT_ANDROID_RELASZ = 0x60000012;

constexpr uint32_t R_AARCH64_ABS64     = 257u;
constexpr uint32_t R_AARCH64_GLOB_DAT  = 1025u;
constexpr uint32_t R_AARCH64_JUMP_SLOT = 1026u;
constexpr uint32_t R_AARCH64_RELATIVE  = 1027u;

constexpr uint16_t SHN_UNDEF     = 0u;
constexpr uint16_t SHN_ABS       = 0xfff1u;
constexpr uint8_t  STT_FUNC      = 2u;
constexpr uint8_t  STT_GNU_IFUNC = 10u;

#endif // PLAYBACK_OFFLINE_ELF_LOADER

// -----------------------------------------------------------------------------
// Pure bit-level ARM64 instruction decoders
// -----------------------------------------------------------------------------

constexpr uint32_t kInsnRet      = 0xD65F03C0u;
constexpr uint32_t kInsnFmovS8S0 = 0x1E204008u;
constexpr uint32_t kInsnMovW0_1  = 0x52800020u;
constexpr uint32_t kInsnCmpX0_0  = 0xF100001Fu;
constexpr uint32_t kInsnCsetW0Ne = 0x1A9F07E0u;

inline int64_t signExt(uint32_t val, int bits) noexcept {
    uint64_t const sign = 1ULL << (bits - 1);
    return static_cast<int64_t>((static_cast<uint64_t>(val) ^ sign) - sign);
}

struct BranchTarget {
    bool      isBl   = false;
    uintptr_t target = 0;
};

[[nodiscard]] std::optional<BranchTarget> decBBl(uint32_t w, uintptr_t pc) noexcept {
    uint32_t const op = w & 0xFC000000u;
    if (op == 0x14000000u || op == 0x94000000u) {
        int64_t const disp = signExt(w & 0x03FFFFFFu, 26) * 4;
        return BranchTarget{op == 0x94000000u, static_cast<uintptr_t>(static_cast<int64_t>(pc) + disp)};
    }
    return std::nullopt;
}

struct RegBranch {
    bool    isBlr = false;
    uint8_t rn    = 0;
};

[[nodiscard]] std::optional<RegBranch> decBrBlr(uint32_t w) noexcept {
    if ((w & 0xFFFFFC1Fu) == 0xD61F0000u) {
        return RegBranch{false, static_cast<uint8_t>((w >> 5) & 0x1Fu)};
    }
    if ((w & 0xFFFFFC1Fu) == 0xD63F0000u) {
        return RegBranch{true, static_cast<uint8_t>((w >> 5) & 0x1Fu)};
    }
    return std::nullopt;
}

struct MemOp {
    uint8_t rt  = 0;
    uint8_t rn  = 0;
    int32_t off = 0;
};

[[nodiscard]] std::optional<MemOp> decLdrXUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0xF9400000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(((w >> 10) & 0xFFFu) * 8u),
        };
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<MemOp> decStrXUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0xF9000000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(((w >> 10) & 0xFFFu) * 8u),
        };
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<MemOp> decStrXPreIndex(uint32_t w) noexcept {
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

struct PairMemOp {
    uint8_t rt1 = 0;
    uint8_t rt2 = 0;
    uint8_t rn  = 0;
    int32_t off = 0;
};

// stp Xt1, Xt2, [Xn, #imm]! — pre-index (opc=10, V=0, L=0). decStpXSigned only matches the
// signed-offset form, which the packet-handler scan relies on, so this stays separate.
[[nodiscard]] std::optional<PairMemOp> decStpXPreIndex(uint32_t w) noexcept {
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

[[nodiscard]] std::optional<PairMemOp> decStpXSigned(uint32_t w) noexcept {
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

[[nodiscard]] std::optional<PairMemOp> decLdpXSigned(uint32_t w) noexcept {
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

[[nodiscard]] std::optional<MemOp> decLdrbUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0x39400000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>((w >> 10) & 0xFFFu),
        };
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<MemOp> decStrbUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0x39000000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>((w >> 10) & 0xFFFu),
        };
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<MemOp> decLdrSUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0xBD400000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(((w >> 10) & 0xFFFu) * 4u),
        };
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<MemOp> decStrSUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0xBD000000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(((w >> 10) & 0xFFFu) * 4u),
        };
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<MemOp> decLdrDUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0xFD400000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(((w >> 10) & 0xFFFu) * 8u),
        };
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<MemOp> decStrDUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0xFD000000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(((w >> 10) & 0xFFFu) * 8u),
        };
    }
    return std::nullopt;
}

struct LdpSOp {
    uint8_t rt1 = 0;
    uint8_t rt2 = 0;
    uint8_t rn  = 0;
    int32_t off = 0;
};

[[nodiscard]] std::optional<LdpSOp> decLdpS(uint32_t w) noexcept {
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

struct RegPair {
    uint8_t dst = 0;
    uint8_t src = 0;
};

[[nodiscard]] std::optional<RegPair> decMovXReg(uint32_t w) noexcept {
    if ((w & 0xFFE0FFE0u) == 0xAA0003E0u) {
        return RegPair{static_cast<uint8_t>(w & 0x1Fu), static_cast<uint8_t>((w >> 16) & 0x1Fu)};
    }
    return std::nullopt;
}

struct MovzImm {
    uint8_t  rd    = 0;
    uint16_t imm16 = 0;
};

[[nodiscard]] std::optional<MovzImm> decMovzW(uint32_t w) noexcept {
    if ((w & 0xFFE00000u) == 0x52800000u) {
        return MovzImm{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint16_t>((w >> 5) & 0xFFFFu),
        };
    }
    return std::nullopt;
}

struct AdrpOp {
    uint8_t   rd   = 0;
    uintptr_t page = 0;
};

[[nodiscard]] std::optional<AdrpOp> decAdrp(uint32_t w, uintptr_t pc) noexcept {
    if ((w & 0x9F000000u) == 0x90000000u) {
        uint32_t const  immlo = (w >> 29) & 0x3u;
        uint32_t const  immhi = (w >> 5) & 0x7FFFFu;
        int64_t const   imm21 = signExt((immhi << 2) | immlo, 21);
        uintptr_t const page  = static_cast<uintptr_t>(static_cast<int64_t>(pc & ~uintptr_t{0xFFFu}) + (imm21 << 12));
        return AdrpOp{static_cast<uint8_t>(w & 0x1Fu), page};
    }
    return std::nullopt;
}

struct AddImmOp {
    uint8_t rd  = 0;
    uint8_t rn  = 0;
    int32_t imm = 0;
};

[[nodiscard]] std::optional<AddImmOp> decAddXUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0x91000000u) {
        return AddImmOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>((w >> 10) & 0xFFFu),
        };
    }
    return std::nullopt;
}

// 64-bit `add Xd, Xn, #imm12, lsl #12` (`sf=1, op=0, S=0, bits[28:24]=10001, sh=1`); returns unshifted imm12.
[[nodiscard]] std::optional<AddImmOp> decAddXUimmLsl12(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0x91400000u) {
        return AddImmOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>((w >> 10) & 0xFFFu),
        };
    }
    return std::nullopt;
}

// sub Xd, Xn, #imm12 (unshifted). The this-adjust thunk in front of ClientInstance::onTick is
// `sub x0, x0, #0x60`.
[[nodiscard]] std::optional<AddImmOp> decSubXUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0xD1000000u) {
        return AddImmOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>((w >> 10) & 0xFFFu),
        };
    }
    return std::nullopt;
}

// stp Wt1, Wt2, [Xn, #imm] — signed offset. ClientInstance::onTick opens with `stp w2, w1`.
[[nodiscard]] std::optional<PairMemOp> decStpWSigned(uint32_t w) noexcept {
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

// ldp Wt1, Wt2, [Xn, #imm] — signed offset (32-bit pair load).
[[nodiscard]] std::optional<PairMemOp> decLdpWSigned(uint32_t w) noexcept {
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

[[nodiscard]] std::optional<uint8_t> isFmovS1_0(uint32_t w) noexcept {
    if ((w & 0xFFFFFFE0u) == 0x1E2E1000u) {
        return static_cast<uint8_t>(w & 0x1Fu);
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<uint8_t> isFmovS0_25(uint32_t w) noexcept {
    if ((w & 0xFFFFFFE0u) == 0x1E2A1000u) {
        return static_cast<uint8_t>(w & 0x1Fu);
    }
    return std::nullopt;
}

[[nodiscard]] bool isFdivS(uint32_t w) noexcept { return (w & 0xFFE0FC00u) == 0x1E201800u; }

[[nodiscard]] bool isFcmpSZero(uint32_t w) noexcept { return (w & 0xFFFFFC0Fu) == 0x1E202008u; }

[[nodiscard]] bool isFmulS(uint32_t w) noexcept { return (w & 0xFFE0FC00u) == 0x1E200800u; }

[[nodiscard]] std::optional<uint8_t> decMovWWzr(uint32_t w) noexcept {
    if ((w & 0xFFFFFFE0u) == 0x2A1F03E0u) {
        return static_cast<uint8_t>(w & 0x1Fu);
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<RegPair> isEorWImm1(uint32_t w) noexcept {
    if ((w & 0xFFFFFC00u) == 0x52000000u) {
        return RegPair{static_cast<uint8_t>(w & 0x1Fu), static_cast<uint8_t>((w >> 5) & 0x1Fu)};
    }
    return std::nullopt;
}

[[nodiscard]] bool isTbzW1Bit0(uint32_t w) noexcept { return (w & 0xFFF8001Fu) == 0x36000001u; }

struct CondBranchTarget {
    uint8_t   reg    = 0;
    uintptr_t target = 0;
};

[[nodiscard]] std::optional<CondBranchTarget> decCbzX(uint32_t w, uintptr_t pc) noexcept {
    if ((w & 0xFF000000u) == 0xB4000000u) {
        int64_t const disp = signExt((w >> 5) & 0x7FFFFu, 19) * 4;
        return CondBranchTarget{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uintptr_t>(static_cast<int64_t>(pc) + disp),
        };
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<CondBranchTarget> decTbzBit0W(uint32_t w, uintptr_t pc, bool isTbnz) noexcept {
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

[[nodiscard]] bool isMovz70f(uint32_t w) noexcept { return (w & 0xFFFFFFE0u) == 0x52A85180u; }

[[nodiscard]] std::optional<MemOp> decLdrWUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0xB9400000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(((w >> 10) & 0xFFFu) * 4u),
        };
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<MemOp> decStrWUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0xB9000000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(((w >> 10) & 0xFFFu) * 4u),
        };
    }
    return std::nullopt;
}

[[nodiscard]] bool isAndW0x30(uint32_t w) noexcept {
    return (w & 0xFFC00000u) == 0x12000000u && ((w >> 16) & 0x3Fu) == 28u && ((w >> 10) & 0x3Fu) == 1u;
}

[[nodiscard]] bool isOrrWReg(uint32_t w) noexcept {
    return (w & 0xFFE0FC00u) == 0x2A000000u && ((w >> 5) & 0x1Fu) != 31u;
}

[[nodiscard]] bool isEorWReg(uint32_t w) noexcept { return (w & 0xFF200000u) == 0x4A000000u; }

[[nodiscard]] bool isUaddlv(uint32_t w) noexcept { return (w & 0xBF3FFC00u) == 0x2E303800u; }

[[nodiscard]] bool isTbzW2Bit0(uint32_t w) noexcept { return (w & 0xFFF8001Fu) == 0x36000002u; }

[[nodiscard]] std::optional<MemOp> decLdrQUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0x3DC00000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(((w >> 10) & 0xFFFu) * 16u),
        };
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<MemOp> decStrQUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0x3D800000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(((w >> 10) & 0xFFFu) * 16u),
        };
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<MemOp> decSturQ(uint32_t w) noexcept {
    if ((w & 0xFFE00C00u) == 0x3C800000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(signExt((w >> 12) & 0x1FFu, 9)),
        };
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<MemOp> decSturX(uint32_t w) noexcept {
    if ((w & 0xFFE00C00u) == 0xF8000000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(signExt((w >> 12) & 0x1FFu, 9)),
        };
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<RegPair> decMovWReg(uint32_t w) noexcept {
    if ((w & 0xFFE0FFE0u) == 0x2A0003E0u) {
        return RegPair{static_cast<uint8_t>(w & 0x1Fu), static_cast<uint8_t>((w >> 16) & 0x1Fu)};
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<uint8_t> decMovWImm1(uint32_t w) noexcept {
    if (auto const mz = decMovzW(w); mz && mz->imm16 == 1u && mz->rd < 31u) {
        return mz->rd;
    }
    if ((w & 0xFFFFFFE0u) == 0x320003E0u && (w & 0x1Fu) < 31u) {
        return static_cast<uint8_t>(w & 0x1Fu);
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<RegPair> decFcvtzsWS(uint32_t w) noexcept {
    if ((w & 0xFFFFFC00u) == 0x1E380000u) {
        return RegPair{static_cast<uint8_t>(w & 0x1Fu), static_cast<uint8_t>((w >> 5) & 0x1Fu)};
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<uint8_t> decCmpWImm(uint32_t w, uint16_t imm12) noexcept {
    if ((w & 0xFFC0001Fu) == (0x7100001Fu | (static_cast<uint32_t>(imm12) << 10))) {
        return static_cast<uint8_t>((w >> 5) & 0x1Fu);
    }
    return std::nullopt;
}

struct CselOp {
    uint8_t rd = 0;
    uint8_t rn = 0;
    uint8_t rm = 0;
};

[[nodiscard]] std::optional<CselOp> decCselW(uint32_t w) noexcept {
    if ((w & 0xFFE00C00u) == 0x1A800000u) {
        return CselOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<uint8_t>((w >> 16) & 0x1Fu),
        };
    }
    return std::nullopt;
}

// -----------------------------------------------------------------------------
// ELF64 Runtime Image Representation + Indexes
// -----------------------------------------------------------------------------

struct AddrRange {
    uintptr_t start = 0;
    uintptr_t end   = 0;
};

struct VtableCandidate {
    uintptr_t              zts      = 0;
    uintptr_t              zti      = 0;
    int64_t                offToTop = 0;
    uintptr_t              vtable   = 0;
    std::vector<uintptr_t> slots;
};

struct BranchCallerHit {
    uintptr_t pc   = 0;
    bool      isBl = false;
};

[[nodiscard]] inline size_t anchorWorkerCount(size_t maxWorkers = 8u) noexcept {
    unsigned int const hw = std::thread::hardware_concurrency();
    if (hw == 0u) return std::min<size_t>(4u, maxWorkers);
    return std::clamp<size_t>(static_cast<size_t>(hw), 1u, maxWorkers);
}

using RodataExactCache = std::unordered_map<std::string_view, std::vector<uintptr_t>>;

struct RuntimeImage {
    bool                   found = false;
    std::string            path;
    std::string            buildIdHex;
    uintptr_t              loadBias  = 0;
    size_t                 imageSize = 0;
    AddrRange              rxMain{};
    AddrRange              textRange{};
    AddrRange              ehHdrRange{};
    AddrRange              relroRange{};
    AddrRange              dynstrRange{};
    uintptr_t              dynsymAddr = 0;
    AddrRange              jmprelRange{};
    uintptr_t              cxaPureVirtual    = 0;
    uintptr_t              cxaDeletedVirtual = 0;
    uintptr_t              jsonIsBoolVa      = 0;
    uintptr_t              jsonCtorBoolVa    = 0;
    uintptr_t              jsonIsStringVa    = 0;
    uintptr_t              jsonAsStringVa    = 0;
    size_t                 maxWorkerThreads  = 0;
    std::vector<AddrRange> roRanges;
    std::vector<AddrRange> rwRanges;
    std::vector<AddrRange> allExecRanges;

    [[nodiscard]] size_t workerCount(size_t maxWorkers = 8u) const noexcept {
        size_t const cap = (maxWorkerThreads > 0u) ? std::min(maxWorkers, maxWorkerThreads) : maxWorkers;
        return anchorWorkerCount(cap);
    }

    std::vector<uintptr_t>                     ehStarts;
    std::vector<std::pair<uint64_t, uint32_t>> relroSorted;

    void parseEhFrameHdr() {
        if (ehHdrRange.start == 0 || ehHdrRange.end <= ehHdrRange.start + 4u) return;
        auto const*   base = reinterpret_cast<uint8_t const*>(ehHdrRange.start);
        auto const*   end  = reinterpret_cast<uint8_t const*>(ehHdrRange.end);
        uint8_t const ver  = base[0];
        if (ver != 1u) return;
        uint8_t const ehPtrEnc  = base[1];
        uint8_t const fdeCntEnc = base[2];
        uint8_t const tableEnc  = base[3];
        if (fdeCntEnc == 0xFFu || tableEnc == 0xFFu) return;

        auto const* p = base + 4u;

        auto readSleb = [&](int64_t& out) -> bool {
            uint64_t res = 0;
            unsigned sh  = 0;
            uint8_t  b   = 0;
            do {
                if (p >= end || sh >= 64u) return false;
                b    = *p++;
                res |= static_cast<uint64_t>(b & 0x7Fu) << sh;
                sh  += 7u;
            } while ((b & 0x80u) != 0);
            if (sh < 64u && (b & 0x40u) != 0) res |= (~0ULL << sh);
            out = static_cast<int64_t>(res);
            return true;
        };

        auto readUleb = [&](uint64_t& out) -> bool {
            uint64_t res = 0;
            unsigned sh  = 0;
            uint8_t  b   = 0;
            do {
                if (p >= end || sh >= 64u) return false;
                b    = *p++;
                res |= static_cast<uint64_t>(b & 0x7Fu) << sh;
                sh  += 7u;
            } while ((b & 0x80u) != 0);
            out = res;
            return true;
        };

        auto readEnc = [&](uint8_t enc, uint64_t& val) -> bool {
            if (enc == 0xFFu) return false;
            uintptr_t const curVa    = reinterpret_cast<uintptr_t>(p);
            uint8_t const   fmt      = enc & 0x0Fu;
            uint8_t const   app      = enc & 0x70u;
            int64_t         sval     = 0;
            uint64_t        uval     = 0;
            bool            isSigned = false;

            switch (fmt) {
            case 0x01u: {
                if (!readUleb(uval)) return false;
                break;
            }
            case 0x02u: {
                if (p + 2 > end) return false;
                uint16_t v = 0;
                std::memcpy(&v, p, 2);
                p    += 2;
                uval  = v;
                break;
            }
            case 0x03u: {
                if (p + 4 > end) return false;
                uint32_t v = 0;
                std::memcpy(&v, p, 4);
                p    += 4;
                uval  = v;
                break;
            }
            case 0x04u: {
                if (p + 8 > end) return false;
                std::memcpy(&uval, p, 8);
                p += 8;
                break;
            }
            case 0x09u: {
                isSigned = true;
                if (!readSleb(sval)) return false;
                break;
            }
            case 0x0Au: {
                isSigned = true;
                if (p + 2 > end) return false;
                int16_t v = 0;
                std::memcpy(&v, p, 2);
                p    += 2;
                sval  = v;
                break;
            }
            case 0x0Bu: {
                isSigned = true;
                if (p + 4 > end) return false;
                int32_t v = 0;
                std::memcpy(&v, p, 4);
                p    += 4;
                sval  = v;
                break;
            }
            case 0x0Cu: {
                isSigned = true;
                if (p + 8 > end) return false;
                std::memcpy(&sval, p, 8);
                p += 8;
                break;
            }
            default:
                return false;
            }

            int64_t const relVal = isSigned ? sval : static_cast<int64_t>(uval);
            if (app == 0x00u) {
                val = isSigned ? static_cast<uint64_t>(sval) : uval;
            } else if (app == 0x10u) {
                val = static_cast<uint64_t>(static_cast<int64_t>(curVa) + relVal);
            } else if (app == 0x30u) {
                val = static_cast<uint64_t>(static_cast<int64_t>(ehHdrRange.start) + relVal);
            } else {
                return false;
            }
            return true;
        };

        uint64_t dummyPtr = 0;
        if (ehPtrEnc != 0xFFu && !readEnc(ehPtrEnc, dummyPtr)) return;
        uint64_t fdeCount = 0;
        if (!readEnc(fdeCntEnc, fdeCount)) return;
        if (fdeCount > 2000000u) return;

        // Fast path for DW_EH_PE_datarel | DW_EH_PE_sdata4 (0x3Bu)
        if (tableEnc == 0x3Bu) {
            struct Entry {
                int32_t initLoc;
                int32_t fdeOff;
            };
            size_t const avail = static_cast<size_t>(end - p) / sizeof(Entry);
            size_t const n     = std::min<size_t>(static_cast<size_t>(fdeCount), avail);
            ehStarts.reserve(n);
            auto const* entries = reinterpret_cast<Entry const*>(p);
            for (size_t i = 0; i < n; ++i) {
                uintptr_t const loc = static_cast<uintptr_t>(
                    static_cast<int64_t>(ehHdrRange.start) + static_cast<int64_t>(entries[i].initLoc)
                );
                if (loc >= rxMain.start && loc < rxMain.end) {
                    ehStarts.push_back(loc);
                }
            }
        } else {
            ehStarts.reserve(static_cast<size_t>(fdeCount));
            for (uint64_t i = 0; i < fdeCount; ++i) {
                uint64_t loc = 0;
                uint64_t fde = 0;
                if (!readEnc(tableEnc, loc) || !readEnc(tableEnc, fde)) break;
                if (loc >= rxMain.start && loc < rxMain.end) {
                    ehStarts.push_back(static_cast<uintptr_t>(loc));
                }
            }
        }
        std::sort(ehStarts.begin(), ehStarts.end());
        ehStarts.erase(std::unique(ehStarts.begin(), ehStarts.end()), ehStarts.end());
    }

    void buildRelroIndex() {
        if (relroRange.start == 0 || relroRange.end <= relroRange.start + 8u) return;
        size_t const count = static_cast<size_t>((relroRange.end - relroRange.start) / 8u);
        auto const*  words = reinterpret_cast<uint64_t const*>(relroRange.start);
        relroSorted.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            uint64_t const v = words[i];
            if (v != 0) {
                relroSorted.emplace_back(v, static_cast<uint32_t>(i));
            }
        }
        std::sort(relroSorted.begin(), relroSorted.end(), [](auto const& a, auto const& b) {
            return a.first < b.first;
        });
    }

    [[nodiscard]] bool isText(uintptr_t va) const noexcept {
        return va >= textRange.start && va < textRange.end && (va & 3u) == 0u;
    }

    [[nodiscard]] bool isRodata(uintptr_t va) const noexcept {
        for (auto const& r : roRanges) {
            if (va >= r.start && va < r.end) return true;
        }
        return false;
    }

    [[nodiscard]] bool isInAllExec(uintptr_t va) const noexcept {
        for (auto const& r : allExecRanges) {
            if (va >= r.start && va < r.end) return true;
        }
        return false;
    }

    [[nodiscard]] bool isPureVirtual(uintptr_t va) const noexcept {
        if (va == 0 || (va & 3u) != 0u) return false;
        if ((cxaPureVirtual != 0 && va == cxaPureVirtual) || (cxaDeletedVirtual != 0 && va == cxaDeletedVirtual)) {
            return true;
        }
#ifndef PLAYBACK_OFFLINE_ELF_LOADER
        if ((va >> 48) == 0 && va >= 0x1000000u && !(va >= rxMain.start && va < rxMain.end)
            && !(va >= relroRange.start && va < relroRange.end) && !isRodata(va)) {
            Dl_info dli{};
            if (::dladdr(reinterpret_cast<void const*>(va), &dli) != 0 && dli.dli_sname != nullptr) {
                std::string_view const nm(dli.dli_sname);
                if (nm.find("pure_virtual") != std::string_view::npos
                    || nm.find("deleted_virtual") != std::string_view::npos) {
                    return true;
                }
            }
        }
#endif
        return false;
    }

    [[nodiscard]] bool isVtableSlotStrict(uintptr_t va) const noexcept {
        if (va == 0 || (va & 3u) != 0u) return false;
        if (isText(va)) return true;
        return isPureVirtual(va);
    }

    [[nodiscard]] uint32_t readRelroU32(uintptr_t va) const noexcept {
        uint32_t val = 0;
        std::memcpy(&val, reinterpret_cast<void const*>(va), sizeof(val));
        return val;
    }

    [[nodiscard]] uint64_t readRelroU64(uintptr_t va) const noexcept {
        uint64_t val = 0;
        std::memcpy(&val, reinterpret_cast<void const*>(va), sizeof(val));
        return val;
    }

    [[nodiscard]] int64_t readRelroI64(uintptr_t va) const noexcept {
        int64_t val = 0;
        std::memcpy(&val, reinterpret_cast<void const*>(va), sizeof(val));
        return val;
    }

    [[nodiscard]] bool isPltStub(uintptr_t va) const noexcept {
        if (!isText(va)) return false;
        if (!ehStarts.empty() && va > ehStarts.back()) {
            auto const [ins, cnt] = getInsns(va, 1u);
            if (cnt == 1u && (ins[0] & 0x9F00001Fu) == 0x90000010u) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] size_t funcSize(uintptr_t fnVa) const noexcept {
        if (!isText(fnVa) || isPltStub(fnVa)) return 0;
        auto const [st, en] = funcBounds(fnVa);
        return (en > st) ? static_cast<size_t>(en - st) : 0u;
    }

    [[nodiscard]] uintptr_t resolveVeneer(uintptr_t va) const noexcept {
        for (int hop = 0; hop < 4 && isText(va) && !isPltStub(va); ++hop) {
            auto const [ins, cnt] = getInsns(va, 1u);
            if (cnt != 1u) break;
            auto const br = decBBl(ins[0], va);
            if (!br || br->isBl || !isText(br->target) || isPltStub(br->target)) break;
            va = br->target;
        }
        return va;
    }

    [[nodiscard]] bool isReadableAddr(uintptr_t va, size_t len) const noexcept {
        if (va == 0 || len == 0) return false;
        uintptr_t const clean = va & 0x00FFFFFFFFFFFFFFULL;
        if (clean > UINTPTR_MAX - len) return false;
        uintptr_t const end     = clean + len;
        auto            inRange = [clean, end](AddrRange const& r) noexcept {
            return r.start != 0 && clean >= r.start && end <= r.end;
        };
        if (inRange(relroRange) || inRange(rxMain)) return true;
        for (auto const& r : rwRanges) {
            if (inRange(r)) return true;
        }
        for (auto const& r : roRanges) {
            if (inRange(r)) return true;
        }
        return false;
    }

    [[nodiscard]] uintptr_t resolveCallTarget(uintptr_t targetVa) const noexcept {
        for (int hop = 0; hop < 2 && isText(targetVa) && !isPltStub(targetVa); ++hop) {
            auto const [ins, cnt] = getInsns(targetVa, 1u);
            if (cnt != 1u) break;
            auto const br = decBBl(ins[0], targetVa);
            if (!br || br->isBl || !isText(br->target)) break;
            targetVa = br->target;
        }
        if (isText(targetVa)) {
            auto const [ins, cnt] = getInsns(targetVa, 5u);
            size_t const idx      = (cnt >= 1u && ins[0] == 0xD503245Fu) ? 1u : 0u;
            if (cnt >= idx + 3u) {
                auto const ad       = decAdrp(ins[idx], targetVa + idx * 4u);
                auto const ld       = decLdrXUimm(ins[idx + 1u]);
                bool       hasBrX17 = false;
                for (size_t k = idx + 2u; k < cnt; ++k) {
                    auto const br = decBrBlr(ins[k]);
                    if (br && !br->isBlr && br->rn == 17u) {
                        hasBrX17 = true;
                        break;
                    }
                }
                if (ad && ad->rd == 16u && ld && ld->rn == 16u && ld->rt == 17u && hasBrX17) {
                    uintptr_t const gotVa = ad->page + static_cast<uintptr_t>(ld->off);
                    if (loadBias != 0 && isReadableAddr(gotVa, sizeof(uintptr_t))) {
                        uintptr_t const resolved = static_cast<uintptr_t>(readRelroU64(gotVa)) & 0x00FFFFFFFFFFFFFFULL;
                        if (resolved != 0) {
                            return resolved;
                        }
                    }
                }
            }
        }
        return targetVa & 0x00FFFFFFFFFFFFFFULL;
    }

    // Locate the ARM64 .plt stub VA for a dynamically imported symbol via .rela.plt (DT_JMPREL).
    [[nodiscard]] uintptr_t findPltStubBySymbol(std::string_view symbolName, bool prefix = false) const noexcept {
        if (dynsymAddr == 0 || dynstrRange.start == 0 || jmprelRange.start == 0 || loadBias == 0) {
            return 0;
        }
        uintptr_t targetGotVa = 0;
        for (uintptr_t p = jmprelRange.start; p + sizeof(Elf64_Rela) <= jmprelRange.end; p += sizeof(Elf64_Rela)) {
            Elf64_Rela r{};
            std::memcpy(&r, reinterpret_cast<void const*>(p), sizeof(r));
            uint32_t const symIdx = static_cast<uint32_t>(r.r_info >> 32);
            Elf64_Sym      sym{};
            std::memcpy(
                &sym,
                reinterpret_cast<void const*>(dynsymAddr + static_cast<size_t>(symIdx) * sizeof(Elf64_Sym)),
                sizeof(sym)
            );
            uintptr_t const strOff = dynstrRange.start + sym.st_name;
            if (strOff >= dynstrRange.end) continue;
            auto const*  s     = reinterpret_cast<char const*>(strOff);
            size_t const avail = static_cast<size_t>(dynstrRange.end - strOff);
            if (avail > symbolName.size() && std::memcmp(s, symbolName.data(), symbolName.size()) == 0
                && (prefix || s[symbolName.size()] == '\0')) {
                targetGotVa = loadBias + static_cast<uintptr_t>(r.r_offset);
                break;
            }
        }
        if (targetGotVa == 0 || textRange.start >= textRange.end) return 0;

        auto scanPltRange = [&](uintptr_t startVa, uintptr_t endVa) noexcept -> uintptr_t {
            if (startVa < textRange.start) startVa = textRange.start;
            if (endVa > textRange.end) endVa = textRange.end;
            if (endVa < startVa + 12u) return 0;
            for (uintptr_t va = startVa; va + 12u <= endVa; va += 4u) {
                auto const [ins, cnt] = getInsns(va, 4u);
                if (cnt < 3u) break;
                auto const ad = decAdrp(ins[0], va);
                if (!ad || ad->rd != 16u) continue;
                auto const ld = decLdrXUimm(ins[1]);
                if (!ld || ld->rn != 16u || ld->rt != 17u) continue;
                if (ad->page + static_cast<uintptr_t>(ld->off) != targetGotVa) continue;
                bool hasBrX17 = false;
                for (size_t k = 2u; k < cnt; ++k) {
                    auto const br = decBrBlr(ins[k]);
                    if (br && !br->isBlr && br->rn == 17u) {
                        hasBrX17 = true;
                        break;
                    }
                }
                if (!hasBrX17) continue;
                if (va >= textRange.start + 4u) {
                    auto const [prev, pCnt] = getInsns(va - 4u, 1u);
                    if (pCnt == 1u && prev[0] == 0xD503245Fu) {
                        return va - 4u;
                    }
                }
                return va;
            }
            return 0;
        };

        if (!ehStarts.empty() && ehStarts.back() >= textRange.start && ehStarts.back() < textRange.end) {
            if (uintptr_t const hit = scanPltRange(ehStarts.back(), textRange.end); hit != 0) {
                return hit;
            }
        }
        return scanPltRange(textRange.start, textRange.end);
    }

    [[nodiscard]] std::pair<uintptr_t, uintptr_t> funcBounds(uintptr_t pc) const noexcept {
        if (ehStarts.empty()) {
            return {pc, pc + 0x400u};
        }
        auto it = std::upper_bound(ehStarts.begin(), ehStarts.end(), pc);
        if (it == ehStarts.begin()) {
            return {pc, pc + 0x400u};
        }
        uintptr_t const start = *std::prev(it);
        uintptr_t       end   = (it != ehStarts.end()) ? *it : (start + 0x1000u);
        if (end > textRange.end) end = textRange.end;
        if (end <= start) end = std::min(start + 0x400u, textRange.end);
        if (end - start > 0x20000u) end = start + 0x20000u;
        return {start, end};
    }

    [[nodiscard]] std::pair<uint32_t const*, size_t> getInsns(uintptr_t startVa, size_t maxCount) const noexcept {
        if (!isText(startVa)) return {nullptr, 0};
        size_t const avail = static_cast<size_t>((textRange.end - startVa) / 4u);
        size_t const cnt   = std::min(maxCount, avail);
        return {reinterpret_cast<uint32_t const*>(startVa), cnt};
    }

    [[nodiscard]] std::tuple<size_t, uint32_t const*, size_t>
    getFuncInsns(uintptr_t fnVa, size_t maxInsns = 2048) const noexcept {
        auto const [st, en] = funcBounds(fnVa);
        if (fnVa < textRange.start || fnVa >= textRange.end || en <= fnVa) {
            return {0, nullptr, 0};
        }
        size_t const cnt         = std::min(maxInsns, std::max<size_t>(1u, static_cast<size_t>((en - fnVa) / 4u)));
        auto const [ptr, actual] = getInsns(fnVa, cnt);
        return {static_cast<size_t>(en - st), ptr, actual};
    }

    [[nodiscard]] std::vector<uintptr_t> findRelroRefs(uintptr_t targetVa) const {
        std::vector<uintptr_t> refs;
        auto const             lo =
            std::lower_bound(relroSorted.begin(), relroSorted.end(), targetVa, [](auto const& entry, uintptr_t val) {
                return entry.first < val;
            });
        for (auto it = lo; it != relroSorted.end() && it->first == targetVa; ++it) {
            refs.push_back(relroRange.start + static_cast<uintptr_t>(it->second) * 8u);
        }
        std::sort(refs.begin(), refs.end());
        return refs;
    }

    [[nodiscard]] std::vector<uintptr_t> findRodataCstrExact(std::string_view s) const {
        std::vector<uintptr_t> res;
        if (s.empty()) return res;
        size_t const numThreads = workerCount();
        for (auto const& r : roRanges) {
            auto const*  base = reinterpret_cast<uint8_t const*>(r.start);
            size_t const len  = static_cast<size_t>(r.end - r.start);
            if (len < s.size() + 1u) continue;

            if (std::memcmp(base, s.data(), s.size()) == 0 && base[s.size()] == 0) {
                res.push_back(r.start);
            }

            size_t const scanEnd = len - s.size();
            if (scanEnd <= 1u) continue;
            size_t const total = scanEnd - 1u;

            if (numThreads <= 1u || total < (256u * 1024u)) {
                size_t pos = 1u;
                while (pos < scanEnd) {
                    void const* hit = std::memchr(base + pos, static_cast<unsigned char>(s[0]), scanEnd - pos);
                    if (!hit) break;
                    size_t const idx = static_cast<size_t>(static_cast<uint8_t const*>(hit) - base);
                    if (base[idx - 1u] == 0 && base[idx + s.size()] == 0
                        && std::memcmp(base + idx, s.data(), s.size()) == 0) {
                        res.push_back(r.start + idx);
                    }
                    pos = idx + 1u;
                }
            } else {
                std::vector<std::vector<uintptr_t>> chunks(numThreads);
                std::vector<std::thread>            threads;
                threads.reserve(numThreads - 1u);
                auto worker = [&](size_t t) {
                    size_t const cStart = 1u + (total * t) / numThreads;
                    size_t const cEnd   = 1u + (total * (t + 1u)) / numThreads;
                    size_t       pos    = cStart;
                    auto&        local  = chunks[t];
                    while (pos < cEnd) {
                        void const* hit = std::memchr(base + pos, static_cast<unsigned char>(s[0]), cEnd - pos);
                        if (!hit) break;
                        size_t const idx = static_cast<size_t>(static_cast<uint8_t const*>(hit) - base);
                        if (base[idx - 1u] == 0 && base[idx + s.size()] == 0
                            && std::memcmp(base + idx, s.data(), s.size()) == 0) {
                            local.push_back(r.start + idx);
                        }
                        pos = idx + 1u;
                    }
                };
                for (size_t t = 1u; t < numThreads; ++t) {
                    threads.emplace_back(worker, t);
                }
                worker(0u);
                for (auto& th : threads) th.join();
                for (auto const& c : chunks) {
                    res.insert(res.end(), c.begin(), c.end());
                }
            }
        }
        return res;
    }

    [[nodiscard]] RodataExactCache findRodataCstrExactBatch(std::vector<std::string_view> const& queries) const {
        RodataExactCache results;
        if (queries.empty() || roRanges.empty()) return results;

        struct ByteGroup {
            uint8_t                       c0 = 0;
            std::vector<std::string_view> strs;
        };
        std::array<int, 256> groupIdx{};
        groupIdx.fill(-1);
        std::vector<ByteGroup> groups;

        for (std::string_view q : queries) {
            if (q.empty()) continue;
            if (!results.try_emplace(q).second) continue;
            uint8_t const c0 = static_cast<uint8_t>(q[0]);
            if (groupIdx[c0] < 0) {
                groupIdx[c0] = static_cast<int>(groups.size());
                groups.push_back(ByteGroup{c0, {q}});
            } else {
                groups[static_cast<size_t>(groupIdx[c0])].strs.push_back(q);
            }
        }
        if (groups.empty()) return results;

        size_t const        numThreads = std::min(workerCount(), groups.size());
        std::atomic<size_t> nextGroup{0u};

        auto worker = [&]() {
            while (true) {
                size_t const gIdx = nextGroup.fetch_add(1u, std::memory_order_relaxed);
                if (gIdx >= groups.size()) break;
                auto const&   g  = groups[gIdx];
                uint8_t const c0 = g.c0;
                for (auto const& r : roRanges) {
                    auto const*  base = reinterpret_cast<uint8_t const*>(r.start);
                    size_t const len  = static_cast<size_t>(r.end - r.start);
                    if (len < 2u) continue;

                    if (base[0] == c0) {
                        for (std::string_view s : g.strs) {
                            if (len >= s.size() + 1u && base[s.size()] == 0
                                && std::memcmp(base, s.data(), s.size()) == 0) {
                                results[s].push_back(r.start);
                            }
                        }
                    }

                    size_t pos = 1u;
                    while (pos < len) {
                        void const* hit = std::memchr(base + pos, c0, len - pos);
                        if (!hit) break;
                        size_t const idx = static_cast<size_t>(static_cast<uint8_t const*>(hit) - base);
                        if (base[idx - 1u] == 0) {
                            for (std::string_view s : g.strs) {
                                if (idx + s.size() < len && base[idx + s.size()] == 0
                                    && std::memcmp(base + idx, s.data(), s.size()) == 0) {
                                    results[s].push_back(r.start + idx);
                                }
                            }
                        }
                        pos = idx + 1u;
                    }
                }
            }
        };

        if (numThreads <= 1u) {
            worker();
        } else {
            std::vector<std::thread> threads;
            threads.reserve(numThreads - 1u);
            for (size_t t = 1u; t < numThreads; ++t) {
                threads.emplace_back(worker);
            }
            worker();
            for (auto& th : threads) th.join();
        }
        return results;
    }

    [[nodiscard]] std::vector<uintptr_t> findRodataCstrTail(std::string_view s) const {
        std::vector<uintptr_t> res;
        if (s.empty()) return res;
        size_t const numThreads = workerCount();
        for (auto const& r : roRanges) {
            auto const*  base = reinterpret_cast<uint8_t const*>(r.start);
            size_t const len  = static_cast<size_t>(r.end - r.start);
            if (len < s.size() + 1u) continue;

            size_t const scanEnd = len - s.size();
            if (numThreads <= 1u || scanEnd < (256u * 1024u)) {
                size_t pos = 0;
                while (pos < scanEnd) {
                    void const* hit = std::memchr(base + pos, static_cast<unsigned char>(s[0]), scanEnd - pos);
                    if (!hit) break;
                    size_t const idx = static_cast<size_t>(static_cast<uint8_t const*>(hit) - base);
                    if (base[idx + s.size()] == 0 && std::memcmp(base + idx, s.data(), s.size()) == 0) {
                        res.push_back(r.start + idx);
                    }
                    pos = idx + 1u;
                }
            } else {
                std::vector<std::vector<uintptr_t>> chunks(numThreads);
                std::vector<std::thread>            threads;
                threads.reserve(numThreads - 1u);
                auto worker = [&](size_t t) {
                    size_t const cStart = (scanEnd * t) / numThreads;
                    size_t const cEnd   = (scanEnd * (t + 1u)) / numThreads;
                    size_t       pos    = cStart;
                    auto&        local  = chunks[t];
                    while (pos < cEnd) {
                        void const* hit = std::memchr(base + pos, static_cast<unsigned char>(s[0]), cEnd - pos);
                        if (!hit) break;
                        size_t const idx = static_cast<size_t>(static_cast<uint8_t const*>(hit) - base);
                        if (base[idx + s.size()] == 0 && std::memcmp(base + idx, s.data(), s.size()) == 0) {
                            local.push_back(r.start + idx);
                        }
                        pos = idx + 1u;
                    }
                };
                for (size_t t = 1u; t < numThreads; ++t) {
                    threads.emplace_back(worker, t);
                }
                worker(0u);
                for (auto& th : threads) th.join();
                for (auto const& c : chunks) {
                    res.insert(res.end(), c.begin(), c.end());
                }
            }
        }
        return res;
    }

    struct RodataSubstrQuery {
        std::string_view sub;
        size_t           limit = 32u;
    };

    [[nodiscard]] RodataExactCache findRodataCstrTailBatch(std::vector<std::string_view> const& queries) const {
        RodataExactCache results;
        if (queries.empty() || roRanges.empty()) return results;

        std::vector<std::string_view> uniqueQueries;
        uniqueQueries.reserve(queries.size());
        for (std::string_view q : queries) {
            if (q.empty()) continue;
            if (results.try_emplace(q).second) {
                uniqueQueries.push_back(q);
            }
        }
        if (uniqueQueries.empty()) return results;
        if (uniqueQueries.size() == 1u) {
            results[uniqueQueries[0]] = findRodataCstrTail(uniqueQueries[0]);
            return results;
        }

        size_t minLen = uniqueQueries[0].size();
        for (std::string_view q : uniqueQueries) {
            minLen = std::min(minLen, q.size());
        }

        for (auto const& r : roRanges) {
            auto const*  base = reinterpret_cast<uint8_t const*>(r.start);
            size_t const len  = static_cast<size_t>(r.end - r.start);
            if (len < minLen + 1u) continue;

            size_t const                                     numThreads = (len >= (256u * 1024u)) ? workerCount() : 1u;
            std::vector<std::vector<std::vector<uintptr_t>>> chunks(
                numThreads,
                std::vector<std::vector<uintptr_t>>(uniqueQueries.size())
            );
            constexpr size_t kTileBytes = 256u * 1024u;

            auto worker = [&](size_t t) {
                size_t const cStart = (len * t) / numThreads;
                size_t const cEnd   = (len * (t + 1u)) / numThreads;
                auto&        local  = chunks[t];
                for (size_t bStart = cStart; bStart < cEnd; bStart += kTileBytes) {
                    size_t const bEnd = std::min(bStart + kTileBytes, cEnd);
                    for (size_t qIdx = 0u; qIdx < uniqueQueries.size(); ++qIdx) {
                        std::string_view const s = uniqueQueries[qIdx];
                        if (len < s.size() + 1u) continue;
                        size_t const scanEnd = std::min(bEnd, len - s.size());
                        size_t       pos     = bStart;
                        auto&        dst     = local[qIdx];
                        while (pos < scanEnd) {
                            void const* hit = std::memchr(base + pos, static_cast<unsigned char>(s[0]), scanEnd - pos);
                            if (!hit) break;
                            size_t const idx = static_cast<size_t>(static_cast<uint8_t const*>(hit) - base);
                            if (base[idx + s.size()] == 0 && std::memcmp(base + idx, s.data(), s.size()) == 0) {
                                dst.push_back(r.start + idx);
                            }
                            pos = idx + 1u;
                        }
                    }
                }
            };

            if (numThreads <= 1u) {
                worker(0u);
            } else {
                std::vector<std::thread> threads;
                threads.reserve(numThreads - 1u);
                for (size_t t = 1u; t < numThreads; ++t) {
                    threads.emplace_back(worker, t);
                }
                worker(0u);
                for (auto& th : threads) th.join();
            }

            for (size_t qIdx = 0u; qIdx < uniqueQueries.size(); ++qIdx) {
                auto& dst = results[uniqueQueries[qIdx]];
                for (size_t t = 0u; t < numThreads; ++t) {
                    auto const& src = chunks[t][qIdx];
                    dst.insert(dst.end(), src.begin(), src.end());
                }
            }
        }
        for (std::string_view q : uniqueQueries) {
            auto& dst = results[q];
            std::sort(dst.begin(), dst.end());
        }
        return results;
    }

    [[nodiscard]] std::vector<std::vector<std::pair<uintptr_t, std::string>>>
    findRodataCstrSubstrBatch(std::vector<RodataSubstrQuery> const& queries) const {
        std::vector<std::vector<std::pair<uintptr_t, std::string>>> results(queries.size());
        if (queries.empty() || roRanges.empty()) return results;

        for (auto const& r : roRanges) {
            auto const*  base = reinterpret_cast<uint8_t const*>(r.start);
            size_t const len  = static_cast<size_t>(r.end - r.start);
            if (len < 2u) continue;

            std::vector<size_t> activeIndices;
            activeIndices.reserve(queries.size());
            for (size_t qIdx = 0u; qIdx < queries.size(); ++qIdx) {
                auto const& q = queries[qIdx];
                if (q.sub.empty() || q.limit == 0u || results[qIdx].size() >= q.limit) continue;
                if (len < q.sub.size() + 1u) continue;
                activeIndices.push_back(qIdx);
            }
            if (activeIndices.empty()) continue;

            size_t const numThreads = (len >= (256u * 1024u)) ? workerCount() : 1u;
            std::vector<std::vector<std::vector<std::pair<uintptr_t, std::string>>>> chunks(
                numThreads,
                std::vector<std::vector<std::pair<uintptr_t, std::string>>>(activeIndices.size())
            );
            constexpr size_t kTileBytes = 256u * 1024u;

            auto worker = [&](size_t t) {
                size_t const cStart = (len * t) / numThreads;
                size_t const cEnd   = (len * (t + 1u)) / numThreads;
                auto&        local  = chunks[t];
                for (size_t bStart = cStart; bStart < cEnd; bStart += kTileBytes) {
                    size_t const bEnd = std::min(bStart + kTileBytes, cEnd);
                    for (size_t aIdx = 0u; aIdx < activeIndices.size(); ++aIdx) {
                        size_t const qIdx   = activeIndices[aIdx];
                        auto const&  q      = queries[qIdx];
                        size_t const remLim = q.limit - results[qIdx].size();
                        auto&        dst    = local[aIdx];
                        if (dst.size() >= remLim) continue;

                        size_t const subLen    = q.sub.size();
                        size_t const maxIdxEnd = std::min(bEnd, len - subLen + 1u);
                        size_t       pos       = bStart;
                        while (pos < maxIdxEnd && dst.size() < remLim) {
                            void const* hit =
                                std::memchr(base + pos, static_cast<unsigned char>(q.sub[0]), maxIdxEnd - pos);
                            if (!hit) break;
                            size_t const idx = static_cast<size_t>(static_cast<uint8_t const*>(hit) - base);
                            if (std::memcmp(base + idx, q.sub.data(), subLen) == 0) {
                                size_t const sStart = (idx > 240u) ? (idx - 240u) : 0u;
                                size_t       s      = idx;
                                while (s > sStart && base[s - 1u] != 0) --s;
                                if (s > 0 && base[s - 1u] != 0) {
                                    pos = idx + 1u;
                                    continue;
                                }
                                size_t const eMax = std::min(len, idx + 240u);
                                size_t       e    = idx + subLen;
                                while (e < eMax && base[e] != 0) ++e;
                                if (e < eMax && base[e] == 0) {
                                    bool printable = true;
                                    for (size_t k = s; k < e; ++k) {
                                        if (base[k] < 0x20u || base[k] > 0x7Eu) {
                                            printable = false;
                                            break;
                                        }
                                    }
                                    if (printable) {
                                        dst.emplace_back(
                                            r.start + s,
                                            std::string(reinterpret_cast<char const*>(base + s), e - s)
                                        );
                                    }
                                    pos = e + 1u;
                                    continue;
                                }
                            }
                            pos = idx + 1u;
                        }
                    }
                }
            };

            if (numThreads <= 1u) {
                worker(0u);
            } else {
                std::vector<std::thread> threads;
                threads.reserve(numThreads - 1u);
                for (size_t t = 1u; t < numThreads; ++t) {
                    threads.emplace_back(worker, t);
                }
                worker(0u);
                for (auto& th : threads) th.join();
            }

            for (size_t aIdx = 0u; aIdx < activeIndices.size(); ++aIdx) {
                size_t const                                   qIdx = activeIndices[aIdx];
                std::vector<std::pair<uintptr_t, std::string>> rangeHits;
                for (size_t t = 0u; t < numThreads; ++t) {
                    for (auto& item : chunks[t][aIdx]) {
                        rangeHits.push_back(std::move(item));
                    }
                }
                if (rangeHits.empty()) continue;
                std::sort(rangeHits.begin(), rangeHits.end(), [](auto const& a, auto const& b) {
                    return a.first < b.first;
                });
                rangeHits.erase(
                    std::unique(
                        rangeHits.begin(),
                        rangeHits.end(),
                        [](auto const& a, auto const& b) { return a.first == b.first; }
                    ),
                    rangeHits.end()
                );
                auto&        dst  = results[qIdx];
                size_t const take = std::min(rangeHits.size(), queries[qIdx].limit - dst.size());
                for (size_t k = 0u; k < take; ++k) {
                    dst.push_back(std::move(rangeHits[k]));
                }
            }
        }
        for (auto& vec : results) {
            std::sort(vec.begin(), vec.end(), [](auto const& a, auto const& b) { return a.first < b.first; });
        }
        return results;
    }

    [[nodiscard]] std::vector<std::pair<uintptr_t, std::string>>
    findRodataCstrSubstr(std::string_view sub, size_t limit = 32) const {
        if (sub.empty() || limit == 0u) return {};
        auto res = findRodataCstrSubstrBatch({
            RodataSubstrQuery{sub, limit}
        });
        return std::move(res[0]);
    }

    [[nodiscard]] std::optional<std::string> readRodataCstr(uintptr_t va, size_t maxLen = 160) const {
        for (auto const& r : roRanges) {
            if (va >= r.start && va < r.end) {
                auto const*  p     = reinterpret_cast<char const*>(va);
                size_t const avail = std::min<size_t>(maxLen, static_cast<size_t>(r.end - va));
                size_t       n     = 0;
                while (n < avail && p[n] != '\0') ++n;
                return std::string(p, n);
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] std::vector<int32_t> extractBlrVoffs(uintptr_t fnVa, size_t maxInsns = 64) const {
        std::vector<int32_t> voffs;
        auto const [sz, insns, cnt] = getFuncInsns(fnVa, maxInsns);
        (void)sz;
        if (!insns || cnt == 0) return voffs;
        for (size_t k = 1u; k < cnt; ++k) {
            auto const br = decBrBlr(insns[k]);
            if (!br || !br->isBlr) continue;
            size_t const jMin = (k > 5u) ? (k - 5u) : 0u;
            for (size_t j = k; j-- > jMin;) {
                if (auto const dl = decLdrXUimm(insns[j]); dl && dl->rt == br->rn) {
                    if (dl->off > 0 && (dl->off % 8) == 0) {
                        voffs.push_back(dl->off);
                    }
                    break;
                }
            }
        }
        return voffs;
    }

    // Single-pass batch ADRP+ADD xref scanner across .text
    [[nodiscard]] std::unordered_map<uintptr_t, std::vector<uintptr_t>>
    findAdrpAddXrefsBatch(std::vector<uintptr_t> const& targetVas, size_t window = 16) const {
        std::unordered_map<uintptr_t, std::vector<uintptr_t>> results;
        if (targetVas.empty() || textRange.start >= textRange.end) return results;

        std::vector<uintptr_t> uniqueVas;
        uniqueVas.reserve(targetVas.size());
        std::unordered_map<uintptr_t, std::vector<std::pair<uint32_t, size_t>>> byPage;
        std::array<uint64_t, 64>                                                pageBloom{};
        for (uintptr_t va : targetVas) {
            if (va == 0) continue;
            if (!results.try_emplace(va).second) continue;
            size_t const vaIdx = uniqueVas.size();
            uniqueVas.push_back(va);
            uintptr_t const page = va & ~uintptr_t{0xFFFu};
            uint32_t const  off  = static_cast<uint32_t>(va & 0xFFFu);
            byPage[page].emplace_back(off, vaIdx);
            uint64_t const h   = (static_cast<uint64_t>(page >> 12) * 0x9E3779B97F4A7C15ULL) >> 52;
            pageBloom[h >> 6] |= (1ULL << (h & 63u));
        }
        if (byPage.empty()) return results;

        auto const*  insns      = reinterpret_cast<uint32_t const*>(textRange.start);
        size_t const n          = static_cast<size_t>((textRange.end - textRange.start) / 4u);
        size_t const numThreads = (n >= 262144u) ? workerCount() : 1u;

        auto scanChunk = [&](size_t cStart, size_t cEnd, std::vector<std::vector<uintptr_t>>& localHits) {
            for (size_t i = cStart; i < cEnd; ++i) {
                uint32_t const w = insns[i];
                if ((w & 0x9F000000u) != 0x90000000u) continue;
                uintptr_t const pc   = textRange.start + i * 4u;
                auto const      adrp = decAdrp(w, pc);
                if (!adrp) continue;
                uint64_t const h = (static_cast<uint64_t>(adrp->page >> 12) * 0x9E3779B97F4A7C15ULL) >> 52;
                if ((pageBloom[h >> 6] & (1ULL << (h & 63u))) == 0) continue;
                auto pageIt = byPage.find(adrp->page);
                if (pageIt == byPage.end()) continue;

                auto const&  wants = pageIt->second;
                size_t const endJ  = std::min(i + 1u + window, n);
                for (size_t j = i + 1u; j < endJ; ++j) {
                    uint32_t const w2 = insns[j];
                    if ((w2 & 0xFFC00000u) == 0x91000000u && ((w2 >> 5) & 0x1Fu) == adrp->rd) {
                        uint32_t const imm12 = (w2 >> 10) & 0xFFFu;
                        for (auto const& [wantOff, vaIdx] : wants) {
                            if (wantOff == imm12) {
                                localHits[vaIdx].push_back(pc);
                            }
                        }
                        break;
                    }
                    if ((w2 & 0x9F000000u) == 0x90000000u && (w2 & 0x1Fu) == adrp->rd) {
                        break;
                    }
                }
            }
        };

        std::vector<std::vector<std::vector<uintptr_t>>> threadHits(
            numThreads,
            std::vector<std::vector<uintptr_t>>(uniqueVas.size())
        );
        if (numThreads <= 1u) {
            scanChunk(0u, n, threadHits[0]);
        } else {
            std::vector<std::thread> threads;
            threads.reserve(numThreads - 1u);
            for (size_t t = 1u; t < numThreads; ++t) {
                size_t const cStart = (n * t) / numThreads;
                size_t const cEnd   = (n * (t + 1u)) / numThreads;
                threads.emplace_back([&, t, cStart, cEnd]() { scanChunk(cStart, cEnd, threadHits[t]); });
            }
            scanChunk(0u, n / numThreads, threadHits[0]);
            for (auto& th : threads) th.join();
        }

        for (size_t vaIdx = 0; vaIdx < uniqueVas.size(); ++vaIdx) {
            auto& dst = results[uniqueVas[vaIdx]];
            for (size_t t = 0; t < numThreads; ++t) {
                auto const& src = threadHits[t][vaIdx];
                dst.insert(dst.end(), src.begin(), src.end());
            }
        }
        return results;
    }

    // Single-pass batch B and BL caller scanner across .text
    [[nodiscard]] std::unordered_map<uintptr_t, std::vector<BranchCallerHit>>
    findBranchCallersBatch(std::vector<uintptr_t> const& targetVas) const {
        std::unordered_map<uintptr_t, std::vector<BranchCallerHit>> results;
        if (targetVas.empty() || textRange.start >= textRange.end) return results;

        std::vector<uintptr_t>                uniqueVas;
        std::unordered_map<uintptr_t, size_t> vaToIdx;
        std::array<uint64_t, 64>              bloom{};
        uniqueVas.reserve(targetVas.size());
        for (uintptr_t va : targetVas) {
            if (!isText(va)) continue;
            if (!results.try_emplace(va).second) continue;
            vaToIdx.emplace(va, uniqueVas.size());
            uniqueVas.push_back(va);
            uint64_t const h  = (static_cast<uint64_t>(va >> 2) * 0x9E3779B97F4A7C15ULL) >> 52;
            bloom[h >> 6]    |= (1ULL << (h & 63u));
        }
        if (uniqueVas.empty()) return results;

        auto const*  insns      = reinterpret_cast<uint32_t const*>(textRange.start);
        size_t const n          = static_cast<size_t>((textRange.end - textRange.start) / 4u);
        size_t const numThreads = (n >= 262144u) ? workerCount() : 1u;

        auto scanChunk = [&](size_t cStart, size_t cEnd, std::vector<std::vector<BranchCallerHit>>& localHits) {
            for (size_t i = cStart; i < cEnd; ++i) {
                uint32_t const w  = insns[i];
                uint32_t const op = w & 0xFC000000u;
                if (op != 0x14000000u && op != 0x94000000u) continue;
                int64_t const   imm26 = signExt(w & 0x03FFFFFFu, 26);
                uintptr_t const pc    = textRange.start + i * 4u;
                uintptr_t const dest  = static_cast<uintptr_t>(static_cast<int64_t>(pc) + (imm26 << 2));
                uint64_t const  h     = (static_cast<uint64_t>(dest >> 2) * 0x9E3779B97F4A7C15ULL) >> 52;
                if ((bloom[h >> 6] & (1ULL << (h & 63u))) == 0) continue;
                auto it = vaToIdx.find(dest);
                if (it != vaToIdx.end()) {
                    localHits[it->second].push_back(BranchCallerHit{pc, op == 0x94000000u});
                }
            }
        };

        std::vector<std::vector<std::vector<BranchCallerHit>>> threadHits(
            numThreads,
            std::vector<std::vector<BranchCallerHit>>(uniqueVas.size())
        );
        if (numThreads <= 1u) {
            scanChunk(0u, n, threadHits[0]);
        } else {
            std::vector<std::thread> threads;
            threads.reserve(numThreads - 1u);
            for (size_t t = 1u; t < numThreads; ++t) {
                size_t const cStart = (n * t) / numThreads;
                size_t const cEnd   = (n * (t + 1u)) / numThreads;
                threads.emplace_back([&, t, cStart, cEnd]() { scanChunk(cStart, cEnd, threadHits[t]); });
            }
            scanChunk(0u, n / numThreads, threadHits[0]);
            for (auto& th : threads) th.join();
        }

        for (size_t vaIdx = 0; vaIdx < uniqueVas.size(); ++vaIdx) {
            auto& dst = results[uniqueVas[vaIdx]];
            for (size_t t = 0; t < numThreads; ++t) {
                auto const& src = threadHits[t][vaIdx];
                dst.insert(dst.end(), src.begin(), src.end());
            }
        }
        return results;
    }

    // Resolves all Itanium RTTI vtables (offset_to_top <= 0) using strict slot validation.
    [[nodiscard]] std::vector<VtableCandidate> resolveAllVtables(
        std::string_view        ztsName,
        RodataExactCache const* exactCache        = nullptr,
        bool                    allowTailFallback = true
    ) const {
        std::vector<VtableCandidate> result;
        std::set<uintptr_t>          seenVt;
        std::vector<uintptr_t>       ztsHits;
        if (exactCache) {
            if (auto it = exactCache->find(ztsName); it != exactCache->end()) {
                ztsHits = it->second;
            } else {
                ztsHits = findRodataCstrExact(ztsName);
            }
        } else {
            ztsHits = findRodataCstrExact(ztsName);
        }
        if (ztsHits.empty() && allowTailFallback) {
            ztsHits = findRodataCstrTail(ztsName);
        }

        for (uintptr_t ztsVa : ztsHits) {
            for (uintptr_t ref : findRelroRefs(ztsVa)) {
                if (ref < relroRange.start + 8u) continue;
                uintptr_t const ztiVa = ref - 8u;
                uint64_t const  vptr  = readRelroU64(ztiVa);
                if (vptr == 0 || isText(static_cast<uintptr_t>(vptr)) || isRodata(static_cast<uintptr_t>(vptr))) {
                    continue;
                }
                for (uintptr_t r2 : findRelroRefs(ztiVa)) {
                    if (r2 < relroRange.start + 8u || r2 + 16u > relroRange.end) continue;
                    int64_t const   offToTop = readRelroI64(r2 - 8u);
                    uintptr_t const firstFn  = static_cast<uintptr_t>(readRelroU64(r2 + 8u));
                    if (offToTop <= 0 && isVtableSlotStrict(firstFn)) {
                        uintptr_t const vtVa = r2 + 8u;
                        if (!seenVt.insert(vtVa).second) continue;
                        VtableCandidate cand;
                        cand.zts      = ztsVa;
                        cand.zti      = ztiVa;
                        cand.offToTop = offToTop;
                        cand.vtable   = vtVa;
                        uintptr_t cur = vtVa;
                        while (cur + 8u <= relroRange.end && cand.slots.size() < 2048u) {
                            uintptr_t const fn = static_cast<uintptr_t>(readRelroU64(cur));
                            if (!isVtableSlotStrict(fn)) break;
                            cand.slots.push_back(fn);
                            cur += 8u;
                        }
                        result.push_back(std::move(cand));
                    }
                }
            }
        }
        std::sort(result.begin(), result.end(), [](VtableCandidate const& a, VtableCandidate const& b) {
            return a.vtable < b.vtable;
        });
        return result;
    }

    // Resolves primary Itanium RTTI vtable (offset_to_top == 0) using strict slot validation.
    [[nodiscard]] std::vector<VtableCandidate> resolvePrimaryVtable(
        std::string_view        ztsName,
        RodataExactCache const* exactCache        = nullptr,
        bool                    allowTailFallback = true
    ) const {
        auto all = resolveAllVtables(ztsName, exactCache, allowTailFallback);
        all.erase(
            std::remove_if(all.begin(), all.end(), [](VtableCandidate const& c) { return c.offToTop != 0; }),
            all.end()
        );
        return all;
    }

    [[nodiscard]] std::vector<uintptr_t>
    findZtisExact(std::string_view ztsName, RodataExactCache const* exactCache = nullptr) const {
        std::vector<uintptr_t> ztis;
        std::vector<uintptr_t> ztsHits;
        if (exactCache) {
            if (auto it = exactCache->find(ztsName); it != exactCache->end()) {
                ztsHits = it->second;
            } else {
                ztsHits = findRodataCstrExact(ztsName);
            }
        } else {
            ztsHits = findRodataCstrExact(ztsName);
        }
        for (uintptr_t ztsVa : ztsHits) {
            for (uintptr_t ref : findRelroRefs(ztsVa)) {
                if (ref < relroRange.start + 8u) continue;
                uintptr_t const ztiVa = ref - 8u;
                uint64_t const  vptr  = readRelroU64(ztiVa);
                if (vptr == 0 || isText(static_cast<uintptr_t>(vptr)) || isRodata(static_cast<uintptr_t>(vptr))) {
                    continue;
                }
                ztis.push_back(ztiVa);
            }
        }
        std::sort(ztis.begin(), ztis.end());
        ztis.erase(std::unique(ztis.begin(), ztis.end()), ztis.end());
        return ztis;
    }

    // Resolves the first matching ZTS candidate among alternates.
    [[nodiscard]] std::pair<std::string, std::optional<VtableCandidate>> resolvePrimaryFromAlternates(
        std::initializer_list<char const*> ztsCandidates,
        RodataExactCache const*            exactCache = nullptr
    ) const {
        for (char const* zts : ztsCandidates) {
            auto cands = resolvePrimaryVtable(zts, exactCache, false);
            if (cands.size() == 1u) {
                return {std::string(zts), std::move(cands[0])};
            }
        }
        for (char const* zts : ztsCandidates) {
            auto cands = resolvePrimaryVtable(zts, exactCache, true);
            if (cands.size() == 1u) {
                return {std::string(zts), std::move(cands[0])};
            }
        }
        return {{}, std::nullopt};
    }
};

void addRangeExcluding(std::vector<AddrRange>& out, uintptr_t start, uintptr_t end, AddrRange excl) {
    if (start >= end) return;
    if (excl.start == 0 || excl.end <= start || excl.start >= end) {
        out.push_back({start, end});
        return;
    }
    if (excl.start > start) out.push_back({start, excl.start});
    if (excl.end < end) out.push_back({excl.end, end});
}

[[nodiscard]] std::string formatHexBytes(uint8_t const* data, size_t count) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string           out;
    out.reserve(count * 2u);
    for (size_t i = 0; i < count; ++i) {
        uint8_t const b = data[i];
        out.push_back(kHex[(b >> 4) & 0xFu]);
        out.push_back(kHex[b & 0xFu]);
    }
    return out;
}

[[nodiscard]] std::string parseGnuBuildIdFromNoteBytes(uint8_t const* noteBase, size_t noteSize) {
    size_t cur = 0;
    while (cur + 12u <= noteSize) {
        uint32_t namesz = 0;
        uint32_t descsz = 0;
        uint32_t ntype  = 0;
        std::memcpy(&namesz, noteBase + cur + 0u, 4);
        std::memcpy(&descsz, noteBase + cur + 4u, 4);
        std::memcpy(&ntype, noteBase + cur + 8u, 4);
        size_t const nameStart = cur + 12u;
        size_t const namePad   = (static_cast<size_t>(namesz) + 3u) & ~size_t{3u};
        size_t const descStart = nameStart + namePad;
        size_t const descEnd   = descStart + static_cast<size_t>(descsz);
        if (descStart < nameStart || descEnd < descStart || descEnd > noteSize) break;
        if (ntype == 3u && namesz >= 3u && std::memcmp(noteBase + nameStart, "GNU", 3u) == 0) {
            return formatHexBytes(noteBase + descStart, static_cast<size_t>(descsz));
        }
        size_t const descPad = (static_cast<size_t>(descsz) + 3u) & ~size_t{3u};
        size_t const nextCur = descStart + descPad;
        if (nextCur <= cur) break;
        cur = nextCur;
    }
    return {};
}

// -----------------------------------------------------------------------------
// ELF Loading: Live Android (dl_iterate_phdr) vs Offline File Loader
// -----------------------------------------------------------------------------

#ifndef PLAYBACK_OFFLINE_ELF_LOADER

std::string_view baseName(char const* path) noexcept {
    if (!path) return {};
    std::string_view sv(path);
    auto const       pos = sv.find_last_of('/');
    return (pos == std::string_view::npos) ? sv : sv.substr(pos + 1);
}

int phdrCallback(struct dl_phdr_info* info, size_t, void* data) {
    auto* img = static_cast<RuntimeImage*>(data);
    if (!info || !info->dlpi_name || !info->dlpi_phdr) return 0;

    if (baseName(info->dlpi_name) != "libminecraftpe.so") {
        return 0;
    }

    uintptr_t const bias = static_cast<uintptr_t>(info->dlpi_addr);
    img->found           = true;
    img->path            = info->dlpi_name;
    img->loadBias        = bias;

    std::vector<AddrRange> mappedLoads;
    std::vector<AddrRange> rOnlyLoads;
    std::vector<AddrRange> rxLoads;
    std::vector<AddrRange> rwLoads;
    std::vector<AddrRange> noteRanges;
    uintptr_t              dynAddr     = 0;
    size_t                 dynSize     = 0;
    uint64_t               minVaddr    = UINT64_MAX;
    uint64_t               maxVaddrEnd = 0;

    for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
        auto const&     ph = info->dlpi_phdr[i];
        uintptr_t const st = bias + static_cast<uintptr_t>(ph.p_vaddr);
        uintptr_t const en = st + static_cast<uintptr_t>(ph.p_memsz);
        if (ph.p_type == PT_LOAD && ph.p_memsz > 0) {
            uint64_t const lo = static_cast<uint64_t>(ph.p_vaddr) & ~uint64_t{0xFFFu};
            uint64_t const hi =
                (static_cast<uint64_t>(ph.p_vaddr) + static_cast<uint64_t>(ph.p_memsz) + 0xFFFu) & ~uint64_t{0xFFFu};
            if (lo < minVaddr) minVaddr = lo;
            if (hi > maxVaddrEnd) maxVaddrEnd = hi;
            mappedLoads.push_back({st, en});

            bool const r = (ph.p_flags & PF_R) != 0;
            bool const w = (ph.p_flags & PF_W) != 0;
            bool const x = (ph.p_flags & PF_X) != 0;
            if (x) img->allExecRanges.push_back({st, en});
            if (r && x && !w) {
                rxLoads.push_back({st, en});
            } else if (r && !w && !x) {
                rOnlyLoads.push_back({st, en});
            } else if (r && w) {
                rwLoads.push_back({st, en});
            }
        } else if (ph.p_type == PT_GNU_EH_FRAME && ph.p_memsz > 0) {
            img->ehHdrRange = {st, en};
        } else if (ph.p_type == PT_GNU_RELRO && ph.p_memsz > 0) {
            img->relroRange = {st, en};
        } else if (ph.p_type == PT_DYNAMIC && ph.p_memsz > 0) {
            dynAddr = st;
            dynSize = static_cast<size_t>(ph.p_memsz);
        } else if (ph.p_type == PT_NOTE && ph.p_memsz > 0) {
            noteRanges.push_back({st, en});
        }
    }

    if (minVaddr != UINT64_MAX && maxVaddrEnd > minVaddr) {
        img->imageSize = static_cast<size_t>(maxVaddrEnd - minVaddr);
    }

    for (auto const& nr : noteRanges) {
        bool inMapped = false;
        for (auto const& ml : mappedLoads) {
            if (nr.start >= ml.start && nr.end <= ml.end) {
                inMapped = true;
                break;
            }
        }
        if (!inMapped) continue;
        std::string bid = parseGnuBuildIdFromNoteBytes(
            reinterpret_cast<uint8_t const*>(nr.start),
            static_cast<size_t>(nr.end - nr.start)
        );
        if (!bid.empty()) {
            img->buildIdHex = std::move(bid);
            break;
        }
    }

    if (dynAddr != 0 && dynSize >= sizeof(ElfW(Dyn))) {
        uintptr_t    strtabRaw = 0;
        size_t       strsz     = 0;
        uintptr_t    symtabRaw = 0;
        uintptr_t    jmprelRaw = 0;
        size_t       pltrelsz  = 0;
        auto const*  dyn       = reinterpret_cast<ElfW(Dyn) const*>(dynAddr);
        size_t const nDyn      = dynSize / sizeof(ElfW(Dyn));
        for (size_t i = 0; i < nDyn; ++i) {
            if (dyn[i].d_tag == DT_NULL) break;
            if (dyn[i].d_tag == DT_STRTAB) strtabRaw = static_cast<uintptr_t>(dyn[i].d_un.d_ptr);
            if (dyn[i].d_tag == DT_STRSZ) strsz = static_cast<size_t>(dyn[i].d_un.d_val);
            if (dyn[i].d_tag == DT_SYMTAB) symtabRaw = static_cast<uintptr_t>(dyn[i].d_un.d_ptr);
            if (dyn[i].d_tag == DT_JMPREL) jmprelRaw = static_cast<uintptr_t>(dyn[i].d_un.d_ptr);
            if (dyn[i].d_tag == DT_PLTRELSZ) pltrelsz = static_cast<size_t>(dyn[i].d_un.d_val);
        }
        if (strtabRaw != 0 && strsz > 0) {
            uintptr_t strAddr = strtabRaw;
            if (strAddr < bias) strAddr = bias + strtabRaw;
            img->dynstrRange = {strAddr, strAddr + strsz};
        }
        if (symtabRaw != 0) {
            uintptr_t symAddr = symtabRaw;
            if (symAddr < bias) symAddr = bias + symtabRaw;
            img->dynsymAddr = symAddr;
        }
        if (jmprelRaw != 0 && pltrelsz > 0) {
            uintptr_t jmpAddr = jmprelRaw;
            if (jmpAddr < bias) jmpAddr = bias + jmprelRaw;
            img->jmprelRange = {jmpAddr, jmpAddr + pltrelsz};
        }
    }

    for (auto const& seg : rxLoads) {
        if ((seg.end - seg.start) > (img->rxMain.end - img->rxMain.start)) {
            img->rxMain = seg;
        }
    }

    img->rwRanges = rwLoads;

    if (img->relroRange.start == 0) {
        for (auto const& seg : rwLoads) {
            if ((seg.end - seg.start) > (img->relroRange.end - img->relroRange.start)) {
                img->relroRange = seg;
            }
        }
    }

    for (auto const& seg : rOnlyLoads) {
        addRangeExcluding(img->roRanges, seg.start, seg.end, img->dynstrRange);
    }
    if (img->ehHdrRange.start > img->rxMain.start && img->ehHdrRange.start < img->rxMain.end) {
        addRangeExcluding(img->roRanges, img->rxMain.start, img->ehHdrRange.start, img->dynstrRange);
    }

    auto resolveExtSym = [](char const* name) -> uintptr_t {
        if (void* sym = ::dlsym(RTLD_DEFAULT, name)) {
            return reinterpret_cast<uintptr_t>(sym);
        }
        for (char const* lib : {"libc++_shared.so", "libminecraftpe.so"}) {
            if (void* h = ::dlopen(lib, RTLD_NOLOAD | RTLD_NOW)) {
                void* sym = ::dlsym(h, name);
                ::dlclose(h);
                if (sym) return reinterpret_cast<uintptr_t>(sym);
            }
        }
        return 0;
    };
    img->cxaPureVirtual          = resolveExtSym("__cxa_pure_virtual");
    img->cxaDeletedVirtual       = resolveExtSym("__cxa_deleted_virtual");
    constexpr uintptr_t kTagMask = 0x00FFFFFFFFFFFFFFULL;
    img->jsonIsBoolVa            = resolveExtSym("_ZNK4Json5Value6isBoolEv") & kTagMask;
    img->jsonCtorBoolVa          = resolveExtSym("_ZN4Json5ValueC1Eb") & kTagMask;
    img->jsonIsStringVa          = resolveExtSym("_ZNK4Json5Value8isStringEv") & kTagMask;
    img->jsonAsStringVa =
        resolveExtSym("_ZNK4Json5Value8asStringERKNSt6__ndk112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEE")
        & kTagMask;

    return 0;
}

#else // PLAYBACK_OFFLINE_ELF_LOADER

struct MappedElfImage {
    std::vector<uint8_t> storage;
    uint8_t*             ptr  = nullptr;
    size_t               size = 0;

    bool allocateAligned(size_t spanSize) {
        storage.assign(spanSize + 65536u, 0u);
        uintptr_t const raw = reinterpret_cast<uintptr_t>(storage.data());
        uintptr_t const aln = (raw + 65535u) & ~uintptr_t{65535u};
        ptr                 = reinterpret_cast<uint8_t*>(aln);
        size                = spanSize;
        return ptr != nullptr;
    }
};

bool readSleb128(uint8_t const*& p, uint8_t const* end, int64_t& outVal) noexcept {
    uint64_t result = 0;
    unsigned shift  = 0;
    uint8_t  byte   = 0;
    do {
        if (p >= end || shift >= 64u) return false;
        byte    = *p++;
        result |= static_cast<uint64_t>(byte & 0x7Fu) << shift;
        shift  += 7u;
    } while ((byte & 0x80u) != 0);
    if (shift < 64u && (byte & 0x40u) != 0) {
        result |= (~0ULL << shift);
    }
    outVal = static_cast<int64_t>(result);
    return true;
}

bool loadOfflineElf64(std::string const& elfPath, MappedElfImage& mapped, RuntimeImage& img, std::string& errOut) {
    std::ifstream f(elfPath, std::ios::binary | std::ios::ate);
    if (!f) {
        errOut = "failed to open ELF file: " + elfPath;
        return false;
    }
    std::streamoff const fileSizeOff = f.tellg();
    if (fileSizeOff < static_cast<std::streamoff>(sizeof(Elf64_Ehdr))) {
        errOut = "ELF file too small: " + elfPath;
        return false;
    }
    uint64_t const fileSize = static_cast<uint64_t>(fileSizeOff);
    f.seekg(0, std::ios::beg);

    Elf64_Ehdr ehdr{};
    f.read(reinterpret_cast<char*>(&ehdr), sizeof(ehdr));
    if (!f) {
        errOut = "failed to read ELF header";
        return false;
    }
    if (ehdr.e_ident[0] != 0x7Fu || ehdr.e_ident[1] != 'E' || ehdr.e_ident[2] != 'L' || ehdr.e_ident[3] != 'F') {
        errOut = "invalid ELF magic";
        return false;
    }
    if (ehdr.e_ident[4] != 2u || ehdr.e_ident[5] != 1u) {
        errOut = "not little-endian ELF64";
        return false;
    }
    if (ehdr.e_machine != 183u) {
        errOut = "not ARM64 (EM_AARCH64) ELF";
        return false;
    }
    if (ehdr.e_phnum == 0 || ehdr.e_phentsize != sizeof(Elf64_Phdr)) {
        errOut = "invalid ELF program header table";
        return false;
    }
    uint64_t const phTableSize = static_cast<uint64_t>(ehdr.e_phnum) * sizeof(Elf64_Phdr);
    if (ehdr.e_phoff > fileSize || phTableSize > fileSize - ehdr.e_phoff) {
        errOut = "program headers out of file bounds";
        return false;
    }

    std::vector<Elf64_Phdr> phdrs(ehdr.e_phnum);
    f.seekg(static_cast<std::streamoff>(ehdr.e_phoff), std::ios::beg);
    f.read(reinterpret_cast<char*>(phdrs.data()), static_cast<std::streamsize>(phTableSize));
    if (!f) {
        errOut = "failed to read program headers";
        return false;
    }

    uint64_t minVaddr    = UINT64_MAX;
    uint64_t maxVaddrEnd = 0;
    for (auto const& ph : phdrs) {
        if (ph.p_type == PT_LOAD && ph.p_memsz > 0) {
            uint64_t const lo = ph.p_vaddr & ~uint64_t{0xFFFu};
            uint64_t const hi = (ph.p_vaddr + ph.p_memsz + 0xFFFu) & ~uint64_t{0xFFFu};
            if (lo < minVaddr) minVaddr = lo;
            if (hi > maxVaddrEnd) maxVaddrEnd = hi;
        }
    }
    if (minVaddr == UINT64_MAX || maxVaddrEnd <= minVaddr) {
        errOut = "no loadable PT_LOAD segments";
        return false;
    }

    uint64_t const spanSizeU64 = maxVaddrEnd - minVaddr;
    if (spanSizeU64 > (2ULL << 30)) {
        errOut = "ELF virtual memory span exceeds 2 GiB";
        return false;
    }
    size_t const spanSize = static_cast<size_t>(spanSizeU64);
    if (!mapped.allocateAligned(spanSize)) {
        errOut = "failed to allocate memory buffer for ELF image";
        return false;
    }

    for (auto const& ph : phdrs) {
        if (ph.p_type != PT_LOAD || ph.p_filesz == 0) continue;
        if (ph.p_offset > fileSize || ph.p_filesz > fileSize - ph.p_offset) {
            errOut = "PT_LOAD segment out of file bounds";
            return false;
        }
        uint64_t const relOff = ph.p_vaddr - minVaddr;
        if (relOff > spanSizeU64 || ph.p_filesz > spanSizeU64 - relOff) {
            errOut = "PT_LOAD segment out of mapped span";
            return false;
        }
        f.seekg(static_cast<std::streamoff>(ph.p_offset), std::ios::beg);
        f.read(reinterpret_cast<char*>(mapped.ptr + relOff), static_cast<std::streamsize>(ph.p_filesz));
        if (!f) {
            errOut = "failed to read PT_LOAD segment bytes";
            return false;
        }
    }

    uintptr_t const bias = reinterpret_cast<uintptr_t>(mapped.ptr) - static_cast<uintptr_t>(minVaddr);

    auto vaddrToPtr = [&](uint64_t vaddr, size_t nBytes) noexcept -> uint8_t* {
        if (vaddr < minVaddr) return nullptr;
        uint64_t const rel = vaddr - minVaddr;
        if (rel > spanSizeU64 || nBytes > spanSizeU64 - rel) return nullptr;
        return mapped.ptr + rel;
    };

    img.found     = true;
    img.path      = elfPath;
    img.loadBias  = bias;
    img.imageSize = spanSize;

    std::vector<AddrRange> rOnlyLoads;
    std::vector<AddrRange> rxLoads;
    std::vector<AddrRange> rwLoads;
    uint64_t               dynVaddr = 0;
    size_t                 dynSize  = 0;

    for (auto const& ph : phdrs) {
        uintptr_t const st = bias + static_cast<uintptr_t>(ph.p_vaddr);
        uintptr_t const en = st + static_cast<uintptr_t>(ph.p_memsz);
        if (ph.p_type == PT_LOAD && ph.p_memsz > 0) {
            bool const r = (ph.p_flags & PF_R) != 0;
            bool const w = (ph.p_flags & PF_W) != 0;
            bool const x = (ph.p_flags & PF_X) != 0;
            if (x) img.allExecRanges.push_back({st, en});
            if (r && x && !w) {
                rxLoads.push_back({st, en});
            } else if (r && !w && !x) {
                rOnlyLoads.push_back({st, en});
            } else if (r && w) {
                rwLoads.push_back({st, en});
            }
        } else if (ph.p_type == PT_GNU_EH_FRAME && ph.p_memsz > 0) {
            img.ehHdrRange = {st, en};
        } else if (ph.p_type == PT_GNU_RELRO && ph.p_memsz > 0) {
            img.relroRange = {st, en};
        } else if (ph.p_type == PT_DYNAMIC && ph.p_memsz > 0) {
            dynVaddr = ph.p_vaddr;
            dynSize  = static_cast<size_t>(ph.p_memsz);
        } else if (ph.p_type == PT_NOTE && ph.p_filesz >= 12u && img.buildIdHex.empty()) {
            uint8_t const* notePtr = vaddrToPtr(ph.p_vaddr, static_cast<size_t>(ph.p_filesz));
            if (notePtr != nullptr) {
                img.buildIdHex = parseGnuBuildIdFromNoteBytes(notePtr, static_cast<size_t>(ph.p_filesz));
            } else if (ph.p_offset <= fileSize && ph.p_filesz <= fileSize - ph.p_offset && ph.p_filesz <= 65536u) {
                std::vector<uint8_t> noteBuf(static_cast<size_t>(ph.p_filesz));
                f.seekg(static_cast<std::streamoff>(ph.p_offset), std::ios::beg);
                f.read(reinterpret_cast<char*>(noteBuf.data()), static_cast<std::streamsize>(ph.p_filesz));
                if (f) {
                    img.buildIdHex = parseGnuBuildIdFromNoteBytes(noteBuf.data(), noteBuf.size());
                }
            }
        }
    }

    uint64_t strtabVaddr      = 0;
    size_t   strsz            = 0;
    uint64_t symtabVaddr      = 0;
    size_t   syment           = sizeof(Elf64_Sym);
    uint64_t relaVaddr        = 0;
    size_t   relasz           = 0;
    size_t   relaent          = sizeof(Elf64_Rela);
    uint64_t jmprelVaddr      = 0;
    size_t   pltrelsz         = 0;
    uint64_t relrVaddr        = 0;
    size_t   relrsz           = 0;
    size_t   relrent          = sizeof(uint64_t);
    uint64_t androidRelaVaddr = 0;
    size_t   androidRelasz    = 0;

    if (dynVaddr != 0 && dynSize >= sizeof(Elf64_Dyn)) {
        if (auto const* dynPtr = vaddrToPtr(dynVaddr, dynSize)) {
            size_t const nDyn = dynSize / sizeof(Elf64_Dyn);
            for (size_t i = 0; i < nDyn; ++i) {
                Elf64_Dyn d{};
                std::memcpy(&d, dynPtr + i * sizeof(Elf64_Dyn), sizeof(d));
                if (d.d_tag == DT_NULL) break;
                switch (d.d_tag) {
                case DT_STRTAB:
                    strtabVaddr = d.d_un.d_ptr;
                    break;
                case DT_STRSZ:
                    strsz = static_cast<size_t>(d.d_un.d_val);
                    break;
                case DT_SYMTAB:
                    symtabVaddr = d.d_un.d_ptr;
                    break;
                case DT_SYMENT:
                    if (d.d_un.d_val >= sizeof(Elf64_Sym)) syment = static_cast<size_t>(d.d_un.d_val);
                    break;
                case DT_RELA:
                    relaVaddr = d.d_un.d_ptr;
                    break;
                case DT_RELASZ:
                    relasz = static_cast<size_t>(d.d_un.d_val);
                    break;
                case DT_RELAENT:
                    if (d.d_un.d_val >= sizeof(Elf64_Rela)) relaent = static_cast<size_t>(d.d_un.d_val);
                    break;
                case DT_JMPREL:
                    jmprelVaddr = d.d_un.d_ptr;
                    break;
                case DT_PLTRELSZ:
                    pltrelsz = static_cast<size_t>(d.d_un.d_val);
                    break;
                case DT_RELR:
                    relrVaddr = d.d_un.d_ptr;
                    break;
                case DT_RELRSZ:
                    relrsz = static_cast<size_t>(d.d_un.d_val);
                    break;
                case DT_RELRENT:
                    if (d.d_un.d_val >= sizeof(uint64_t)) relrent = static_cast<size_t>(d.d_un.d_val);
                    break;
                case DT_ANDROID_RELA:
                    androidRelaVaddr = d.d_un.d_ptr;
                    break;
                case DT_ANDROID_RELASZ:
                    androidRelasz = static_cast<size_t>(d.d_un.d_val);
                    break;
                default:
                    break;
                }
            }
        }
    }

    if (strtabVaddr != 0 && strsz > 0) {
        if (auto const* strPtr = vaddrToPtr(strtabVaddr, strsz)) {
            uintptr_t const strAddr = reinterpret_cast<uintptr_t>(strPtr);
            img.dynstrRange         = {strAddr, strAddr + strsz};
        }
    }
    if (symtabVaddr != 0) {
        if (auto const* symPtr = vaddrToPtr(symtabVaddr, syment)) {
            img.dynsymAddr = reinterpret_cast<uintptr_t>(symPtr);
        }
    }
    if (jmprelVaddr != 0 && pltrelsz > 0) {
        if (auto const* jmpPtr = vaddrToPtr(jmprelVaddr, pltrelsz)) {
            uintptr_t const jmpAddr = reinterpret_cast<uintptr_t>(jmpPtr);
            img.jmprelRange         = {jmpAddr, jmpAddr + pltrelsz};
        }
    }

    for (auto const& seg : rxLoads) {
        if ((seg.end - seg.start) > (img.rxMain.end - img.rxMain.start)) {
            img.rxMain = seg;
        }
    }
    img.rwRanges = rwLoads;
    if (img.relroRange.start == 0) {
        for (auto const& seg : rwLoads) {
            if ((seg.end - seg.start) > (img.relroRange.end - img.relroRange.start)) {
                img.relroRange = seg;
            }
        }
    }
    for (auto const& seg : rOnlyLoads) {
        addRangeExcluding(img.roRanges, seg.start, seg.end, img.dynstrRange);
    }
    if (img.ehHdrRange.start > img.rxMain.start && img.ehHdrRange.start < img.rxMain.end) {
        addRangeExcluding(img.roRanges, img.rxMain.start, img.ehHdrRange.start, img.dynstrRange);
    }

    // Synthetic external address ranges outside the mapped ELF span:
    // - extExec: pure virtual stubs and external function jump slots
    // - extData: external type_info vptrs (non-executable)
    uintptr_t const bufEnd      = reinterpret_cast<uintptr_t>(mapped.ptr) + mapped.size;
    uintptr_t const extExecBase = (bufEnd + 0x100000ULL) & ~uintptr_t{0xFFFFu};
    uintptr_t const extExecEnd  = extExecBase + 0x10000000ULL;
    uintptr_t const extDataBase = extExecEnd + 0x100000ULL;

    img.cxaPureVirtual    = extExecBase + 0x10u;
    img.cxaDeletedVirtual = extExecBase + 0x20u;
    img.allExecRanges.push_back({extExecBase, extExecEnd});

    auto applyRela = [&](uint64_t rOffset, uint64_t rInfo, int64_t rAddend) {
        uint8_t* dst = vaddrToPtr(rOffset, sizeof(uint64_t));
        if (!dst) return;

        uint32_t const rType  = static_cast<uint32_t>(rInfo & 0xFFFFFFFFULL);
        uint32_t const symIdx = static_cast<uint32_t>(rInfo >> 32);

        if (rType == R_AARCH64_RELATIVE) {
            uint64_t const val = static_cast<uint64_t>(static_cast<int64_t>(bias) + rAddend);
            std::memcpy(dst, &val, sizeof(val));
            return;
        }

        if (rType == R_AARCH64_ABS64 || rType == R_AARCH64_GLOB_DAT || rType == R_AARCH64_JUMP_SLOT) {
            uint64_t resolved = 0;
            if (symtabVaddr != 0) {
                uint64_t const symOff = static_cast<uint64_t>(symIdx) * static_cast<uint64_t>(syment);
                if (auto const* symPtr = vaddrToPtr(symtabVaddr + symOff, sizeof(Elf64_Sym))) {
                    Elf64_Sym sym{};
                    std::memcpy(&sym, symPtr, sizeof(sym));

                    std::string_view symName;
                    if (img.dynstrRange.start != 0 && img.dynstrRange.start + sym.st_name < img.dynstrRange.end) {
                        auto const*  p = reinterpret_cast<char const*>(img.dynstrRange.start + sym.st_name);
                        size_t const avail =
                            static_cast<size_t>(img.dynstrRange.end - (img.dynstrRange.start + sym.st_name));
                        size_t len = 0;
                        while (len < avail && p[len] != '\0') ++len;
                        symName = std::string_view(p, len);
                    }

                    if (symName == "__cxa_pure_virtual") {
                        resolved = static_cast<uint64_t>(static_cast<int64_t>(img.cxaPureVirtual) + rAddend);
                    } else if (symName == "__cxa_deleted_virtual") {
                        resolved = static_cast<uint64_t>(static_cast<int64_t>(img.cxaDeletedVirtual) + rAddend);
                    } else if (sym.st_shndx != SHN_UNDEF) {
                        uint64_t const symBase =
                            (sym.st_shndx == SHN_ABS) ? sym.st_value : (static_cast<uint64_t>(bias) + sym.st_value);
                        resolved = static_cast<uint64_t>(static_cast<int64_t>(symBase) + rAddend);
                    } else {
                        uint8_t const symType = static_cast<uint8_t>(sym.st_info & 0xFu);
                        if (rType == R_AARCH64_JUMP_SLOT || symType == STT_FUNC || symType == STT_GNU_IFUNC) {
                            uintptr_t const slotVa =
                                extExecBase + 0x100u + static_cast<uintptr_t>(symIdx & 0xFFFFFFu) * 0x10u;
                            resolved = static_cast<uint64_t>(static_cast<int64_t>(slotVa) + rAddend);
                        } else {
                            uintptr_t const slotVa = extDataBase + 0x100u + static_cast<uintptr_t>(symIdx) * 0x100u;
                            resolved               = static_cast<uint64_t>(static_cast<int64_t>(slotVa) + rAddend);
                        }
                    }
                }
            }
            std::memcpy(dst, &resolved, sizeof(resolved));
        }
    };

    if (relaVaddr != 0 && relasz > 0) {
        if (auto const* relaBytes = vaddrToPtr(relaVaddr, relasz)) {
            size_t const nRel = relasz / relaent;
            for (size_t i = 0; i < nRel; ++i) {
                Elf64_Rela r{};
                std::memcpy(&r, relaBytes + i * relaent, sizeof(r));
                applyRela(r.r_offset, r.r_info, r.r_addend);
            }
        }
    }

    if (jmprelVaddr != 0 && pltrelsz > 0) {
        if (auto const* jmpBytes = vaddrToPtr(jmprelVaddr, pltrelsz)) {
            size_t const nRel = pltrelsz / sizeof(Elf64_Rela);
            for (size_t i = 0; i < nRel; ++i) {
                Elf64_Rela r{};
                std::memcpy(&r, jmpBytes + i * sizeof(Elf64_Rela), sizeof(r));
                applyRela(r.r_offset, r.r_info, r.r_addend);
            }
        }
    }

    if (relrVaddr != 0 && relrsz > 0) {
        if (auto const* relrBytes = vaddrToPtr(relrVaddr, relrsz)) {
            size_t const nRelr = relrsz / relrent;
            uint64_t     where = 0;
            for (size_t i = 0; i < nRelr; ++i) {
                uint64_t entry = 0;
                std::memcpy(&entry, relrBytes + i * relrent, sizeof(entry));
                if ((entry & 1ULL) == 0ULL) {
                    where = entry;
                    if (uint8_t* dst = vaddrToPtr(where, sizeof(uint64_t))) {
                        uint64_t val = 0;
                        std::memcpy(&val, dst, sizeof(val));
                        val += static_cast<uint64_t>(bias);
                        std::memcpy(dst, &val, sizeof(val));
                    }
                    where += sizeof(uint64_t);
                } else {
                    uint64_t const bitmap = entry >> 1;
                    for (size_t bit = 0; bit < 63u; ++bit) {
                        if ((bitmap & (1ULL << bit)) != 0ULL) {
                            if (uint8_t* dst = vaddrToPtr(where + bit * sizeof(uint64_t), sizeof(uint64_t))) {
                                uint64_t val = 0;
                                std::memcpy(&val, dst, sizeof(val));
                                val += static_cast<uint64_t>(bias);
                                std::memcpy(dst, &val, sizeof(val));
                            }
                        }
                    }
                    where += 63u * sizeof(uint64_t);
                }
            }
        }
    }

    if (androidRelaVaddr != 0 && androidRelasz > 4u) {
        if (auto const* p = vaddrToPtr(androidRelaVaddr, androidRelasz)) {
            auto const* end = p + androidRelasz;
            if (std::memcmp(p, "APS2", 4u) == 0) {
                p                 += 4u;
                int64_t numRelocs  = 0;
                int64_t rOffset    = 0;
                if (readSleb128(p, end, numRelocs) && readSleb128(p, end, rOffset)) {
                    int64_t rInfo   = 0;
                    int64_t rAddend = 0;
                    while (numRelocs > 0 && p < end) {
                        int64_t groupSize  = 0;
                        int64_t groupFlags = 0;
                        if (!readSleb128(p, end, groupSize) || !readSleb128(p, end, groupFlags)) break;
                        int64_t groupOffsetDelta = 0;
                        if ((groupFlags & 2) != 0) {
                            if (!readSleb128(p, end, groupOffsetDelta)) break;
                        }
                        if ((groupFlags & 1) != 0) {
                            if (!readSleb128(p, end, rInfo)) break;
                        }
                        if ((groupFlags & 8) != 0) {
                            if ((groupFlags & 4) != 0) {
                                int64_t delta = 0;
                                if (!readSleb128(p, end, delta)) break;
                                rAddend += delta;
                            }
                        } else {
                            rAddend = 0;
                        }
                        for (int64_t i = 0; i < groupSize; ++i) {
                            if ((groupFlags & 2) != 0) {
                                rOffset += groupOffsetDelta;
                            } else {
                                int64_t delta = 0;
                                if (!readSleb128(p, end, delta)) break;
                                rOffset += delta;
                            }
                            if ((groupFlags & 1) == 0) {
                                if (!readSleb128(p, end, rInfo)) break;
                            }
                            if ((groupFlags & 8) != 0 && (groupFlags & 4) == 0) {
                                int64_t delta = 0;
                                if (!readSleb128(p, end, delta)) break;
                                rAddend += delta;
                            }
                            applyRela(static_cast<uint64_t>(rOffset), static_cast<uint64_t>(rInfo), rAddend);
                        }
                        numRelocs -= groupSize;
                    }
                }
            }
        }
    }

    return true;
}

#endif // PLAYBACK_OFFLINE_ELF_LOADER

[[nodiscard]] std::string detectMajorLine(AndroidGameAnchors const& a) {
    // Structural classification using decoded offsets and RTTI vtable slot counts
    if (a.mcSimTimerOff >= 0xE0 || a.actorStateVectorOff >= 0x228 || a.necSlotCount >= 260 || a.lpSlotCount >= 247) {
        return "26.6x";
    }
    if (a.mcSimTimerOff == 0xD8 || (a.levelSlotCount == 413 && a.necSlotCount == 256)) {
        return "26.5x";
    }
    if (a.mcSimTimerOff == 0xD0 || a.ciOptionsOff == 0xC80 || a.levelSlotCount == 412) {
        return "26.4x";
    }
    if (a.ciOptionsOff == 0xB98 || (a.levelSlotCount == 410 && a.necSlotCount == 254)) {
        return "26.3x";
    }
    if (a.ciOptionsOff == 0xB68 || (a.levelSlotCount == 409 && a.necSlotCount == 251)) {
        return "26.2x";
    }
    if (a.ciOptionsOff == 0xB38 || (a.levelSlotCount == 408 && a.necSlotCount == 249)) {
        return "26.1x";
    }

    // Build-ID fallback for stripped/unexpected layouts
    struct BuildIdLine {
        char const* buildId;
        char const* line;
    };
    static constexpr std::array<BuildIdLine, 13> kKnownBuildIds = {
        {
         {"cccca5f512a0a69180ed81dff2670da26a82270a", "26.1x"},
         {"f07e2092cb79a8d008764bd7ecc1a70dbd3c53a1", "26.1x"},
         {"f34ca70640599fb4e638e664911eb40e97511978", "26.2x"},
         {"f63cd9d5270c274bb9422f050a3677ccdeb8b8b5", "26.2x"},
         {"2dd6f453b4cfadea91a35e498a1055601a22850a", "26.3x"},
         {"2e318db12824cadb2618754ab7c82fa96fb30659", "26.3x"},
         {"5893edc8d56c93cbdb50e0f9436320236b78c89d", "26.4x"},
         {"868e275cb295e9a275bb29d2258edc2f7dc48761", "26.4x"},
         {"afa62bd3385161f1facfe36aad58ac63998f46d2", "26.5x"},
         {"56de9eed077631e03a31f4f58eb2f0e00071d335", "26.5x"},
         {"eb291b883dfdfaff70c4999c2eabd61885ae3e15", "26.6x"},
         {"c60fa32908019eecae39ebfe7bac5755dc35cde2", "26.6x"},
         {"e96ddd68541814923c35460f8b99f27a66c51232", "26.6x"},
         }
    };
    for (auto const& entry : kKnownBuildIds) {
        if (a.buildIdHex == entry.buildId) {
            return entry.line;
        }
    }
    return "unknown";
}

[[nodiscard]] std::string jsonEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8u);
    for (char ch : s) {
        switch (ch) {
        case '\\':
            out += "\\\\";
            break;
        case '"':
            out += "\\\"";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            out.push_back(ch);
            break;
        }
    }
    return out;
}

[[nodiscard]] std::string formatRvaHex(uintptr_t va, uintptr_t bias) {
    if (va == 0 || va < bias) return "null";
    char buf[32];
    std::snprintf(buf, sizeof(buf), "\"0x%llx\"", static_cast<unsigned long long>(va - bias));
    return std::string(buf);
}

[[nodiscard]] std::string formatSignedHex(int32_t val) {
    if (val < 0) return "null";
    char buf[32];
    std::snprintf(buf, sizeof(buf), "\"0x%x\"", static_cast<unsigned int>(val));
    return std::string(buf);
}

// -----------------------------------------------------------------------------
// Anchor Resolution Pipeline
// -----------------------------------------------------------------------------

struct RprSlotInfo {
    size_t               size                   = 0;
    bool                 hasAnyIndirectBranch   = false;
    bool                 readsX2BeforeFirstCall = false;
    std::vector<int>     blrSlots;
    std::vector<int>     brSlots;
    std::vector<int32_t> x0ThisAddOffs;
};

[[nodiscard]] std::set<int> resolveBindPmfVtableSlot(
    RuntimeImage const&           img,
    std::vector<uintptr_t> const& bindVts,
    std::vector<uintptr_t> const& bindXrefs,
    size_t                        targetSlotCount
) {
    struct StackLoc {
        bool    valid = false;
        bool    isFp  = false;
        int32_t disp  = 0;
    };
    struct PageVal {
        bool      valid = false;
        uintptr_t page  = 0;
    };

    std::set<int> slots;
    for (uintptr_t adrpPc : bindXrefs) {
        auto const [fStart, fEnd] = img.funcBounds(adrpPc);
        if (!img.isText(fStart) || fEnd <= fStart || (fEnd - fStart) < 0x200u) continue;

        auto const [hdrIns, hdrCnt] = img.getInsns(adrpPc, 16u);
        if (!hdrIns || hdrCnt < 2u) continue;
        auto const ad0 = decAdrp(hdrIns[0], adrpPc);
        if (!ad0) continue;

        int vptrReg = -1;
        for (size_t k = 1u; k < hdrCnt; ++k) {
            auto const ad1 = decAddXUimm(hdrIns[k]);
            if (ad1 && ad1->rn == ad0->rd) {
                uintptr_t const candVa = ad0->page + static_cast<uintptr_t>(ad1->imm);
                if (std::find(bindVts.begin(), bindVts.end(), candVa) != bindVts.end()) {
                    vptrReg = static_cast<int>(ad1->rd);
                    break;
                }
            }
            if (auto const otherAd = decAdrp(hdrIns[k], adrpPc + k * 4u); otherAd && otherAd->rd == ad0->rd) {
                break;
            }
        }
        if (vptrReg < 0) continue;

        uintptr_t const scanStart = ((fEnd - fStart) <= 0x4000u)
                                      ? fStart
                                      : std::max(fStart, adrpPc - std::min<uintptr_t>(adrpPc - fStart, 0x800u));
        uintptr_t const scanEnd   = std::min(fEnd, adrpPc + 0x100u);
        size_t const    scanCnt   = static_cast<size_t>((scanEnd - scanStart) / 4u);
        auto const [ins, insCnt]  = img.getInsns(scanStart, scanCnt);
        if (!ins || insCnt == 0) continue;

        std::array<StackLoc, 32>  stackReg{};
        std::array<PageVal, 32>   pageReg{};
        std::array<uintptr_t, 32> qRodata{};
        stackReg[31] = StackLoc{true, false, 0};
        stackReg[29] = StackLoc{true, true, 0};

        auto pmfKey = [](bool isFp, int32_t disp) noexcept {
            return (static_cast<uint64_t>(isFp ? 1u : 0u) << 32) | static_cast<uint32_t>(disp);
        };
        std::unordered_map<uint64_t, uintptr_t> pmfStores;
        StackLoc                                objLoc{};

        for (size_t i = 0u; i < insCnt; ++i) {
            uintptr_t const pc = scanStart + i * 4u;
            uint32_t const  w  = ins[i];

            if (auto const br = decBBl(w, pc); br && br->isBl) {
                if (objLoc.valid) break;
                pageReg.fill(PageVal{});
                qRodata.fill(0);
                for (size_t r = 0u; r < 19u; ++r) {
                    stackReg[r].valid = false;
                }
                continue;
            }
            if (auto const ad = decAdrp(w, pc)) {
                pageReg[ad->rd]        = PageVal{true, ad->page};
                stackReg[ad->rd].valid = false;
                continue;
            }
            if (auto const add = decAddXUimm(w)) {
                if (add->rn == 31u || (add->rn < 31u && stackReg[add->rn].valid)) {
                    StackLoc const& base = stackReg[add->rn];
                    stackReg[add->rd]    = StackLoc{true, base.isFp, base.disp + add->imm};
                } else if (add->rd < 31u) {
                    stackReg[add->rd].valid = false;
                }
                if (add->rd < 31u) pageReg[add->rd].valid = false;
                continue;
            }
            if (auto const sub = decSubXUimm(w)) {
                if (sub->rn == 31u || (sub->rn < 31u && stackReg[sub->rn].valid)) {
                    StackLoc const& base = stackReg[sub->rn];
                    stackReg[sub->rd]    = StackLoc{true, base.isFp, base.disp - sub->imm};
                } else if (sub->rd < 31u) {
                    stackReg[sub->rd].valid = false;
                }
                if (sub->rd < 31u) pageReg[sub->rd].valid = false;
                continue;
            }
            if (auto const mv = decMovXReg(w)) {
                if (mv->dst < 31u) {
                    stackReg[mv->dst]      = (mv->src < 31u) ? stackReg[mv->src] : StackLoc{};
                    pageReg[mv->dst].valid = false;
                }
                continue;
            }
            if (auto const lq = decLdrQUimm(w)) {
                if (lq->rn < 31u && pageReg[lq->rn].valid) {
                    uintptr_t const va = pageReg[lq->rn].page + static_cast<uintptr_t>(lq->off);
                    qRodata[lq->rt]    = img.isRodata(va) ? va : 0;
                } else {
                    qRodata[lq->rt] = 0;
                }
                continue;
            }
            if (auto const sq = decStrQUimm(w) ? decStrQUimm(w) : decSturQ(w)) {
                if (qRodata[sq->rt] != 0 && stackReg[sq->rn].valid) {
                    StackLoc const& base                              = stackReg[sq->rn];
                    pmfStores[pmfKey(base.isFp, base.disp + sq->off)] = qRodata[sq->rt];
                }
                continue;
            }
            if (pc > adrpPc && !objLoc.valid) {
                if (auto const sx = decStrXUimm(w) ? decStrXUimm(w) : decSturX(w);
                    sx && static_cast<int>(sx->rt) == vptrReg && stackReg[sx->rn].valid) {
                    StackLoc const& base = stackReg[sx->rn];
                    objLoc               = StackLoc{true, base.isFp, base.disp + sx->off};
                    continue;
                }
            }
            if (auto const lx = decLdrXUimm(w)) {
                if (lx->rt < 31u) {
                    stackReg[lx->rt].valid = false;
                    pageReg[lx->rt].valid  = false;
                }
            } else if (auto const lw = decLdrWUimm(w)) {
                if (lw->rt < 31u) {
                    stackReg[lw->rt].valid = false;
                    pageReg[lw->rt].valid  = false;
                }
            } else if (auto const lb = decLdrbUimm(w)) {
                if (lb->rt < 31u) {
                    stackReg[lb->rt].valid = false;
                    pageReg[lb->rt].valid  = false;
                }
            }
        }

        if (!objLoc.valid) continue;
        auto const it = pmfStores.find(pmfKey(objLoc.isFp, objLoc.disp + 8));
        if (it == pmfStores.end()) continue;
        uintptr_t const pmfVa = it->second;
        if (!img.isReadableAddr(pmfVa, 16u)) continue;

        int64_t pmf[2] = {0, 0};
        std::memcpy(pmf, reinterpret_cast<void const*>(pmfVa), sizeof(pmf));
        if ((pmf[1] & 1) == 1 && pmf[0] >= 0 && (pmf[0] % 8) == 0) {
            size_t const slot = static_cast<size_t>(pmf[0] / 8);
            if (slot < targetSlotCount) {
                slots.insert(static_cast<int>(slot));
            }
        }
    }
    return slots;
}

[[nodiscard]] RprSlotInfo analyzeRprSlot(RuntimeImage const& img, uintptr_t fn, size_t rprSlotCount) {
    RprSlotInfo info;
    if (!img.isText(fn) || img.isPltStub(fn)) return info;
    auto const [sz, ins, cnt] = img.getFuncInsns(fn, 512u);
    info.size                 = sz;
    if (!ins || cnt == 0) return info;

    std::array<bool, 32> isThis{};
    std::array<bool, 32> isVptr{};
    std::array<int, 32>  loadedSlot{};
    isThis[0] = true;
    loadedSlot.fill(-1);
    bool seenCall = false;

    auto clearScratch = [&]() {
        for (size_t r = 0u; r < 19u; ++r) {
            isThis[r]     = false;
            isVptr[r]     = false;
            loadedSlot[r] = -1;
        }
    };

    for (size_t i = 0u; i < cnt; ++i) {
        uint32_t const  w  = ins[i];
        uintptr_t const pc = fn + i * 4u;

        if (auto const br = decBBl(w, pc); br && br->isBl) {
            seenCall = true;
            clearScratch();
            continue;
        }
        if (auto const br = decBrBlr(w)) {
            info.hasAnyIndirectBranch = true;
            int const slot            = loadedSlot[br->rn];
            if (slot >= 0 && static_cast<size_t>(slot) < rprSlotCount) {
                if (br->isBlr) {
                    info.blrSlots.push_back(slot);
                } else {
                    info.brSlots.push_back(slot);
                }
            }
            if (br->isBlr) {
                seenCall = true;
                clearScratch();
            }
            continue;
        }
        if (auto const mv = decMovXReg(w)) {
            if (!seenCall && mv->src == 2u) info.readsX2BeforeFirstCall = true;
            if (mv->dst < 31u) {
                isThis[mv->dst]     = (mv->src < 31u && isThis[mv->src]);
                isVptr[mv->dst]     = false;
                loadedSlot[mv->dst] = -1;
            }
            continue;
        }
        if (auto const ld = decLdrXUimm(w)) {
            if (!seenCall && ld->rn == 2u) info.readsX2BeforeFirstCall = true;
            if (ld->rt < 31u) {
                if (ld->off == 0 && ld->rn < 31u && isThis[ld->rn]) {
                    isVptr[ld->rt]     = true;
                    isThis[ld->rt]     = false;
                    loadedSlot[ld->rt] = -1;
                } else if (ld->rn < 31u && isVptr[ld->rn] && (ld->off % 8) == 0
                           && static_cast<size_t>(ld->off / 8) < rprSlotCount) {
                    loadedSlot[ld->rt] = ld->off / 8;
                    isVptr[ld->rt]     = false;
                    isThis[ld->rt]     = false;
                } else {
                    isThis[ld->rt]     = false;
                    isVptr[ld->rt]     = false;
                    loadedSlot[ld->rt] = -1;
                }
            }
            continue;
        }
        if (auto const add = decAddXUimm(w)) {
            if (!seenCall && add->rn == 2u) info.readsX2BeforeFirstCall = true;
            if (add->rd == 0u && add->rn < 31u && isThis[add->rn] && add->imm >= 0x40 && add->imm < 0x400) {
                if (std::find(info.x0ThisAddOffs.begin(), info.x0ThisAddOffs.end(), add->imm)
                    == info.x0ThisAddOffs.end()) {
                    info.x0ThisAddOffs.push_back(add->imm);
                }
            }
            if (add->rd < 31u) {
                isThis[add->rd]     = false;
                isVptr[add->rd]     = false;
                loadedSlot[add->rd] = -1;
            }
            continue;
        }
        if (auto const st = decStrXUimm(w)) {
            if (!seenCall && st->rt == 2u) info.readsX2BeforeFirstCall = true;
        }
    }
    return info;
}

// Returns a bitmask of GP registers (bits 0..30) overwritten by instruction `w`.
// Call instructions (`bl`/`blr`) conservatively clobber caller-saved x0..x18 and x30.
[[nodiscard]] uint32_t overwrittenGpRegMask(uint32_t w) noexcept {
    auto bit = [](uint8_t r) noexcept -> uint32_t { return (r < 31u) ? (uint32_t{1} << r) : 0u; };

    if (auto const br = decBBl(w, 0); br && br->isBl) {
        return 0x4007FFFFu;
    }
    if (auto const rbr = decBrBlr(w); rbr && rbr->isBlr) {
        return 0x4007FFFFu;
    }
    // Branches / system / barriers (bits[28:26] == 101): only `mrs Xt, sysreg` writes GP Rt.
    if ((w & 0x1C000000u) == 0x14000000u) {
        if ((w & 0xFFF00000u) == 0xD5300000u) {
            return bit(static_cast<uint8_t>(w & 0x1Fu));
        }
        return 0u;
    }
    // Data Processing -- Immediate (bits[28:26] == 100): writes Rd (Rd=31 is SP or XZR).
    if ((w & 0x1C000000u) == 0x10000000u) {
        return bit(static_cast<uint8_t>(w & 0x1Fu));
    }
    // Data Processing -- Register (bits[27:25] == 101): writes Rd except ccmp/ccmn.
    if ((w & 0x0E000000u) == 0x0A000000u) {
        if ((w & 0x1FE00800u) == 0x1A400000u) return 0u;
        return bit(static_cast<uint8_t>(w & 0x1Fu));
    }
    // Data Processing -- Scalar FP / SIMD (bits[27:25] == 111): FP/SIMD->GP moves & converts.
    if ((w & 0x0E000000u) == 0x0E000000u) {
        if ((w & 0x5F20FC00u) == 0x1E200000u && ((w >> 16) & 7u) != 7u) {
            return bit(static_cast<uint8_t>(w & 0x1Fu));
        }
        if ((w & 0xBF20FC00u) == 0x0E003C00u) {
            return bit(static_cast<uint8_t>(w & 0x1Fu));
        }
        return 0u;
    }
    // Load / Store (bit 27 == 1, bit 25 == 0).
    if ((w & 0x0A000000u) == 0x08000000u) {
        uint32_t       mask = 0u;
        uint32_t const top3 = (w >> 27) & 7u;
        bool const     isV  = (w & 0x04000000u) != 0u;
        if (top3 == 5u) {
            if (!isV && (w & 0x00400000u) != 0u) {
                mask |= bit(static_cast<uint8_t>(w & 0x1Fu));
                mask |= bit(static_cast<uint8_t>((w >> 10) & 0x1Fu));
            }
            uint32_t const mode = (w >> 23) & 3u;
            if (mode == 1u || mode == 3u) {
                mask |= bit(static_cast<uint8_t>((w >> 5) & 0x1Fu));
            }
        } else if (top3 == 3u) {
            if (!isV && ((w >> 30) & 3u) != 3u) {
                mask |= bit(static_cast<uint8_t>(w & 0x1Fu));
            }
        } else if (top3 == 7u) {
            uint32_t const size = (w >> 30) & 3u;
            uint32_t const opc  = (w >> 22) & 3u;
            if (!isV && opc != 0u && !(size == 3u && opc == 2u)) {
                mask |= bit(static_cast<uint8_t>(w & 0x1Fu));
            }
            if ((w & 0x01200000u) == 0u) {
                uint32_t const wb = (w >> 10) & 3u;
                if (wb == 1u || wb == 3u) {
                    mask |= bit(static_cast<uint8_t>((w >> 5) & 0x1Fu));
                }
            }
        } else if (top3 == 1u && (w & 0x01000000u) == 0u) {
            if ((w & 0x00400000u) != 0u) {
                mask |= bit(static_cast<uint8_t>(w & 0x1Fu));
                if ((w & 0x00200000u) != 0u) {
                    mask |= bit(static_cast<uint8_t>((w >> 10) & 0x1Fu));
                }
            } else {
                mask |= bit(static_cast<uint8_t>((w >> 16) & 0x1Fu));
            }
        }
        return mask;
    }
    return 0u;
}

// Check sources before destinations: even `ldr x8, [x8]` consumes the incoming x8.
[[nodiscard]] bool rprMayReadX8(uint32_t w) noexcept {
    uint32_t const rt = w & 31u;
    uint32_t const rn = (w >> 5) & 31u;
    uint32_t const rm = (w >> 16) & 31u;
    if ((w & 0x0A000000u) == 0x08000000u) { // Load/store
        bool const pair = (w & 0x38000000u) == 0x28000000u;
        if (rn == 8u || ((w & 0x3B200C00u) == 0x38200800u && rm == 8u)) return true;
        return !(w & 0x04400000u) && (rt == 8u || (pair && ((w >> 10) & 31u) == 8u));
    }
    if ((w & 0x0E000000u) == 0x0A000000u) { // Register arithmetic, including MOV
        return rn == 8u || rm == 8u || ((w & 0x1F000000u) == 0x1B000000u && ((w >> 10) & 31u) == 8u);
    }
    if ((w & 0x1C000000u) == 0x10000000u) { // Immediate arithmetic, ADR(P), wide moves
        if ((w & 0x1F800000u) == 0x12800000u) return (w & 0x60000000u) == 0x60000000u && rt == 8u; // MOVK
        return (w & 0x1F000000u) != 0x10000000u && rn == 8u;
    }
    if (auto const br = decBrBlr(w)) return br->rn == 8u;
    return (w & 0xFFFFF01Fu) != 0xD503201Fu && (w & 0xFFF00000u) != 0xD5300000u; // Hints / MRS
}

[[nodiscard]] bool matchesRprPackLookup(RuntimeImage const& img, uintptr_t target, bool inlined) {
    if (!img.isText(target) || img.isPltStub(target)) return false;
    auto const [size, ins, count] = img.getFuncInsns(target, 256u);
    if (!ins || !count) return false;

    // Merge possible register values at branch targets. The empty-vector exit can
    // reach the shared epilogue with x8 still live, unlike the comparison loop.
    struct State {
        uint32_t               unknown = 0, zero = 0, one = 0, origin = 0;
        bool                   liveX8 = false;
        std::optional<int64_t> x1Off;
    };
    std::vector<State>  states(count);
    std::vector<size_t> pending{0};
    states[0]  = {0x7FFFFFFFu, 0x80000000u, 0, inlined ? 0u : 1u << 3, true, 0}; // WZR is always zero.
    auto merge = [&](size_t i, State const& s) {
        if (i >= count) return false;
        auto& d = states[i];
        // Every reachable state contains WZR. Keep an offset only if all incoming paths agree.
        if (!d.zero) d.x1Off = s.x1Off;
        bool const lostX1 = d.x1Off && d.x1Off != s.x1Off;
        if ((s.unknown & ~d.unknown) || (s.zero & ~d.zero) || (s.one & ~d.one) || (s.origin & ~d.origin)
            || (s.liveX8 && !d.liveX8) || lostX1) {
            if (lostX1) d.x1Off.reset();
            d.unknown |= s.unknown;
            d.zero    |= s.zero;
            d.one     |= s.one;
            d.origin  |= s.origin;
            d.liveX8  |= s.liveX8;
            pending.push_back(i);
        }
        return true;
    };
    bool uuid = false, origin = false, returnsZero = false, returnsOne = false;
    while (!pending.empty()) {
        size_t const i = pending.back();
        pending.pop_back();
        State          s = states[i];
        uint32_t const w = ins[i];
        if (w == kInsnRet) {
            if (s.unknown & 1u) return false;
            returnsZero |= (s.zero & 1u) != 0;
            returnsOne  |= (s.one & 1u) != 0;
            continue;
        }
        auto const direct = decBBl(w, i * 4u);
        if (direct && !direct->isBl) {
            if (!merge(direct->target / 4u, s)) return false;
            continue;
        }
        bool const cb = (w & 0x7E000000u) == 0x34000000u, tb = (w & 0x7E000000u) == 0x36000000u;
        if (cb || tb || (w & 0xFF000010u) == 0x54000000u) {
            if (s.liveX8 && (cb || tb) && (w & 31u) == 8u) return false;
            auto const delta = tb ? signExt((w >> 5) & 0x3FFFu, 14) : signExt((w >> 5) & 0x7FFFFu, 19);
            if (!merge(i + delta, s) || !merge(i + 1u, s)) return false;
            continue;
        }
        if (auto const br = decBrBlr(w); br && !br->isBlr) return false;
        if (s.liveX8 && !direct && rprMayReadX8(w)) return false;
        if (auto ld = decLdpXSigned(w); ld && ld->rn == 1u && ld->off == 0) uuid = true;
        auto const byte = decLdrbUimm(w);
        auto const rn   = (w >> 5) & 31u;
        auto const cmp  = w & 0xFFE0FC1Fu; // CMP Wn, Wm [UXTB], with origin on either side.
        if ((cmp == 0x6B00001Fu || cmp == 0x6B20001Fu) && (s.origin & ((1u << rn) | (1u << ((w >> 16) & 31u))))) {
            origin = true;
        }

        uint32_t const writes = overwrittenGpRegMask(w);
        if (s.x1Off && (writes & (1u << 1))) {
            if (rn == 1u && (w & 0x3FA00400u) == 0x38000400u && (w & 31u) != 1u) { // Pre/post-index LDR/STR
                *s.x1Off += signExt((w >> 12) & 0x1FFu, 9);
            } else if (rn == 1u && (w & 0xBF800000u) == 0x91000000u) { // ADD/SUB X1, X1, #imm
                int64_t const imm  = ((w >> 10) & 0xFFFu) << ((w & 0x00400000u) ? 12 : 0);
                *s.x1Off          += (w & 0x40000000u) ? -imm : imm;
            } else {
                s.x1Off.reset(); // Includes BL/BLR.
            }
        }
        if (writes & (1u << 8)) s.liveX8 = false; // Includes caller-saved clobbers on BL/BLR.
        auto const mv       = decMovWReg(w);
        auto       transfer = [&](uint32_t mask) {
            return (mask & ~writes) | (mv && (mask & (1u << mv->src)) ? writes : 0u);
        };
        s.zero   = transfer(s.zero);
        s.one    = transfer(s.one);
        s.origin = transfer(s.origin);
        if (inlined && byte && byte->rn == 2u && !byte->off) s.origin |= writes;
        if (mv) {
            s.unknown = transfer(s.unknown);
        } else if ((w & 0xFFFF0FE0u) == 0x1A9F07E0u) { // CSET Wd, cond
            s.unknown &= ~writes;
            s.zero    |= writes;
            s.one     |= writes;
        } else if (auto const mz = decMovzW(w); mz && mz->imm16 <= 1u) {
            s.unknown                    &= ~writes;
            (mz->imm16 ? s.one : s.zero) |= writes;
        } else {
            s.unknown |= writes;
        }
        if (!merge(i + 1u, s)) return false;
    }
    if (!(uuid && origin && returnsZero && returnsOne)) return false;
    // Check mAnyVersion after convergence: a later predecessor can invalidate an earlier x1 offset.
    // Inline bodies may advance PackIdVersion by 0x18 before LDURB [x1, #-1]. Outlined ones take SemVersion in x2.
    for (size_t i = 0; i < count; ++i) {
        auto const& s = states[i];
        if (!s.zero) continue;
        uint32_t const w    = ins[i];
        auto const     byte = decLdrbUimm(w);
        if (!inlined) {
            if (byte && byte->rn == 2u && byte->off == 7) return true;
        } else if (s.x1Off) {
            if (byte && byte->rn == 1u && *s.x1Off + byte->off == 0x17) return true;
            if ((w & 0xFFE00C00u) == 0x38400000u && ((w >> 5) & 31u) == 1u
                && *s.x1Off + signExt((w >> 12) & 0x1FFu, 9) == 0x17)
                return true;
        }
    }
    return false;
}

[[nodiscard]] bool matchesRprIsResourcePackLoaded(RuntimeImage const& img, uintptr_t fn) {
    if (!img.isText(fn) || img.isPltStub(fn)) return false;
    auto const [size, ins, count] = img.getFuncInsns(fn, 6u);
    bool packs = false, origin = false, version = false;
    for (size_t i = 0; i < count; ++i) {
        uint32_t const w = ins[i];
        if (w == 0xD503245Fu || w == 0xD503201Fu) continue; // BTI c / NOP
        if (auto ld = decLdrXUimm(w); ld && !packs && ld->rn == 0u && ld->rt == 0u && ld->off > 0) {
            packs = true;
        } else if (auto byte = decLdrbUimm(w); byte && !origin && byte->rn == 2u && byte->rt == 3u && !byte->off) {
            origin = true;
        } else if (auto add = decAddXUimm(w);
                   add && origin && !version && add->rn == 1u && add->rd == 2u && add->imm == 0x10) {
            version = true; // x2 now points past the UUID, to PackIdVersion::mVersion.
        } else {
            auto const tail = decBBl(w, fn + i * 4u);
            if (packs && origin && version && tail && !tail->isBl)
                return matchesRprPackLookup(img, tail->target, false);
            return matchesRprPackLookup(img, fn, true);
        }
    }
    return false;
}

[[nodiscard]] uint32_t updateTrackedRegMask(uint32_t mask, uint32_t w) noexcept {
    if (auto const mv = decMovXReg(w); mv && mv->dst < 31u) {
        if (mv->src < 31u && ((mask >> mv->src) & 1u) != 0u) {
            return mask | (uint32_t{1} << mv->dst);
        }
        return mask & ~(uint32_t{1} << mv->dst);
    }
    if (auto const add0 = decAddXUimm(w); add0 && add0->imm == 0 && add0->rd < 31u && add0->rn < 31u) {
        if (((mask >> add0->rn) & 1u) != 0u) {
            return mask | (uint32_t{1} << add0->rd);
        }
        return mask & ~(uint32_t{1} << add0->rd);
    }
    return mask & ~overwrittenGpRegMask(w);
}

// GuiData initializes the scale to 3.0f and stores its floating-point reciprocal next to it.
// The compiler can reorder the stores, use STP, or copy both floats from a constant pool.
void collectGuiScaleOffsets(
    RuntimeImage const& img,
    uintptr_t           fn,
    uint32_t const*     ins,
    size_t              count,
    std::set<int32_t>&  offsets
) {
    struct Store {
        size_t  index;
        int32_t off;
        bool    scale;
        bool    fp;
    };
    std::vector<Store>        stores;
    uint32_t                  thisRegs = 1u; // x0
    uint32_t                  threeW   = 0;
    uint32_t                  threeS   = 0;
    std::array<uintptr_t, 32> pages{};
    uint32_t                  pageRegs = 0, packedX = 0, packedD = 0;
    for (size_t i = 0; i < count; ++i) {
        uint32_t const w = ins[i];
        // D and X loads/stores differ only in the V bit for these addressing modes.
        bool const     simd  = (w & 0x04000000u) != 0u;
        uint32_t const gpOp  = w & ~0x04000000u;
        auto           store = decStrXUimm(gpOp);
        if (!store) store = decSturX(gpOp);
        if (store && ((simd ? packedD : packedX) & (1u << store->rt)) && (thisRegs & (1u << store->rn))
            && store->off >= 0x10 && store->off <= 0x200) {
            offsets.insert(store->off);
        }
        auto record = [&](uint8_t base, int32_t off, uint8_t rt, bool fp) {
            if (!(thisRegs & (1u << base)) || off < 0x10 || off > 0x200 + 4) return;
            bool const scale = ((fp ? threeS : threeW) & (1u << rt)) != 0u;
            if (!scale && !fp) return;
            for (auto it = stores.rbegin(); it != stores.rend() && i - it->index <= 32u; ++it) {
                if (scale && it->fp && it->off == off + 4) offsets.insert(off);
                if (fp && it->scale && off == it->off + 4) offsets.insert(it->off);
            }
            stores.push_back({i, off, scale, fp});
        };
        if (auto const sw = decStrWUimm(w)) {
            record(sw->rn, sw->off, sw->rt, false);
        } else if (auto const ss = decStrSUimm(w)) {
            record(ss->rn, ss->off, ss->rt, true);
        } else if (auto const pair = decStpWSigned(w & ~0x04000000u)) {
            // STP S and STP W share the signed offset encoding apart from the V bit.
            bool const fp = (w & 0x04000000u) != 0u;
            record(pair->rn, pair->off, pair->rt1, fp);
            record(pair->rn, pair->off + 4, pair->rt2, fp);
        }

        thisRegs = updateTrackedRegMask(thisRegs, w);
        if (!thisRegs) break;
        uint32_t const dst      = 1u << (w & 31u);
        uint32_t const src      = 1u << ((w >> 5) & 31u);
        uint32_t       fpWrites = 0;
        if ((w & 0x0E000000u) == 0x0E000000u || (w & 0x0E400000u) == 0x0C400000u) {
            fpWrites = dst;
            if ((w & 0x3E000000u) == 0x2C000000u) fpWrites |= 1u << ((w >> 10) & 31u);
        }
        packedD &= ~fpWrites;
        if ((w & 0x3F000000u) == 0x1C000000u) packedD &= ~dst;         // SIMD literal load
        if ((w & 0xFFFFFFE0u) == 0x1E211000u                           // FMOV Sd, #3.0
            || ((w & 0xFFFFFC00u) == 0x1E270000u && (threeW & src))) { // FMOV Sd, Wn
            threeS |= dst;
        } else {
            threeS &= ~fpWrites;
        }
        auto const bl  = decBBl(w, 0);
        auto const blr = decBrBlr(w);
        if ((bl && bl->isBl) || (blr && blr->isBlr)) {
            threeS  &= 0x0000FF00u; // s8-s15 are preserved
            packedD &= 0x0000FF00u;
        }
        uint32_t const overwritten  = overwrittenGpRegMask(w);
        threeW                     &= ~overwritten;
        if ((w & 0xFFFFFFE0u) == 0x52A80800u && (w & 31u) != 31u) { // MOVZ Wd, #0x4040, LSL #16
            threeW |= dst;
        }

        // Resolve the address before invalidating the base for LDR Xn, [Xn, #imm].
        uintptr_t const pc   = fn + i * 4u;
        uintptr_t       pool = 0;
        if (auto const ld = decLdrXUimm(gpOp); ld && (pageRegs & src)) {
            pool = pages[ld->rn] + ld->off;
        } else if ((gpOp & 0xFF000000u) == 0x58000000u) { // LDR Xt/Dt, literal
            pool = pc + signExt((w >> 5) & 0x7FFFFu, 19) * 4;
        }
        pageRegs &= ~overwritten;
        packedX  &= ~overwritten;
        if (auto const ad = decAdrp(w, pc); ad && ad->rd < 31u) {
            pages[ad->rd]  = ad->page;
            pageRegs      |= dst;
        }
        if (pool && img.isRodata(pool) && img.isReadableAddr(pool, sizeof(uint64_t))
            && img.readRelroU64(pool) == 0x3EAAAAAB40400000ULL) {
            if (simd) packedD |= dst;
            else if ((w & 31u) != 31u) packedX |= dst;
        }
    }
}

// Scans [startIdx, endIdx) for consecutive 32-bit loads at `+offW` and `+(offW + 4)`
// (`0 <= offW <= 0x80`) from `resReg` before `xRes` is overwritten.
[[nodiscard]] std::optional<int32_t>
findResolutionWidthOffset(uint32_t const* ins, size_t startIdx, size_t endIdx, uint8_t resReg) noexcept {
    if (resReg >= 31u) return std::nullopt;
    constexpr int32_t kMaxOffW  = 0x80;
    constexpr size_t  kNumSlots = static_cast<size_t>(kMaxOffW / 4 + 3);

    std::array<int, kNumSlots> firstLdr{};
    std::array<int, kNumSlots> firstLdp{};
    firstLdr.fill(-1);
    firstLdp.fill(-1);

    uint32_t resRegs = uint32_t{1} << resReg;
    for (size_t k = startIdx; k < endIdx; ++k) {
        uint32_t const w = ins[k];
        if (w == kInsnRet) break;
        if (auto const br = decBrBlr(w); br && !br->isBlr) break;

        if (auto const ld = decLdrWUimm(w);
            ld && ld->rn < 31u && ((resRegs >> ld->rn) & 1u) != 0u && ld->off >= 0 && ld->off <= kMaxOffW + 8) {
            size_t const idx = static_cast<size_t>(ld->off / 4);
            if (firstLdr[idx] < 0) firstLdr[idx] = static_cast<int>(k);
        } else if (auto const ldp = decLdpWSigned(w); ldp && ldp->rn < 31u && ((resRegs >> ldp->rn) & 1u) != 0u
                                                      && ldp->off >= 0 && ldp->off <= kMaxOffW + 4) {
            size_t const idx = static_cast<size_t>(ldp->off / 4);
            if (firstLdp[idx] < 0) firstLdp[idx] = static_cast<int>(k);
        }

        resRegs = updateTrackedRegMask(resRegs, w);
        if (resRegs == 0u) break;
    }

    int     bestPos  = 0x7FFFFFFF;
    int32_t bestOffW = -1;
    auto    consider = [&](int32_t offW, int pos) noexcept {
        if (pos < bestPos || (pos == bestPos && (bestOffW < 0 || offW < bestOffW))) {
            bestPos  = pos;
            bestOffW = offW;
        }
    };

    for (size_t i = 0u; i + 1u < kNumSlots; ++i) {
        int32_t const offW = static_cast<int32_t>(i * 4u);
        if (offW > kMaxOffW) break;
        // Flags follow height, either loaded separately or as the second half of a pair.
        if (firstLdr[i + 2] < 0 && firstLdp[i + 1] < 0) continue;
        if (firstLdr[i] >= 0 && firstLdr[i + 1u] >= 0) {
            consider(offW, std::max(firstLdr[i], firstLdr[i + 1u]));
        }
        if (firstLdr[i] >= 0 && firstLdp[i + 1u] >= 0) {
            consider(offW, std::max(firstLdr[i], firstLdp[i + 1u]));
        }
        if (firstLdp[i] >= 0) {
            int const  diff              = (i > 0u && firstLdr[i - 1u] >= 0) ? (firstLdr[i - 1u] - firstLdp[i]) : 100;
            bool const pairedWithPrevLdr = (diff >= -12 && diff <= 12);
            if (!pairedWithPrevLdr) {
                consider(offW, firstLdp[i]);
            }
        }
    }
    if (bestOffW >= 0) return bestOffW;
    return std::nullopt;
}

struct BgfxResolutionOffsets {
    int32_t resolutionOff = -1;
    int32_t widthOff      = -1;
    int32_t heightOff     = -1;
    int32_t flagsOff      = -1;
};

[[nodiscard]] std::optional<BgfxResolutionOffsets>
extractBgfxRenderFrameResolution(RuntimeImage const& img, uintptr_t submitVa) noexcept {
    auto const [bytes, ins, cnt] = img.getFuncInsns(submitVa, 256u);
    if (!ins || cnt == 0u) return std::nullopt;

    uint32_t rfRegs = uint32_t{1} << 1u; // x1 = RenderFrame*
    int32_t  spill  = -1;
    for (size_t i = 0u; i < cnt && (rfRegs != 0u || spill >= 0); ++i) {
        uint32_t const w = ins[i];
        if (auto st = decStrXUimm(w); st && st->rn == 31) {
            if (rfRegs & (1u << st->rt)) spill = st->off;
            else if (spill == st->off) spill = -1;
        }
        if (auto ld = decLdrXUimm(w); ld && ld->rn == 31 && ld->off == spill && ld->rt < 31) {
            rfRegs |= 1u << ld->rt;
            continue;
        }
        // Large frame offsets can be materialized with MOVZ/MOVK before the register ADD.
        if ((w & 0xffe0fc00u) == 0x8b000000u && (rfRegs & (1u << ((w >> 5) & 31u)))) {
            uint32_t const reg  = (w >> 16) & 31u;
            uint32_t       high = 0;
            for (size_t j = i; j > 0 && i - j < 40;) {
                uint32_t const part = ins[--j];
                if ((part & 0xfff0001fu) == (0x72a00000u | reg) && !high) {
                    high = ((part >> 5) & 0x7fffu) << 16;
                    continue;
                }
                if (auto lo = decMovzW(part); lo && lo->rd == reg && high) {
                    if (auto width = findResolutionWidthOffset(ins, i + 1, std::min(cnt, i + 128), w & 31u)) {
                        return BgfxResolutionOffsets{
                            static_cast<int32_t>(high | lo->imm16),
                            *width,
                            *width + 4,
                            *width + 8
                        };
                    }
                    break;
                }
                if (overwrittenGpRegMask(part) & (1u << reg)) break;
            }
        }
        if (auto const addHi = decAddXUimmLsl12(w);
            addHi && addHi->imm > 0 && addHi->rd < 31u && addHi->rn < 31u && ((rfRegs >> addHi->rn) & 1u) != 0u) {
            uint8_t const xTmp     = addHi->rd;
            size_t const  loWinEnd = std::min(cnt, i + 13u);
            for (size_t j = i + 1u; j < loWinEnd; ++j) {
                uint32_t const wLo = ins[j];
                if (wLo == kInsnRet) break;
                if (auto const br = decBrBlr(wLo); br && !br->isBlr) break;

                if (auto const addLo = decAddXUimm(wLo); addLo && addLo->rd < 31u && addLo->rn == xTmp) {
                    int32_t const baseOff = static_cast<int32_t>(
                        (static_cast<uint32_t>(addHi->imm) << 12) | static_cast<uint32_t>(addLo->imm)
                    );
                    size_t const resWinEnd = std::min(cnt, j + 128u);
                    if (auto const offW = findResolutionWidthOffset(ins, j + 1u, resWinEnd, addLo->rd)) {
                        return BgfxResolutionOffsets{baseOff, *offW, *offW + 4, *offW + 8};
                    }
                }
                if ((overwrittenGpRegMask(wLo) & (uint32_t{1} << xTmp)) != 0u) break;
            }
        }
        rfRegs = updateTrackedRegMask(rfRegs, w);
    }
    return std::nullopt;
}

struct GlResize {
    uintptr_t resize = 0;
    int32_t   fbo    = -1;
    int32_t   msaa   = -1;
};

std::optional<GlResize> extractGlResize(RuntimeImage const& img, uintptr_t update) {
    auto const [bytes, code, n] = img.getFuncInsns(update, 160);
    GlResize result;
    for (size_t i = 0; i + 4 < n; ++i) {
        auto const a = decLdrWUimm(code[i]);
        auto const b = decLdrWUimm(code[i + 1]);
        if (!a || !b || a->rn != b->rn || b->off != a->off + 4 || a->rt == b->rt) continue;
        size_t cmp = i + 2;
        if (auto addr = decAddXUimm(code[cmp]); addr && addr->rn == b->rn && addr->imm == b->off) ++cmp;
        if (cmp + 2 >= n || code[cmp] != (0x6b00001fu | (uint32_t(b->rt) << 16) | (uint32_t(a->rt) << 5))
            || (code[cmp + 1] & 0xff00001fu) != 0x54000000u || (code[cmp + 2] & 0xff00001fu) != (0x34000000u | b->rt))
            continue;
        for (size_t j = i; j > 0;) {
            auto const hi = decAddXUimmLsl12(code[--j]);
            if (!hi || hi->rd != a->rn || hi->rn != 0) continue;
            if (result.fbo >= 0) return std::nullopt;
            result.fbo  = (hi->imm << 12) + a->off;
            result.msaa = (hi->imm << 12) + b->off;
            break;
        }
    }
    if (result.fbo < 0) return std::nullopt;
    // The initialized path computes the sample count immediately after resizing.
    for (size_t i = 4; i + 3 < n; ++i) {
        auto const call = decBBl(code[i], update + i * 4);
        if (!call || !call->isBl || !img.isText(call->target) || (code[i - 4] & 0xffe0fc1fu) != 0x8b000000u) continue;
        auto const flags = decMovWReg(code[i - 1]);
        if (!flags || flags->dst != 3 || (code[i + 1] & ~31u) != 0x528000e0u || (code[i + 2] & ~31u) != 0x52800020u)
            continue;
        if ((code[i + 3] & ~31u) != (0x6a401000u | (uint32_t(flags->src) << 16) | ((code[i + 1] & 31u) << 5))) continue;
        if (result.resize) return std::nullopt;
        result.resize = call->target;
    }
    if (!result.resize) return std::nullopt;
    return result;
}

void resolveGlExport(RuntimeImage const& img, AndroidGameAnchors& out, std::vector<uintptr_t> const& slots) {
    std::vector<std::tuple<int, BgfxResolutionOffsets, uintptr_t, GlResize>> matches;
    for (size_t s = 0; s < slots.size(); ++s) {
        auto const res = extractBgfxRenderFrameResolution(img, slots[s]);
        if (!res) continue;
        auto const [bytes, code, n] = img.getFuncInsns(slots[s], 384);
        for (size_t i = 0; i < n; ++i) {
            auto const call = decBBl(code[i], slots[s] + i * 4);
            if (!call || !call->isBl || !img.isText(call->target)) continue;
            if (auto gl = extractGlResize(img, call->target))
                matches.emplace_back(static_cast<int>(s), *res, call->target, *gl);
        }
    }
    if (matches.size() != 1) {
        if (!slots.empty())
            out.notes.push_back(
                "RendererContextGL::submit: expected one resolution and resize chain, got "
                + std::to_string(matches.size())
            );
        return;
    }
    auto const& [slot, res, update, gl] = matches.front();
    out.bgfxGlSubmitSlot                = slot;
    out.bgfxGlSubmitVa                  = slots[slot];
    out.bgfxRenderFrameResolutionOff    = res.resolutionOff;
    out.bgfxRenderFrameWidthOff         = res.widthOff;
    out.bgfxRenderFrameHeightOff        = res.heightOff;
    out.bgfxRenderFrameFlagsOff         = res.flagsOff;
    out.bgfxGlUpdateResolutionVa        = update;
    out.bgfxGlContextResizeVa           = gl.resize;
    out.bgfxGlBackBufferFboOff          = gl.fbo;
    out.bgfxGlMsaaBackBufferFboOff      = gl.msaa;
}

void resolveViewport(RuntimeImage const& img, AndroidGameAnchors& out, std::vector<uintptr_t> const& slots) {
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

// Recover the virtual displacement from the load feeding a BR/BLR (including tail calls).
int virtualSlot(uint32_t const* ins, size_t at) {
    auto const br = decBrBlr(ins[at]);
    if (!br) return -1;
    for (size_t j = at; j > 0 && at - j < 24u;) {
        auto const ld = decLdrXUimm(ins[--j]);
        if (ld && ld->rt == br->rn) return ld->rn == 31 ? -1 : ld->off / 8;
        if (decBrBlr(ins[j]) || arm64decode::isBl(ins[j])) break;
    }
    return -1;
}

bool savesSret(uint32_t w) {
    if (auto mv = decMovXReg(w)) return mv->src == 8 && mv->dst >= 19 && mv->dst <= 28;
    if (auto st = decStrXUimm(w)) return st->rt == 8 && st->rn == 31;
    if (auto st = decStpXSigned(w)) return st->rn == 31 && (st->rt1 == 8 || st->rt2 == 8);
    return false;
}

void resolveScenePop(
    RuntimeImage const&           img,
    AndroidGameAnchors&           out,
    std::vector<uintptr_t> const& slots,
    std::vector<uintptr_t> const& eventRefs
) {
    std::set<uintptr_t> helpers;
    for (auto pc : eventRefs) helpers.insert(img.funcBounds(pc).first);
    std::set<std::pair<int, uintptr_t>> schedules;
    for (size_t i = 0; i < slots.size() && !helpers.empty(); ++i) {
        auto const [sz, ins, n] = img.getFuncInsns(slots[i]);
        bool readsNames = false, shift = false, multiply = false;
        for (size_t j = 0; j < n; ++j) {
            uint32_t const w = ins[j];
            if (auto ld = decLdpXSigned(w); ld && ld->rn == 1 && !ld->off) readsNames = true;
            if (auto ld = decLdrXUimm(w); ld && ld->rn == 1 && !ld->off) readsNames = true;
            // vector<string>::size(): divide the byte span by 8, then multiply by 3's inverse.
            shift           |= (w & 0xfffffc00u) == 0x9343fc00u || (w & 0xfffffc00u) == 0xd343fc00u;
            multiply        |= (w & 0xffe0fc00u) == 0x9b007c00u || (w & 0xffe0fc00u) == 0x1b007c00u;
            auto const call  = decBBl(w, slots[i] + j * 4);
            if (!call || !readsNames || !shift || !multiply) continue;
            auto const target = img.resolveVeneer(call->target);
            if (helpers.count(target)) schedules.emplace(static_cast<int>(i), target);
        }
    }
    if (schedules.size() != 1) return;
    auto const [slot, helper]     = *schedules.begin();
    out.sceneStackSchedulePopSlot = slot;
    out.sceneStackSchedulePopVa   = slots[slot];

    std::set<int32_t> counters;
    auto const [sz, ins, n] = img.getFuncInsns(helper);
    for (size_t i = 0; i < n; ++i) {
        auto const ld = decLdrWUimm(ins[i]);
        if (!ld || ld->rn == 31) continue;
        for (size_t j = i + 1; j < n && j <= i + 12; ++j) {
            if ((ins[j] & 0xffffffe0u) != (0x11000400u | (ld->rt << 5))) continue; // add Wd,Wt,#1
            for (size_t k = j + 1; k < n && k <= j + 12; ++k) {
                auto const st = decStrWUimm(ins[k]);
                if (st && st->rn == ld->rn && st->off == ld->off && st->rt == (ins[j] & 31u)) counters.insert(ld->off);
            }
        }
    }
    std::vector<int> getters;
    for (size_t i = 0; i < slots.size(); ++i) {
        auto const [bytes, code, count] = img.getFuncInsns(slots[i], 2);
        if (bytes != 8 || count != 2 || code[1] != kInsnRet) continue;
        auto const ld = decLdrWUimm(code[0]);
        if (ld && !ld->rt && !ld->rn && counters.count(ld->off)) getters.push_back(static_cast<int>(i));
    }
    if (getters.size() == 1) {
        out.sceneStackGetScheduledPopCountSlot = getters.front();
        out.sceneStackGetScheduledPopCountVa   = slots[getters.front()];
    }
}

void resolveFetchEntity(RuntimeImage const& img, AndroidGameAnchors& out, std::vector<uintptr_t> const& slots) {
    std::vector<int> matches, runtimeMatches;
    for (size_t i = 0; i < slots.size(); ++i) {
        auto const [code, count] = img.getInsns(slots[i], 2);
        if (count != 2) continue;
        auto const ld = decLdrXUimm(code[0]);
        auto const b  = decBBl(code[1], slots[i] + 4);
        if (!ld || ld->rt || ld->rn || !b || b->isBl) continue;
        auto const [sz, ins, n] = img.getFuncInsns(img.resolveVeneer(b->target), 48);
        unsigned stage = 0, runtimeStage = 0;
        for (size_t j = 0; j < n; ++j) {
            auto const w = ins[j];
            if (savesSret(w) || w == kInsnRet || arm64decode::isBl(w)) break;
            if (runtimeStage == 0 && (w & 0xffc003ffu) == 0xf90003e1u) ++runtimeStage;      // str x1,[sp,...]
            else if (runtimeStage == 1 && (w & 0xffc003ffu) == 0x390003e2u) ++runtimeStage; // strb w2,[sp,...]
            else if (runtimeStage == 2 && (w & 0xff00001fu) == 0xb4000001u) {               // cbz x1
                runtimeMatches.push_back(static_cast<int>(i));
                break;
            }
            if (stage == 0 && w == 0xb100043fu) ++stage;                      // cmn x1,#1
            else if (stage == 1 && (w & 0xffc003ffu) == 0xf90003e1u) ++stage; // str x1,[sp,...]
            else if (stage == 2 && (w & 0xff00001fu) == 0x54000000u) ++stage; // b.eq
            else if (stage == 3 && (w & 0xffffffe0u) == 0x12000040u) {        // and Wd,w2,#1
                matches.push_back(static_cast<int>(i));
                break;
            }
        }
    }
    if (matches.size() == 1) {
        out.levelFetchEntitySlot = matches.front();
        out.levelFetchEntityVa   = slots[matches.front()]; // Preserve the forwarding this adjustment.
    }
    if (runtimeMatches.size() == 1) {
        out.levelGetRuntimeEntitySlot = runtimeMatches.front();
        out.levelGetRuntimeEntityVa   = slots[runtimeMatches.front()];
    }
}

std::vector<uintptr_t> directCalls(RuntimeImage const& img, uintptr_t fn, bool includeTail = false) {
    std::vector<uintptr_t> calls;
    auto const [sz, ins, n] = img.getFuncInsns(fn);
    for (size_t i = 0; i < n; ++i) {
        auto const b = decBBl(ins[i], fn + 4 * i);
        if (!b || (!b->isBl && (!includeTail || (b->target >= fn && b->target < fn + sz)))) continue;
        calls.push_back(img.resolveVeneer(b->target));
    }
    return calls;
}

// Follow the dense table load into the indexed group load. The field displacement is immaterial.
int componentStride(RuntimeImage const& img, uintptr_t hash) {
    auto const [size, p, n] = img.getFuncInsns(hash, 96);
    for (size_t i = 1; i < n; ++i) {
        if (p[i] == kInsnRet || arm64decode::isBl(p[i])) break;
        if ((p[i] & 0xFFFFFC00u) != 0x92401800u && (p[i] & 0xFFFFFC00u) != 0x12001800u) continue;
        unsigned const           index = p[i] & 31u;
        unsigned                 group = 32;
        std::array<uint32_t, 32> factors{};
        std::array<int64_t, 32>  scales{};
        for (size_t j = i > 12 ? i - 12 : 0; j < std::min(n, i + 10); ++j) {
            uint32_t const w  = p[j];
            unsigned const rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
            if ((w & 0x7FE00000u) == 0x52800000u) factors[rd] = (w >> 5) & 0xFFFFu;
            if ((w & 0x7FE00000u) == 0x72A00000u) factors[rd] = (factors[rd] & 0xFFFFu) | ((w << 11) & 0xFFFF0000u);
            if ((w & 0xFFE0FC00u) == 0xF8606800u) {
                for (size_t k = j; k > 0 && j - k < 8;) {
                    auto const ld = decLdrXUimm(p[--k]);
                    if (ld && ld->rt == rn) {
                        group = rd;
                        break;
                    }
                }
            }
            if (j == i) scales[index] = 1;
            if (j <= i) continue;
            if (w == kInsnRet || arm64decode::isBl(w)) break;
            // Track index coefficients through LSL and shifted ADD/SUB (including negative intermediates).
            unsigned const shift = (w >> 10) & 63u;
            if ((w & 0x7FE00000u) == 0x53000000u || (w & 0xFFC00000u) == 0xD3400000u) {
                unsigned const bits = w >> 31 ? 64 : 32;
                unsigned const left = bits - 1 - shift;
                if (left < 31 && ((w >> 16) & 63u) == left + 1) {
                    auto const scale = scales[rn] * (int64_t{1} << left);
                    scales[rd]       = scale >= INT32_MIN && scale <= INT32_MAX ? scale : 0;
                }
            }
            if ((w & 0x3FE00000u) == 0x0B000000u && shift < 31) {
                int64_t const sign  = (w & 0x40000000u) ? -1 : 1;
                auto const    scale = scales[rn] + scales[rm] * (sign * (int64_t{1} << shift));
                if (rn == group && scale > 0 && scale <= INT32_MAX) return static_cast<int>(scale);
                scales[rd] = scale >= INT32_MIN && scale <= INT32_MAX ? scale : 0;
            }
            // MADD/MUL, UMADDL/UMULL and SMADDL/SMULL. The factor may precede the index mask.
            unsigned const addend = (w >> 10) & 31u;
            if (group == 32 || (w & 0x7F008000u) != 0x1B000000u || (addend != group && addend != 31)) continue;
            unsigned const factor = rn == index ? factors[rm] : rm == index ? factors[rn] : 0;
            if (factor && factor <= INT32_MAX) return static_cast<int>(factor);
        }
    }
    return -1;
}

// The UUID is returned by value in x0:x1.
int uuidGetterOffset(RuntimeImage const& img, uintptr_t target) {
    auto const [q, count] = img.getInsns(img.resolveVeneer(target), 3);
    if (count != 3 || q[2] != kInsnRet) return -1;
    auto const pair = decLdpXSigned(q[0]);
    auto const move = decMovXReg(q[1]);
    return pair && pair->rn == 0 && pair->rt2 == 1 && move && move->dst == 0 && move->src == pair->rt1 ? pair->off : -1;
}

bool uuidPredicate(RuntimeImage const& img, uintptr_t fn, std::set<int>& offsets) {
    auto const [size, p, n] = img.getFuncInsns(fn, 160);
    int  off                = -1;
    bool found              = false;
    for (size_t i = 0; i < n && p[i] != kInsnRet; ++i) {
        // The inlined getter loads a full UUID into one of the two CMEQ .2d operands.
        if (i + 1 < n && (p[i + 1] & 0xFFE0FC00u) == 0x6EE08C00u) {
            auto load = decLdrQUimm(p[i]);
            if ((p[i] & 0xFFE00C00u) == 0x3CC00000u) {
                load = MemOp{
                    static_cast<uint8_t>(p[i] & 31u),
                    static_cast<uint8_t>((p[i] >> 5) & 31u),
                    static_cast<int32_t>(signExt((p[i] >> 12) & 0x1FFu, 9))
                };
            }
            if (load && load->rn != 31 && load->off >= 0
                && (load->rt == ((p[i + 1] >> 5) & 31u) || load->rt == ((p[i + 1] >> 16) & 31u))) {
                offsets.insert(load->off);
                found = true;
            }
        }
        if (auto b = decBBl(p[i], fn + 4 * i); b && b->isBl) off = uuidGetterOffset(img, b->target);
        if (off < 0 || i + 3 >= n || !decLdpXSigned(p[i]) || (p[i + 1] & 0xFFE0FC1Fu) != 0xEB00001Fu
            || (p[i + 2] & 0xFFE0FC1Fu) != 0xFA400000u || p[i + 3] != 0x1A9F17E0u)
            continue;
        offsets.insert(off);
        found = true;
    }
    return found;
}

// A forwarding slot loads the implementation object into x0 and tail-calls its method.
uintptr_t levelThunkTarget(RuntimeImage const& img, uintptr_t slotVa) {
    auto const [p, n] = img.getInsns(slotVa, 2);
    if (n != 2 || (p[0] & 0xFFC003FFu) != 0xF9400000u) return 0;
    auto const branch = decBBl(p[1], slotVa + 4);
    if (!branch || branch->isBl || !img.isText(branch->target)) return 0;
    return img.resolveVeneer(branch->target);
}

void resolveUuidLookup(
    RuntimeImage const&                                img,
    AndroidGameAnchors&                                out,
    std::vector<uintptr_t> const&                      slots,
    std::vector<std::pair<uint32_t, uintptr_t>> const& hashes
) {
    std::set<int>    offsets;
    std::vector<int> matches;
    for (size_t s = 0; s < slots.size(); ++s) {
        auto const      target  = levelThunkTarget(img, slots[s]);
        uintptr_t const fn      = target ? target : slots[s];
        bool            found   = false;
        auto const [size, p, n] = img.getFuncInsns(fn, 160);
        for (size_t i = 0; i < n && p[i] != kInsnRet; ++i) {
            auto const page = decAdrp(p[i], fn + 4 * i);
            if (!page) continue;
            for (size_t j = i + 1; j < std::min(n, i + 8); ++j) {
                auto const add = decAddXUimm(p[j]);
                if (!add || add->rn != page->rd) continue;
                uintptr_t const vt    = page->page + add->imm;
                auto const      range = img.relroRange;
                if (vt < range.start + 16 || vt + 8 > range.end || img.readRelroI64(vt - 16) != 0) break;
                uintptr_t const ti = img.readRelroU64(vt - 8);
                if (ti < range.start || ti > range.end - 16) break;
                auto const name = img.readRodataCstr(img.readRelroU64(ti + 8));
                if (name && name->find("findPlayerByUUID") != std::string::npos) found = true;
                for (uintptr_t a = vt; a + 8 <= range.end && a < vt + 256; a += 8) {
                    auto const method = img.readRelroU64(a);
                    if (!img.isText(method)) break;
                    if (uuidPredicate(img, method, offsets)) found = true;
                }
                break;
            }
        }
        if (found) matches.push_back(static_cast<int>(s));
    }
    if (matches.size() == 1) {
        out.serverLevelGetPlayerByUuidSlot = matches.front();
        out.serverLevelGetPlayerByUuidVa   = slots[matches.front()];
    } else out.notes.push_back("ServerLevel::getPlayer(UUID): matching slots=" + std::to_string(matches.size()));
    // If the comparison was rescheduled, check the first consumer of each verified dense address.
    if (offsets.empty() && out.userEntityIdComponentStride > 0) {
        for (auto [id, hash] : hashes) {
            if (id != kUserEntityIdentifierComponentId || componentStride(img, hash) != out.userEntityIdComponentStride)
                continue;
            auto const [size, p, n] = img.getFuncInsns(hash, 96);
            for (size_t i = 0; i < n && p[i] != kInsnRet; ++i) {
                auto const b = decBBl(p[i], hash + i * 4);
                if (!b || !b->isBl) continue;
                if (int off = uuidGetterOffset(img, b->target); off >= 0) offsets.insert(off);
                break;
            }
        }
    }
    if (offsets.size() == 1 && *offsets.begin() + 16 <= out.userEntityIdComponentStride)
        out.userEntityIdUuidOff = *offsets.begin();
    else out.notes.push_back("UserEntityIdentifierComponent: UUID offset missing, ambiguous or outside stride");
}

void resolveDimensionRequest(
    RuntimeImage const&           img,
    AndroidGameAnchors&           out,
    std::vector<uintptr_t> const& players,
    std::vector<uintptr_t> const& levels
) {
    std::set<std::pair<int, int>> matches;
    for (size_t s = 0; s < players.size(); ++s) {
        auto const [size, p, n] = img.getFuncInsns(players[s]);
        bool timeout            = false;
        for (size_t i = 0; i < n && p[i] != kInsnRet; ++i) {
            if (auto mov = decMovzW(p[i]); mov && mov->imm16 == 300) {
                timeout = true;
                break;
            }
        }
        if (!timeout) continue;
        // Level receives the stack request in x2 even when construction is inlined.
        for (size_t i = 0; i < n && p[i] != kInsnRet; ++i) {
            if (!arm64decode::blrReg(p[i])) continue;
            int const slot = virtualSlot(p, i);
            if (slot < 0 || static_cast<size_t>(slot) >= levels.size() || !levelThunkTarget(img, levels[slot]))
                continue;
            for (size_t j = i; j > 0 && i - j < 24;) {
                auto const w = p[--j];
                if (arm64decode::isBl(w) || decBrBlr(w)) break;
                if (auto add = decAddXUimm(w); add && add->rd == 2) {
                    if (add->rn == 31) matches.emplace(static_cast<int>(s), slot);
                    break;
                }
                if (auto mov = decMovXReg(w); mov && mov->dst == 2) break;
                if (auto load = decLdrXUimm(w); load && load->rt == 2) break;
            }
        }
    }
    if (matches.size() != 1) {
        out.notes.push_back("ServerPlayer::changeDimension: Level request matches=" + std::to_string(matches.size()));
        return;
    }
    std::tie(out.serverPlayerChangeDimensionSlot, out.levelRequestPlayerChangeDimensionSlot) = *matches.begin();
    out.serverPlayerChangeDimensionVa       = players[out.serverPlayerChangeDimensionSlot];
    out.levelRequestPlayerChangeDimensionVa = levels[out.levelRequestPlayerChangeDimensionSlot];
}

int immediateArg(uint32_t const* ins, size_t call, uint8_t reg) {
    for (size_t i = call; i && call - i < 24;) {
        auto const w = ins[--i];
        if (decBrBlr(w) || arm64decode::isBl(w)) break;
        if (decMovWWzr(w) == reg) return 0;
        if (auto mv = decMovzW(w); mv && mv->rd == reg) return mv->imm16;
    }
    return -1;
}

void resolveBlockUpdates(
    RuntimeImage const&           img,
    AndroidGameAnchors&           out,
    std::vector<uintptr_t> const& slots,
    std::vector<uintptr_t> const& callbacks
) {
    if (callbacks.size() != 1 || slots.empty()) return;
    auto const fn                  = callbacks.front();
    auto const [size, code, count] = img.getFuncInsns(fn);
    std::unordered_map<uintptr_t, unsigned> layers;
    for (size_t i = 0; i < count; ++i) {
        auto const call = decBBl(code[i], fn + i * 4);
        if (!call || !call->isBl) continue;
        int const layer = immediateArg(code, i, 3);
        if (layer == 0 || layer == 1) layers[img.resolveVeneer(call->target)] |= 1u << layer;
    }
    std::set<std::pair<int, int>> matches;
    for (auto const& [helper, mask] : layers) {
        if (mask != 3) continue;
        auto const [sz, ins, n] = img.getFuncInsns(helper);
        // cmp <saved w3>,#1; b.eq extra; cbnz <saved w3>,skip. Only layer zero passes &context.
        unsigned layerReg = 3;
        for (size_t i = 0; i < n; ++i) {
            if ((ins[i] & 0xffffffe0u) == 0x2a0303e0u) layerReg = ins[i] & 31u;
            if (ins[i] != (0x7100041fu | (layerReg << 5))) continue;
            for (size_t j = i + 1; j + 1 < n && j <= i + 6; ++j) {
                if ((ins[j] & 0xff00001fu) != 0x54000000u || (ins[j + 1] & 0xff00001fu) != (0x35000000u | layerReg))
                    continue;
                auto branchIndex = [&](size_t k) {
                    return static_cast<size_t>(static_cast<int64_t>(k) + signExt((ins[k] >> 5) & 0x7ffffu, 19));
                };
                auto const extra = branchIndex(j), skip = branchIndex(j + 1);
                if (skip <= j + 2 || skip > n || extra < skip || extra >= n) continue;
                auto firstSlot = [&](size_t start, size_t end, bool needsContext) {
                    bool context = false;
                    for (size_t k = start; k < end; ++k) {
                        if (auto add = decAddXUimm(ins[k]); add && add->rd == 5 && add->rn == 31) context = true;
                        if (arm64decode::isBl(ins[k]) || ins[k] == kInsnRet) break;
                        if (auto br = decBrBlr(ins[k]); br && br->isBlr) {
                            int const slot = virtualSlot(ins, k);
                            if (context != needsContext || static_cast<size_t>(slot) >= slots.size()) break;
                            return img.isText(slots[slot]) ? slot : -1;
                        }
                    }
                    return -1;
                };
                int const baseSlot = firstSlot(j + 2, skip, true), extraSlot = firstSlot(extra, n, false);
                if (baseSlot >= 0 && extraSlot >= 0 && baseSlot != extraSlot) matches.emplace(baseSlot, extraSlot);
            }
        }
    }
    if (matches.size() != 1) return;
    auto const [base, extra]         = *matches.begin();
    out.blockSourceSetBlockSlot      = base;
    out.blockSourceSetBlockVa        = slots[base];
    out.blockSourceSetExtraBlockSlot = extra;
    out.blockSourceSetExtraBlockVa   = slots[extra];
}

void resolveEquipment(
    RuntimeImage const&           img,
    AndroidGameAnchors&           out,
    std::vector<uintptr_t> const& slots,
    uintptr_t                     armorHandler,
    uintptr_t                     equipmentHandler
) {
    std::set<int> armor;
    for (auto helper : directCalls(img, armorHandler, true)) {
        auto const [sz, ins, n] = img.getFuncInsns(helper);
        std::vector<int> next(slots.size());
        for (size_t i = 0; i < n; ++i) {
            int const slot = virtualSlot(ins, i);
            if (static_cast<size_t>(slot) >= slots.size() || !img.isText(slots[slot])) continue;
            int const part = immediateArg(ins, i, 1);
            next[slot]     = part == next[slot] ? part + 1 : (part == 0 ? 1 : 0);
            if (next[slot] == 5) armor.insert(slot);
        }
    }
    if (armor.size() == 1) {
        out.actorSetArmorSlot = *armor.begin();
        out.actorSetArmorVa   = slots[out.actorSetArmorSlot];
    }
    if (out.levelGetRuntimeEntitySlot < 0) return;
    auto const [bytes, code, count] = img.getFuncInsns(equipmentHandler);
    bool looksUpActor               = false;
    for (size_t i = 0; i < count; ++i) {
        if (virtualSlot(code, i) == out.levelGetRuntimeEntitySlot) {
            looksUpActor = true;
            break;
        }
    }
    if (!looksUpActor) return;
    // The packet handler dispatches a combined hand setter. Match its two public Actor wrappers by tail target.
    std::unordered_map<uintptr_t, std::array<std::vector<int>, 2>> hands;
    for (size_t i = 0; i < slots.size(); ++i) {
        auto const [ins, n] = img.getInsns(slots[i], 2);
        if (n != 2) continue;
        int const  hand = immediateArg(ins, 1, 2);
        auto const b    = decBBl(ins[1], slots[i] + 4);
        if (hand < 0 || hand > 1 || !b || b->isBl || !img.isText(b->target)) continue;
        hands[img.resolveVeneer(b->target)][hand].push_back(static_cast<int>(i));
    }
    std::set<std::pair<int, int>> pairs;
    for (auto const& [helper, byHand] : hands) {
        if (byHand[0].size() == 1 && byHand[1].size() == 1) pairs.emplace(byHand[0].front(), byHand[1].front());
    }
    if (pairs.size() != 1) return;
    auto const [main, off]      = *pairs.begin();
    out.actorSetCarriedItemSlot = main;
    out.actorSetCarriedItemVa   = slots[main];
    out.actorSetOffhandSlotSlot = off;
    out.actorSetOffhandSlotVa   = slots[off];
}

// Xrefs point at ADRP. Follow the matching ADD to the actual vptr store, including paired stores.
uintptr_t vptrStore(RuntimeImage const& img, uintptr_t pc, uintptr_t vtable) {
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

uintptr_t resolveNbtRead(RuntimeImage const& img, uintptr_t vtable, std::vector<uintptr_t> const& refs) {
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

uintptr_t resolveItemFromTag(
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

void resolveBlockEntity(
    RuntimeImage const&           img,
    AndroidGameAnchors&           out,
    std::vector<uintptr_t> const& slots,
    std::vector<uintptr_t> const& callbacks
) {
    if (callbacks.size() != 1) return;
    auto const calls = directCalls(img, callbacks.front());
    if (calls.empty()) return;
    // The direct implementation and the virtual override can be distinct functions.
    auto const                direct = directCalls(img, calls.front(), true);
    std::set<uintptr_t> const signature(direct.begin(), direct.end());
    std::vector<int>          matches;
    for (size_t i = 0; i < slots.size(); ++i) {
        auto const fn = img.resolveVeneer(slots[i]);
        if (!img.isText(fn)) continue;
        std::set<uintptr_t> shared;
        for (auto target : directCalls(img, fn, true)) {
            if (signature.count(target) && !img.isPltStub(target)) shared.insert(target);
        }
        if (fn == calls.front() || shared.size() >= 2) {
            matches.push_back(static_cast<int>(i));
        }
    }
    if (matches.size() == 1) {
        out.blockSourceGetBlockEntitySlot = matches.front();
        out.blockSourceGetBlockEntityVa   = slots[matches.front()];
    }
}

void resolveBlockClip(
    RuntimeImage const&           img,
    AndroidGameAnchors&           out,
    std::vector<uintptr_t> const& blocks,
    std::vector<uintptr_t> const& dims,
    std::vector<uintptr_t> const& commandRefs,
    std::vector<uintptr_t> const& callbacks,
    std::vector<uintptr_t> const& callbackRefs
) {
    std::set<int> commandSlots;
    for (auto pc : commandRefs) {
        auto const start = img.funcBounds(pc).first;
        for (auto off : img.extractBlrVoffs(start, (pc - start) / 4)) commandSlots.insert(off / 8);
    }
    if (commandSlots.empty() || callbacks.empty()) return;
    std::set<uintptr_t> picks;
    for (auto callback : callbacks) {
        for (auto fn : directCalls(img, callback, true)) picks.insert(fn);
    }
    // When the callback is constructed inline, its vptr store is inside _pick itself.
    for (auto pc : callbackRefs) picks.insert(img.funcBounds(pc).first);
    std::set<std::tuple<uintptr_t, int, int32_t, int, int, uintptr_t>> matches;
    for (auto fn : picks) {
        auto const [sz, ins, n] = img.getFuncInsns(fn);
        for (size_t i = 0; i + 1 < n; ++i) {
            auto const call = decBBl(ins[i], fn + i * 4);
            if (!call || !call->isBl) continue;
            auto const vt = decLdrXUimm(ins[i + 1]);
            if (!vt || vt->rn || vt->off) continue;
            size_t j = i + 2;
            while (j < n && j <= i + 16 && !decBrBlr(ins[j]) && !arm64decode::isBl(ins[j])) ++j;
            if (j >= n || j > i + 16) continue;
            auto const br = decBrBlr(ins[j]);
            if (!br || !br->isBlr) continue;
            int const params = virtualSlot(ins, j);
            if (params < 0 || static_cast<size_t>(params) >= blocks.size()) continue;
            auto const [wrapperSize, wrapper, words] = img.getFuncInsns(blocks[params], 64);
            std::set<int> nested;
            for (size_t k = 0; k < words; ++k) {
                if (auto b = decBrBlr(wrapper[k]); b && b->isBlr) nested.insert(virtualSlot(wrapper, k));
            }
            if (nested.size() != 1 || *nested.begin() < 0) continue;
            int const clip = *nested.begin();
            if (clip == params || static_cast<size_t>(clip) >= blocks.size() || !img.isText(blocks[clip])) continue;

            auto const actor                = img.resolveVeneer(call->target);
            auto const [bytes, body, count] = img.getFuncInsns(actor, 96);
            std::set<int> tails;
            for (size_t k = 0; k < count; ++k) {
                if (auto b = decBrBlr(body[k]); b && !b->isBlr) tails.insert(virtualSlot(body, k));
            }
            if (tails.size() != 1 || !commandSlots.count(*tails.begin())) continue;
            int const dim = *tails.begin();
            if (static_cast<size_t>(dim) >= dims.size()) continue;
            auto const [getter, len] = img.getInsns(dims[dim], 2);
            if (len != 2 || getter[1] != kInsnRet) continue;
            auto const ld = decLdrXUimm(getter[0]);
            if (!ld || ld->rt || ld->rn || !ld->off) continue;

            // The moved and temporary HitResult both release a nullable control block in x0.
            std::unordered_map<uintptr_t, unsigned> releases;
            for (size_t k = j + 1; k + 1 < n && k <= j + 64; ++k) {
                if (decBrBlr(ins[k])) break;
                auto const cbz = decCbzX(ins[k], fn + k * 4);
                auto const bl  = decBBl(ins[k + 1], fn + (k + 1) * 4);
                if (!cbz || cbz->reg || cbz->target <= fn + (k + 1) * 4 || !bl || !bl->isBl) continue;
                if (img.isText(bl->target) && ++releases[bl->target] >= 2) {
                    matches.emplace(actor, dim, ld->off, params, clip, bl->target);
                }
            }
        }
    }
    if (matches.size() != 1) return;
    auto const [actor, dim, off, params, clip, release] = *matches.begin();
    out.actorGetDimensionBlockSourceVa                  = actor;
    out.dimGetBlockSourceSlot                           = dim;
    out.dimGetBlockSourceVa                             = dims[dim];
    out.dimBlockSourceOff                               = off;
    out.blockSourceClipParamsSlot                       = params;
    out.blockSourceClipSlot                             = clip;
    out.blockSourceClipVa                               = blocks[clip];
    out.hitResultWeakRefReleaseVa                       = release;
}

[[nodiscard]] bool isTimerControlFlowInsn(uint32_t w) noexcept {
    if (w == kInsnRet || decBBl(w, 0) || decBrBlr(w)) return true;
    if ((w & 0xFF000010u) == 0x54000000u) return true; // b.cond
    if ((w & 0x7E000000u) == 0x34000000u) return true; // cbz / cbnz
    if ((w & 0x7E000000u) == 0x36000000u) return true; // tbz / tbnz
    return false;
}

[[nodiscard]] bool writesTimerGPReg32(uint32_t w, uint8_t reg) noexcept {
    if (reg >= 31u) return false;
    if (auto const mz = decMovzW(w); mz && mz->rd == reg) return true;
    if (auto const mvW = decMovWReg(w); mvW && mvW->dst == reg) return true;
    if (decMovWWzr(w) == reg) return true;
    if (auto const mvX = decMovXReg(w); mvX && mvX->dst == reg) return true;
    if (auto const ldw = decLdrWUimm(w); ldw && ldw->rt == reg) return true;
    if (auto const ldx = decLdrXUimm(w); ldx && ldx->rt == reg) return true;
    if (auto const ldb = decLdrbUimm(w); ldb && ldb->rt == reg) return true;
    if (auto const add = decAddXUimm(w); add && add->rd == reg) return true;
    if (auto const sub = decSubXUimm(w); sub && sub->rd == reg) return true;
    if (auto const fc = decFcvtzsWS(w); fc && fc->dst == reg) return true;
    if (auto const cs = decCselW(w); cs && cs->rd == reg) return true;
    return false;
}

void extractTimerAdvanceTimeOffsets(RuntimeImage const& img, AndroidGameAnchors& out) {
    if (out.timerAdvanceTimeVa == 0) return;
    // funcBounds can close early on an inner ret, so scan a fixed window and stop at a new prologue.
    auto const [ins, cnt] = img.getInsns(out.timerAdvanceTimeVa, 256u);
    if (!ins || cnt == 0u) return;

    size_t scanCnt = cnt;
    for (size_t i = 8u; i < cnt; ++i) {
        uint32_t const prev      = ins[i - 1u];
        bool const     prevEnded = prev == kInsnRet || (decBBl(prev, 0) && !decBBl(prev, 0)->isBl);
        if (!prevEnded) continue;
        auto const stpPre = decStpXPreIndex(ins[i]);
        auto const subSp  = decSubXUimm(ins[i]);
        if ((stpPre && stpPre->rn == 31u) || (subSp && subSp->rd == 31u && subSp->rn == 31u) || ins[i] == 0xD503237Fu) {
            scanCnt = i;
            break;
        }
    }

    // Track registers holding Timer* `this` (starts in x0, typically copied to callee-saved x19/x20).
    std::vector<uint32_t> baseMaskAt(scanCnt, 0u);
    uint32_t              timerRegs = 1u << 0;
    for (size_t i = 0; i < scanCnt; ++i) {
        baseMaskAt[i]    = timerRegs;
        uint32_t const w = ins[i];
        if (auto const mv = decMovXReg(w); mv && mv->dst < 31u) {
            if (mv->src < 31u && (timerRegs & (1u << mv->src)) != 0u) {
                timerRegs |= (1u << mv->dst);
            } else {
                timerRegs &= ~(1u << mv->dst);
            }
        } else if (auto const add = decAddXUimm(w); add && add->rd < 31u) {
            if (add->imm == 0 && add->rn < 31u && (timerRegs & (1u << add->rn)) != 0u) {
                timerRegs |= (1u << add->rd);
            } else {
                timerRegs &= ~(1u << add->rd);
            }
        } else if (auto const br = decBBl(w, 0); br && br->isBl) {
            timerRegs &= ~0x7FFFFu; // caller-saved x0..x18 clobbered
        } else if (auto const rbr = decBrBlr(w); rbr && rbr->isBlr) {
            timerRegs &= ~0x7FFFFu; // caller-saved x0..x18 clobbered
        } else {
            auto clearReg = [&](uint8_t reg) {
                if (reg < 31u) timerRegs &= ~(1u << reg);
            };
            if (auto const sub = decSubXUimm(w)) clearReg(sub->rd);
            else if (auto const addHi = decAddXUimmLsl12(w)) clearReg(addHi->rd);
            else if (auto const adrp = decAdrp(w, 0)) clearReg(adrp->rd);
            else if (auto const mz = decMovzW(w)) clearReg(mz->rd);
            else if (auto const ld = decLdrXUimm(w); ld && ld->rn != 31u) clearReg(ld->rt);
            else if (auto const ldw = decLdrWUimm(w); ldw && ldw->rn != 31u) clearReg(ldw->rt);
            else if (auto const ldb = decLdrbUimm(w); ldb && ldb->rn != 31u) clearReg(ldb->rt);
            else if (auto const mvW = decMovWReg(w)) clearReg(mvW->dst);
        }
    }

    constexpr int32_t kMaxTimerFieldOff = 0x60;
    auto const isValidOff = [](int32_t off) noexcept { return off >= 0 && off <= kMaxTimerFieldOff && (off % 4) == 0; };
    auto const isBaseAt   = [&](size_t idx, uint8_t reg) noexcept {
        return reg < 31u && (baseMaskAt[idx] & (1u << reg)) != 0u;
    };

    std::set<int32_t> earlyTicksCands;
    std::set<int32_t> fcvtTicksCands;
    for (size_t i = 0; i < scanCnt; ++i) {
        if (auto const reg1 = decMovWImm1(ins[i])) {
            uint8_t const wN  = *reg1;
            size_t const  end = std::min(scanCnt, i + 6u);
            for (size_t j = i + 1u; j < end; ++j) {
                uint32_t const wj = ins[j];
                if (isTimerControlFlowInsn(wj)) break;
                if (auto const st = decStrWUimm(wj); st && st->rt == wN && isBaseAt(j, st->rn) && isValidOff(st->off)) {
                    earlyTicksCands.insert(st->off);
                    break;
                }
                if (writesTimerGPReg32(wj, wN)) break;
            }
        }

        if (auto const fcvt = decFcvtzsWS(ins[i]); fcvt && fcvt->dst < 31u) {
            uint8_t const wN     = fcvt->dst;
            size_t const  cmpEnd = std::min(scanCnt, i + 8u);
            size_t        cmpIdx = scanCnt;
            for (size_t j = i + 1u; j < cmpEnd; ++j) {
                if (auto const cmpRn = decCmpWImm(ins[j], 0xAu); cmpRn && *cmpRn == wN) {
                    cmpIdx = j;
                    break;
                }
                if (writesTimerGPReg32(ins[j], wN)) break;
            }
            if (cmpIdx < scanCnt) {
                uint32_t     tickRegs = 1u << wN;
                size_t const strEnd   = std::min(scanCnt, cmpIdx + 12u);
                for (size_t k = i + 1u; k < strEnd; ++k) {
                    uint32_t const wk = ins[k];
                    if (wk == kInsnRet) break;
                    if (auto const br = decBBl(wk, 0); br && br->isBl) break;
                    if (auto const rbr = decBrBlr(wk); rbr && rbr->isBlr) break;
                    if (auto const st = decStrWUimm(wk); st && st->rt < 31u && (tickRegs & (1u << st->rt)) != 0u
                                                         && isBaseAt(k, st->rn) && isValidOff(st->off)) {
                        fcvtTicksCands.insert(st->off);
                        break;
                    }
                    if (auto const cs = decCselW(wk); cs && cs->rd < 31u) {
                        if ((cs->rn < 31u && (tickRegs & (1u << cs->rn)) != 0u)
                            || (cs->rm < 31u && (tickRegs & (1u << cs->rm)) != 0u)) {
                            tickRegs |= (1u << cs->rd);
                        } else {
                            tickRegs &= ~(1u << cs->rd);
                        }
                    } else if (auto const mv = decMovWReg(wk); mv && mv->dst < 31u) {
                        if (mv->src < 31u && (tickRegs & (1u << mv->src)) != 0u) {
                            tickRegs |= (1u << mv->dst);
                        } else {
                            tickRegs &= ~(1u << mv->dst);
                        }
                    }
                }
            }
        }
    }

    int32_t ticksOff = -1;
    if (fcvtTicksCands.size() == 1u) {
        int32_t const cand = *fcvtTicksCands.begin();
        if (earlyTicksCands.empty() || earlyTicksCands.count(cand) != 0u) {
            ticksOff = cand;
        }
    } else if (fcvtTicksCands.empty() && earlyTicksCands.size() == 1u) {
        ticksOff = *earlyTicksCands.begin();
    } else if (!fcvtTicksCands.empty() && !earlyTicksCands.empty()) {
        std::vector<int32_t> common;
        for (int32_t off : fcvtTicksCands) {
            if (earlyTicksCands.count(off) != 0u) common.push_back(off);
        }
        if (common.size() == 1u) ticksOff = common[0];
    }

    if (ticksOff < 0) {
        out.notes.push_back(
            "Timer::advanceTime: mTicks offset unresolved (early=" + std::to_string(earlyTicksCands.size())
            + ", fcvtzs=" + std::to_string(fcvtTicksCands.size()) + ")"
        );
        return;
    }
    out.timerTicksOff = ticksOff;

    std::set<std::pair<int32_t, int32_t>> alphaPassedCands;
    for (size_t i = 0; i < scanCnt; ++i) {
        auto const stZ = decStrWUimm(ins[i]);
        if (!stZ || stZ->rt != 31u || !isBaseAt(i, stZ->rn) || stZ->off != ticksOff) continue;

        std::vector<int32_t> floatOffs;
        size_t const         end = std::min(scanCnt, i + 10u);
        for (size_t j = i + 1u; j < end; ++j) {
            uint32_t const wj = ins[j];
            if (isTimerControlFlowInsn(wj)) break;
            if (auto const stW = decStrWUimm(wj); stW && isBaseAt(j, stW->rn) && stW->off == ticksOff) break;
            if (auto const stS = decStrSUimm(wj); stS && isBaseAt(j, stS->rn) && isValidOff(stS->off)
                                                  && stS->off != ticksOff && stS->off != out.timerTimeScaleOff
                                                  && stS->off != out.timerTicksPerSecondOff) {
                if (std::find(floatOffs.begin(), floatOffs.end(), stS->off) == floatOffs.end()) {
                    floatOffs.push_back(stS->off);
                    if (floatOffs.size() == 2u) break;
                }
            }
        }
        if (floatOffs.size() == 2u && floatOffs[0] < floatOffs[1]) {
            alphaPassedCands.emplace(floatOffs[0], floatOffs[1]);
        }
    }

    if (alphaPassedCands.size() == 1u) {
        out.timerAlphaOff      = alphaPassedCands.begin()->first;
        out.timerPassedTimeOff = alphaPassedCands.begin()->second;
    } else {
        out.notes.push_back(
            "Timer::advanceTime: mAlpha/mPassedTime offsets expected 1 candidate pair, got "
            + std::to_string(alphaPassedCands.size())
        );
    }
}

// clang-format off
#include "playback/platform/android/runtime/AndroidPacketAnchorsChunkMove.inl"
#include "playback/platform/android/runtime/AndroidPacketAnchorsPlayerGame.inl"
#include "playback/platform/android/runtime/AndroidPacketAnchorsEnvActor.inl"
#include "playback/platform/android/runtime/AndroidPacketAnchorsUiContainer.inl"
#include "playback/platform/android/runtime/AndroidPacketAnchorsRemapCore.inl"
#include "playback/platform/android/runtime/AndroidPacketAnchorsRemapExt.inl"
// clang-format on

// Body is in the anonymous namespace reopened after the field table below. Declaring it here,
// in this same namespace, makes the call bind to that body instead of an undefined external symbol.
void logAnchorStats(AndroidGameAnchors const& anchors);

// The constructor clears the active flag and previous weak pointer, then passes
// a temporary weak pointer on the stack to set(this, temporary).
[[nodiscard]] bool isScopedItemRegistryCtor(RuntimeImage const& img, uintptr_t fn, uintptr_t set = 0) {
    auto const [size, ins, count] = img.getFuncInsns(fn, 128);
    bool activeZero = false, weakZero = false;
    int  temporary = -1;
    for (size_t i = 0; i < count; ++i) {
        // STRB WZR, [X0], #8 followed by an outlined weak pointer initializer.
        if (ins[i] == 0x3800841fu && i + 1 < count) {
            auto b = decBBl(ins[i + 1], fn + (i + 1) * 4);
            if (!b || !b->isBl) return false;
            auto [body, n] = img.getInsns(b->target, 1);
            if (!n) return false;
            auto s     = decStpXSigned(body[0]);
            activeZero = weakZero = s && !s->rn && !s->off && s->rt1 == 31 && s->rt2 == 31;
        }
        if (auto s = decStrbUimm(ins[i]); s && s->rn == 0 && s->off == 0 && s->rt == 31) activeZero = true;
        if (auto s = decStpXSigned(ins[i]); s && s->rn == 0 && s->off == 8 && s->rt1 == 31 && s->rt2 == 31)
            weakZero = true;
        if (auto a = decAddXUimm(ins[i]); a && a->rd == 1 && a->rn == 31) temporary = a->imm;
        if (auto b = decBBl(ins[i], fn + i * 4); b && b->isBl) {
            if (!activeZero || !weakZero) return false;
            if (temporary >= 0 && img.isText(b->target) && (!set || set == b->target)) {
                for (size_t j = i; j && i - j < 8; --j) {
                    auto s = decStpXSigned(ins[j - 1]);
                    if (s && s->rn == 31 && s->off == temporary) return true;
                }
            }
            temporary = -1;
        }
    }
    return false;
}

struct RegistryCleanup {
    uintptr_t reset   = 0;
    uintptr_t release = 0;
};

[[nodiscard]] RegistryCleanup registryCleanup(RuntimeImage const& img, uintptr_t fn) {
    auto const [size, ins, count] = img.getFuncInsns(fn, 32);
    if (size > 32 * sizeof(uint32_t)) return {};
    int       saved    = -1;
    uintptr_t reset    = 0;
    uintptr_t skip     = 0;
    bool      outlined = false;
    for (size_t i = 0; i < count; ++i) {
        uintptr_t const pc = fn + i * 4;
        if (skip && pc >= skip) break;
        if (!reset) {
            if (auto m = decMovXReg(ins[i]); m && m->src == 0 && m->dst >= 19 && m->dst <= 28) saved = m->dst;
        } else if (i + 1 < count) {
            if (auto a = decAddXUimm(ins[i]); a && !a->rd && a->rn == saved && a->imm == 8) outlined = true;
            auto l = decLdrXUimm(ins[i]);
            auto z = decCbzX(ins[i + 1], pc + 4);
            if (l && l->rt == 0 && l->rn == saved && l->off == 16 && z && z->reg == 0) skip = z->target;
        }
        if (auto b = decBBl(ins[i], pc)) {
            if (!img.isText(b->target)) return {};
            if (skip) return {reset, b->target};
            if (outlined) {
                auto [body, n] = img.getInsns(b->target, 3);
                if (n < 3) return {};
                auto l    = decLdrXUimm(body[0]);
                auto z    = decCbzX(body[1], b->target + 4);
                auto tail = decBBl(body[2], b->target + 8);
                if (l && !l->rt && !l->rn && l->off == 8 && z && !z->reg && tail && img.isText(tail->target))
                    return {reset, tail->target};
                return {};
            }
            if (reset || saved < 0 || !b->isBl) return {};
            reset = b->target;
        }
    }
    return {};
}

struct RegistryTls {
    uintptr_t           helper = 0;
    std::set<uintptr_t> descriptors;
    bool                returnsPair = false;
};

[[nodiscard]] RegistryTls registryTls(RuntimeImage const& img, uintptr_t fn, uintptr_t helper = 0) {
    auto const [size, ins, count] = img.getFuncInsns(fn, 128);
    RegistryTls tls;
    tls.helper = helper;
    int result = -1;
    for (size_t i = 0; i < count; ++i) {
        if (auto m = decMovXReg(ins[i]); m && m->src == 8 && m->dst >= 19 && m->dst <= 28) result = m->dst;
        if (auto s = decStpXSigned(ins[i]); s && s->rn == result && s->off == 0) tls.returnsPair = true;
        // The pair copy can also be outlined as copy(savedResult, &temporary).
        if (auto m = decMovXReg(ins[i]); m && !m->dst && m->src == result && i + 1 < count) {
            auto b = decBBl(ins[i + 1], fn + (i + 1) * 4);
            if (!b || !b->isBl) continue;
            auto [body, n] = img.getInsns(b->target, 2);
            if (n < 2) continue;
            auto l = decLdpXSigned(body[0]);
            auto s = decStpXSigned(body[1]);
            if (l && s && l->rn == 1 && !l->off && !s->rn && !s->off && l->rt1 == s->rt1 && l->rt2 == s->rt2)
                tls.returnsPair = true;
        }
        auto page = decAdrp(ins[i], fn + i * 4);
        if (!page || i + 2 >= count) continue;
        auto add = decAddXUimm(ins[i + 1]);
        if (!add || add->rn != page->rd || add->rd != 0) continue;
        // A save of the indirect result register can be scheduled before BL.
        for (size_t j = i + 2; j < count && j <= i + 4; ++j) {
            auto b = decBBl(ins[j], fn + j * 4);
            if (!b) continue;
            if (b->isBl && img.isText(b->target)) {
                if (!tls.helper) tls.helper = b->target;
                if (b->target == tls.helper) tls.descriptors.insert(page->page + add->imm);
            }
            break;
        }
    }
    return tls;
}

[[nodiscard]] uintptr_t findItemRegistryGet(RuntimeImage const& img, uintptr_t reset) {
    auto const tls = registryTls(img, reset);
    if (tls.descriptors.size() != 2) return 0;
    constexpr uintptr_t radius = 0x4000;
    auto      it    = std::lower_bound(img.ehStarts.begin(), img.ehStarts.end(), reset - std::min(reset, radius));
    uintptr_t match = 0;
    for (; it != img.ehStarts.end() && *it <= reset + radius; ++it) {
        if (*it == reset) continue;
        auto const candidate = registryTls(img, *it, tls.helper);
        if (!candidate.returnsPair || candidate.descriptors != tls.descriptors) continue;
        if (match && match != *it) return 0;
        match = *it;
    }
    return match;
}

void resolveScopedItemRegistryAnchors(RuntimeImage const& img, AndroidGameAnchors& out, uintptr_t frame) {
    auto const [size, ins, count] = img.getFuncInsns(frame, 8192);
    struct StackCall {
        uintptr_t fn;
        int       slot;
        int       source;
    };
    std::vector<StackCall> calls;
    for (size_t i = 0; i < count; ++i) {
        auto b = decBBl(ins[i], frame + i * 4);
        if (!b || !b->isBl || !img.isText(b->target)) continue;
        int args[] = {-1, -1};
        for (size_t j = i; j && i - j < 8; --j) {
            auto w = ins[j - 1];
            if (decBBl(w, frame + (j - 1) * 4) || decBrBlr(w)) break;
            if (auto a = decAddXUimm(w); a && a->rn == 31 && a->rd < 2 && args[a->rd] < 0) args[a->rd] = a->imm;
        }
        if (args[0] >= 0) calls.push_back({b->target, args[0], args[1]});
    }
    for (auto ctor = calls.begin(); ctor != calls.end(); ++ctor) {
        if (ctor->source < 0 || ctor->slot - ctor->source != 16 || !isScopedItemRegistryCtor(img, ctor->fn)) continue;
        for (auto dtor = std::next(ctor); dtor != calls.end(); ++dtor) {
            if (dtor->slot != ctor->slot || dtor->fn == ctor->fn) continue;
            auto const cleanup = registryCleanup(img, dtor->fn);
            if (!cleanup.reset) continue;
            out.scopedItemRegistryCtorVa = ctor->fn;
            out.scopedItemRegistryDtorVa = dtor->fn;
            out.weakPtrReleaseWeakVa     = cleanup.release;
            out.itemRegistryGetVa        = findItemRegistryGet(img, cleanup.reset);
            return;
        }
    }
    // Inlined scope management calls set and reset directly on the same stack
    // slot. Recover the out-of-line wrappers by matching their callees.
    for (auto set = calls.begin(); set != calls.end(); ++set) {
        for (auto reset = std::next(set); reset != calls.end(); ++reset) {
            if (reset->slot != set->slot || reset->fn == set->fn) continue;
            auto get = findItemRegistryGet(img, reset->fn);
            if (!get) continue;
            uintptr_t ctor = 0, dtor = 0, release = 0;
            auto      it = std::lower_bound(img.ehStarts.begin(), img.ehStarts.end(), reset->fn - 0x4000u);
            for (; it != img.ehStarts.end() && *it <= reset->fn + 0x4000u; ++it) {
                if (isScopedItemRegistryCtor(img, *it, set->fn)) ctor = *it;
                if (auto c = registryCleanup(img, *it); c.reset == reset->fn) {
                    dtor    = *it;
                    release = c.release;
                }
            }
            if (!ctor || !dtor) continue;
            out.scopedItemRegistryCtorVa = ctor;
            out.scopedItemRegistryDtorVa = dtor;
            out.weakPtrReleaseWeakVa     = release;
            out.itemRegistryGetVa        = get;
            return;
        }
    }
}

[[nodiscard]] AndroidGameAnchors resolveFromRuntimeImage(RuntimeImage& img, bool emitLogs = true) {
    auto const         t0 = std::chrono::steady_clock::now();
    AndroidGameAnchors out;

    if (!img.found) {
        out.errors.push_back("libminecraftpe.so not loaded");
        return out;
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

    auto addErr = [&out](std::string msg) { out.errors.push_back(std::move(msg)); };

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
    static constexpr std::string_view kStrLrcRenderSky         = "Level renderer camera - Render sky";
    static constexpr std::string_view kStrLrcRenderClouds      = "Level renderer camera - Render clouds";
    static constexpr std::string_view kStrRenderChunkBuild     = "Render Chunk Build";
    static constexpr std::string_view kStrNoRendererFound =
        "No renderer found - have you set the entity's description:identifier correctly?";
    static constexpr std::string_view kStrRprBindZts =
        "NSt6__ndk110__function6__funcINS_6__bindIM13MinecraftGameKFR23IResourcePackRepositoryvEJPS3_EEENS_"
        "9allocatorIS9_EEFS5_vEEE";

    auto const exactCache = img.findRodataCstrExactBatch({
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

    std::unordered_map<std::string, VtableCandidate> vtables;

    auto resolveRequired = [&](std::string const& key, std::initializer_list<char const*> names, bool required) {
        auto [matched, cand] = img.resolvePrimaryFromAlternates(names, &exactCache);
        if (cand) {
            vtables.emplace(key, std::move(*cand));
            return matched;
        }
        if (required) {
            addErr("RTTI " + key + ": primary vtable not found");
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
        auto it = vtables.find(key);
        if (it != vtables.end()) {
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
    if (auto it = vtables.find("ScreenController"); it != vtables.end()) {
        out.vtableScreenController = it->second.vtable;
        out.scSlotCount            = it->second.slots.size();
    }
    if (auto it = vtables.find("PauseScreenController"); it != vtables.end()) {
        out.vtablePauseScreenController = it->second.vtable;
        out.pscSlotCount                = it->second.slots.size();
    }
    if (auto it = vtables.find("HudScreenController"); it != vtables.end()) {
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

    static std::vector<uintptr_t> const kEmptySlots;
    auto                                getSlots = [&](char const* key) -> std::vector<uintptr_t> const& {
        auto it = vtables.find(key);
        return (it != vtables.end()) ? it->second.slots : kEmptySlots;
    };

    auto const& ciSlots  = getSlots("ClientInstance");
    auto const& mgSlots  = getSlots("MinecraftGame");
    auto const& mcSlots  = getSlots("Minecraft");
    auto const& lvSlots  = getSlots("Level");
    auto const& slvSlots = getSlots("ServerLevel");
    auto const& clvSlots = getSlots("ClientLevel");
    auto const& acSlots  = getSlots("Actor");
    auto const& plSlots  = getSlots("Player");
    auto const& lpSlots  = getSlots("LocalPlayer");
    auto const& optSlots = getSlots("Options");
    auto const& lrpSlots = getSlots("LevelRendererPlayer");
    auto const& lrcSlots = getSlots("LevelRendererCamera");
    auto const& lpsSlots = getSlots("LoopbackPacketSender");
    auto const& cnhSlots = getSlots("ClientNetworkHandler");
    if (auto const& tag = getSlots("CompoundTag"); tag.size() > 1 && img.isText(tag[1])) {
        out.compoundTagDeletingDtorVa = tag[1]; // Itanium D0.
    }
    if (auto const& stack = getSlots("ItemStack"); !stack.empty() && img.isText(stack.front())) {
        out.itemStackDtorVa = stack.front(); // Itanium D1.
    }
    auto const& scSlots      = getSlots("ScreenController");
    auto const& mscSlots     = getSlots("MinecraftScreenController");
    auto const& smscSlots    = getSlots("StartMenuScreenController");
    auto const& pscSlots     = getSlots("PauseScreenController");
    auto const& hscSlots     = getSlots("HudScreenController");
    auto const& uiSceneSlots = getSlots("UIScene");
    auto const& peSlots      = getSlots("ParticleEngine");
    auto const& pseSlots     = getSlots("ParticleSystemEngine");
    auto const& ssfSlots     = getSlots("SoundSystemFMOD");
    auto const& msmSlots     = getSlots("MinecraftScreenModel");
    auto const& llcSlots     = getSlots("LevelListCache");
    auto const& bgfxGlSlots  = getSlots("RendererContextGL");
    (void)pscSlots;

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

    auto const ciMap  = buildFnMap(ciSlots);
    auto const lvMap  = buildFnMap(lvSlots);
    auto const lrpMap = buildFnMap(lrpSlots);
    auto const lrcMap = buildFnMap(lrcSlots);

    // -------------------------------------------------------------------------
    // 2. Collect Lambda RTTIs & Batch ADRP+ADD Xref Scan (1 pass over .text)
    // -------------------------------------------------------------------------
    auto lookupExact = [&exactCache](std::string_view key) -> std::vector<uintptr_t> {
        if (auto it = exactCache.find(key); it != exactCache.end()) {
            return it->second;
        }
        return {};
    };

    std::vector<uintptr_t>                       hitsIgpsRender = lookupExact(kStrIgpsRender);
    std::vector<RuntimeImage::RodataSubstrQuery> substrQueries  = {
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
    bool const needIgpsSubstr = hitsIgpsRender.empty();
    if (needIgpsSubstr) {
        substrQueries.push_back({"InGamePlayScreen::_renderLevel(", 5u});
    }
    auto substrResults = img.findRodataCstrSubstrBatch(substrQueries);

    auto const& subHitsLvIlgd    = substrResults[0];
    auto const& subHitsLp        = substrResults[1];
    auto const& subHitsGev       = substrResults[2];
    auto const& subHitsPreRender = substrResults[3];
    auto const& subHitsLrcRender = substrResults[4];
    auto const& pickHits         = substrResults[5];
    auto        blockHits        = std::move(substrResults[6]);
    std::erase_if(blockHits, [](auto const& hit) {
        return hit.second.find("LegacyClientNetworkHandler") == std::string::npos
            || hit.second.find("R11BlockSource") == std::string::npos;
    });
    auto updateHits = std::move(substrResults[7]);
    std::erase_if(updateHits, [](auto const& hit) {
        return hit.second.find("ClientNetworkHandler") == std::string::npos
            || hit.second.find("R11BlockSource") == std::string::npos;
    });
    if (needIgpsSubstr) {
        for (auto const& [va, txt] : substrResults.back()) {
            (void)txt;
            hitsIgpsRender.push_back(va);
        }
    }
    std::vector<std::string_view> lambdaZtsQueries;
    auto                          appendZtsQueries = [&lambdaZtsQueries](auto const& hits) {
        for (auto const& [va, ztsStr] : hits) {
            (void)va;
            lambdaZtsQueries.push_back(ztsStr);
        }
    };
    appendZtsQueries(subHitsLvIlgd);
    appendZtsQueries(subHitsLp);
    appendZtsQueries(subHitsGev);
    appendZtsQueries(pickHits);
    appendZtsQueries(blockHits);
    appendZtsQueries(updateHits);
    appendZtsQueries(substrResults[8]);
    appendZtsQueries(substrResults[9]);
    appendZtsQueries(substrResults[10]);
    RodataExactCache const lambdaExactCache = img.findRodataCstrExactBatch(lambdaZtsQueries);

    auto collectLambdaVtablesFromHits = [&](std::vector<std::pair<uintptr_t, std::string>> const& hits) {
        std::vector<uintptr_t> vts;
        for (auto const& [va, ztsStr] : hits) {
            (void)va;
            for (auto const& cand : img.resolvePrimaryVtable(ztsStr, &lambdaExactCache)) {
                vts.push_back(cand.vtable);
            }
        }
        return vts;
    };

    auto collectLambdaSlot6FromHits = [&](std::vector<std::pair<uintptr_t, std::string>> const& hits) {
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
    };

    auto const lvIlgdLamVts   = collectLambdaVtablesFromHits(subHitsLvIlgd);
    auto const lpLamSlot6Fns  = collectLambdaSlot6FromHits(subHitsLp);
    auto const gevLamSlot6Fns = collectLambdaSlot6FromHits(subHitsGev);

    auto const hitsPtr                        = lookupExact(kStrPtr);
    auto const hitsReqLeave                   = lookupExact(kStrReqLeave);
    auto const hitsReqLeaveAsy                = lookupExact(kStrReqLeaveAsy);
    auto const hitsPauseScreen                = lookupExact(kStrPauseScreen);
    auto const hitsNoBlockSource              = lookupExact(kStrNoBlockSource);
    auto const hitsProgressScreen             = lookupExact(kStrProgressScreen);
    auto const hitsWorldLoadingProgressScreen = lookupExact(kStrWorldLoadingProgressScreen);
    auto const hitsLvTick                     = lookupExact(kStrLvTick);
    auto const hitsHideHud                    = lookupExact(kStrHideHud);

    auto const  hitsMcFrameUpdateUpper = lookupExact(kStrMcFrameUpdate);
    auto const  hitsMcFrameUpdateLower = lookupExact(kStrMcFrameUpdateLower);
    auto const& hitsMcFrameUpdate  = hitsMcFrameUpdateUpper.empty() ? hitsMcFrameUpdateLower : hitsMcFrameUpdateUpper;
    auto const  hitsMcOuterUpdate  = lookupExact(kStrMcOuterUpdate);
    auto const  hitsUpdateGraphics = lookupExact(kStrUpdateGraphics);
    auto const  hitsClearColorDepthScene = lookupExact(kStrClearColorDepthScene);
    auto const  hitsLrcRenderSky         = lookupExact(kStrLrcRenderSky);
    auto const  hitsLrcRenderClouds      = lookupExact(kStrLrcRenderClouds);
    auto const  hitsRenderChunkBuild     = lookupExact(kStrRenderChunkBuild);
    auto const  hitsNoRendererFound      = lookupExact(kStrNoRendererFound);

    std::vector<uintptr_t> hitsPreRenderUpdate;
    for (auto const& [va, txt] : subHitsPreRender) {
        (void)txt;
        hitsPreRenderUpdate.push_back(va);
    }
    std::vector<uintptr_t> hitsLrcRender;
    for (auto const& [va, txt] : subHitsLrcRender) {
        (void)txt;
        hitsLrcRender.push_back(va);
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

    auto const extraLvTickScope = collectScopeStructTargets(hitsLvTick);
    auto const extraIgpsScope   = collectScopeStructTargets(hitsIgpsRender);
    auto const extraPreScope    = collectScopeStructTargets(hitsPreRenderUpdate);
    auto const extraRenScope    = collectScopeStructTargets(hitsLrcRender);

    // Emplace helpers for MinecraftPackets::createPacket
    std::vector<uintptr_t> emplaceVts;
    for (char const* ez : kEmplaceZts) {
        auto cands = img.resolvePrimaryVtable(ez, &exactCache);
        if (cands.size() == 1u) {
            emplaceVts.push_back(cands[0].vtable);
        }
    }

    std::vector<uintptr_t> allXrefTargets;
    auto                   appendVec = [&allXrefTargets](std::vector<uintptr_t> const& v) {
        allXrefTargets.insert(allXrefTargets.end(), v.begin(), v.end());
    };
    appendVec(lvIlgdLamVts);
    appendVec(hitsPtr);
    appendVec(hitsReqLeave);
    appendVec(hitsReqLeaveAsy);
    appendVec(hitsPauseScreen);
    appendVec(hitsNoBlockSource);
    auto const pickVts = collectLambdaVtablesFromHits(pickHits);
    appendVec(pickVts);
    auto const sizeVts = collectLambdaVtablesFromHits(substrResults[8]);
    appendVec(sizeVts);
    auto const uiSizeVts = collectLambdaVtablesFromHits(substrResults[9]);
    appendVec(uiSizeVts);
    auto const uiSizeAndScaleVts = collectLambdaVtablesFromHits(substrResults[10]);
    appendVec(uiSizeAndScaleVts);
    std::vector<uintptr_t> popEventVts;
    for (auto const& cand : img.resolvePrimaryVtable(kPopEventZts, &exactCache)) {
        popEventVts.push_back(cand.vtable);
    }
    appendVec(popEventVts);
    appendVec(hitsProgressScreen);
    appendVec(hitsWorldLoadingProgressScreen);
    appendVec(hitsLvTick);
    appendVec(hitsHideHud);
    appendVec(hitsMcFrameUpdateUpper);
    appendVec(hitsMcFrameUpdateLower);
    appendVec(hitsMcOuterUpdate);
    appendVec(hitsUpdateGraphics);
    appendVec(hitsClearColorDepthScene);
    appendVec(hitsLrcRenderSky);
    appendVec(hitsLrcRenderClouds);
    appendVec(hitsRenderChunkBuild);
    appendVec(hitsNoRendererFound);
    appendVec(extraLvTickScope);
    appendVec(hitsIgpsRender);
    appendVec(extraIgpsScope);
    appendVec(hitsPreRenderUpdate);
    appendVec(extraPreScope);
    appendVec(hitsLrcRender);
    appendVec(extraRenScope);
    std::vector<uintptr_t> rprBindVts;
    for (auto const& cand : img.resolvePrimaryVtable(kStrRprBindZts, &exactCache)) {
        rprBindVts.push_back(cand.vtable);
    }

    appendVec(emplaceVts);
    appendVec(rprBindVts);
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
    RodataExactCache              nbtKeys;
    std::vector<std::string_view> nbtTailQueries;
    for (std::string_view key : kNbtKeyNames) {
        auto& vas = nbtKeys[key];
        vas       = lookupExact(key);
        if (vas.empty()) nbtTailQueries.push_back(key);
    }
    if (!nbtTailQueries.empty()) {
        auto tailCache = img.findRodataCstrTailBatch(nbtTailQueries);
        for (std::string_view key : nbtTailQueries) {
            nbtKeys[key] = std::move(tailCache[key]);
        }
    }
    for (std::string_view key : kNbtKeyNames) {
        appendVec(nbtKeys[key]);
    }

    auto const xrefMap = img.findAdrpAddXrefsBatch(allXrefTargets, 16u);

    auto collectXrefs = [&xrefMap](std::vector<uintptr_t> const& vas) {
        std::vector<uintptr_t> pcs;
        for (uintptr_t va : vas) {
            auto it = xrefMap.find(va);
            if (it != xrefMap.end()) {
                pcs.insert(pcs.end(), it->second.begin(), it->second.end());
            }
        }
        return pcs;
    };

    auto nbtKeyCandidates = [&](std::initializer_list<std::string_view> keys) -> std::vector<uintptr_t> {
        std::unordered_map<uintptr_t, size_t> hits;
        for (auto key : keys) {
            std::set<uintptr_t> functions;
            for (auto pc : collectXrefs(nbtKeys.at(key))) functions.insert(img.funcBounds(pc).first);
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
    out.nbtIoReadVa = resolveNbtRead(img, out.vtableStringByteInput, collectXrefs({out.vtableStringByteInput}));

    auto slotsFromXrefs = [&](std::vector<uintptr_t> const& pcs, std::unordered_map<uintptr_t, int> const& fnToSlot) {
        std::set<int> slots;
        for (uintptr_t pc : pcs) {
            uintptr_t const fst = img.funcBounds(pc).first;
            auto            it  = fnToSlot.find(fst);
            if (it != fnToSlot.end()) slots.insert(it->second);
        }
        return std::vector<int>(slots.begin(), slots.end());
    };

    resolveViewport(img, out, ciSlots);
    auto resolveSize = [&](std::vector<uintptr_t> const& vts, int& slot, uintptr_t& va) {
        std::set<uintptr_t> functions;
        for (auto pc : collectXrefs(vts)) functions.insert(img.funcBounds(pc).first);
        std::vector<int> matches;
        for (size_t i = 0; i < std::min<size_t>(256, mgSlots.size()); ++i) {
            if (functions.count(mgSlots[i])) matches.push_back(static_cast<int>(i));
        }
        if (matches.size() != 1) return false;
        slot = matches.front();
        va   = mgSlots[slot];
        return true;
    };
    resolveSize(sizeVts, out.mgSetRenderingSizeSlot, out.mgSetRenderingSizeVa);
    if (!resolveSize(uiSizeVts, out.mgSetUiSizeSlot, out.mgSetUiSizeVa)) {
        out.mgSetUiSizeTakesScale = resolveSize(uiSizeAndScaleVts, out.mgSetUiSizeSlot, out.mgSetUiSizeVa);
    }

    auto xrefsViaStrOrScope = [&](std::vector<uintptr_t> const& strVas, std::vector<uintptr_t> const& scopeVas) {
        auto pcs = collectXrefs(strVas);
        if (pcs.empty()) {
            pcs = collectXrefs(scopeVas);
        }
        return pcs;
    };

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
    uintptr_t const lrLo  = (lrMed > 0x80000u) ? (lrMed - 0x80000u) : 0u;
    uintptr_t const lrHi  = (lrMed > 0) ? (lrMed + 0x80000u) : 0u;

    uintptr_t lrpFovVa = 0;
    if (lrLo > 0 && lrHi > lrLo && lrLo >= img.textRange.start && lrHi <= img.textRange.end) {
        std::set<uintptr_t> fovFns;
        auto const*         insns = reinterpret_cast<uint32_t const*>(lrLo);
        size_t const        n     = static_cast<size_t>((lrHi - lrLo) / 4u);
        for (size_t i = 0; i < n; ++i) {
            if (isMovz70f(insns[i])) {
                fovFns.insert(img.funcBounds(lrLo + i * 4u).first);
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
            lrpFovVa        = fovCands[0];
            out.lrpGetFovVa = lrpFovVa;
        } else {
            addErr("LevelRendererPlayer::getFov: expected 1 candidate, got " + std::to_string(fovCands.size()));
        }
    }

    std::set<uintptr_t> guiDataCtorFns;
    if (out.vtableGuiData != 0) {
        auto it = xrefMap.find(out.vtableGuiData);
        if (it != xrefMap.end()) {
            for (uintptr_t pc : it->second) {
                guiDataCtorFns.insert(img.funcBounds(pc).first);
            }
        }
    }

    std::vector<std::set<uintptr_t>> emplaceHelperSets(emplaceVts.size());
    for (size_t ei = 0; ei < emplaceVts.size(); ++ei) {
        auto it = xrefMap.find(emplaceVts[ei]);
        if (it != xrefMap.end()) {
            for (uintptr_t pc : it->second) {
                emplaceHelperSets[ei].insert(img.funcBounds(pc).first);
            }
        }
    }

    // Level::tick structural candidates (computed early so we can check callers in the same batch scan)
    struct LvTickCand {
        int       slot   = -1;
        uintptr_t fn     = 0;
        size_t    size   = 0;
        size_t    blrCnt = 0;
    };
    std::vector<LvTickCand> lvTickStructCands;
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
                    lvTickStructCands.push_back(LvTickCand{static_cast<int>(i), fn, sz, blrCnt});
                }
            }
        }
    }

    // Export frame: MinecraftGame::updateGraphics ("Update Graphics" profiler scope) ->
    // MG+mGameRenderer & GameRenderer::renderCurrentFrame. Resolved before findBranchCallersBatch
    // so renderCurrentFrame rides on the existing single-pass branch caller scan.
    uintptr_t mgUpdateGraphicsBodyVa = 0;
    {
        auto soleFnFromStr = [&](std::vector<uintptr_t> const& strVas) -> uintptr_t {
            std::set<uintptr_t> fns;
            for (uintptr_t pc : collectXrefs(strVas)) {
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

        mgUpdateGraphicsBodyVa = soleFnFromStr(hitsUpdateGraphics);
        std::set<std::pair<int32_t, uintptr_t>> rcfHits;
        if (mgUpdateGraphicsBodyVa != 0) {
            rcfHits = findRenderCurrentFrameIn(mgUpdateGraphicsBodyVa);
        }
        if (rcfHits.empty()) {
            uintptr_t const frameUpdateFn = soleFnFromStr(hitsMcFrameUpdate);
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
    if (lrpFovVa != 0) branchTargets.push_back(lrpFovVa);
    if (out.gameRendererRenderCurrentFrameVa != 0) branchTargets.push_back(out.gameRendererRenderCurrentFrameVa);
    if (out.particleEngineClearVa != 0) branchTargets.push_back(out.particleEngineClearVa);
    for (uintptr_t f : guiDataCtorFns) branchTargets.push_back(f);
    for (auto const& s : emplaceHelperSets) {
        for (uintptr_t f : s) branchTargets.push_back(f);
    }
    for (auto const& c : lvTickStructCands) branchTargets.push_back(c.fn);

    auto const branchCallerMap = img.findBranchCallersBatch(branchTargets);
    if (auto it = branchCallerMap.find(out.itemStackBaseLoadVa); it != branchCallerMap.end()) {
        out.itemStackFromTagVa =
            resolveItemFromTag(img, out.vtableItemStack, collectXrefs({out.vtableItemStack}), it->second);
    }

    // -------------------------------------------------------------------------
    // 4. Core Engine & Lifecycle Anchors
    // -------------------------------------------------------------------------

    // A1) Minecraft::setSimTimeScale / setSimTimePause / getSimPaused / Timer
    {
        std::vector<std::pair<int, uintptr_t>> scaleCands;
        for (size_t idx = 0; idx < mcSlots.size(); ++idx) {
            uintptr_t const fn = mcSlots[idx];
            if (!img.isText(fn)) continue;
            auto const [sz, insns, cnt] = img.getFuncInsns(fn, 40u);
            (void)sz;
            for (size_t j = 0; j < cnt; ++j) {
                auto const rd = isFmovS1_0(insns[j]);
                if (rd && *rd == 1) {
                    scaleCands.emplace_back(static_cast<int>(idx), fn);
                    break;
                }
            }
        }
        if (scaleCands.size() != 1u || scaleCands[0].first <= 0
            || static_cast<size_t>(scaleCands[0].first + 1) >= mcSlots.size()) {
            addErr("Minecraft::setSimTimeScale: expected 1 valid candidate, got " + std::to_string(scaleCands.size()));
        } else {
            int const       sScale    = scaleCands[0].first;
            uintptr_t const fnScale   = scaleCands[0].second;
            out.mcSetSimTimeScaleSlot = sScale;
            out.mcSetSimTimeScaleVa   = fnScale;
            out.mcSetSimTimePauseSlot = sScale - 1;
            out.mcSetSimTimePauseVa   = mcSlots[static_cast<size_t>(sScale - 1)];
            out.mcGetSimPausedSlot    = sScale + 1;
            out.mcGetSimPausedVa      = mcSlots[static_cast<size_t>(sScale + 1)];

            auto const [szScale, insnsScale, cntScale] = img.getFuncInsns(fnScale, 40u);
            int     simTimerReg                        = -1;
            int32_t simTimerOff                        = -1;
            for (size_t j = 0; j < cntScale; ++j) {
                auto const dl = decLdrXUimm(insnsScale[j]);
                if (dl && dl->rn == 0) {
                    simTimerReg = dl->rt;
                    simTimerOff = dl->off;
                    break;
                }
            }
            if (simTimerOff >= 0) {
                out.mcSimTimerOff = simTimerOff;
            } else {
                addErr("Minecraft::mSimTimer: not found in setSimTimeScale");
            }

            std::vector<uintptr_t> blTargets;
            std::vector<uintptr_t> bExtTargets;
            for (size_t j = 0; j < cntScale; ++j) {
                auto const br = decBBl(insnsScale[j], fnScale + j * 4u);
                if (!br) continue;
                if (br->isBl) {
                    blTargets.push_back(br->target);
                } else if (!(br->target >= fnScale && br->target < fnScale + szScale)) {
                    bExtTargets.push_back(br->target);
                }
            }

            if (blTargets.size() == 1u && bExtTargets.size() == 1u) {
                out.timerInlined        = false;
                out.timerGetTimeScaleVa = blTargets[0];
                out.timerSetTimeScaleVa = bExtTargets[0];

                int32_t getOff          = -1;
                auto const [gIns, gCnt] = img.getInsns(out.timerGetTimeScaleVa, 4u);
                if (gCnt >= 2u && gIns[1] == kInsnRet) {
                    if (auto const dl = decLdrSUimm(gIns[0]); dl && dl->rt == 0 && dl->rn == 0) {
                        getOff = dl->off;
                    }
                }
                int32_t setOff               = -1;
                auto const [sSz, sIns, sCnt] = img.getFuncInsns(out.timerSetTimeScaleVa, 20u);
                (void)sSz;
                for (size_t j = 0; j < sCnt; ++j) {
                    if (auto const ds = decStrSUimm(sIns[j]); ds && ds->rn == 0) {
                        setOff = ds->off;
                    }
                }
                if (getOff >= 0 && getOff == setOff) {
                    out.timerTimeScaleOff = getOff;
                } else {
                    addErr("Timer::mTimeScale mismatch between getTimeScale and setTimeScale");
                }
            } else if (blTargets.empty() && bExtTargets.empty() && simTimerReg >= 0) {
                out.timerInlined = true;
                std::set<int32_t> ldrOffs;
                std::set<int32_t> strOffs;
                for (size_t j = 0; j < cntScale; ++j) {
                    if (auto const dl = decLdrSUimm(insnsScale[j]); dl && dl->rn == simTimerReg) {
                        ldrOffs.insert(dl->off);
                    }
                    if (auto const ds = decStrSUimm(insnsScale[j]); ds && ds->rn == simTimerReg) {
                        strOffs.insert(ds->off);
                    }
                }
                std::vector<int32_t> both;
                for (int32_t off : ldrOffs) {
                    if (strOffs.count(off) != 0) both.push_back(off);
                }
                if (both.size() == 1u) {
                    out.timerTimeScaleOff = both[0];
                } else {
                    addErr("Timer::mTimeScale (inlined): expected 1 shared offset");
                }
            } else {
                addErr("Timer::getTimeScale: unexpected branch layout in setSimTimeScale");
            }

            // Timer::mTicksPerSecond via setSimTimePause
            auto const [pSz, pIns, pCnt] = img.getFuncInsns(out.mcSetSimTimePauseVa, 80u);
            (void)pSz;
            std::vector<uintptr_t> pauseBls;
            for (size_t j = 0; j < pCnt; ++j) {
                auto const br = decBBl(pIns[j], out.mcSetSimTimePauseVa + j * 4u);
                if (br && br->isBl) pauseBls.push_back(br->target);
            }
            uint32_t const* scanPtr = pIns;
            size_t          scanCnt = pCnt;
            if (!out.timerInlined && pauseBls.size() >= 2u) {
                auto const [tSz, tIns, tCnt] = img.getFuncInsns(pauseBls[1], 40u);
                (void)tSz;
                if (tIns && tCnt > 0) {
                    scanPtr = tIns;
                    scanCnt = tCnt;
                }
            }
            for (size_t j = 0; j < scanCnt; ++j) {
                auto const dl = decLdrSUimm(scanPtr[j]);
                if (!dl) continue;
                size_t const kEnd    = std::min(scanCnt, j + 6u);
                bool         hasFdiv = false;
                for (size_t k = j + 1u; k < kEnd; ++k) {
                    if (isFdivS(scanPtr[k])) {
                        hasFdiv = true;
                        break;
                    }
                }
                if (hasFdiv) {
                    out.timerTicksPerSecondOff = dl->off;
                    break;
                }
            }
        }
    }

    // Level::setSimPaused and its adjacent getter access the same byte on this.
    {
        int tailSlot = -1;
        if (out.mcSetSimTimePauseVa != 0) {
            auto const [size, ins, count] = img.getFuncInsns(out.mcSetSimTimePauseVa, 80u);
            for (size_t end = count; end >= 2u; --end) {
                auto const br = decBrBlr(ins[end - 1u]);
                if (!br || br->isBlr) continue;
                auto const ld = decLdrXUimm(ins[end - 2u]);
                if (ld && ld->rt == br->rn && ld->off % 8 == 0) {
                    tailSlot = static_cast<int>(ld->off / 8);
                    break;
                }
            }
        }

        int  slot        = -1;
        int  matches     = 0;
        bool tailMatched = false;
        for (size_t i = 0; i + 1u < lvSlots.size(); ++i) {
            auto const [setter, ns] = img.getInsns(lvSlots[i], 2u);
            if (ns != 2u || setter[1] != kInsnRet) continue;
            auto const st = decStrbUimm(setter[0]);
            if (!st || st->rt != 1 || st->rn != 0) continue;
            auto const [getter, ng] = img.getInsns(lvSlots[i + 1u], 2u);
            if (ng != 2u || getter[1] != kInsnRet) continue;
            auto const ld = decLdrbUimm(getter[0]);
            if (!ld || ld->rt != 0 || ld->rn != 0 || ld->off != st->off) continue;
            ++matches;
            slot = static_cast<int>(i);
            if (slot == tailSlot) tailMatched = true;
        }
        if (matches == 1) {
            if (tailSlot >= 0 && !tailMatched) {
                out.notes.push_back(
                    "Level::setSimPaused: pair slot " + std::to_string(slot) + " differs from Minecraft tail slot "
                    + std::to_string(tailSlot)
                );
            }
        } else if (matches > 1) {
            slot = tailMatched ? tailSlot : -1;
        } else if (tailSlot >= 0 && static_cast<size_t>(tailSlot) < lvSlots.size()) {
            auto const target = lvSlots[static_cast<size_t>(tailSlot)];
            if (img.isText(target) && (target & 3u) == 0 && !img.isPltStub(target)) slot = tailSlot;
        }
        if (slot >= 0) {
            out.levelSetSimPausedSlot = slot;
            out.levelSetSimPausedVa   = lvSlots[static_cast<size_t>(slot)];
            if (matches > 0) {
                auto const st = decStrbUimm(*img.getInsns(out.levelSetSimPausedVa, 1u).first);
                out.notes.push_back("Level::mSimPaused offset=" + std::to_string(st->off));
            }
        }
    }

    // A2) ClientInstance::requestLeaveGame & requestLeaveGameAsync
    {
        auto const rlSlots = slotsFromXrefs(collectXrefs(hitsReqLeave), ciMap);
        if (rlSlots.size() == 1u) {
            out.ciRequestLeaveGameSlot = rlSlots[0];
            out.ciRequestLeaveGameVa   = ciSlots[static_cast<size_t>(rlSlots[0])];
        } else {
            addErr("CI::requestLeaveGame: expected 1 slot, got " + std::to_string(rlSlots.size()));
        }

        auto const rlaSlots = slotsFromXrefs(collectXrefs(hitsReqLeaveAsy), ciMap);
        if (rlaSlots.size() == 1u) {
            out.ciRequestLeaveGameAsyncSlot = rlaSlots[0];
            out.ciRequestLeaveGameAsyncVa   = ciSlots[static_cast<size_t>(rlaSlots[0])];
        } else {
            addErr("CI::requestLeaveGameAsync: expected 1 slot, got " + std::to_string(rlaSlots.size()));
        }
    }

    // A3) Level::isLeaveGameDone -> CI::isLeaveGameDone + CI::mMinecraft_off
    {
        auto const lvIlgdSlots = slotsFromXrefs(collectXrefs(lvIlgdLamVts), lvMap);
        if (lvIlgdSlots.size() == 1u) {
            out.levelIsLeaveGameDoneSlot = lvIlgdSlots[0];
            int32_t const lvIlgdVoff     = lvIlgdSlots[0] * 8;

            auto dispatchesLevelIlgd = [&](auto& self, uintptr_t fnVa, int depth) -> bool {
                auto const [sz, insns, cnt] = img.getFuncInsns(fnVa, 24u);
                if (!insns || sz > 0x50u) return false;
                bool                   hasVcall = false;
                bool                   hasRet1  = false;
                std::vector<uintptr_t> tailB;
                for (size_t j = 0; j < cnt; ++j) {
                    uint32_t const w = insns[j];
                    if (auto const dl = decLdrXUimm(w); dl && dl->off == lvIlgdVoff && j + 1u < cnt) {
                        auto const br = decBrBlr(insns[j + 1u]);
                        if (br && !br->isBlr && br->rn == dl->rt) hasVcall = true;
                    }
                    if (w == kInsnMovW0_1 && j + 1u < cnt && insns[j + 1u] == kInsnRet) {
                        hasRet1 = true;
                    }
                    if (auto const brDir = decBBl(w, fnVa + j * 4u);
                        brDir && !brDir->isBl && !(brDir->target >= fnVa && brDir->target < fnVa + sz)) {
                        tailB.push_back(brDir->target);
                    }
                }
                if (hasVcall && hasRet1) return true;
                if (depth > 0 && hasRet1) {
                    for (uintptr_t t : tailB) {
                        if (img.isText(t) && self(self, t, depth - 1)) return true;
                    }
                }
                return false;
            };

            struct IlgdCand {
                int       slot  = -1;
                uintptr_t fn    = 0;
                int32_t   mcOff = -1;
            };
            std::vector<IlgdCand> cands;
            for (size_t idx = 0; idx < ciSlots.size(); ++idx) {
                uintptr_t const fn = ciSlots[idx];
                if (!img.isText(fn)) continue;
                auto const [sz, insns, cnt] = img.getFuncInsns(fn, 24u);
                if (!insns || cnt < 2u) continue;
                auto const d0 = decLdrXUimm(insns[0]);
                if (!d0 || d0->rn != 0) continue;
                if (sz == 8u && d0->rt == 0) {
                    auto const br = decBBl(insns[1], fn + 4u);
                    if (br && !br->isBl && dispatchesLevelIlgd(dispatchesLevelIlgd, br->target, 1)) {
                        cands.push_back({static_cast<int>(idx), fn, d0->off});
                    }
                } else if (sz <= 0x50u && dispatchesLevelIlgd(dispatchesLevelIlgd, fn, 0)) {
                    cands.push_back({static_cast<int>(idx), fn, d0->off});
                }
            }
            if (cands.size() == 1u) {
                out.ciIsLeaveGameDoneSlot = cands[0].slot;
                out.ciIsLeaveGameDoneVa   = cands[0].fn;
                out.ciMinecraftOff        = cands[0].mcOff;
            } else {
                addErr("CI::isLeaveGameDone: expected 1 candidate, got " + std::to_string(cands.size()));
            }
        } else {
            addErr("Level::isLeaveGameDone: expected 1 slot, got " + std::to_string(lvIlgdSlots.size()));
        }
    }

    // A4) ClientInstance::update & Minecraft::update
    {
        auto const updSlots = slotsFromXrefs(collectXrefs(hitsPtr), ciMap);
        if (updSlots.size() == 1u) {
            out.ciUpdateSlot = updSlots[0];
            out.ciUpdateVa   = ciSlots[static_cast<size_t>(updSlots[0])];

            if (out.ciMinecraftOff >= 0 && !mcSlots.empty()) {
                uintptr_t mcMin = UINTPTR_MAX;
                uintptr_t mcMax = 0;
                for (uintptr_t fn : mcSlots) {
                    if (img.isText(fn)) {
                        if (fn < mcMin) mcMin = fn;
                        if (fn > mcMax) mcMax = fn;
                    }
                }
                if (mcMin <= mcMax) {
                    uintptr_t const mcLo         = (mcMin > 0x20000u) ? (mcMin - 0x20000u) : 0u;
                    uintptr_t const mcHi         = mcMax + 0x20000u;
                    auto const [uSz, uIns, uCnt] = img.getFuncInsns(out.ciUpdateVa, 2048u);
                    (void)uSz;
                    std::set<uintptr_t> mcUpdCands;
                    for (size_t j = 0; j < uCnt; ++j) {
                        auto const br = decBBl(uIns[j], out.ciUpdateVa + j * 4u);
                        if (!br || !br->isBl || br->target < mcLo || br->target > mcHi) continue;
                        size_t const kStart  = (j >= 4u) ? (j - 4u) : 0u;
                        bool         loadsMc = false;
                        for (size_t k = kStart; k < j; ++k) {
                            auto const dl = decLdrXUimm(uIns[k]);
                            if (dl && dl->rt == 0 && dl->off == out.ciMinecraftOff) {
                                loadsMc = true;
                                break;
                            }
                        }
                        if (loadsMc) {
                            auto const [tst, ten] = img.funcBounds(br->target);
                            if (ten > tst && (ten - tst) >= 0x400u) {
                                mcUpdCands.insert(br->target);
                            }
                        }
                    }
                    if (mcUpdCands.size() == 1u) {
                        out.mcUpdateVa = *mcUpdCands.begin();
                    } else {
                        addErr("Minecraft::update: expected 1 candidate, got " + std::to_string(mcUpdCands.size()));
                    }
                }
            }
        } else {
            addErr("CI::update: expected 1 slot, got " + std::to_string(updSlots.size()));
        }
    }

    // A4a) ClientInstance::onTick and ItemInHandRenderer::tick. Both optional: a miss is a note.
    // The GameCallbacks subobject sits at CI+0x60. Its secondary vtable (offset_to_top == -0x60)
    // slot 5 is the thunk `sub x0, x0, #0x60; b <body>`; the anchor is that branch's target, and
    // the body opens with `stp w2, w1`. ItemInHandRenderer::tick is the first `bl` in that body
    // after it fetches the renderer with `blr` through main-vtable slot +0x5C8.
    {
        auto const allCi  = img.resolveAllVtables("14ClientInstance", &exactCache);
        uintptr_t  thunk  = 0;
        int        thunks = 0;
        for (auto const& c : allCi) {
            if (c.offToTop != -0x60 || c.slots.size() <= 5u || !img.isText(c.slots[5])) continue;
            thunk = c.slots[5];
            ++thunks;
        }
        if (thunks == 1) {
            auto const [tIns, tCnt] = img.getInsns(thunk, 2u);
            auto const adj          = (tCnt == 2u) ? decSubXUimm(tIns[0]) : std::nullopt;
            auto const hop          = (tCnt == 2u) ? decBBl(tIns[1], thunk + 4u) : std::nullopt;
            bool const thisAdjust   = adj && adj->rd == 0 && adj->rn == 0 && adj->imm == 0x60;
            if (thisAdjust && hop && !hop->isBl && img.isText(hop->target)) {
                // The body builds a frame before it spills the two tick arguments, so match the first
                // `stp w2, w1` rather than the first instruction.
                auto const [bIns, bCnt] = img.getInsns(hop->target, 32u);
                bool spillsArgs         = false;
                for (size_t j = 0; j < bCnt; ++j) {
                    auto const stp = decStpWSigned(bIns[j]);
                    if (stp && stp->rt1 == 2 && stp->rt2 == 1) {
                        spillsArgs = true;
                        break;
                    }
                }
                if (spillsArgs) {
                    out.clientInstanceOnTickVa = hop->target;
                } else {
                    out.notes.push_back("ClientInstance::onTick: thunk target never spills w2, w1");
                }
            } else {
                out.notes.push_back("ClientInstance::onTick: slot 5 is not a sub x0,#0x60; b thunk");
            }
        } else {
            out.notes.push_back(
                "ClientInstance::onTick: expected 1 secondary vtable at -0x60, got " + std::to_string(thunks)
            );
        }

        if (out.clientInstanceOnTickVa != 0 && !ciSlots.empty()) {
            // The body runs on the GameCallbacks subobject, so it reloads the ClientInstance and
            // calls through the main vtable. The same slot is fetched twice (26.6x +0x5C8, 26.5x
            // +0x5D8): the tick is the `bl` whose `x0` is the register the `blr` returned in.
            // The thunk sits immediately after the body, so it is the scan bound.
            uintptr_t const body    = out.clientInstanceOnTickVa;
            size_t const    bodyMax = (thunk > body) ? std::min<size_t>((thunk - body) / 4u, 4096u) : 4096u;
            auto const [bIns, bCnt] = img.getInsns(body, bodyMax);
            std::set<uintptr_t> ticks;
            for (size_t j = 2u; j + 1u < bCnt; ++j) {
                auto const     fetch    = decBrBlr(bIns[j]);
                uint32_t const slotWord = bIns[j - 1u];
                uint32_t const callWord = bIns[j + 1u];
                // The byte offset is the scaled immediate. Division is used because a shift-and-mask of
                // these bits compiles to the wrong value.
                uint32_t const slotOff = ((slotWord / 1024u) % 4096u) * 8u;
                uint32_t const slotRt  = slotWord % 32u;
                if (!fetch || !fetch->isBlr || (slotWord / 4194304u) != 997u || slotRt != fetch->rn) continue;
                if (slotOff < 0x500 || static_cast<size_t>(slotOff / 8u) >= ciSlots.size()) continue;
                // `ldr xN,[x19]; ldr xN,[xN,#slot]; blr xN; bl tick`. The reload is the load directly
                // before the slot load; the sibling call writes x1 in between instead of calling.
                uint32_t const callTop = callWord / 4194304u;
                if (callTop < 592u || callTop > 607u) continue;
                if (!isSmallLdrX(bIns[j - 3u], static_cast<uint8_t>(slotRt))) continue;
                int64_t const disp = signExt(callWord % 67108864u, 26) * 4;
                auto const    tick =
                    BranchTarget{true, static_cast<uintptr_t>(static_cast<int64_t>(body + (j + 1u) * 4u) + disp)};
                uintptr_t const tgt = img.resolveVeneer(tick.target);
                if (img.isText(tgt) && !img.isPltStub(tgt)) ticks.insert(tgt);
            }
            if (ticks.size() == 1u) {
                out.itemInHandRendererTickVa = *ticks.begin();
            } else {
                out.notes.push_back(
                    "ItemInHandRenderer::tick: expected 1 call after the renderer vtable fetch, got "
                    + std::to_string(ticks.size())
                );
            }
        }
    }

    // A4b) MinecraftGame::updateGraphics and MinecraftGame::_update. Both are optional: a miss is
    // a note, not an error, so an older build that lacks the string does not fail resolution.
    // updateGraphics is not virtual; its body is the sole xref of "Update Graphics"
    // (mgUpdateGraphicsBodyVa, signature (MinecraftGame*, NonOwnerPointer<IClientInstance> const*,
    // Timer*)). "Minecraft Game - Frame update" actually lands in MinecraftGame::_update and is
    // kept in mcFrameUpdateVa for the 26.5x Timer::advanceTime scan and G1 caller exclusion.
    // mcOuterUpdateVa is MinecraftGame vtable slot 3 and the sole xref of "Main app outer update".
    // None of these is mcUpdateVa, which stays Minecraft::update.
    uintptr_t mcFrameUpdateVa = 0;
    {
        auto noteMiss = [&](char const* what, std::string why) {
            out.notes.push_back(std::string(what) + ": " + std::move(why));
        };
        auto soleContainingFn = [&](std::vector<uintptr_t> const& strVas) -> uintptr_t {
            std::set<uintptr_t> fns;
            for (uintptr_t pc : collectXrefs(strVas)) {
                uintptr_t const fst = img.funcBounds(pc).first;
                if (img.isText(fst)) fns.insert(fst);
            }
            return fns.size() == 1u ? *fns.begin() : 0;
        };

        if (hitsMcFrameUpdate.size() == 1u) {
            if (uintptr_t const fn = soleContainingFn(hitsMcFrameUpdate)) {
                mcFrameUpdateVa = fn;
                resolveScopedItemRegistryAnchors(img, out, mcFrameUpdateVa);
            } else {
                noteMiss("MinecraftGame::_update (frame update)", "expected 1 containing function");
            }
        } else {
            noteMiss(
                "MinecraftGame::_update (frame update)",
                "expected 1 string hit, got " + std::to_string(hitsMcFrameUpdate.size())
            );
        }

        if (mgUpdateGraphicsBodyVa != 0) {
            out.mcUpdateGraphicsVa = mgUpdateGraphicsBodyVa;
        } else if (hitsUpdateGraphics.size() != 1u) {
            noteMiss(
                "MinecraftGame::updateGraphics",
                "expected 1 string hit, got " + std::to_string(hitsUpdateGraphics.size())
            );
        } else {
            noteMiss("MinecraftGame::updateGraphics", "expected 1 containing function");
        }

        if (hitsMcOuterUpdate.size() == 1u && mgSlots.size() > 3u && img.isText(mgSlots[3])) {
            uintptr_t const fn = soleContainingFn(hitsMcOuterUpdate);
            if (fn != 0 && fn == mgSlots[3]) {
                out.mcOuterUpdateVa = fn;
            } else {
                noteMiss("MinecraftGame::_update", "string xref does not land on vtable slot 3");
            }
        } else {
            noteMiss(
                "MinecraftGame::_update",
                "expected 1 string hit and a text slot 3, got " + std::to_string(hitsMcOuterUpdate.size())
            );
        }
    }

    // A4c) Timer::advanceTime. 26.6x gates it inside ClientInstance::update; 26.5x moved the same
    // path into MinecraftGame::_update (mcFrameUpdateVa, 8192-insn window covers _clientUpdate).
    // Either way it is `tbz Wt, #0`, an fdiv of 1/60, then two calls. Optional: a layout that does
    // not match is a note.
    if (out.ciUpdateVa != 0 || mcFrameUpdateVa != 0) {
        uintptr_t const scanVa  = out.ciUpdateVa != 0 ? out.ciUpdateVa : mcFrameUpdateVa;
        auto const [uIns, uCnt] = img.getInsns(scanVa, 8192u);
        bool found              = false;
        // The gate is `tbz Wt, #0` and the register is not stable (the documented site uses w21,
        // the slot-24 body on 1.26.66.1 uses another). Take the one followed by the 1/60 fdiv.
        int tbzAt = -1;
        for (size_t j = 0; j + 1u < uCnt; ++j) {
            // tbz (not tbnz) Wt, #0: opcode 0x36000000. The tested register is in b[4:0] and is not
            // stable across versions, so it is not part of the match.
            if ((uIns[j] & 0x7F000000u) != 0x36000000u) continue;
            size_t const win = std::min(uCnt, j + 16u);
            bool         div = false;
            for (size_t k = j + 1u; k < win; ++k) {
                if (isFdivS(uIns[k])) {
                    div = true;
                    break;
                }
            }
            if (div) {
                tbzAt = static_cast<int>(j);
                break;
            }
        }
        std::set<uintptr_t> advCands;
        if (tbzAt >= 0) {
            size_t const win    = std::min(uCnt, static_cast<size_t>(tbzAt) + 48u);
            bool         sawDiv = false;
            for (size_t j = static_cast<size_t>(tbzAt) + 1u; j < win; ++j) {
                if (isFdivS(uIns[j])) sawDiv = true;
                if (!sawDiv) continue;
                auto const br = decBBl(uIns[j], scanVa + j * 4u);
                if (!br || !br->isBl || j == 0u) continue;
                // The `this` setup is not adjacent to the `bl`: 26.6x uses `add x0, x19, #imm` with a
                // `mov w1` in between, 26.5x loads the timer with `ldr x0, [xN, #imm]`.
                bool setsX0 = false;
                for (size_t k = j; k-- > j - std::min<size_t>(j, 4u);) {
                    if (auto const add = decAddXUimm(uIns[k]); add && add->rd == 0 && add->rn != 31) {
                        setsX0 = true;
                        break;
                    }
                    if (auto const ld = decLdrXUimm(uIns[k]); ld && ld->rt == 0 && ld->rn != 31 && ld->off != 0) {
                        setsX0 = true;
                        break;
                    }
                    if (decBBl(uIns[k], scanVa + k * 4u)) break;
                }
                if (setsX0) {
                    uintptr_t const tgt = img.resolveVeneer(br->target);
                    if (img.isText(tgt) && !img.isPltStub(tgt)) advCands.insert(tgt);
                }
            }
        }
        // The clock is a virtual call through the object at timer+imm: load it, load its vtable,
        // load the slot, then blr. A null check and a few moves sit between them on 1.26.66.1, and
        // the field offset and registers move between versions, so match the shape within a window.
        auto const clockCall = [](uint32_t const* ins, size_t n) noexcept {
            for (size_t k = 0; k + 3u < n; ++k) {
                auto const obj = decLdrXUimm(ins[k]);
                if (!obj || obj->off == 0 || obj->rn != 19) continue;
                size_t const end = std::min(n, k + 8u);
                for (size_t m = k + 1u; m + 2u < end; ++m) {
                    auto const vt = decLdrXUimm(ins[m]);
                    if (!vt || vt->off != 0 || vt->rn != obj->rt) continue;
                    auto const slot = decLdrXUimm(ins[m + 1u]);
                    auto const br   = decBrBlr(ins[m + 2u]);
                    if (slot && slot->rn == vt->rt && br && br->isBlr && br->rn == slot->rt) return true;
                }
            }
            return false;
        };
        if (advCands.size() == 1u) {
            uintptr_t fn = *advCands.begin();
            // Some versions call a one-instruction `b` thunk in front of the body.
            if (auto const [tIns, tCnt] = img.getInsns(fn, 1u); tCnt == 1u) {
                if (auto const hop = decBBl(tIns[0], fn); hop && !hop->isBl && img.isText(hop->target)) {
                    fn = hop->target;
                }
            }
            // funcBounds can close early on an inner ret, so read a fixed window of the body.
            auto const [aIns, aCnt] = img.getInsns(fn, 256u);
            if (aIns && clockCall(aIns, aCnt)) {
                out.timerAdvanceTimeVa = fn;
                found                  = true;
            } else if (scanVa != mcFrameUpdateVa) {
                // 26.5x keeps this path in the frame update window instead of ClientInstance::update.
            } else {
                out.notes.push_back("Timer::advanceTime: candidate lacks the timer clock call");
            }
        } else if (scanVa == mcFrameUpdateVa) {
            out.notes.push_back(
                "Timer::advanceTime: expected 1 candidate after the 1/60 fdiv, got " + std::to_string(advCands.size())
            );
        }
        if (!found && scanVa == out.ciUpdateVa && mcFrameUpdateVa != 0) {
            auto const [gIns, gCnt] = img.getInsns(mcFrameUpdateVa, 8192u);
            int gTbz                = -1;
            int gDiv                = -1;
            for (size_t j = 0; j < gCnt; ++j) {
                if (!isFdivS(gIns[j])) continue;
                int          gate = -1;
                size_t const back = j > 24u ? j - 24u : 0u;
                for (size_t k = j; k-- > back;) {
                    if ((gIns[k] & 0x7F000000u) == 0x36000000u) {
                        gate = static_cast<int>(k);
                        break;
                    }
                }
                if (gate >= 0) {
                    gTbz = gate;
                    gDiv = static_cast<int>(j);
                }
            }
            std::set<uintptr_t> gCands;
            if (gTbz >= 0 && gDiv >= 0) {
                size_t const win    = std::min(gCnt, static_cast<size_t>(gDiv) + 48u);
                bool         sawDiv = false;
                for (size_t j = static_cast<size_t>(gTbz) + 1u; j < win; ++j) {
                    if (isFdivS(gIns[j])) sawDiv = true;
                    if (!sawDiv) continue;
                    auto const br = decBBl(gIns[j], mcFrameUpdateVa + j * 4u);
                    if (!br || !br->isBl || j == 0u) continue;
                    bool setsX0 = false;
                    for (size_t k = j; k-- > j - std::min<size_t>(j, 4u);) {
                        if (auto const add = decAddXUimm(gIns[k]); add && add->rd == 0 && add->rn != 31) {
                            setsX0 = true;
                            break;
                        }
                        if (auto const ld = decLdrXUimm(gIns[k]); ld && ld->rt == 0 && ld->rn != 31 && ld->off != 0) {
                            setsX0 = true;
                            break;
                        }
                        if (decBBl(gIns[k], mcFrameUpdateVa + k * 4u)) break;
                    }
                    if (setsX0) {
                        uintptr_t const tgt = img.resolveVeneer(br->target);
                        if (img.isText(tgt) && !img.isPltStub(tgt)) gCands.insert(tgt);
                    }
                }
            }
            // Two calls of the same function count as one candidate; a later unrelated add/bl does not.
            if (gCands.size() == 1u || gCands.size() == 2u) {
                uintptr_t fn = *gCands.begin();
                if (auto const [tIns, tCnt] = img.getInsns(fn, 1u); tCnt == 1u) {
                    if (auto const hop = decBBl(tIns[0], fn); hop && !hop->isBl && img.isText(hop->target)) {
                        fn = hop->target;
                    }
                }
                auto const [body, bodyCnt] = img.getInsns(fn, 256u);
                if (body && clockCall(body, bodyCnt)) out.timerAdvanceTimeVa = fn;
            }
            if (out.timerAdvanceTimeVa == 0) {
                out.notes.push_back("Timer::advanceTime: not found in CI::update or frame update");
            }
        }
        if (out.timerAdvanceTimeVa != 0) {
            extractTimerAdvanceTimeOffsets(img, out);
        }
    }

    // A5) ClientInstance::getLocalPlayer (via FP11LocalPlayerv lambda operator())
    {
        std::set<int> glpSlots;
        for (uintptr_t fn6 : lpLamSlot6Fns) {
            auto const [sz, insns, cnt] = img.getFuncInsns(fn6, 128u);
            if (!insns || sz > 0x200u) continue;
            for (size_t j = 0; j + 1u < cnt; ++j) {
                auto const dl = decLdrXUimm(insns[j]);
                if (!dl || dl->off < 0x80 || (dl->off % 8) != 0) continue;
                auto const br = decBrBlr(insns[j + 1u]);
                if (br && br->isBlr && br->rn == dl->rt) {
                    int const slot = dl->off / 8;
                    if (slot < static_cast<int>(ciSlots.size())) {
                        glpSlots.insert(slot);
                    }
                }
            }
        }
        if (glpSlots.size() == 1u) {
            out.ciGetLocalPlayerSlot = *glpSlots.begin();
            out.ciGetLocalPlayerVa   = ciSlots[static_cast<size_t>(out.ciGetLocalPlayerSlot)];
        } else {
            addErr("CI::getLocalPlayer: expected 1 slot, got " + std::to_string(glpSlots.size()));
        }
    }

    // A6) ClientInstance::mMinecraftGame_off & getMinecraftGame
    {
        std::unordered_map<int32_t, int> fwdCounts;
        for (uintptr_t fn : ciSlots) {
            if (!img.isText(fn)) continue;
            auto const [ins4, cnt4] = img.getInsns(fn, 4u);
            if (cnt4 != 4u) continue;
            auto const d0 = decLdrXUimm(ins4[0]);
            auto const d1 = decLdrXUimm(ins4[1]);
            auto const d2 = decLdrXUimm(ins4[2]);
            auto const b3 = decBrBlr(ins4[3]);
            if (d0 && d0->rt == 0 && d0->rn == 0 && d1 && d1->rn == 0 && d1->off == 0 && d2 && b3 && !b3->isBlr
                && b3->rn == d2->rt) {
                fwdCounts[d0->off] += 1;
            }
        }
        int32_t bestOff   = -1;
        int     bestCount = 0;
        for (auto const& [off, cnt] : fwdCounts) {
            if (cnt > bestCount) {
                bestCount = cnt;
                bestOff   = off;
            }
        }
        if (bestOff >= 0 && bestCount >= 10) {
            out.ciMinecraftGameOff = bestOff;
            for (size_t idx = 0; idx < ciSlots.size(); ++idx) {
                uintptr_t const fn = ciSlots[idx];
                if (!img.isText(fn)) continue;
                auto const [ins2, cnt2] = img.getInsns(fn, 2u);
                if (cnt2 == 2u && ins2[1] == kInsnRet) {
                    auto const d0 = decLdrXUimm(ins2[0]);
                    if (d0 && d0->rt == 0 && d0->rn == 0 && d0->off == bestOff) {
                        out.ciGetMinecraftGameSlot = static_cast<int>(idx);
                        out.ciGetMinecraftGameVa   = fn;
                        break;
                    }
                }
            }
            if (out.ciGetMinecraftGameSlot < 0) {
                addErr("CI::getMinecraftGame: no 2-insn getter for mMinecraftGame_off");
            }
        } else {
            addErr("CI::mMinecraftGame_off: insufficient forwarders");
        }
    }

    // A7) ClientInstance::getLevel (forwarder pair or inlined via hasLevel)
    auto decodeMcLevelOff = [&](uintptr_t tgt) -> int32_t {
        if (!img.isText(tgt)) return -1;
        auto const [ins, cnt] = img.getInsns(tgt, 8u);
        for (size_t j = 0; j < cnt; ++j) {
            auto const dl = decLdrXUimm(ins[j]);
            if (dl && dl->rn == 0) return dl->off;
        }
        return -1;
    };
    if (out.ciMinecraftOff >= 0) {
        struct FwdPair {
            int       s0  = -1;
            int       s1  = -1;
            uintptr_t fn0 = 0;
            uintptr_t fn1 = 0;
            uintptr_t tgt = 0;
        };
        std::vector<FwdPair> fwdPairs;
        for (size_t idx = 0; idx + 1u < ciSlots.size(); ++idx) {
            uintptr_t const fn0 = ciSlots[idx];
            uintptr_t const fn1 = ciSlots[idx + 1u];
            if (!img.isText(fn0) || !img.isText(fn1)) continue;
            auto const [sz0, ins0, cnt0] = img.getFuncInsns(fn0, 4u);
            auto const [sz1, ins1, cnt1] = img.getFuncInsns(fn1, 4u);
            if (sz0 == 8u && sz1 == 8u && cnt0 >= 2u && cnt1 >= 2u) {
                auto const d0 = decLdrXUimm(ins0[0]);
                auto const b0 = decBBl(ins0[1], fn0 + 4u);
                auto const d1 = decLdrXUimm(ins1[0]);
                auto const b1 = decBBl(ins1[1], fn1 + 4u);
                if (d0 && d0->rt == 0 && d0->rn == 0 && d0->off == out.ciMinecraftOff && d1 && d1->rt == 0
                    && d1->rn == 0 && d1->off == out.ciMinecraftOff && b0 && !b0->isBl && b1 && !b1->isBl
                    && b0->target == b1->target) {
                    fwdPairs.push_back({static_cast<int>(idx), static_cast<int>(idx + 1u), fn0, fn1, b0->target});
                }
            }
        }
        if (fwdPairs.size() == 1u) {
            out.ciGetLevelSlot      = fwdPairs[0].s0;
            out.ciGetLevelConstSlot = fwdPairs[0].s1;
            out.ciGetLevelVa        = fwdPairs[0].fn0;
            out.ciGetLevelConstVa   = fwdPairs[0].fn1;
            out.mcGetLevelVa        = fwdPairs[0].tgt;
            // The shared tail is Minecraft::getLevel (`ldr x,[x0,#imm]`). The inlined fallback
            // never runs once this pair matches, so the level field offset has to come from here.
            out.mcLevelOff = decodeMcLevelOff(fwdPairs[0].tgt);
        } else {
            std::set<std::pair<int, int32_t>> inlinedCands;
            for (size_t idx = 0; idx < ciSlots.size(); ++idx) {
                uintptr_t const fn = ciSlots[idx];
                if (!img.isText(fn)) continue;
                auto const [sz, insns, cnt] = img.getFuncInsns(fn, 12u);
                if (!insns || sz > 0x30u) continue;
                bool hasCmp0  = false;
                bool hasCset1 = false;
                for (size_t j = 0; j < cnt; ++j) {
                    if (insns[j] == kInsnCmpX0_0) hasCmp0 = true;
                    if (insns[j] == kInsnCsetW0Ne) hasCset1 = true;
                }
                if (!hasCmp0 || !hasCset1) continue;
                for (size_t j = 0; j + 1u < cnt; ++j) {
                    auto const dl = decLdrXUimm(insns[j]);
                    if (!dl || dl->off < 0x400 || (dl->off % 8) != 0) continue;
                    auto const br = decBrBlr(insns[j + 1u]);
                    if (!br || !br->isBlr || br->rn != dl->rt) continue;
                    int const tgtSlot = dl->off / 8;
                    if (tgtSlot >= 0 && static_cast<size_t>(tgtSlot) < ciSlots.size() && img.isText(ciSlots[tgtSlot])) {
                        auto const [tins, tcnt] = img.getInsns(ciSlots[tgtSlot], 2u);
                        if (tcnt == 2u) {
                            auto const td0 = decLdrXUimm(tins[0]);
                            auto const td1 = decLdrXUimm(tins[1]);
                            if (td0 && td0->rn == 0 && td0->off == out.ciMinecraftOff && td1 && td1->rn == td0->rt) {
                                inlinedCands.emplace(tgtSlot, td1->off);
                            }
                        }
                    }
                }
            }
            if (inlinedCands.size() == 1u) {
                auto const [sGl, lvOff] = *inlinedCands.begin();
                out.ciGetLevelSlot      = sGl;
                out.ciGetLevelVa        = ciSlots[static_cast<size_t>(sGl)];
                out.mcLevelOff          = lvOff;
            } else {
                addErr("CI::getLevel: expected 1 forwarder or inlined getter");
            }
        }
    }

    // A8) ClientInstance::getGuiData (best-effort when GuiData RTTI is present)
    if (!guiDataCtorFns.empty()) {
        std::set<int32_t> scaleOffsets;
        for (uintptr_t f : guiDataCtorFns) {
            auto const [size, ins, count] = img.getFuncInsns(f);
            if (ins) collectGuiScaleOffsets(img, f, ins, count, scaleOffsets);
        }
        if (scaleOffsets.size() == 1u) out.guiDataScaleOff = *scaleOffsets.begin();

        int32_t guiOff = -1;
        for (uintptr_t f : guiDataCtorFns) {
            auto it = branchCallerMap.find(f);
            if (it == branchCallerMap.end()) continue;
            for (auto const& hit : it->second) {
                if (!hit.isBl) continue;
                uintptr_t const fst = img.funcBounds(hit.pc).first;
                if (ciMap.find(fst) == ciMap.end()) continue;
                auto const [after, aCnt] = img.getInsns(hit.pc + 4u, 4u);
                for (size_t j = 0; j < aCnt; ++j) {
                    auto const ds = decStrXUimm(after[j]);
                    if (ds && ds->off >= 0x100) {
                        guiOff = ds->off;
                        break;
                    }
                }
                if (guiOff >= 0) break;
            }
            if (guiOff >= 0) break;
        }
        if (guiOff >= 0) {
            out.ciGuiDataOff = guiOff;
            for (size_t idx = 0; idx < ciSlots.size(); ++idx) {
                uintptr_t const fn = ciSlots[idx];
                if (!img.isText(fn)) continue;
                auto const [sz, insns, cnt] = img.getFuncInsns(fn, 28u);
                if (!insns || sz > 0x80u) continue;
                size_t const checkN = std::min<size_t>(8u, cnt);
                for (size_t j = 0; j < checkN; ++j) {
                    auto const dl = decLdrXUimm(insns[j]);
                    if (dl && dl->rn == 0 && dl->off == guiOff) {
                        out.ciGetGuiDataSlot = static_cast<int>(idx);
                        out.ciGetGuiDataVa   = fn;
                        break;
                    }
                }
                if (out.ciGetGuiDataSlot >= 0) break;
            }
        }
    }

    // A9) ClientInstance::setCameraEntity / getCameraEntity / setCameraTargetEntity / getCameraTargetEntity
    {
        struct CamEntCand {
            int     idx    = -1;
            int32_t offCam = -1;
            int32_t offTgt = -1;
        };
        std::vector<CamEntCand> cands;
        for (size_t idx = 0; idx + 3u < ciSlots.size(); ++idx) {
            uintptr_t const f0 = ciSlots[idx];
            uintptr_t const f1 = ciSlots[idx + 1u];
            uintptr_t const f2 = ciSlots[idx + 2u];
            uintptr_t const f3 = ciSlots[idx + 3u];
            if (!img.isText(f0) || !img.isText(f1) || !img.isText(f2) || !img.isText(f3)) continue;
            auto const [i0, c0] = img.getInsns(f0, 2u);
            auto const [i1, c1] = img.getInsns(f1, 2u);
            auto const [i2, c2] = img.getInsns(f2, 2u);
            auto const [i3, c3] = img.getInsns(f3, 2u);
            if (c0 != 2u || c1 != 2u || c2 != 2u || c3 != 2u) continue;
            if (i0[1] != kInsnRet || i1[1] != kInsnRet || i2[1] != kInsnRet || i3[1] != kInsnRet) continue;
            auto const s0 = decStrXUimm(i0[0]);
            auto const g0 = decLdrXUimm(i1[0]);
            auto const s1 = decStrXUimm(i2[0]);
            auto const g1 = decLdrXUimm(i3[0]);
            if (s0 && g0 && s1 && g1 && s0->rt == 1 && s0->rn == 0 && g0->rt == 0 && g0->rn == 0 && g0->off == s0->off
                && s1->rt == 1 && s1->rn == 0 && g1->rt == 0 && g1->rn == 0 && g1->off == s1->off && s1->off > s0->off
                && (s1->off - s0->off) <= 0x40) {
                cands.push_back({static_cast<int>(idx), s0->off, s1->off});
            }
        }
        if (cands.size() == 1u) {
            int const idx                   = cands[0].idx;
            out.ciSetCameraEntitySlot       = idx;
            out.ciSetCameraEntityVa         = ciSlots[static_cast<size_t>(idx)];
            out.ciGetCameraEntitySlot       = idx + 1;
            out.ciGetCameraEntityVa         = ciSlots[static_cast<size_t>(idx + 1)];
            out.ciCameraEntityOff           = cands[0].offCam;
            out.ciSetCameraTargetEntitySlot = idx + 2;
            out.ciSetCameraTargetEntityVa   = ciSlots[static_cast<size_t>(idx + 2)];
            out.ciGetCameraTargetEntitySlot = idx + 3;
            out.ciGetCameraTargetEntityVa   = ciSlots[static_cast<size_t>(idx + 3)];
            out.ciCameraTargetEntityOff     = cands[0].offTgt;
        } else {
            addErr("CI::getCameraEntity: expected 1 adjacent setter/getter pair, got " + std::to_string(cands.size()));
        }
    }

    // A10) ClientInstance::getLevelRenderer & ClientInstance::getOptions & LevelRenderer::renderLevel
    uintptr_t igpsRenderLevelVa = 0;
    {
        std::set<uintptr_t> igpsFns;
        for (uintptr_t pc : xrefsViaStrOrScope(hitsIgpsRender, extraIgpsScope)) {
            igpsFns.insert(img.funcBounds(pc).first);
        }
        if (igpsFns.size() == 1u) {
            igpsRenderLevelVa = *igpsFns.begin();
        }
    }

    {
        struct GlrCand {
            int       slot          = -1;
            uintptr_t fn            = 0;
            int32_t   lrOff         = -1;
            uintptr_t lrGetLrpVa    = 0;
            int32_t   inlinedLrpOff = -1;
        };
        std::vector<GlrCand> glrCands;
        for (size_t idx = 0; idx + 1u < ciSlots.size(); ++idx) {
            uintptr_t const fn0 = ciSlots[idx];
            uintptr_t const fn1 = ciSlots[idx + 1u];
            if (!img.isText(fn0) || !img.isText(fn1)) continue;
            auto const [ins2, cnt2] = img.getInsns(fn0, 2u);
            if (cnt2 != 2u || ins2[1] != kInsnRet) continue;
            auto const d0 = decLdrXUimm(ins2[0]);
            if (!d0 || d0->rt != 0 || d0->rn != 0) continue;

            auto const [szNext, insNext, cntNext] = img.getFuncInsns(fn1, 10u);
            if (!insNext) continue;
            bool         usesOff = false;
            size_t const checkN  = std::min<size_t>(6u, cntNext);
            for (size_t j = 0; j < checkN; ++j) {
                if (auto const dl = decLdrXUimm(insNext[j]); dl && dl->rn == 0 && dl->off == d0->off) {
                    usesOff = true;
                    break;
                }
            }
            if (!usesOff) continue;

            bool      callsLr       = false;
            uintptr_t lrGetLrpVa    = 0;
            int32_t   inlinedLrpOff = -1;
            if (lrLo > 0 && lrHi > lrLo) {
                for (size_t j = 0; j < cntNext; ++j) {
                    auto const br = decBBl(insNext[j], fn1 + j * 4u);
                    if (br && br->target >= lrLo && br->target <= lrHi) {
                        callsLr = true;
                        if (br->isBl && lrGetLrpVa == 0) {
                            lrGetLrpVa = br->target;
                        }
                    }
                }
            }
            if (!callsLr && szNext == 0x10u && cntNext == 4u && insNext[3] == kInsnRet) {
                auto const n0 = decLdrXUimm(insNext[0]);
                auto const n1 = decLdrXUimm(insNext[1]);
                auto const n2 = decLdrXUimm(insNext[2]);
                if (n0 && n1 && n2 && n0->rn == 0 && n0->off == d0->off && n1->rn == n0->rt && n1->off >= 0x200
                    && n2->rt == 0 && n2->rn == n1->rt) {
                    callsLr       = true;
                    inlinedLrpOff = n1->off;
                }
            }
            if (callsLr) {
                glrCands.push_back({static_cast<int>(idx), fn0, d0->off, lrGetLrpVa, inlinedLrpOff});
            }
        }
        if (glrCands.size() == 1u) {
            auto const& c              = glrCands[0];
            out.ciGetLevelRendererSlot = c.slot;
            out.ciGetLevelRendererVa   = c.fn;
            out.ciLevelRendererOff     = c.lrOff;
            if (c.lrGetLrpVa != 0) {
                auto const [gIns, gCnt] = img.getInsns(c.lrGetLrpVa, 2u);
                if (gCnt == 2u && gIns[1] == kInsnRet) {
                    auto const dl = decLdrXUimm(gIns[0]);
                    if (dl && dl->rt == 0 && dl->rn == 0) {
                        out.lrGetLevelRendererPlayerVa = c.lrGetLrpVa;
                        out.lrLevelRendererPlayerOff   = dl->off;
                    }
                }
            } else if (c.inlinedLrpOff >= 0) {
                out.lrLevelRendererPlayerOff = c.inlinedLrpOff;
            }
        } else {
            addErr("CI::getLevelRenderer: expected 1 candidate, got " + std::to_string(glrCands.size()));
        }
    }

    // CI::getOptions
    {
        struct OptCand {
            int       s0  = -1;
            int       s1  = -1;
            uintptr_t fn0 = 0;
            uintptr_t fn1 = 0;
            int32_t   off = -1;
        };
        std::vector<OptCand> optCands;
        for (size_t idx = 0; idx + 4u < ciSlots.size(); ++idx) {
            uintptr_t const fn0 = ciSlots[idx];
            uintptr_t const fn1 = ciSlots[idx + 1u];
            if (!img.isText(fn0) || !img.isText(fn1)) continue;
            auto const [i0, c0] = img.getInsns(fn0, 2u);
            auto const [i1, c1] = img.getInsns(fn1, 2u);
            if (c0 != 2u || c1 != 2u || i0[1] != kInsnRet || i1[1] != kInsnRet) continue;
            auto const d0 = decLdrXUimm(i0[0]);
            auto const d1 = decLdrXUimm(i1[0]);
            if (!d0 || !d1 || d0->rt != 0 || d0->rn != 0 || d1->rt != 0 || d1->rn != 0 || d0->off != d1->off) {
                continue;
            }
            int32_t const off          = d0->off;
            bool          hasSharedPtr = false;
            for (size_t delta : {2u, 3u, 4u}) {
                uintptr_t const fnSp = ciSlots[idx + delta];
                if (!img.isText(fnSp)) continue;
                auto const [spSz, spIns, spCnt] = img.getFuncInsns(fnSp, 14u);
                (void)spSz;
                bool hasLo = false;
                bool hasHi = false;
                for (size_t j = 0; j < spCnt; ++j) {
                    auto const dl = decLdrXUimm(spIns[j]);
                    if (dl && dl->rn == 0) {
                        if (dl->off == off) hasLo = true;
                        if (dl->off == off + 8) hasHi = true;
                    }
                }
                if (hasLo && hasHi) {
                    hasSharedPtr = true;
                    break;
                }
            }
            if (hasSharedPtr) {
                optCands.push_back({static_cast<int>(idx), static_cast<int>(idx + 1u), fn0, fn1, off});
            }
        }
        if (optCands.size() == 1u) {
            out.ciGetOptionsSlot      = optCands[0].s0;
            out.ciGetOptionsConstSlot = optCands[0].s1;
            out.ciGetOptionsVa        = optCands[0].fn0;
            out.ciGetOptionsConstVa   = optCands[0].fn1;
            out.ciOptionsOff          = optCands[0].off;
        } else {
            addErr("CI::getOptions: expected 1 paired shared_ptr getter, got " + std::to_string(optCands.size()));
        }
    }

    resolveScenePop(img, out, getSlots("SceneStack"), collectXrefs(popEventVts));
    resolveFetchEntity(img, out, clvSlots.empty() ? lvSlots : clvSlots);
    resolveBlockEntity(img, out, getSlots("BlockSource"), collectLambdaSlot6FromHits(blockHits));
    resolveBlockUpdates(img, out, getSlots("BlockSource"), collectLambdaSlot6FromHits(updateHits));
    resolveBlockClip(
        img,
        out,
        getSlots("BlockSource"),
        getSlots("Dimension"),
        collectXrefs(hitsNoBlockSource),
        collectLambdaSlot6FromHits(pickHits),
        collectXrefs(pickVts)
    );

    // A11) ClientInstance::isInGame, isShowingMenu, SceneStack::getTopScreenName (via "pause_screen")
    {
        std::set<std::pair<int, uintptr_t>> psShort;
        std::set<std::pair<int, uintptr_t>> psLong;
        for (uintptr_t pc : collectXrefs(hitsPauseScreen)) {
            auto const [fst, fen] = img.funcBounds(pc);
            auto it               = ciMap.find(fst);
            if (it != ciMap.end()) {
                if (fen > fst && (fen - fst) <= 0x20u) {
                    psShort.emplace(it->second, fst);
                } else {
                    psLong.emplace(it->second, fst);
                }
            }
        }
        int32_t ciSsVoff    = -1;
        int32_t ssTopVoff   = -1;
        int32_t ssEmptyVoff = -1;
        if (psLong.size() == 1u) {
            auto const voffs = img.extractBlrVoffs(psLong.begin()->second, 64u);
            if (voffs.size() >= 2u) {
                ciSsVoff  = voffs[0];
                ssTopVoff = voffs[1];
            }
        }
        if (psShort.size() == 1u) {
            auto const [ins4, cnt4] = img.getInsns(psShort.begin()->second, 4u);
            if (cnt4 == 4u) {
                auto const br = decBBl(ins4[3], psShort.begin()->second + 12u);
                if (br && !br->isBl) {
                    auto const hvoffs = img.extractBlrVoffs(br->target, 64u);
                    if (hvoffs.size() >= 2u) {
                        ssEmptyVoff = hvoffs[1];
                    }
                }
            }
        }
        if (ssTopVoff > 0) {
            int const ssSlot                   = ssTopVoff / 8;
            out.sceneStackGetTopScreenNameSlot = ssSlot;
            auto const& ssSlots                = getSlots("SceneStack");
            if (ssSlot < static_cast<int>(ssSlots.size())) {
                out.sceneStackGetTopScreenNameVa = ssSlots[static_cast<size_t>(ssSlot)];
            }
        }
        if (ciSsVoff > 0) {
            std::set<int> current;
            for (size_t i = 0; i < ciSlots.size(); ++i) {
                auto const [sz, ins, n] = img.getFuncInsns(ciSlots[i]);
                bool sret               = false;
                for (size_t j = 0; j < n; ++j) {
                    sret          |= savesSret(ins[j]);
                    auto const br  = decBrBlr(ins[j]);
                    if (sret && br && !br->isBlr && virtualSlot(ins, j) == ciSsVoff / 8) {
                        current.insert(static_cast<int>(i));
                    }
                }
            }
            if (current.size() == 1) {
                out.ciGetCurrentSceneStackSlot = *current.begin();
                out.ciGetCurrentSceneStackVa   = ciSlots[*current.begin()];
            }
        }
        if (ciSsVoff > 0 && ssEmptyVoff > 0) {
            struct IgCand {
                int       slot     = -1;
                uintptr_t fn       = 0;
                int       menuSlot = -1;
            };
            std::vector<IgCand> igCands;
            for (size_t idx = 0; idx < ciSlots.size(); ++idx) {
                uintptr_t const fn = ciSlots[idx];
                if (!img.isText(fn)) continue;
                auto const [sz, insns, cnt] = img.getFuncInsns(fn, 140u);
                if (!insns || sz < 0x80u || sz > 0x280u) continue;
                auto const voffs = img.extractBlrVoffs(fn, 96u);
                if (voffs.size() < 3u || voffs[0] != ciSsVoff || voffs[1] != ssEmptyVoff) continue;
                size_t const scanN = std::min<size_t>(96u, cnt);
                for (size_t j = 0; j < scanN; ++j) {
                    auto const dl = decLdrXUimm(insns[j]);
                    if (!dl || dl->off <= 0 || (dl->off % 8) != 0) continue;
                    size_t const kEnd  = std::min(scanN - 1u, j + 4u);
                    bool         found = false;
                    for (size_t k = j + 1u; k < kEnd; ++k) {
                        auto const br = decBrBlr(insns[k]);
                        if (br && br->isBlr && br->rn == dl->rt) {
                            auto const eor = isEorWImm1(insns[k + 1u]);
                            if (eor && eor->src == 0) {
                                igCands.push_back({static_cast<int>(idx), fn, dl->off / 8});
                                found = true;
                                break;
                            }
                        }
                    }
                    if (found) break;
                }
            }
            if (igCands.size() == 1u) {
                out.ciIsInGameSlot      = igCands[0].slot;
                out.ciIsInGameVa        = igCands[0].fn;
                out.ciIsShowingMenuSlot = igCands[0].menuSlot;
                if (igCands[0].menuSlot >= 0 && static_cast<size_t>(igCands[0].menuSlot) < ciSlots.size()) {
                    out.ciIsShowingMenuVa = ciSlots[static_cast<size_t>(igCands[0].menuSlot)];
                }
            } else {
                addErr("CI::isInGame: expected 1 candidate, got " + std::to_string(igCands.size()));
            }
        } else {
            addErr("CI::isInGame: pause_screen anchors incomplete");
        }
    }

    // A11b) ClientInstance progress / world-loading progress screen thunks.
    // Each is a 16-byte slot (adrp+add of the screen name, mov of its length, tail branch to the
    // shared top-screen compare helper), the same shape as isShowingMenu's neighbours.
    {
        auto resolveScreenThunk =
            [&](std::vector<uintptr_t> const& hits, std::string_view name, int& outSlot, uintptr_t& outVa) {
                if (hits.empty()) {
                    addErr(std::string("CI::") + std::string(name) + ": screen string absent");
                    return;
                }
                std::set<int> slots;
                for (uintptr_t pc : collectXrefs(hits)) {
                    auto const [fst, fen] = img.funcBounds(pc);
                    auto it               = ciMap.find(fst);
                    if (it == ciMap.end() || fen <= fst || (fen - fst) != 0x10u) continue;
                    auto const [ins, cnt] = img.getInsns(fst, 4u);
                    if (cnt != 4u) continue;
                    auto const ad  = decAdrp(ins[0], fst);
                    auto const add = decAddXUimm(ins[1]);
                    auto const mv  = decMovzW(ins[2]);
                    auto const br  = decBBl(ins[3], fst + 12u);
                    if (!ad || !add || !mv || !br || br->isBl) continue;
                    if (add->rn != ad->rd || mv->rd != 2u) continue;
                    uintptr_t const target    = ad->page + static_cast<uintptr_t>(add->imm);
                    bool            namesThis = false;
                    for (uintptr_t va : hits) {
                        if (va == target) {
                            namesThis = true;
                            break;
                        }
                    }
                    if (!namesThis) continue;
                    if (mv->imm16 != name.size()) continue;
                    slots.insert(it->second);
                }
                if (slots.size() == 1u) {
                    outSlot = *slots.begin();
                    outVa   = ciSlots[static_cast<size_t>(outSlot)];
                } else {
                    addErr(
                        std::string("CI::") + std::string(name) + ": expected 1 thunk, got "
                        + std::to_string(slots.size())
                    );
                }
            };
        resolveScreenThunk(hitsProgressScreen, "progress_screen", out.ciIsProgressScreenSlot, out.ciIsProgressScreenVa);
        resolveScreenThunk(
            hitsWorldLoadingProgressScreen,
            "world_loading_progress_screen",
            out.ciIsWorldLoadingProgressScreenSlot,
            out.ciIsWorldLoadingProgressScreenVa
        );
    }

    // A12) ClientInstance::onGameEventNotification
    {
        int       gevSlot = -1;
        uintptr_t gevVa   = 0;
        for (uintptr_t fn6 : gevLamSlot6Fns) {
            auto const [sz, insns, cnt] = img.getFuncInsns(fn6, 16u);
            (void)sz;
            if (!insns) continue;
            for (size_t j = 0; j + 1u < cnt; ++j) {
                auto const dl = decLdrXUimm(insns[j]);
                if (!dl || dl->off <= 0 || (dl->off % 8) != 0) continue;
                auto const br = decBrBlr(insns[j + 1u]);
                if (br && br->rn == dl->rt) {
                    int const s = dl->off / 8;
                    if (s >= 0 && static_cast<size_t>(s) < ciSlots.size()) {
                        gevSlot = s;
                        gevVa   = ciSlots[static_cast<size_t>(s)];
                        break;
                    }
                }
            }
            if (gevSlot >= 0) break;
        }
        if (gevSlot >= 0) {
            out.ciOnGameEventNotificationSlot = gevSlot;
            out.ciOnGameEventNotificationVa   = gevVa;
        } else {
            addErr("CI::onGameEventNotification: could not resolve from lambda");
        }
    }

    // A13) Level::tick & ClientLevel/MultiPlayerLevel::tick
    {
        auto lvTickSlots = slotsFromXrefs(xrefsViaStrOrScope(hitsLvTick, extraLvTickScope), lvMap);
        if (lvTickSlots.empty() && !lvTickStructCands.empty()) {
            if (lvTickStructCands.size() == 1u) {
                lvTickSlots.push_back(lvTickStructCands[0].slot);
            } else {
                // Disambiguate when multiple Level slots match broad size/blr bounds:
                // true Level::tick has >= 8 virtual calls (BLR) and direct subclass callers in .text.
                for (auto const& c : lvTickStructCands) {
                    auto   it        = branchCallerMap.find(c.fn);
                    size_t callerCnt = (it != branchCallerMap.end()) ? it->second.size() : 0u;
                    if (c.blrCnt >= 8u && callerCnt >= 1u) {
                        lvTickSlots.push_back(c.slot);
                    }
                }
                if (lvTickSlots.empty()) {
                    for (auto const& c : lvTickStructCands) {
                        if (c.blrCnt >= 8u) lvTickSlots.push_back(c.slot);
                    }
                }
            }
        }
        if (lvTickSlots.size() == 1u) {
            int const sLt     = lvTickSlots[0];
            out.levelTickSlot = sLt;
            out.levelTickVa   = lvSlots[static_cast<size_t>(sLt)];
            if (static_cast<size_t>(sLt) < clvSlots.size()) {
                out.clientLevelTickVa = clvSlots[static_cast<size_t>(sLt)];
            }

            // ServerLevel::_subTick: decode Level::tick virtual BLR offset (typically slot == serverLevelSlotCount - 2)
            if (!slvSlots.empty()) {
                auto const blrVoffs    = img.extractBlrVoffs(out.levelTickVa, 256u);
                int        subTickSlot = -1;
                for (int32_t off : blrVoffs) {
                    int const slot = off / 8;
                    if (slot == out.serverLevelSlotCount - 2 && static_cast<size_t>(slot) < slvSlots.size()
                        && img.isText(slvSlots[static_cast<size_t>(slot)])) {
                        subTickSlot = slot;
                        break;
                    }
                }
                if (subTickSlot < 0) {
                    for (int32_t off : blrVoffs) {
                        int const slot = off / 8;
                        if (slot >= 0 && static_cast<size_t>(slot) < slvSlots.size()
                            && static_cast<size_t>(slot) < lvSlots.size()
                            && slvSlots[static_cast<size_t>(slot)] != lvSlots[static_cast<size_t>(slot)]
                            && img.isText(slvSlots[static_cast<size_t>(slot)])) {
                            subTickSlot = slot;
                        }
                    }
                }
                if (subTickSlot >= 0) {
                    out.serverLevelSubTickSlot = subTickSlot;
                    out.serverLevelSubTickVa   = slvSlots[static_cast<size_t>(subTickSlot)];
                } else {
                    addErr("ServerLevel::_subTick: could not resolve from Level::tick");
                }
            }
        } else {
            addErr("Level::tick: expected 1 Level slot, got " + std::to_string(lvTickSlots.size()));
        }
    }

    // -------------------------------------------------------------------------
    // 5. Camera & Actor Anchors
    // -------------------------------------------------------------------------

    // B0) Dimension::getDimensionId. On 1.26.60.4 it is the only Dimension slot shaped
    // `ldr w0, [x0, #imm]; ret`, and nothing in .text calls it (the id is read from the field),
    // so the getter both identifies the slot and yields the field offset. The local player's
    // dimension id is not an Actor field (it is the DimensionTypeComponent entt component), so
    // actorDimensionOff is left unresolved rather than guessed. Diagnostics only.
    {
        auto const&      dimSlots = getSlots("Dimension");
        std::vector<int> idSlots;
        for (size_t idx = 0; idx < dimSlots.size(); ++idx) {
            uintptr_t const fn = dimSlots[idx];
            if (!img.isText(fn)) continue;
            auto const [ins, cnt] = img.getInsns(fn, 2u);
            if (cnt != 2u || ins[1] != kInsnRet) continue;
            auto const lw = decLdrWUimm(ins[0]);
            if (lw && lw->rt == 0 && lw->rn == 0 && lw->off >= 0x40) {
                idSlots.push_back(static_cast<int>(idx));
            }
        }
        if (idSlots.size() == 1u) {
            out.dimensionGetIdSlot = idSlots[0];
            out.dimensionGetIdVa   = dimSlots[static_cast<size_t>(idSlots[0])];
            auto const [ins, cnt]  = img.getInsns(out.dimensionGetIdVa, 1u);
            if (cnt == 1u) {
                if (auto const lw = decLdrWUimm(ins[0])) out.dimensionIdOff = lw->off;
            }
        } else if (!dimSlots.empty()) {
            addErr("Dimension::getDimensionId: expected 1 word getter, got " + std::to_string(idSlots.size()));
        }
    }

    // Fused single-pass parallel .text scan for B0w (Weather ctor + apply), B0d (DimensionTypeComponent),
    // B6b (ParticleSystemEngine::tick), and B6c (SubChunk state getter/setter).
    struct WeatherApplySiteHit {
        uintptr_t            site = 0;
        std::vector<int32_t> floatOffs;
    };
    struct FusedTextScanResults {
        std::vector<std::pair<uint32_t, uintptr_t>> componentHashes;
        std::vector<std::pair<uintptr_t, size_t>>   weatherCtorCalls; // (target, wordIdx)
        std::vector<WeatherApplySiteHit>            weatherApplyHits;
        std::vector<uintptr_t>                      dimTypePatHits;
        std::vector<uintptr_t>                      particleTickHits;
        std::vector<uintptr_t>                      subChunkStateHits;
    };

    // The Weather constructor is the one short function that zeroes two of its own fields and
    // reloads [this,#0x58] (its Level*) before returning. The Dimension constructor is its only
    // caller, and the weather pointer is the `str` written right after that call.
    auto const isWeatherCtor = [&](uintptr_t fn) -> bool {
        auto const [sz, ins, cnt] = img.getFuncInsns(fn, 64u);
        if (ins == nullptr || cnt < 48u || cnt > 64u || sz > 64u * 4u) return false;
        bool     reloadsLevel = false;
        unsigned zeroed       = 0;
        bool     returned     = false;
        for (size_t j = 0; j < cnt; ++j) {
            if (ins[j] == kInsnRet) {
                returned = j >= 40u;
                break;
            }
            if (auto const ld = decLdrXUimm(ins[j]); ld && ld->off == 0x58) reloadsLevel = true;
            if (auto const st = decStrWUimm(ins[j]); st && st->rt == 31) ++zeroed;
        }
        return returned && reloadsLevel && zeroed >= 2u;
    };

    // ldr x9, [x0, #0x10]; mov w10, #0x3816; movk w10, #0xaf99, lsl #16
    static constexpr uint8_t kDimTypePat[12] = {
        0x09,
        0x08,
        0x40,
        0xF9,
        0xCA,
        0x02,
        0x87,
        0x52,
        0x2A,
        0xF3,
        0xB5,
        0x72,
    };
    // ParticleSystemEngine::tick: ldrb w8,[x19,#0xa0]; tbz w8,#bit; ldr x8,[x19,#0xa8]; str x0,[x19,#0xa8]; sub
    // x8,x0,x8.
    static constexpr uint32_t kParticleLdrbFlag = 0x39428268u;
    static constexpr uint32_t kParticleLdrNow   = 0xF9405668u;
    static constexpr uint32_t kParticleStrNow   = 0xF9005660u;
    static constexpr uint32_t kParticleSubDelta = 0xCB080008u;
    // SubChunk state getter/setter at +0x18.
    static constexpr uint32_t kSubChunkLdrW0 = 0xB9401800u;
    static constexpr uint32_t kSubChunkStrW1 = 0xB9001801u;
    static constexpr uint32_t kSubChunkLdrW8 = 0xB9401808u;

    FusedTextScanResults fusedTextHits;
    if (img.textRange.start < img.textRange.end) {
        auto const*      base       = reinterpret_cast<uint8_t const*>(img.textRange.start);
        auto const*      words      = reinterpret_cast<uint32_t const*>(img.textRange.start);
        size_t const     byteLen    = static_cast<size_t>(img.textRange.end - img.textRange.start);
        size_t const     n          = byteLen / 4u;
        size_t const     patMaxEnd  = (byteLen >= sizeof(kDimTypePat)) ? (byteLen - sizeof(kDimTypePat) + 1u) : 0u;
        size_t const     numThreads = (n >= 262144u) ? img.workerCount() : 1u;
        constexpr size_t kTileWords = 65536u;

        std::vector<FusedTextScanResults> threadResults(numThreads);
        auto                              worker = [&](size_t t) {
            size_t const wStart = (n * t) / numThreads;
            size_t const wEnd   = (n * (t + 1u)) / numThreads;
            size_t const bStart = wStart * 4u;
            size_t const bEnd = (t + 1u == numThreads) ? patMaxEnd : std::min(wEnd * 4u, patMaxEnd);

            auto&                               local = threadResults[t];
            std::unordered_map<uintptr_t, bool> weatherCtorCache;

            for (size_t tileStart = wStart; tileStart < wEnd; tileStart += kTileWords) {
                size_t const tileEnd = std::min(tileStart + kTileWords, wEnd);
                for (size_t i = tileStart; i < tileEnd; ++i) {
                    uint32_t const w = words[i];
                    if ((w & 0xFFE00000u) == 0x52800000u && i + 1 < n
                        && (words[i + 1] & 0xFFE0001Fu) == (0x72A00000u | (w & 31u))) {
                        uint32_t const id = ((w >> 5) & 0xFFFFu) | ((words[i + 1] << 11) & 0xFFFF0000u);
                        if (id == kLocalPlayerDimensionWaitComponentId || id == kUserEntityIdentifierComponentId)
                            local.componentHashes.emplace_back(id, img.textRange.start + i * 4);
                    }
                    if ((w & 0xFC000000u) == 0x94000000u) {
                        int64_t const   disp = signExt(w & 0x03FFFFFFu, 26) * 4;
                        uintptr_t const target =
                            static_cast<uintptr_t>(static_cast<int64_t>(img.textRange.start + i * 4u) + disp);
                        if (img.isText(target) && img.funcSize(target) == 58u * 4u) {
                            auto [it, inserted] = weatherCtorCache.emplace(target, false);
                            if (inserted) {
                                it->second = isWeatherCtor(target);
                            }
                            if (it->second) {
                                local.weatherCtorCalls.emplace_back(target, i);
                            }
                        }
                    }
                    if (w == 0x712EE91Fu && i + 48u < n) {
                        std::vector<int32_t> floatOffs;
                        std::vector<int32_t> zeroOffs;
                        for (size_t j = i; j < i + 96u && j < n; ++j) {
                            if (auto const st = decStrSUimm(words[j]);
                                st && st->rt == 0 && st->rn == 0 && st->off >= 0x20) {
                                floatOffs.push_back(st->off);
                            }
                            if (auto const st = decStrWUimm(words[j]);
                                st && st->rt == 31 && st->rn == 0 && st->off >= 0x20) {
                                zeroOffs.push_back(st->off);
                            }
                            if (words[j] == kInsnRet && j > i + 40u) break;
                        }
                        std::sort(floatOffs.begin(), floatOffs.end());
                        floatOffs.erase(std::unique(floatOffs.begin(), floatOffs.end()), floatOffs.end());
                        std::sort(zeroOffs.begin(), zeroOffs.end());
                        zeroOffs.erase(std::unique(zeroOffs.begin(), zeroOffs.end()), zeroOffs.end());
                        if (floatOffs.size() == 2u && zeroOffs == floatOffs) {
                            local.weatherApplyHits.push_back(
                                WeatherApplySiteHit{img.textRange.start + i * 4u, std::move(floatOffs)}
                            );
                        }
                    }
                    if (w == kParticleLdrbFlag && i + 4u < n && words[i + 2u] == kParticleLdrNow
                        && words[i + 3u] == kParticleStrNow && words[i + 4u] == kParticleSubDelta
                        && (words[i + 1u] & 0x7F000000u) == 0x36000000u && (words[i + 1u] & 0x1Fu) == 8u) {
                        local.particleTickHits.push_back(img.textRange.start + i * 4u);
                    }
                    if (w == kSubChunkLdrW0 && i + 4u < n && words[i + 1u] == kInsnRet
                        && words[i + 2u] == kSubChunkStrW1 && words[i + 3u] == kInsnRet
                        && words[i + 4u] == kSubChunkLdrW8) {
                        local.subChunkStateHits.push_back(img.textRange.start + i * 4u);
                    }
                }

                size_t const tileBStart = std::max(bStart, tileStart * 4u);
                size_t const tileBEnd = (t + 1u == numThreads && tileEnd == wEnd) ? bEnd : std::min(bEnd, tileEnd * 4u);
                size_t       pos = tileBStart;
                while (pos < tileBEnd) {
                    void const* hit = std::memchr(base + pos, kDimTypePat[0], tileBEnd - pos);
                    if (!hit) break;
                    size_t const idx = static_cast<size_t>(static_cast<uint8_t const*>(hit) - base);
                    if (std::memcmp(base + idx, kDimTypePat, sizeof(kDimTypePat)) == 0) {
                        local.dimTypePatHits.push_back(img.textRange.start + idx);
                    }
                    pos = idx + 1u;
                }
            }
        };

        if (numThreads <= 1u) {
            worker(0u);
        } else {
            std::vector<std::thread> threads;
            threads.reserve(numThreads - 1u);
            for (size_t t = 1u; t < numThreads; ++t) {
                threads.emplace_back(worker, t);
            }
            worker(0u);
            for (auto& th : threads) th.join();
        }

        for (auto& local : threadResults) {
            fusedTextHits.weatherCtorCalls.insert(
                fusedTextHits.weatherCtorCalls.end(),
                local.weatherCtorCalls.begin(),
                local.weatherCtorCalls.end()
            );
            for (auto& item : local.weatherApplyHits) {
                fusedTextHits.weatherApplyHits.push_back(std::move(item));
            }
            fusedTextHits.dimTypePatHits
                .insert(fusedTextHits.dimTypePatHits.end(), local.dimTypePatHits.begin(), local.dimTypePatHits.end());
            fusedTextHits.componentHashes.insert(
                fusedTextHits.componentHashes.end(),
                local.componentHashes.begin(),
                local.componentHashes.end()
            );
            fusedTextHits.particleTickHits.insert(
                fusedTextHits.particleTickHits.end(),
                local.particleTickHits.begin(),
                local.particleTickHits.end()
            );
            fusedTextHits.subChunkStateHits.insert(
                fusedTextHits.subChunkStateHits.end(),
                local.subChunkStateHits.begin(),
                local.subChunkStateHits.end()
            );
        }
        std::sort(
            fusedTextHits.weatherCtorCalls.begin(),
            fusedTextHits.weatherCtorCalls.end(),
            [](auto const& a, auto const& b) {
                return (a.second != b.second) ? (a.second < b.second) : (a.first < b.first);
            }
        );
        std::sort(
            fusedTextHits.weatherApplyHits.begin(),
            fusedTextHits.weatherApplyHits.end(),
            [](auto const& a, auto const& b) { return a.site < b.site; }
        );
        std::sort(fusedTextHits.dimTypePatHits.begin(), fusedTextHits.dimTypePatHits.end());
        std::sort(fusedTextHits.particleTickHits.begin(), fusedTextHits.particleTickHits.end());
        std::sort(fusedTextHits.subChunkStateHits.begin(), fusedTextHits.subChunkStateHits.end());
    }

    // B0w) Dimension::mWeather and the Weather rain/lightning targets. Optional: a miss is a note.
    // The pointer is the `str` written right after the one call to the Weather constructor, whose VA
    // comes from that call; a store inside the constructor is not a candidate. The targets are the
    // two `str s0,[x0,#imm]` immediates in the one Weather vtable slot that stores both; the slot
    // also zeroes each field.
    {
        auto const note = [&](std::string why) { out.notes.push_back("Dimension weather: " + std::move(why)); };

        std::vector<uintptr_t> ctorVas;
        ctorVas.reserve(fusedTextHits.weatherCtorCalls.size());
        for (auto const& [target, wordIdx] : fusedTextHits.weatherCtorCalls) {
            (void)wordIdx;
            ctorVas.push_back(target);
        }
        std::sort(ctorVas.begin(), ctorVas.end());
        ctorVas.erase(std::unique(ctorVas.begin(), ctorVas.end()), ctorVas.end());

        std::vector<int32_t> weatherOffs;
        if (ctorVas.size() == 1u && img.textRange.start < img.textRange.end) {
            auto const*  words = reinterpret_cast<uint32_t const*>(img.textRange.start);
            size_t const n     = static_cast<size_t>((img.textRange.end - img.textRange.start) / 4u);
            for (auto const& [target, i] : fusedTextHits.weatherCtorCalls) {
                if (target != ctorVas[0] || i + 2u >= n) continue;
                auto const off = arm64decode::dimensionWeatherStore(words + i, 3u);
                if (off) weatherOffs.push_back(*off);
            }
        }
        std::sort(weatherOffs.begin(), weatherOffs.end());
        weatherOffs.erase(std::unique(weatherOffs.begin(), weatherOffs.end()), weatherOffs.end());

        if (weatherOffs.size() != 1u) {
            note(
                "expected 1 Weather constructor store, got " + std::to_string(weatherOffs.size()) + " from "
                + std::to_string(ctorVas.size()) + " constructors"
            );
        } else {
            out.dimensionWeatherOff = weatherOffs[0];

            // The apply function compares the level event against 3001 (0xbb9) and then both stores
            // and zeroes the same two float fields. The compare is what makes it the weather apply.
            std::vector<int32_t> foundOffs;
            uintptr_t            applyFn = 0;
            int                  applyN  = 0;
            for (auto const& hit : fusedTextHits.weatherApplyHits) {
                if (applyFn == 0 || hit.site - applyFn > 0x80u) ++applyN;
                applyFn   = hit.site;
                foundOffs = hit.floatOffs;
            }
            if (applyN == 1) {
                out.weatherRainTargetOff      = foundOffs[0];
                out.weatherLightningTargetOff = foundOffs[1];
            } else {
                note("expected 1 Weather slot storing two targets, got " + std::to_string(applyN));
            }
        }
    }

    // B0c) ClientLevel::getDimension(DimensionType) -> WeakRef<Dimension>. Optional.
    // The first forwarding thunk creates a dimension. The adjacent second thunk only looks it up.
    // The body is four instructions:
    // `ldr x9,[x0,#imm]; and x1,x1,#imm; ldr x0,[x9,#imm]; b <shared>`.
    {
        auto const matchesGetDimPrefix = [&](uintptr_t fn) -> bool {
            if (!img.isText(fn)) return false;
            auto const [ins, cnt] = img.getInsns(fn, 4u);
            auto const first      = (cnt == 4u) ? decLdrXUimm(ins[0]) : std::nullopt;
            auto const second     = (cnt == 4u) ? decLdrXUimm(ins[2]) : std::nullopt;
            auto const tail       = (cnt == 4u) ? decBBl(ins[3], fn + 12u) : std::nullopt;
            // `and x1, x1, #imm` (N=1): the logical immediate covers the whole word, so only the
            // opcode and the two registers are checked.
            bool const masksType = cnt == 4u && (ins[1] & 0xFFE0FC00u) == 0x92407C00u && (ins[1] & 0x1Fu) == 1u
                                && ((ins[1] >> 5) & 0x1Fu) == 1u;
            return first && first->rt == 9 && first->rn == 0 && second && second->rt == 0 && second->rn == 9
                && masksType && tail && !tail->isBl && img.isText(tail->target);
        };

        auto const create = std::find_if(slvSlots.begin(), slvSlots.end(), matchesGetDimPrefix);
        if (create != slvSlots.end()) {
            out.serverLevelGetOrCreateDimensionSlot = static_cast<int>(create - slvSlots.begin());
            out.serverLevelGetOrCreateDimensionVa   = *create;
        } else out.notes.push_back("ServerLevel::getOrCreateDimension: no matching forwarding prefix");
        auto lookup = std::find_if(clvSlots.begin(), clvSlots.end(), matchesGetDimPrefix);
        if (lookup != clvSlots.end()) {
            if (lookup + 1 != clvSlots.end() && matchesGetDimPrefix(lookup[1])) ++lookup;
            out.clientLevelGetDimensionSlot = static_cast<int>(lookup - clvSlots.begin());
            out.clientLevelGetDimensionVa   = *lookup;
        } else if (!clvSlots.empty()) {
            out.notes.push_back("ClientLevel::getDimension: no matching forwarding prefix");
        }
        auto stride = [&](uint32_t id, char const* name) {
            std::set<int> candidates;
            for (auto [key, va] : fusedTextHits.componentHashes) {
                if (key != id) continue;
                if (int value = componentStride(img, va); value > 0) candidates.insert(value);
            }
            if (candidates.size() == 1) return *candidates.begin();
            out.notes.push_back(std::string(name) + ": dense stride candidates=" + std::to_string(candidates.size()));
            return -1;
        };
        out.dimensionWaitComponentStride =
            stride(kLocalPlayerDimensionWaitComponentId, "LocalPlayerDimensionWaitComponent");
        out.userEntityIdComponentStride = stride(kUserEntityIdentifierComponentId, "UserEntityIdentifierComponent");
        resolveUuidLookup(img, out, slvSlots, fusedTextHits.componentHashes);
        resolveDimensionRequest(img, out, getSlots("ServerPlayer"), slvSlots);
    }

    // B0t) Dimension::getTimeOfDay(int, float). Optional: a miss is a note.
    // Unique Dimension vtable slot converting tick time into sky phase via `movz w?, #24000`,
    // `fdiv s...`, and `fmov s?, #0.25`.
    {
        auto const&      dimSlots = getSlots("Dimension");
        std::vector<int> cands;
        for (size_t i = 0; i < dimSlots.size(); ++i) {
            uintptr_t const fn = dimSlots[i];
            if (!img.isText(fn)) continue;
            auto const [sz, ins, cnt] = img.getFuncInsns(fn, 64u);
            (void)sz;
            if (ins == nullptr || cnt < 8u) continue;
            bool has24000   = false;
            bool hasFdiv    = false;
            bool hasFmov025 = false;
            for (size_t j = 0; j < cnt; ++j) {
                if (auto const mz = decMovzW(ins[j]); mz && mz->imm16 == 24000u) has24000 = true;
                if (isFdivS(ins[j])) hasFdiv = true;
                if (isFmovS0_25(ins[j])) hasFmov025 = true;
                if (ins[j] == kInsnRet && j > 2u) break;
            }
            if (has24000 && hasFdiv && hasFmov025) cands.push_back(static_cast<int>(i));
        }
        if (cands.size() == 1u) {
            out.dimensionGetTimeOfDaySlot = cands[0];
            out.dimensionGetTimeOfDayVa   = dimSlots[static_cast<size_t>(cands[0])];
        } else if (!dimSlots.empty()) {
            out.notes.push_back("Dimension::getTimeOfDay: expected 1 candidate, got " + std::to_string(cands.size()));
        }
    }

    // B0e) TheEndDimension::mEndDragonFight and TheEndDimension::tick. Optional: misses are notes.
    // mEndDragonFight offset is the `ldr xR, [xSelf, #off]` preceding the `"DragonFight"` string
    // xref in TheEndDimension::deserialize. TheEndDimension::tick is the unique overridden slot
    // that calls its super Dimension::slot[i], loads mEndDragonFight later in the body (not
    // immediately after the super call like deserialize/serialize), and does not store to it (unlike
    // init).
    {
        auto const& endSlots = getSlots("TheEndDimension");
        auto const& dimSlots = getSlots("Dimension");
        if (!endSlots.empty() && !dimSlots.empty()) {
            auto const note = [&](std::string why) { out.notes.push_back("TheEndDimension: " + std::move(why)); };

            std::vector<uintptr_t> dfVas;
            if (auto it = exactCache.find("DragonFight"); it != exactCache.end()) dfVas = it->second;
            auto const isDfVa = [&](uintptr_t va) { return std::find(dfVas.begin(), dfVas.end(), va) != dfVas.end(); };

            std::vector<int32_t> dfOffs;
            for (size_t i = 0; i < endSlots.size(); ++i) {
                uintptr_t const fn = endSlots[i];
                if (!img.isText(fn)) continue;
                if (i < dimSlots.size() && dimSlots[i] == fn) continue;
                auto const [sz, ins, cnt] = img.getFuncInsns(fn, 96u);
                (void)sz;
                if (ins == nullptr || cnt < 8u) continue;
                size_t dfRefIdx = cnt;
                for (size_t j = 0; j + 1u < cnt; ++j) {
                    auto const ap = decAdrp(ins[j], fn + j * 4u);
                    if (!ap) continue;
                    for (size_t k = j + 1u; k <= j + 2u && k < cnt; ++k) {
                        auto const ad = decAddXUimm(ins[k]);
                        if (ad && ad->rn == ap->rd && isDfVa(ap->page + static_cast<uintptr_t>(ad->imm))) {
                            dfRefIdx = j;
                            break;
                        }
                    }
                    if (dfRefIdx < cnt) break;
                }
                if (dfRefIdx >= cnt) continue;

                uint8_t selfReg = 0;
                for (size_t j = 0; j < dfRefIdx; ++j) {
                    if (auto const mv = decMovXReg(ins[j]); mv && mv->src == 0) selfReg = mv->dst;
                    if (auto const ld = decLdrXUimm(ins[j]);
                        ld && (ld->rn == selfReg || ld->rn == 0) && ld->off >= 0x100) {
                        dfOffs.push_back(ld->off);
                    }
                }
            }
            std::sort(dfOffs.begin(), dfOffs.end());
            dfOffs.erase(std::unique(dfOffs.begin(), dfOffs.end()), dfOffs.end());
            if (dfOffs.size() == 1u) {
                out.theEndDimensionDragonFightOff = dfOffs[0];
            } else {
                note("expected 1 DragonFight offset, got " + std::to_string(dfOffs.size()));
            }

            if (out.theEndDimensionDragonFightOff >= 0) {
                std::vector<int> tickCands;
                size_t const     nSlots = std::min(endSlots.size(), dimSlots.size());
                for (size_t i = 0; i < nSlots; ++i) {
                    uintptr_t const fn  = endSlots[i];
                    uintptr_t const dfn = dimSlots[i];
                    if (!img.isText(fn) || !img.isText(dfn) || fn == dfn) continue;
                    auto const [sz, ins, cnt] = img.getFuncInsns(fn, 320u);
                    (void)sz;
                    if (ins == nullptr || cnt < 24u) continue;
                    size_t superIdx = cnt;
                    for (size_t j = 0; j < std::min<size_t>(cnt, 36u); ++j) {
                        auto const call = decBBl(ins[j], fn + j * 4u);
                        if (call && call->isBl && call->target == dfn) {
                            superIdx = j;
                            break;
                        }
                    }
                    if (superIdx >= cnt) continue;

                    bool hasLateLoad = false;
                    bool hasStore    = false;
                    for (size_t j = 0; j < cnt; ++j) {
                        if (auto const st = decStrXUimm(ins[j]); st && st->off == out.theEndDimensionDragonFightOff) {
                            hasStore = true;
                        }
                        if (j >= superIdx + 16u) {
                            if (auto const ld = decLdrXUimm(ins[j]);
                                ld && ld->off == out.theEndDimensionDragonFightOff) {
                                hasLateLoad = true;
                            }
                        }
                        if (ins[j] == kInsnRet && j > superIdx + 4u) break;
                    }
                    if (hasLateLoad && !hasStore) tickCands.push_back(static_cast<int>(i));
                }
                if (tickCands.size() == 1u) {
                    out.theEndDimensionTickSlot = tickCands[0];
                    out.theEndDimensionTickVa   = endSlots[static_cast<size_t>(tickCands[0])];
                } else {
                    note("expected 1 tick override, got " + std::to_string(tickCands.size()));
                }
            }
        }
    }

    // B0r) LevelRendererPlayer::tickRain. Optional: a miss is a note.
    // Unique LevelRendererPlayer vtable slot referencing `"ambient.weather.rain"`.
    {
        std::vector<uintptr_t> rainVas;
        if (auto it = exactCache.find("ambient.weather.rain"); it != exactCache.end()) rainVas = it->second;
        auto const isRainVa = [&](uintptr_t va) {
            return std::find(rainVas.begin(), rainVas.end(), va) != rainVas.end();
        };
        std::vector<int> cands;
        if (!rainVas.empty()) {
            for (size_t i = 0; i < lrpSlots.size(); ++i) {
                uintptr_t const fn = lrpSlots[i];
                if (!img.isText(fn)) continue;
                auto const [sz, ins, cnt] = img.getFuncInsns(fn, 512u);
                (void)sz;
                if (ins == nullptr || cnt < 8u) continue;
                bool matched = false;
                for (size_t j = 0; j + 1u < cnt; ++j) {
                    auto const ap = decAdrp(ins[j], fn + j * 4u);
                    if (!ap) continue;
                    for (size_t k = j + 1u; k <= j + 2u && k < cnt; ++k) {
                        auto const ad = decAddXUimm(ins[k]);
                        if (ad && ad->rn == ap->rd && isRainVa(ap->page + static_cast<uintptr_t>(ad->imm))) {
                            matched = true;
                            break;
                        }
                    }
                    if (matched) break;
                }
                if (matched) cands.push_back(static_cast<int>(i));
            }
        }
        if (cands.size() == 1u) {
            out.lrpTickRainSlot = cands[0];
            out.lrpTickRainVa   = lrpSlots[static_cast<size_t>(cands[0])];
        } else if (!lrpSlots.empty()) {
            out.notes.push_back(
                "LevelRendererPlayer::tickRain: expected 1 candidate, got " + std::to_string(cands.size())
            );
        }
    }

    // B0b) DimensionTypeComponent getter, int(Actor*). Optional: a miss disables
    // dimension reads rather than failing anchor resolution. The 12-byte body
    // `ldr x9,[x0,#0x10]; mov w10,#0x3816; movk w10,#0xaf99,lsl #16` sits at function+8 on
    // 1.26.60.4 and is followed within a few instructions by `ldr w0,[x8,x9,lsl #2]` ... `ret`.
    // The scale is a match only (the reader calls the function; it does not recompute the stride).
    // Missing the component aborts, so the caller probes the layout and skips the call until ready.
    {
        // ldr w0, [x8, x9, lsl #2]  (0xB8697900; Rm = x9, option = 011, S = 0)
        constexpr uint32_t            kLdrW0Indexed = 0xB8697900u;
        std::vector<uintptr_t> const& hits          = fusedTextHits.dimTypePatHits;
        auto const                    reject        = [&](std::string why) {
            out.notes.push_back("DimensionTypeComponent getter: " + std::move(why));
        };
        if (hits.size() != 1u) {
            reject("expected exactly 1 pattern hit, got " + std::to_string(hits.size()));
        } else if (hits[0] < img.textRange.start + 8u || ((hits[0] - 8u) & 3u) != 0u) {
            reject("pattern hit is not 8 bytes into an aligned function");
        } else {
            uintptr_t const fn    = hits[0] - 8u;
            auto const [ins, cnt] = img.getInsns(fn, 1u);
            // paciasp, or stp x29, x30, [sp, #-16]! (0xA9BF7BFD) — both open the 1.26.60.4 prologue.
            auto const stp        = (cnt == 1u) ? decStpXPreIndex(ins[0]) : std::nullopt;
            bool const prologueOk = cnt == 1u
                                 && (ins[0] == 0xD503233Fu
                                     || (stp && stp->rt1 == 29 && stp->rt2 == 30 && stp->rn == 31 && stp->off == -16));
            bool indexed = false;
            bool rets    = false;
            if (prologueOk) {
                // The indexed load sits at +0xbc and ret further on (pattern ends at +20).
                auto const [body, bodyCnt] = img.getInsns(fn + 20u, 48u);
                for (size_t j = 0; body && j < bodyCnt; ++j) {
                    if (body[j] == kLdrW0Indexed) indexed = true;
                    if (body[j] == kInsnRet) {
                        rets = true;
                        break;
                    }
                }
            }
            size_t const fsz = img.funcSize(fn);
            if (!prologueOk || !indexed || !rets) {
                reject("hit failed prologue / indexed-load / ret validation");
            } else if (fsz != 0 && (fsz < 0x80u || fsz > 0x140u)) {
                reject("function size 0x" + std::to_string(fsz) + " outside ~0xcc window");
            } else {
                out.dimensionTypeGetterVa = fn;
            }
        }
    }

    // B1) Actor::getPosition & mStateVectorComponent_off
    {
        std::vector<std::tuple<int, uintptr_t, int32_t>> svcCands;
        for (size_t idx = 0; idx < acSlots.size(); ++idx) {
            uintptr_t const fn = acSlots[idx];
            if (!img.isText(fn)) continue;
            auto const [ins4, cnt4] = img.getInsns(fn, 4u);
            if (cnt4 == 4u && ins4[3] == kInsnRet) {
                auto const d0 = decLdrXUimm(ins4[0]);
                auto const d1 = decLdpS(ins4[1]);
                auto const d2 = decLdrSUimm(ins4[2]);
                if (d0 && d0->rn == 0 && d1 && d1->rt1 == 0 && d1->rt2 == 1 && d1->rn == d0->rt && d1->off == 0 && d2
                    && d2->rt == 2 && d2->rn == d0->rt && d2->off == 8) {
                    svcCands.emplace_back(static_cast<int>(idx), fn, d0->off);
                }
            }
        }
        if (svcCands.size() == 1u) {
            out.actorGetPositionSlot = std::get<0>(svcCands[0]);
            out.actorGetPositionVa   = std::get<1>(svcCands[0]);
            out.actorStateVectorOff  = std::get<2>(svcCands[0]);
        } else {
            addErr("Actor::getPosition: expected 1 candidate, got " + std::to_string(svcCands.size()));
        }
    }

    // B2) Actor::getYawLeaf, Actor::getInterpolatedRotation, mActorRotationComponent_off
    {
        std::vector<std::tuple<int, uintptr_t, int32_t>> rotCands;
        for (size_t idx = 0; idx < acSlots.size(); ++idx) {
            uintptr_t const fn = acSlots[idx];
            if (!img.isText(fn)) continue;
            auto const [ins3, cnt3] = img.getInsns(fn, 3u);
            if (cnt3 == 3u && ins3[2] == kInsnRet) {
                auto const d0 = decLdrXUimm(ins3[0]);
                auto const d1 = decLdrSUimm(ins3[1]);
                if (d0 && d0->rn == 0 && d1 && d1->rt == 0 && d1->rn == d0->rt && d1->off == 4) {
                    rotCands.emplace_back(static_cast<int>(idx), fn, d0->off);
                }
            }
        }
        if (rotCands.size() == 1u) {
            int32_t const rotOff    = std::get<2>(rotCands[0]);
            out.actorGetYawLeafSlot = std::get<0>(rotCands[0]);
            out.actorGetYawLeafVa   = std::get<1>(rotCands[0]);
            out.actorRotationOff    = rotOff;

            std::vector<std::pair<int, uintptr_t>> girCands;
            for (size_t idx = 0; idx < acSlots.size(); ++idx) {
                uintptr_t const fn = acSlots[idx];
                if (!img.isText(fn)) continue;
                auto const [sz, insns, cnt] = img.getFuncInsns(fn, 36u);
                if (!insns || sz < 0x20u || sz > 0x90u) continue;
                int  rotReg  = -1;
                bool savesS0 = false;
                bool has4    = false;
                bool hasC    = false;
                for (size_t j = 0; j < cnt; ++j) {
                    uint32_t const w = insns[j];
                    if (w == kInsnFmovS8S0) savesS0 = true;
                    if (auto const dl = decLdrXUimm(w); dl && dl->rn == 0 && dl->off == rotOff) {
                        rotReg = dl->rt;
                    } else if (rotReg >= 0) {
                        if (auto const ds = decLdrSUimm(w); ds && ds->rn == rotReg) {
                            if (ds->off == 4) has4 = true;
                            if (ds->off == 0xC) hasC = true;
                        }
                    }
                }
                if (rotReg >= 0 && savesS0 && has4 && hasC) {
                    girCands.emplace_back(static_cast<int>(idx), fn);
                }
            }
            if (girCands.size() == 1u) {
                out.actorGetInterpolatedRotationSlot = girCands[0].first;
                out.actorGetInterpolatedRotationVa   = girCands[0].second;
            } else {
                addErr("Actor::getInterpolatedRotation: expected 1 candidate, got " + std::to_string(girCands.size()));
            }
        } else {
            addErr("Actor::mActorRotationComponent: expected 1 candidate, got " + std::to_string(rotCands.size()));
        }
    }

    // B3) Actor::lerpMotion & Actor::teleportTo
    if (out.actorStateVectorOff >= 0) {
        std::vector<std::pair<int, uintptr_t>> lmCands;
        for (size_t idx = 0; idx < acSlots.size(); ++idx) {
            uintptr_t const fn = acSlots[idx];
            if (!img.isText(fn)) continue;
            auto const [sz, insns, cnt] = img.getFuncInsns(fn, 8u);
            if (!insns || sz > 0x20u || cnt < 5u || insns[cnt - 1u] != kInsnRet) continue;
            auto const d0 = decLdrXUimm(insns[0]);
            if (d0 && d0->rn == 0 && d0->off == out.actorStateVectorOff) {
                for (size_t j = 1u; j < cnt; ++j) {
                    auto const ds = decStrXUimm(insns[j]);
                    if (ds && ds->rn == d0->rt && ds->off == 0x18) {
                        lmCands.emplace_back(static_cast<int>(idx), fn);
                        break;
                    }
                }
            }
        }
        if (lmCands.size() == 1u) {
            int const lmSlot        = lmCands[0].first;
            out.actorLerpMotionSlot = lmSlot;
            out.actorLerpMotionVa   = lmCands[0].second;
            int const tpSlot        = lmSlot - 1;
            if (tpSlot >= 0 && static_cast<size_t>(tpSlot) < plSlots.size()
                && static_cast<size_t>(tpSlot) < lpSlots.size()) {
                if (acSlots[tpSlot] != plSlots[tpSlot] && plSlots[tpSlot] != lpSlots[tpSlot]) {
                    out.actorTeleportToSlot     = tpSlot;
                    out.actorTeleportToVa       = acSlots[static_cast<size_t>(tpSlot)];
                    out.playerTeleportToVa      = plSlots[static_cast<size_t>(tpSlot)];
                    out.localPlayerTeleportToVa = lpSlots[static_cast<size_t>(tpSlot)];
                }
            }
        } else {
            addErr("Actor::lerpMotion: expected 1 candidate, got " + std::to_string(lmCands.size()));
        }
    }

    // B4) LevelRendererPlayer::setupCamera (caller of getFov in renderer cluster)
    if (lrpFovVa != 0 && lrLo > 0 && lrHi > lrLo) {
        auto it = branchCallerMap.find(lrpFovVa);
        if (it != branchCallerMap.end()) {
            std::set<uintptr_t> scCands;
            for (auto const& hit : it->second) {
                if (!hit.isBl) continue;
                uintptr_t const fst = img.funcBounds(hit.pc).first;
                if (fst >= lrLo && fst <= lrHi) {
                    scCands.insert(fst);
                }
            }
            if (!scCands.empty()) {
                out.lrpSetupCameraVa = *scCands.rbegin();
            }
        }
    }

    // B5) LevelRendererPlayer::preRenderUpdate & LevelRendererCamera::render
    {
        auto const preHits = slotsFromXrefs(xrefsViaStrOrScope(hitsPreRenderUpdate, extraPreScope), lrpMap);
        if (preHits.size() == 1u) {
            out.lrpPreRenderUpdateSlot = preHits[0];
            out.lrpPreRenderUpdateVa   = lrpSlots[static_cast<size_t>(preHits[0])];
        }
        auto const renHits = slotsFromXrefs(xrefsViaStrOrScope(hitsLrcRender, extraRenScope), lrcMap);
        if (renHits.size() == 1u) {
            out.lrcRenderSlot = renHits[0];
            out.lrcRenderVa   = lrcSlots[static_cast<size_t>(renHits[0])];
        }

        // Structural fallback when profiler scope strings are absent or LRC RTTI is missing
        if (out.lrcRenderSlot < 0 && !lrpSlots.empty()) {
            std::vector<std::pair<int, uintptr_t>> bigCands;
            if (!lrcSlots.empty()) {
                for (size_t i = 0; i < lrcSlots.size() && i < lrpSlots.size(); ++i) {
                    uintptr_t const f = lrcSlots[i];
                    if (f == lrpSlots[i] && img.isText(f)) {
                        auto const [st, en] = img.funcBounds(f);
                        if (en > st && (en - st) >= 0x3000u) {
                            bigCands.emplace_back(static_cast<int>(i), f);
                        }
                    }
                }
            } else {
                for (size_t i = 2u; i < lrpSlots.size(); ++i) {
                    uintptr_t const f = lrpSlots[i];
                    if (img.isText(f)) {
                        auto const [st, en] = img.funcBounds(f);
                        if (en > st && (en - st) >= 0x3000u) {
                            bigCands.emplace_back(static_cast<int>(i), f);
                        }
                    }
                }
            }
            if (bigCands.size() == 1u) {
                out.lrcRenderSlot = bigCands[0].first;
                out.lrcRenderVa   = bigCands[0].second;
            } else if (out.lrpPreRenderUpdateSlot >= 0
                       && static_cast<size_t>(out.lrpPreRenderUpdateSlot + 1) < lrpSlots.size()) {
                int const sRen = out.lrpPreRenderUpdateSlot + 1;
                if (img.isText(lrpSlots[static_cast<size_t>(sRen)])) {
                    out.lrcRenderSlot = sRen;
                    out.lrcRenderVa   = lrpSlots[static_cast<size_t>(sRen)];
                }
            }
        }
        if (out.lrpPreRenderUpdateSlot < 0 && out.lrcRenderSlot >= 1) {
            int const sPre = out.lrcRenderSlot - 1;
            if (static_cast<size_t>(sPre) < lrpSlots.size() && img.isText(lrpSlots[static_cast<size_t>(sPre)])) {
                if (lrcSlots.empty() || static_cast<size_t>(sPre) >= lrcSlots.size()
                    || lrpSlots[sPre] != lrcSlots[sPre]) {
                    out.lrpPreRenderUpdateSlot = sPre;
                    out.lrpPreRenderUpdateVa   = lrpSlots[static_cast<size_t>(sPre)];
                }
            }
        }
        if (out.lrpPreRenderUpdateSlot < 0) addErr("LevelRendererPlayer::preRenderUpdate not resolved");
        if (out.lrcRenderSlot < 0) addErr("LevelRendererCamera::render not resolved");
    }

    // B6) LevelRendererCamera::mCameraPos & mCameraTargetPos (bit-level ARM64 decoding)
    {
        struct CamPosCand {
            int       slot = -1;
            uintptr_t fn   = 0;
            int32_t   off  = -1;
        };
        std::vector<CamPosCand> cands;
        for (size_t idx = 0; idx < lrpSlots.size(); ++idx) {
            uintptr_t const fn = lrpSlots[idx];
            if (!img.isText(fn)) continue;
            auto const [sz, insns, cnt] = img.getFuncInsns(fn, 24u);
            if (!insns || sz < 0x34u || sz > 0x68u) continue;
            bool    hasLdrD0  = false;
            bool    hasLdrS1  = false;
            int32_t camPosOff = -1;
            bool    hasStrD0  = false;
            bool    hasStrS1  = false;
            for (size_t j = 0; j < cnt; ++j) {
                uint32_t const w = insns[j];
                if (auto const dd = decLdrDUimm(w); dd && dd->rt == 0 && dd->rn == 19 && dd->off == 8) {
                    hasLdrD0 = true;
                } else if (auto const ds = decLdrSUimm(w); ds && ds->rt == 1 && ds->rn == 19 && ds->off == 0x10) {
                    hasLdrS1 = true;
                } else if (auto const ad = decAddXUimm(w); ad && ad->rd == 8 && ad->rn == 20 && ad->imm > 0) {
                    camPosOff = ad->imm;
                } else if (auto const sd = decStrDUimm(w); sd && sd->rt == 0 && sd->rn == 8 && sd->off == 0) {
                    hasStrD0 = true;
                } else if (camPosOff >= 0) {
                    if (auto const ss = decStrSUimm(w); ss && ss->rt == 1 && ss->rn == 20 && ss->off == camPosOff + 8) {
                        hasStrS1 = true;
                    }
                }
            }
            if (hasLdrD0 && hasLdrS1 && camPosOff >= 0 && hasStrD0 && hasStrS1) {
                cands.push_back({static_cast<int>(idx), fn, camPosOff});
            }
        }
        if (cands.size() == 1u) {
            out.lrcCameraPosUpdaterSlot = cands[0].slot;
            out.lrcCameraPosUpdaterVa   = cands[0].fn;
            out.lrcCameraPosOff         = cands[0].off;
            out.lrcCameraTargetPosOff   = cands[0].off + 0xC;
        } else {
            addErr("LevelRendererCamera::mCameraPos: expected 1 candidate, got " + std::to_string(cands.size()));
        }
    }

    // B6b) ParticleSystemEngine::tick. Optional: the byte run sits immediately after a `bl` to a
    // one-instruction `B` stub (steady_clock::now). A miss, or more than one containing function,
    // is a note and leaves the anchor unresolved.
    {
        std::vector<uintptr_t> const& hits = fusedTextHits.particleTickHits;
        std::set<uintptr_t>           fns;
        for (uintptr_t hit : hits) {
            if (hit < img.textRange.start + 4u) continue;
            auto const [prev, pCnt] = img.getInsns(hit - 4u, 1u);
            if (pCnt != 1u) continue;
            auto const bl = decBBl(prev[0], hit - 4u);
            if (!bl || !bl->isBl) continue;
            uintptr_t stub = img.resolveVeneer(bl->target);
            // The now() veneer is adrp/ldr/add/br, sometimes behind one more `b` than resolveVeneer
            // follows. isPltStub only recognises veneers past the last eh_frame start.
            auto [sIns, sCnt] = img.getInsns(stub, 4u);
            if (sCnt >= 1u) {
                if (auto const hop = decBBl(sIns[0], stub); hop && !hop->isBl && img.isText(hop->target)) {
                    stub        = hop->target;
                    auto hopped = img.getInsns(stub, 4u);
                    sIns        = hopped.first;
                    sCnt        = hopped.second;
                }
            }
            auto const tail     = (sCnt >= 4u) ? decBrBlr(sIns[3]) : std::nullopt;
            bool const adrpTail = sCnt >= 4u && (sIns[0] & 0x9F000000u) == 0x90000000u && tail && !tail->isBlr;
            if (img.isPltStub(stub) || adrpTail) {
                uintptr_t const fn = img.funcBounds(hit).first;
                if (img.isText(fn)) fns.insert(fn);
            }
        }
        if (fns.size() == 1u) {
            out.particleEngineTickVa = *fns.begin();
        } else {
            out.notes.push_back(
                "ParticleSystemEngine::tick: expected 1 containing function, got " + std::to_string(fns.size())
            );
        }
    }

    // B6c) SubChunk state getter/setter at +0x18. Optional. The run is the getter, the setter, then
    // the completion check's opening load: `ldr w0,[x0,#0x18]; ret; str w1,[x0,#0x18]; ret;
    // ldr w8,[x0,#0x18]`. A second copy, or none, is a note.
    {
        std::vector<uintptr_t> const& hits = fusedTextHits.subChunkStateHits;
        if (hits.size() == 1u) {
            out.subChunkStateGetVa = hits[0];
            out.subChunkStateSetVa = hits[0] + 8u;
        } else {
            out.notes.push_back(
                "SubChunk state getter/setter: expected 1 byte run, got " + std::to_string(hits.size())
            );
        }
    }

    // B7) LevelRenderer::renderLevel
    if (igpsRenderLevelVa != 0 && lrLo > 0 && lrHi > lrLo) {
        auto const [igSz, igIns, igCnt] = img.getFuncInsns(igpsRenderLevelVa, 1024u);
        (void)igSz;
        size_t    bestSz = 0;
        uintptr_t bestVa = 0;
        for (size_t j = 0; j < igCnt; ++j) {
            auto const br = decBBl(igIns[j], igpsRenderLevelVa + j * 4u);
            if (br && br->isBl && br->target >= lrLo && br->target <= lrHi) {
                auto const [tst, ten] = img.funcBounds(br->target);
                size_t const fsz      = (ten > tst) ? static_cast<size_t>(ten - tst) : 0u;
                if (fsz > bestSz) {
                    bestSz = fsz;
                    bestVa = br->target;
                }
            }
        }
        out.lrRenderLevelVa = bestVa;
    }

    // B8) Options / OptionRegistry::getPlayerViewPerspective & setPlayerViewPerspective
    {
        std::vector<std::pair<int, uintptr_t>> perspCands;
        for (size_t idx = 0; idx < optSlots.size(); ++idx) {
            uintptr_t const fn = optSlots[idx];
            if (!img.isText(fn)) continue;
            auto const [sz, insns, cnt] = img.getFuncInsns(fn, 16u);
            if (!insns || sz > 0x60u) continue;
            for (size_t j = 0; j < cnt; ++j) {
                auto const mv = decMovzW(insns[j]);
                if (mv && mv->rd == 1 && mv->imm16 == 3u) {
                    perspCands.emplace_back(static_cast<int>(idx), fn);
                    break;
                }
            }
        }
        if (perspCands.size() == 1u && perspCands[0].first > 0) {
            int const sGet                          = perspCands[0].first;
            out.optionsGetPlayerViewPerspectiveSlot = sGet;
            out.optionsGetPlayerViewPerspectiveVa   = perspCands[0].second;
            out.optionsSetPlayerViewPerspectiveSlot = sGet - 1;
            out.optionsSetPlayerViewPerspectiveVa   = optSlots[static_cast<size_t>(sGet - 1)];
        } else {
            addErr("Options::PlayerViewPerspective: expected 1 candidate, got " + std::to_string(perspCands.size()));
        }
    }

    // B9) Options / OptionRegistry::getHideHud & setHideHud (optional)
    {
        std::set<int32_t> foundHideHudIds;
        for (uintptr_t xpc : collectXrefs(hitsHideHud)) {
            auto const [sub, scnt] = img.getInsns(xpc, 48u);
            if (!sub || scnt == 0) continue;
            int32_t lastW1 = -1;
            for (size_t j = 0; j < scnt; ++j) {
                uint32_t const w = sub[j];
                if (auto const mz = decMovzW(w); mz && mz->rd == 1 && mz->imm16 >= 0x10u) {
                    lastW1 = static_cast<int32_t>(mz->imm16);
                } else if (decMovWWzr(w) == 1) {
                    lastW1 = -1;
                }
                if (auto const br = decBBl(w, xpc + j * 4u); br && br->isBl && lastW1 >= 0) {
                    auto const [tst, ten] = img.funcBounds(br->target);
                    if (ten > tst && (ten - tst) >= 0x40u) {
                        foundHideHudIds.insert(lastW1);
                        break;
                    }
                }
            }
        }
        if (foundHideHudIds.size() == 1u) {
            out.optIdHideHud = *foundHideHudIds.begin();
            std::vector<std::pair<int, uintptr_t>> hideHudCands;
            for (size_t idx = 0; idx < optSlots.size(); ++idx) {
                uintptr_t const fn = optSlots[idx];
                if (!img.isText(fn)) continue;
                auto const [sz, insns, cnt] = img.getFuncInsns(fn, 16u);
                if (!insns || sz > 0x90u) continue;
                bool         hasId  = false;
                bool         hasGet = false;
                size_t const scanN  = std::min<size_t>(16u, cnt);
                for (size_t j = 0; j < scanN; ++j) {
                    if (auto const mz = decMovzW(insns[j]);
                        mz && mz->rd == 1 && mz->imm16 == static_cast<uint16_t>(out.optIdHideHud)) {
                        hasId = true;
                    }
                    if (auto const dl = decLdrXUimm(insns[j]); dl && dl->off == 0x10) {
                        hasGet = true;
                    }
                }
                if (hasId && hasGet) {
                    hideHudCands.emplace_back(static_cast<int>(idx), fn);
                }
            }
            if (hideHudCands.size() == 1u) {
                int const sGet            = hideHudCands[0].first;
                out.optionsGetHideHudSlot = sGet;
                out.optionsGetHideHudVa   = hideHudCands[0].second;
                if (sGet > 0 && img.isText(optSlots[static_cast<size_t>(sGet - 1)])) {
                    out.optionsSetHideHudSlot = sGet - 1;
                    out.optionsSetHideHudVa   = optSlots[static_cast<size_t>(sGet - 1)];
                }
            } else {
                out.notes.push_back(
                    "Options::getHideHud: expected 1 candidate, got " + std::to_string(hideHudCands.size())
                );
            }
        } else {
            out.notes.push_back(
                "Options::hidehud OptionID: expected 1 id, got " + std::to_string(foundHideHudIds.size())
            );
        }
    }

    // B10) LocalPlayer::localPlayerTurn & applyTurnDelta (optional)
    {
        uintptr_t lpLo = UINTPTR_MAX;
        uintptr_t lpHi = 0;
        for (size_t idx = 0; idx < lpSlots.size(); ++idx) {
            uintptr_t const fn = lpSlots[idx];
            if ((idx >= plSlots.size() || fn != plSlots[idx]) && img.isText(fn)) {
                lpLo = std::min(lpLo, fn);
                lpHi = std::max(lpHi, fn);
            }
        }

        std::vector<std::pair<uintptr_t, uintptr_t>> turnCands;
        if (lpLo <= lpHi && !img.ehStarts.empty()) {
            uintptr_t const scanLo = (lpLo > 0x4000u) ? (lpLo - 0x4000u) : 0u;
            uintptr_t const scanHi = lpHi + 0x4000u;
            auto const      it0    = std::lower_bound(img.ehStarts.begin(), img.ehStarts.end(), scanLo);
            auto const      it1    = std::upper_bound(img.ehStarts.begin(), img.ehStarts.end(), scanHi);

            for (auto it = it0; it != it1; ++it) {
                uintptr_t const fst = *it;
                uintptr_t const fen = (std::next(it) != img.ehStarts.end()) ? *std::next(it) : (fst + 0x200u);
                if (fen <= fst) continue;
                size_t const sz = static_cast<size_t>(fen - fst);
                if (sz < 0x80u || sz > 0x340u) continue;
                auto const [insns, cnt] = img.getInsns(fst, sz / 4u);
                if (!insns || cnt == 0) continue;

                bool      loadsX1    = false;
                bool      hasFmov1   = false;
                bool      hasFcmp0   = false;
                bool      hasFdiv    = false;
                int       fmulCnt    = 0;
                uintptr_t lastBlInLp = 0;
                for (size_t j = 0; j < cnt; ++j) {
                    uint32_t const w = insns[j];
                    if (j < 18u) {
                        if (auto const dl = decLdrXUimm(w); dl && dl->rn == 1 && dl->off == 0) loadsX1 = true;
                        if (auto const dp = decLdpS(w); dp && dp->rn == 1 && dp->off == 0) loadsX1 = true;
                    }
                    if (isFmovS1_0(w).has_value()) hasFmov1 = true;
                    if (isFcmpSZero(w)) hasFcmp0 = true;
                    if (isFdivS(w)) hasFdiv = true;
                    if (isFmulS(w)) ++fmulCnt;
                    if (auto const br = decBBl(w, fst + j * 4u);
                        br && br->isBl && br->target >= scanLo && br->target <= scanHi) {
                        lastBlInLp = br->target;
                    }
                }
                if (loadsX1 && hasFmov1 && hasFcmp0 && hasFdiv && fmulCnt >= 2 && lastBlInLp != 0) {
                    turnCands.emplace_back(fst, lastBlInLp);
                }
            }
        }
        if (turnCands.size() == 1u) {
            out.lpLocalPlayerTurnVa = turnCands[0].first;
            out.lpApplyTurnDeltaVa  = turnCands[0].second;
        } else {
            out.notes.push_back(
                "LocalPlayer::localPlayerTurn: expected 1 candidate, got " + std::to_string(turnCands.size())
            );
        }
    }

    // -------------------------------------------------------------------------
    // 6. Network & Packet Anchors
    // -------------------------------------------------------------------------

    // RTTI slot vectors end at the first non-code sentinel. Exclude pure virtuals,
    // import stubs and interior addresses when accepting concrete overrides.
    auto concreteEntry = [&](uintptr_t fn) {
        return img.isText(fn) && !img.isPltStub(fn) && img.funcBounds(fn).first == fn;
    };

    // C1) LoopbackPacketSender::send & sendToServer
    if (lpsSlots.size() >= 10u) {
        std::vector<std::pair<int, uintptr_t>> stsCands;
        for (size_t idx = 0; idx < lpsSlots.size(); ++idx) {
            uintptr_t const fn = lpsSlots[idx];
            if (!img.isText(fn)) continue;
            auto const [sz, insns, cnt] = img.getFuncInsns(fn, 24u);
            (void)sz;
            if (!insns) continue;
            size_t const scanN = std::min<size_t>(16u, cnt);
            bool         hasLd = false;
            bool         hasSt = false;
            for (size_t j = 0; j < scanN; ++j) {
                if (auto const dl = decLdrbUimm(insns[j]); dl && dl->rn == 0) hasLd = true;
                if (auto const ds = decStrbUimm(insns[j]); ds && ds->rn == 1 && ds->off == 0x10) hasSt = true;
            }
            if (hasLd && hasSt) {
                stsCands.emplace_back(static_cast<int>(idx), fn);
            }
        }
        int initSlot = -1;
        for (size_t idx = 0; idx < std::min<size_t>(6u, lpsSlots.size()); ++idx) {
            uintptr_t const fn = lpsSlots[idx];
            if (!img.isText(fn)) continue;
            auto const [sz, insns, cnt] = img.getFuncInsns(fn, 6u);
            if (sz == 0x10u && cnt == 4u && insns[2] == kInsnCsetW0Ne && insns[3] == kInsnRet) {
                initSlot = static_cast<int>(idx);
                break;
            }
        }
        out.loopbackIsInitializedSlot = initSlot;
        int const sendSlot            = initSlot + 1;
        if (initSlot >= 0 && static_cast<size_t>(sendSlot) < lpsSlots.size()
            && concreteEntry(lpsSlots[static_cast<size_t>(sendSlot)])) {
            out.loopbackSendSlot = sendSlot;
            out.loopbackSendVa   = lpsSlots[static_cast<size_t>(sendSlot)];
        }
        if (stsCands.size() == 1u) {
            out.loopbackSendToServerSlot = stsCands[0].first;
            out.loopbackSendToServerVa   = stsCands[0].second;
            int const stcSlot            = out.loopbackSendToServerSlot + 2;
            if (stcSlot >= 0 && static_cast<size_t>(stcSlot) < lpsSlots.size()
                && concreteEntry(lpsSlots[static_cast<size_t>(stcSlot)])) {
                out.loopbackSendToClientSlot = stcSlot;
                out.loopbackSendToClientVa   = lpsSlots[static_cast<size_t>(stcSlot)];
            } else {
                addErr("LoopbackPacketSender::sendToClient: invalid slot");
            }
        } else {
            addErr("LoopbackPacketSender::sendToServer: expected 1 candidate, got " + std::to_string(stsCands.size()));
        }
    } else {
        addErr("LoopbackPacketSender vtable missing or too short");
    }

    // C2) Packet vtable layout verified via SetTimePacket & MovePlayerPacket
    {
        auto const& stSlots = getSlots("SetTimePacket");
        auto const& mpSlots = getSlots("MovePlayerPacket");
        if (stSlots.size() >= 12u && mpSlots.size() >= 12u) {
            auto returnsId = [&](uintptr_t fn, uint16_t id) {
                auto const [ins, n] = img.getInsns(fn, 2u);
                if (n != 2u || ins[1] != kInsnRet) return false;
                auto const mov = decMovzW(ins[0]);
                return mov && mov->rd == 0 && mov->imm16 == id;
            };
            // getName returns a string/view, either through the indirect result
            // register x8 or as a reference/pointer to static storage.
            auto returnsName = [&](uintptr_t fn) {
                if (!concreteEntry(fn)) return false;
                auto const [sz, ins, n] = img.getFuncInsns(fn, 128u);
                (void)sz;
                bool result = false;
                for (size_t j = 0; j < n; ++j) {
                    if (ins[j] == kInsnRet) return result;
                    if (auto st = decStrXUimm(ins[j]); st && st->rn == 8) result = true;
                    if (auto st = decStrbUimm(ins[j]); st && st->rn == 8) result = true;
                    if (auto st = decStpXSigned(ins[j]); st && st->rn == 8) result = true;
                    if (auto ad = decAdrp(ins[j], fn + j * 4u)) {
                        for (size_t k = j + 1; k < n && k <= j + 4 && ins[k] != kInsnRet; ++k) {
                            auto add = decAddXUimm(ins[k]);
                            if (add && add->rn == ad->rd && (add->rd == 0 || add->rd == 1)) result = true;
                        }
                    }
                }
                return false;
            };
            auto const commonSlots = std::min(stSlots.size(), mpSlots.size());
            for (size_t idx = 0; idx < commonSlots; ++idx) {
                if (!returnsId(stSlots[idx], core::protocol::PacketIds::SetTime)
                    || !returnsId(mpSlots[idx], core::protocol::PacketIds::MovePlayer))
                    continue;
                if (out.packetGetIdSlot >= 0) {
                    out.packetGetIdSlot = -1;
                    break;
                }
                out.packetGetIdSlot = static_cast<int>(idx);
            }
            if (out.packetGetIdSlot >= 0) {
                auto const name = static_cast<size_t>(out.packetGetIdSlot) + 1u;
                if (name < commonSlots && stSlots[name] != mpSlots[name] && returnsName(stSlots[name])
                    && returnsName(mpSlots[name]))
                    out.packetGetNameSlot = static_cast<int>(name);
            }
            if (out.packetGetNameSlot < 0) addErr("Packet::getId / getName: reference packets disagree");

            size_t const maxWriteIdx = std::min<size_t>(12u, stSlots.size());
            for (size_t idx = 4u; idx < maxWriteIdx; ++idx) {
                if (!img.isText(stSlots[idx])) continue;
                auto const [ins4, cnt4] = img.getInsns(stSlots[idx], 4u);
                if (cnt4 != 4u) continue;
                auto const d0 = decLdrXUimm(ins4[0]);
                auto const d2 = decLdrXUimm(ins4[2]);
                auto const b3 = decBrBlr(ins4[3]);
                if (!d2 || d2->off <= 0 || d2->off % 8 != 0) continue;
                auto const mode = static_cast<size_t>(d2->off / 8);
                if (d0 && d0->rn == 0 && d0->off == 0 && d2->rn == d0->rt && b3 && !b3->isBlr && b3->rn == d2->rt
                    && mode < commonSlots && img.isText(stSlots[mode]) && img.isText(mpSlots[mode])) {
                    out.packetWriteWithCtxSlot  = static_cast<int>(idx);
                    out.packetWriteWithModeSlot = d2->off / 8;
                    break;
                }
            }
            if (out.packetWriteWithCtxSlot >= 0) {
                size_t const w1Idx = static_cast<size_t>(out.packetWriteWithCtxSlot + 1);
                if (w1Idx < stSlots.size() && w1Idx < mpSlots.size() && stSlots[w1Idx] != mpSlots[w1Idx]
                    && concreteEntry(stSlots[w1Idx]) && concreteEntry(mpSlots[w1Idx])) {
                    out.packetWriteSlot = static_cast<int>(w1Idx);
                }
            }
            if (out.packetWriteSlot < 0 || out.packetWriteWithModeSlot < 0 || out.packetWriteWithCtxSlot < 0) {
                addErr("Packet::write / writeWithSerializationMode / writeWithCtx slot not found");
            }

            auto decodeGetterOff = [&](uintptr_t fn) -> std::optional<uint32_t> {
                if (!img.isText(fn)) return std::nullopt;
                auto const [ins, cnt] = img.getInsns(fn, 2u);
                if (!ins || cnt != 2u || ins[1] != kInsnRet) return std::nullopt;
                auto op = decLdrWUimm(ins[0]);
                if (!op) op = decLdrbUimm(ins[0]);
                if (!op || op->rt != 0u || op->rn != 0u || op->off < 0) return std::nullopt;
                return static_cast<uint32_t>(op->off);
            };
            auto decodeSetterOff = [&](uintptr_t fn) -> std::optional<uint32_t> {
                if (!img.isText(fn)) return std::nullopt;
                auto const [ins, cnt] = img.getInsns(fn, 2u);
                if (!ins || cnt != 2u || ins[1] != kInsnRet) return std::nullopt;
                auto op = decStrWUimm(ins[0]);
                if (!op) op = decStrbUimm(ins[0]);
                if (!op || op->rt != 1u || op->rn != 0u || op->off < 0) return std::nullopt;
                return static_cast<uint32_t>(op->off);
            };
            auto isZeroGetterStub = [&](uintptr_t fn) -> bool {
                if (!img.isText(fn)) return false;
                auto const [ins, cnt] = img.getInsns(fn, 2u);
                if (!ins || cnt != 2u || ins[1] != kInsnRet) return false;
                return ins[0] == 0x2A1F03E0u || ins[0] == 0x52800000u;
            };
            auto isNoopSetterStub = [&](uintptr_t fn) -> bool {
                if (!img.isText(fn)) return false;
                auto const [ins, cnt] = img.getInsns(fn, 1u);
                return ins && cnt == 1u && ins[0] == kInsnRet;
            };
            auto matchesSerializationPair = [&](size_t slot, bool requireDistinctOffsets) -> bool {
                if (slot + 1u >= stSlots.size() || slot + 1u >= mpSlots.size()) return false;
                auto const stGet = decodeGetterOff(stSlots[slot]);
                auto const stSet = decodeSetterOff(stSlots[slot + 1u]);
                if (!stGet || !stSet || *stGet != *stSet) return false;
                auto const mpGet = decodeGetterOff(mpSlots[slot]);
                auto const mpSet = decodeSetterOff(mpSlots[slot + 1u]);
                if (mpGet && mpSet && *mpGet == *mpSet) {
                    return !requireDistinctOffsets || (*stGet != *mpGet);
                }
                return isZeroGetterStub(mpSlots[slot]) && isNoopSetterStub(mpSlots[slot + 1u]);
            };

            int serModeSlot = -1;
            if (out.packetWriteWithModeSlot >= 0 && static_cast<size_t>(out.packetWriteWithModeSlot) < stSlots.size()) {
                uintptr_t const writeModeFn = stSlots[static_cast<size_t>(out.packetWriteWithModeSlot)];
                if (img.isText(writeModeFn)) {
                    auto const [sz, fins, cnt] = img.getFuncInsns(writeModeFn, 40u);
                    (void)sz;
                    size_t const scanN = fins ? std::min<size_t>(40u, cnt) : 0u;
                    for (size_t j = 0; j + 1u < scanN && serModeSlot < 0; ++j) {
                        auto const dl = decLdrXUimm(fins[j]);
                        if (!dl || dl->off < 32 || (dl->off % 8) != 0) continue;
                        size_t const kEnd = std::min(scanN, j + 5u);
                        for (size_t k = j + 1u; k < kEnd; ++k) {
                            if (fins[k] == kInsnRet) break;
                            if (auto const br = decBrBlr(fins[k])) {
                                if (br->isBlr && br->rn == dl->rt) {
                                    size_t const cand = static_cast<size_t>(dl->off / 8);
                                    if (matchesSerializationPair(cand, false)) {
                                        serModeSlot = static_cast<int>(cand);
                                    }
                                }
                                break;
                            }
                            if (auto const clob = decLdrXUimm(fins[k]); clob && clob->rt == dl->rt) {
                                break;
                            }
                        }
                    }
                }
            }
            if (serModeSlot < 0) {
                size_t const commonLimit = std::min(stSlots.size(), mpSlots.size());
                for (size_t idx = 4u; idx + 1u < commonLimit; ++idx) {
                    if (matchesSerializationPair(idx, true)) {
                        serModeSlot = static_cast<int>(idx);
                        break;
                    }
                }
            }
            if (serModeSlot >= 0) {
                out.packetGetSerializationModeSlot = serModeSlot;
                out.packetSetSerializationModeSlot = serModeSlot + 1;
            } else {
                out.notes.push_back("Packet::getSerializationMode / setSerializationMode slot not found");
            }

            auto decodeReadWrapperImplSlot = [&](uintptr_t fn) -> int {
                if (!img.isText(fn)) return -1;
                auto const [sz, fins, cnt] = img.getFuncInsns(fn, 24u);
                (void)sz;
                if (!fins) return -1;
                bool savesX8 = false;
                for (size_t j = 0; j < std::min<size_t>(16u, cnt); ++j) {
                    auto const mv = decMovXReg(fins[j]);
                    if (mv && mv->src == 8) {
                        savesX8 = true;
                        break;
                    }
                }
                if (!savesX8) return -1;
                size_t const scanN = std::min<size_t>(20u, cnt);
                for (size_t j = 0; j + 1u < scanN; ++j) {
                    auto const dl = decLdrXUimm(fins[j]);
                    if (!dl || dl->off < 0x50 || (dl->off % 8) != 0) continue;
                    size_t const kEnd = std::min(cnt, j + 5u);
                    for (size_t k = j + 1u; k < kEnd; ++k) {
                        auto const br = decBrBlr(fins[k]);
                        if (br && br->isBlr && br->rn == dl->rt) {
                            return dl->off / 8;
                        }
                    }
                }
                return -1;
            };

            auto isVtableTailCallToSlot = [&](uintptr_t fn, int targetSlot) -> bool {
                if (!img.isText(fn) || targetSlot < 0) return false;
                auto const [sz, fins, cnt] = img.getFuncInsns(fn, 8u);
                if (!fins || sz > 0x20u || cnt < 3u) return false;
                for (size_t j = 0; j + 2u < cnt; ++j) {
                    auto const l0 = decLdrXUimm(fins[j]);
                    auto const l1 = decLdrXUimm(fins[j + 1u]);
                    auto const br = decBrBlr(fins[j + 2u]);
                    if (l0 && l0->rn == 0 && l0->off == 0 && l1 && l1->rn == l0->rt && l1->off == targetSlot * 8 && br
                        && !br->isBlr && br->rn == l1->rt) {
                        return true;
                    }
                }
                return false;
            };

            std::vector<std::pair<int, int>> readPairs;
            size_t const maxReadIdx = std::min<size_t>(14u, std::min(stSlots.size(), mpSlots.size()));
            for (size_t idx = 5u; idx < maxReadIdx; ++idx) {
                int const iIdx = static_cast<int>(idx);
                if (iIdx == out.packetWriteWithModeSlot || iIdx == out.packetWriteWithCtxSlot
                    || iIdx == out.packetWriteSlot) {
                    continue;
                }
                int const  stImpl        = decodeReadWrapperImplSlot(stSlots[idx]);
                bool const sharedWrapper = (stSlots[idx] == mpSlots[idx]);
                int const  mpImpl        = sharedWrapper ? stImpl : decodeReadWrapperImplSlot(mpSlots[idx]);
                int const  implSlot      = (stImpl >= 0) ? stImpl : mpImpl;
                if (implSlot < 0 || static_cast<size_t>(implSlot) >= stSlots.size()
                    || static_cast<size_t>(implSlot) >= mpSlots.size()) {
                    continue;
                }
                bool const matched = (stImpl == mpImpl)
                                  || (stImpl >= 0 && mpImpl < 0 && isVtableTailCallToSlot(mpSlots[idx], iIdx + 1))
                                  || (mpImpl >= 0 && stImpl < 0 && isVtableTailCallToSlot(stSlots[idx], iIdx + 1));
                if (matched && stSlots[static_cast<size_t>(implSlot)] != mpSlots[static_cast<size_t>(implSlot)]
                    && img.isText(stSlots[static_cast<size_t>(implSlot)])
                    && img.isText(mpSlots[static_cast<size_t>(implSlot)])) {
                    readPairs.emplace_back(iIdx, implSlot);
                }
            }
            if (readPairs.size() >= 2u) {
                out.packetReadWithCtxSlot     = readPairs[0].first;
                out.packetReadWithCtxImplSlot = readPairs[0].second;
                out.packetReadSlot            = readPairs[1].first;
                out.packetReadImplSlot        = readPairs[1].second;
            } else if (readPairs.size() == 1u) {
                out.packetReadSlot     = readPairs[0].first;
                out.packetReadImplSlot = readPairs[0].second;
                out.notes.push_back("Packet::read: only 1 wrapper pair found");
            } else {
                addErr("Packet::read / _read slot pair not found");
            }
        } else {
            addErr("Packet vtable layout: reference Packet RTTI missing");
        }
    }

    // C3) MinecraftPackets::createPacket (common caller of __shared_ptr_emplace<*Packet> ctors)
    {
        std::unordered_map<uintptr_t, int> callerVotes;
        for (auto const& helperSet : emplaceHelperSets) {
            std::set<uintptr_t> parents;
            for (uintptr_t hf : helperSet) {
                auto it = branchCallerMap.find(hf);
                if (it == branchCallerMap.end()) continue;
                for (auto const& hit : it->second) {
                    parents.insert(img.funcBounds(hit.pc).first);
                }
            }
            for (uintptr_t pf : parents) {
                callerVotes[pf] += 1;
            }
        }
        uintptr_t bestCp    = 0;
        int       bestVotes = 0;
        for (auto const& [pf, votes] : callerVotes) {
            if (votes > bestVotes || (votes == bestVotes && (bestCp == 0 || pf < bestCp))) {
                bestVotes = votes;
                bestCp    = pf;
            }
        }
        if (bestCp != 0 && bestVotes >= 3) {
            out.mcPacketsCreatePacketVa = bestCp;
        } else {
            addErr("MinecraftPackets::createPacket: insufficient ctor caller consensus");
        }

        // Probe Packet::mHandler offset via __shared_ptr_emplace helpers in createPacket
        {
            int32_t foundHandlerOff = -1;
            auto    probeEmplaceSet = [&](std::set<uintptr_t> const& helperFns, uintptr_t emplaceVt) -> int32_t {
                uintptr_t const empPage = emplaceVt & ~uintptr_t{0xFFFu};
                uint32_t const  empOff  = static_cast<uint32_t>(emplaceVt & 0xFFFu);
                for (uintptr_t hf : helperFns) {
                    auto const [sz, fins, cnt] = img.getFuncInsns(hf, 96u);
                    (void)sz;
                    if (!fins || cnt < 6u) continue;
                    int32_t pktCtrlOff = -1;
                    for (size_t j = 0; j < cnt; ++j) {
                        if (auto const add = decAddXUimm(fins[j]);
                            add && add->rn == 0 && add->imm >= 0x10 && add->imm <= 0x28 && (add->imm % 8) == 0) {
                            pktCtrlOff = add->imm;
                            break;
                        }
                        if (auto const sp = decStrXPreIndex(fins[j]);
                            sp && sp->off >= 0x10 && sp->off <= 0x28 && (sp->off % 8) == 0) {
                            pktCtrlOff = sp->off;
                            break;
                        }
                    }
                    if (pktCtrlOff < 0) continue;
                    for (size_t j = 0; j < cnt; ++j) {
                        auto const ad = decAdrp(fins[j], hf + j * 4u);
                        if (!ad) continue;
                        for (size_t k = j + 1u; k < std::min(cnt, j + 4u); ++k) {
                            auto const add = decAddXUimm(fins[k]);
                            if (!add || add->rn != ad->rd) continue;
                            uintptr_t const targetVa = ad->page + static_cast<uintptr_t>(add->imm);
                            if (targetVa == emplaceVt
                                || (ad->page == empPage && static_cast<uint32_t>(add->imm) == empOff)) {
                                continue;
                            }
                            if (img.isRodata(targetVa)) continue;
                            for (size_t m = k + 1u; m < std::min(cnt, k + 8u); ++m) {
                                if (auto const ds = decStrXUimm(fins[m]);
                                    ds && ds->rt == add->rd && ds->off > pktCtrlOff && ds->off <= pktCtrlOff + 0x40) {
                                    return ds->off - pktCtrlOff;
                                }
                                if (auto const dp = decStpXSigned(fins[m])) {
                                    int32_t storeOff = -1;
                                    if (dp->rt1 == add->rd) storeOff = dp->off;
                                    else if (dp->rt2 == add->rd) storeOff = dp->off + 8;
                                    if (storeOff > pktCtrlOff && storeOff <= pktCtrlOff + 0x40) {
                                        return storeOff - pktCtrlOff;
                                    }
                                }
                            }
                        }
                    }
                }
                return -1;
            };

            for (size_t ei = 0; ei < emplaceHelperSets.size() && ei < emplaceVts.size() && foundHandlerOff < 0; ++ei) {
                foundHandlerOff = probeEmplaceSet(emplaceHelperSets[ei], emplaceVts[ei]);
            }
            if (foundHandlerOff >= 0) {
                out.packetHandlerOff = foundHandlerOff;
            } else {
                addErr("Packet::mHandler offset not found in emplace helpers");
            }
        }
    }

    // C4) PacketHandlerDispatcherInstance<T>::handle -> NetEventCallback::handle slots + CNH RVAs
    uintptr_t cnhHandleAddItemActorVa = 0;
    {
        auto decodeDispatcher = [&](uintptr_t fnH) -> int {
            if (!img.isText(fnH) || img.isPltStub(fnH)) return -1;
            auto const [sz, fins, cnt] = img.getFuncInsns(fnH, 32u);
            (void)sz;
            if (!fins) return -1;
            for (size_t j = 0; j < cnt; ++j) {
                if (fins[j] == kInsnRet) break;
                auto const dl = decLdrXUimm(fins[j]);
                if (!dl || dl->off <= 0 || (dl->off % 8) != 0) continue;
                int const    slot = dl->off / 8;
                if (static_cast<size_t>(slot) >= cnhSlots.size() || slot >= out.necSlotCount
                    || !img.isText(cnhSlots[static_cast<size_t>(slot)]))
                    continue;
                size_t const kEnd = std::min(cnt, j + 5u);
                for (size_t k = j + 1u; k < kEnd; ++k) {
                    if (fins[k] == kInsnRet) break;
                    auto const br = decBrBlr(fins[k]);
                    if (br) {
                        if (br->rn == dl->rt && (!br->isBlr || slot >= 20)) return slot;
                        break;
                    }
                }
            }
            return -1;
        };
        // A common dispatcher entry must forward to distinct packet-specific callbacks.
        auto const& moveDispatcher = getSlots("Dispatcher_MovePlayerPacket");
        auto const& timeDispatcher = getSlots("Dispatcher_SetTimePacket");
        for (size_t i = 0; i < std::min(moveDispatcher.size(), timeDispatcher.size()); ++i) {
            int const m = decodeDispatcher(moveDispatcher[i]);
            int const t = decodeDispatcher(timeDispatcher[i]);
            if (m < 0 || t < 0 || m == t) continue;
            if (out.dispatcherHandleSlot >= 0) {
                out.dispatcherHandleSlot = -1;
                break;
            }
            out.dispatcherHandleSlot = static_cast<int>(i);
        }
        auto resolveDispatcherNecSlot = [&](char const* dispKey, int& outSlot, uintptr_t* outCnhVa, bool required) {
            auto const& dsl     = getSlots(dispKey);
            auto const  idx     = static_cast<size_t>(out.dispatcherHandleSlot);
            int const   necSlot = idx < dsl.size() ? decodeDispatcher(dsl[idx]) : -1;
            if (necSlot >= 0) {
                outSlot = necSlot;
                if (outCnhVa && static_cast<size_t>(necSlot) < cnhSlots.size()) {
                    *outCnhVa = cnhSlots[static_cast<size_t>(necSlot)];
                }
            } else if (required) {
                addErr(std::string(dispKey) + ": could not decode NetEventCallback slot");
            }
        };

        resolveDispatcherNecSlot(
            "Dispatcher_MovePlayerPacket",
            out.necMovePlayerSlot,
            &out.cnhHandleMovePlayerVa,
            true
        );
        resolveDispatcherNecSlot("Dispatcher_StartGamePacket", out.necStartGameSlot, &out.cnhHandleStartGameVa, true);
        resolveDispatcherNecSlot(
            "Dispatcher_LevelChunkPacket",
            out.necLevelChunkSlot,
            &out.cnhHandleLevelChunkVa,
            true
        );
        resolveDispatcherNecSlot("Dispatcher_SetTimePacket", out.necSetTimeSlot, &out.cnhHandleSetTimeVa, true);
        int       armorSlot = -1, equipmentSlot = -1;
        uintptr_t armorHandler = 0, equipmentHandler = 0;
        resolveDispatcherNecSlot("Dispatcher_MobArmorEquipmentPacket", armorSlot, &armorHandler, false);
        resolveDispatcherNecSlot("Dispatcher_MobEquipmentPacket", equipmentSlot, &equipmentHandler, false);
        resolveEquipment(img, out, acSlots, armorHandler, equipmentHandler);

        // Level::setTime(int): the SetTime handler loads packet+0x2c between two Level calls.
        // On 1.26.60.4 the getter blr (slot N) sits a few instructions before the load and the
        // setter blr (slot N+1) after it, so the adjacent-after-load pair never forms. Keep the
        // after-the-load path, and also accept a blr of slot N just before the load against a
        // blr of slot N+1 after it. Validated against the Level slot count.
        if (out.cnhHandleSetTimeVa != 0 && out.levelSlotCount > 0) {
            auto const [sz, fins, cnt] = img.getFuncInsns(out.cnhHandleSetTimeVa, 96u);
            (void)sz;
            auto levelSlotOfBlr = [&](size_t k) -> int {
                auto const br = decBrBlr(fins[k]);
                if (!br || !br->isBlr) return -1;
                size_t const jMin = (k > 5u) ? (k - 5u) : 0u;
                for (size_t m = k; m-- > jMin;) {
                    auto const dl = decLdrXUimm(fins[m]);
                    if (!dl || dl->rt != br->rn) continue;
                    if (dl->off <= 0 || (dl->off % 8) != 0) return -1;
                    int const slot = dl->off / 8;
                    if (slot < out.levelSlotCount && static_cast<size_t>(slot) < lvSlots.size()
                        && img.isText(lvSlots[static_cast<size_t>(slot)])) {
                        return slot;
                    }
                    return -1;
                }
                return -1;
            };
            int setSlot = -1;
            for (size_t j = 0; j < cnt && setSlot < 0; ++j) {
                auto const lw = decLdrWUimm(fins[j]);
                if (!lw || lw->off != 0x2c) continue;
                int beforeSlot = -1;
                if (j > 0u) {
                    size_t const bMin = (j > 6u) ? (j - 6u) : 0u;
                    for (size_t k = j; k-- > bMin;) {
                        int const slot = levelSlotOfBlr(k);
                        if (slot >= 0) {
                            beforeSlot = slot;
                            break;
                        }
                    }
                }
                int32_t prevOff = -1;
                for (size_t k = j + 1u; k < cnt && setSlot < 0; ++k) {
                    auto const br = decBrBlr(fins[k]);
                    if (!br || !br->isBlr) continue;
                    size_t const jMin = (k > 5u) ? (k - 5u) : (j + 1u);
                    int32_t      off  = -1;
                    for (size_t m = k; m-- > jMin;) {
                        auto const dl = decLdrXUimm(fins[m]);
                        if (!dl || dl->rt != br->rn) continue;
                        if (dl->off > 0 && (dl->off % 8) == 0) off = dl->off;
                        break;
                    }
                    if (off > 0 && prevOff > 0 && off == prevOff + 8) {
                        int const slot = off / 8;
                        if (slot < out.levelSlotCount && static_cast<size_t>(slot) < lvSlots.size()
                            && img.isText(lvSlots[static_cast<size_t>(slot)])) {
                            setSlot = slot;
                        }
                    }
                    if (setSlot < 0 && beforeSlot >= 0) {
                        int const slot = levelSlotOfBlr(k);
                        if (slot == beforeSlot + 1) setSlot = slot;
                    }
                    prevOff = off;
                }
            }
            if (setSlot >= 0) {
                out.levelSetTimeSlot = setSlot;
                out.levelSetTimeVa   = lvSlots[static_cast<size_t>(setSlot)];
            } else {
                addErr(
                    "Level::setTime: no get+8 Level slot pair follows the packet+0x2c load in handle(SetTimePacket)"
                );
            }
        }

        // Level time-manager offset. setTime calls the getter through a ClientLevel vtable slot:
        // `ldr xN,[xM,#slot*8]; blr xN`, and that slot's function is `ldr x0,[x0,#imm]; ret`. The
        // slot index is the load immediate divided by 8. The getter is shared, so the vtable that
        // owns the slot is the one whose function has that shape. setTime calls through the pointer
        // without a null check, so the runtime probes this offset first. Optional, and a miss stays
        // -1 rather than being reported as resolved.
        if (out.levelSetTimeVa != 0 && out.clientLevelSlotCount > 0) {
            auto const [sz, fins, cnt] = img.getFuncInsns(out.levelSetTimeVa, 256u);
            (void)sz;
            std::vector<int> slots;
            for (size_t j = 1u; j < cnt; ++j) {
                auto const br = decBrBlr(fins[j]);
                if (!br || !br->isBlr) continue;
                size_t const jMin = (j > 4u) ? (j - 4u) : 0u;
                for (size_t m = j; m-- > jMin;) {
                    auto const ld = decLdrXUimm(fins[m]);
                    if (!ld || ld->rt != br->rn) continue;
                    if (ld->off > 0 && (ld->off % 8) == 0) slots.push_back(ld->off / 8);
                    break;
                }
            }
            std::vector<int32_t> offs;
            for (int const slot : slots) {
                if (slot < 0 || slot >= out.clientLevelSlotCount || static_cast<size_t>(slot) >= clvSlots.size()) {
                    continue;
                }
                uintptr_t const fn = clvSlots[static_cast<size_t>(slot)];
                if (!img.isText(fn)) continue;
                auto const [gins, gcnt] = img.getInsns(fn, 2u);
                auto const off          = arm64decode::timeManagerLoad(gins, gcnt);
                if (off && *off >= 0x100) offs.push_back(*off);
            }
            std::sort(offs.begin(), offs.end());
            offs.erase(std::unique(offs.begin(), offs.end()), offs.end());
            if (offs.size() == 1u) {
                out.levelTimeManagerOff = offs[0];
            } else {
                out.notes.push_back(
                    "Level time manager: expected 1 getter among setTime's ClientLevel blr slots, got "
                    + std::to_string(offs.size())
                );
            }
        }

        // Daylight / WorldClock stop chain. Optional: misses add notes, never fail resolution.
        // 1) TickTimeManagerClient getter slots return StackRefResult<WorldClockRegistry> via x8:
        //    `ldr xCtrl, [x0, #ctrlOff]` -> `ldp xA, xB, [xCtrl, #8]` and
        //    `ldr xReg, [xSelf, #regOff]` -> `str xReg, [xRet, #0x10]`.
        // 2) WorldClockRegistry::getClock (called by WorldClockRegistry::getTime from Level::getTime)
        //    loads the sorted keys vector pair at `ldp [xSelf, #keysOff]` and the values vector pair
        //    at `ldp [xSelf, #valuesOff]`.
        // 3) WorldClockRegistryClient::tick (slot 2) iterates `[xSelf, #valuesOff]` and calls
        //    `WorldClock::tick(clock*)`, whose entry checks `ldrb wR, [x0, #stoppedFlagOff]; tb(n)z`.
        //    WorldClock::setStopped(bool) is uniquely located in the local WorldClock TU window by
        //    its `ldrb [x0, #flag]; and w?, w1, #1; cmp; b.eq; ...; strb [x?, #flag]` prologue.
        {
            auto const note = [&](std::string why) { out.notes.push_back("WorldClock chain: " + std::move(why)); };

            // Step 1: TickTimeManagerClient clock control & registry pointer offsets
            auto const& ttmSlots = getSlots("TickTimeManagerClient");
            if (!ttmSlots.empty()) {
                std::vector<std::pair<int32_t, int32_t>> pairs;
                for (uintptr_t const fn : ttmSlots) {
                    if (!img.isText(fn)) continue;
                    auto const [sz, ins, cnt] = img.getFuncInsns(fn, 32u);
                    (void)sz;
                    if (ins == nullptr || cnt < 16u) continue;
                    uint8_t selfReg = 0;
                    uint8_t retReg  = 8;
                    int32_t ctrlOff = -1;
                    uint8_t ctrlReg = 31;
                    int32_t regOff  = -1;
                    for (size_t j = 0; j < cnt; ++j) {
                        if (auto const mv = decMovXReg(ins[j]); mv) {
                            if (mv->src == 0) selfReg = mv->dst;
                            if (mv->src == 8) retReg = mv->dst;
                        }
                        if (ctrlOff < 0) {
                            if (auto const ld = decLdrXUimm(ins[j]); ld && ld->rn == 0 && ld->off > 0) {
                                bool hasCtrlLdp = false;
                                for (size_t k = j + 1u; k < std::min(cnt, j + 5u); ++k) {
                                    if (auto const lp = decLdpXSigned(ins[k]); lp && lp->rn == ld->rt && lp->off == 8) {
                                        hasCtrlLdp = true;
                                        break;
                                    }
                                }
                                if (hasCtrlLdp) {
                                    ctrlOff = ld->off;
                                    ctrlReg = ld->rt;
                                }
                            }
                        } else if (regOff < 0) {
                            if (auto const ld = decLdrXUimm(ins[j]);
                                ld && (ld->rn == selfReg || ld->rn == 0) && ld->off == ctrlOff + 8) {
                                for (size_t k = j + 1u; k < std::min(cnt, j + 4u); ++k) {
                                    if (auto const st = decStrXUimm(ins[k]);
                                        st && st->rt == ld->rt && st->rn == retReg && st->off == 0x10) {
                                        regOff = ld->off;
                                        break;
                                    }
                                }
                            }
                        }
                        if (ins[j] == kInsnRet && j > 2u) break;
                    }
                    (void)ctrlReg;
                    if (ctrlOff > 0 && regOff > 0) pairs.emplace_back(ctrlOff, regOff);
                }
                std::sort(pairs.begin(), pairs.end());
                pairs.erase(std::unique(pairs.begin(), pairs.end()), pairs.end());
                if (pairs.size() == 1u) {
                    out.tickTimeManagerClockCtrlOff     = pairs[0].first;
                    out.tickTimeManagerClockRegistryOff = pairs[0].second;
                } else {
                    note("expected 1 TickTimeManagerClient (ctrl,reg) pair, got " + std::to_string(pairs.size()));
                }
            }

            // Step 2: WorldClockRegistry keys & values vector offsets from Level::getTime -> WCR::getClock
            if (out.levelSetTimeSlot > 0 && static_cast<size_t>(out.levelSetTimeSlot - 1) < lvSlots.size()) {
                uintptr_t const getTimeVa     = lvSlots[static_cast<size_t>(out.levelSetTimeSlot - 1)];
                uintptr_t       wcrGetTimeVa  = 0;
                uintptr_t       wcrGetClockVa = 0;
                if (img.isText(getTimeVa)) {
                    auto const [sz, fins, cnt] = img.getFuncInsns(getTimeVa, 256u);
                    (void)sz;
                    for (size_t j = 0; j < cnt; ++j) {
                        auto const ld = decLdrXUimm(fins[j]);
                        if (!ld || ld->rt != 0 || ld->rn != 31 || ld->off != 0x10) continue;
                        for (size_t k = j + 1u; k < std::min(cnt, j + 8u); ++k) {
                            auto const call = decBBl(fins[k], getTimeVa + k * 4u);
                            if (call && call->isBl && img.isText(call->target)) {
                                wcrGetTimeVa = call->target;
                                break;
                            }
                        }
                        if (wcrGetTimeVa != 0) break;
                    }
                }
                if (wcrGetTimeVa != 0) {
                    auto const [sz, gins, cnt] = img.getFuncInsns(wcrGetTimeVa, 32u);
                    (void)sz;
                    for (size_t j = 0; j < cnt; ++j) {
                        auto const call = decBBl(gins[j], wcrGetTimeVa + j * 4u);
                        if (call && call->isBl && img.isText(call->target)) {
                            wcrGetClockVa = call->target;
                            break;
                        }
                    }
                }
                if (wcrGetClockVa != 0) {
                    auto const [sz, cins, cnt] = img.getFuncInsns(wcrGetClockVa, 128u);
                    (void)sz;
                    uint8_t              selfReg = 0;
                    std::vector<int32_t> ldpOffs;
                    for (size_t j = 0; j < cnt; ++j) {
                        if (auto const mv = decMovXReg(cins[j]); mv && mv->src == 0) selfReg = mv->dst;
                        if (auto const lp = decLdpXSigned(cins[j]);
                            lp && lp->rn == selfReg && lp->off >= 0 && lp->off < 0x100) {
                            if (ldpOffs.empty() || ldpOffs.back() != lp->off) ldpOffs.push_back(lp->off);
                        }
                        if (cins[j] == kInsnRet && j > 4u) break;
                    }
                    if (ldpOffs.size() >= 2u && ldpOffs[0] < ldpOffs[1]) {
                        out.worldClockRegistryKeysOff   = ldpOffs[0];
                        out.worldClockRegistryValuesOff = ldpOffs[1];
                    } else {
                        note("WCR::getClock did not yield 2 ordered ldp offsets");
                    }
                } else {
                    note("could not locate WorldClockRegistry::getClock from Level::getTime");
                }
            }

            // Step 3: WorldClock::tick (via WorldClockRegistryClient slot 2) -> stoppedFlagOff & setStoppedVa
            auto const& wcrcSlots = getSlots("WorldClockRegistryClient");
            if (wcrcSlots.size() > 2u && img.isText(wcrcSlots[2])) {
                uintptr_t const wcrcTickVa = wcrcSlots[2];
                auto const [sz, tins, cnt] = img.getFuncInsns(wcrcTickVa, 32u);
                (void)sz;
                uint8_t   selfReg    = 0;
                uint8_t   iterReg    = 31;
                uintptr_t wcTickVa   = 0;
                int32_t   tickValOff = -1;
                for (size_t j = 0; j < cnt; ++j) {
                    if (auto const mv = decMovXReg(tins[j]); mv && mv->src == 0) selfReg = mv->dst;
                    if (auto const lp = decLdpXSigned(tins[j]);
                        lp && lp->rn == selfReg && lp->off > 0 && lp->off < 0x100) {
                        tickValOff = lp->off;
                        iterReg    = lp->rt1;
                    }
                    if (iterReg != 31) {
                        if (auto const ld = decLdrXUimm(tins[j]);
                            ld && ld->rt == 0 && ld->rn == iterReg && ld->off == 8) {
                            for (size_t k = j + 1u; k < std::min(cnt, j + 3u); ++k) {
                                auto const call = decBBl(tins[k], wcrcTickVa + k * 4u);
                                if (call && call->isBl && img.isText(call->target)) {
                                    wcTickVa = call->target;
                                    break;
                                }
                            }
                            if (wcTickVa != 0) break;
                        }
                    }
                    if (tins[j] == kInsnRet && j > 2u) break;
                }
                if (out.worldClockRegistryValuesOff < 0 && tickValOff > 0) {
                    out.worldClockRegistryValuesOff = tickValOff;
                }

                if (wcTickVa != 0) {
                    auto const [wsz, wins, wcnt] = img.getFuncInsns(wcTickVa, 24u);
                    (void)wsz;
                    for (size_t j = 0; j + 1u < wcnt; ++j) {
                        auto const ldb = decLdrbUimm(wins[j]);
                        if (!ldb || ldb->rn != 0 || ldb->off <= 0 || ldb->off >= 0x100) continue;
                        uint32_t const next    = wins[j + 1u];
                        bool const     isTbz0  = (next & 0xFFF8001Fu) == (0x36000000u | ldb->rt);
                        bool const     isTbnz0 = (next & 0xFFF8001Fu) == (0x37000000u | ldb->rt);
                        if (isTbz0 || isTbnz0) {
                            out.worldClockStoppedFlagOff = ldb->off;
                            break;
                        }
                    }
                    if (out.worldClockStoppedFlagOff < 0) {
                        note("WorldClock::tick stopped-flag ldrb+tb(n)z not found");
                    } else {
                        uintptr_t const winStart =
                            (wcTickVa > img.textRange.start + 0x4000u) ? (wcTickVa - 0x4000u) : img.textRange.start;
                        uintptr_t const        winEnd = std::min(img.textRange.end, wcTickVa + 0x2000u);
                        std::vector<uintptr_t> setStoppedHits;
                        if (winStart < winEnd) {
                            auto const*  words = reinterpret_cast<uint32_t const*>(winStart);
                            size_t const n     = static_cast<size_t>((winEnd - winStart) / 4u);
                            for (size_t k = 0; k + 16u < n; ++k) {
                                auto const ldb = decLdrbUimm(words[k]);
                                if (!ldb || ldb->rn != 0 || ldb->off != out.worldClockStoppedFlagOff) continue;
                                // and wR2, w1, #1
                                if ((words[k + 1u] & 0xFFFFFFE0u) != 0x12000020u) continue;
                                uint8_t const r1 = ldb->rt;
                                uint8_t const r2 = static_cast<uint8_t>(words[k + 1u] & 0x1Fu);
                                // cmp wR1, wR2 (or cmp wR2, wR1)
                                uint32_t const w2 = words[k + 2u];
                                if ((w2 & 0xFFE0FC1Fu) != 0x6B00001Fu) continue;
                                uint8_t const cmpRn = static_cast<uint8_t>((w2 >> 5) & 0x1Fu);
                                uint8_t const cmpRm = static_cast<uint8_t>((w2 >> 16) & 0x1Fu);
                                if (!((cmpRn == r1 && cmpRm == r2) || (cmpRn == r2 && cmpRm == r1))) continue;
                                // b.eq <ret>
                                if ((words[k + 3u] & 0xFF00001Fu) != 0x54000000u) continue;
                                // strb wR2, [x?, #stoppedFlagOff] within next 12 instructions
                                bool hasStore = false;
                                for (size_t m = 4u; m < 16u; ++m) {
                                    auto const stb = decStrbUimm(words[k + m]);
                                    if (stb && stb->rt == r2 && stb->off == out.worldClockStoppedFlagOff) {
                                        hasStore = true;
                                        break;
                                    }
                                }
                                if (hasStore) setStoppedHits.push_back(winStart + k * 4u);
                            }
                        }
                        if (setStoppedHits.size() == 1u) {
                            out.worldClockSetStoppedVa = setStoppedHits[0];
                        } else {
                            note(
                                "WorldClock::setStopped expected 1 hit in TU window, got "
                                + std::to_string(setStoppedHits.size())
                            );
                        }
                    }
                } else {
                    note("WorldClockRegistryClient::tick call to WorldClock::tick not found");
                }
            }
        }
        resolveDispatcherNecSlot("Dispatcher_AddActorPacket", out.necAddActorSlot, &out.cnhHandleAddActorVa, true);
        resolveDispatcherNecSlot("Dispatcher_AddPlayerPacket", out.necAddPlayerSlot, &out.cnhHandleAddPlayerVa, true);
        int necAddItemActorSlot = -1;
        resolveDispatcherNecSlot("Dispatcher_AddItemActorPacket", necAddItemActorSlot, &cnhHandleAddItemActorVa, false);
        (void)necAddItemActorSlot;
        resolveDispatcherNecSlot("Dispatcher_PlayerAuthInputPacket", out.necPlayerAuthInputSlot, nullptr, false);
    }

    // B3b) Extract Actor::setPos / Actor::setRot / getPosPrev / getPosDelta from CNH::handle(MovePlayerPacket)
    if (out.cnhHandleMovePlayerVa != 0 && out.actorStateVectorOff >= 0 && out.actorRotationOff >= 0
        && !acSlots.empty()) {
        uintptr_t acMin = UINTPTR_MAX;
        uintptr_t acMax = 0;
        for (uintptr_t fn : acSlots) {
            if (img.isText(fn)) {
                if (fn < acMin) acMin = fn;
                if (fn > acMax) acMax = fn;
            }
        }
        if (acMin <= acMax) {
            uintptr_t const acLo         = (acMin > 0x60000u) ? (acMin - 0x60000u) : 0u;
            uintptr_t const acHi         = acMax + 0x60000u;
            auto const [mSz, mIns, mCnt] = img.getFuncInsns(out.cnhHandleMovePlayerVa, 400u);
            (void)mSz;
            std::vector<uintptr_t> seenBls;
            for (size_t j = 0; j < mCnt; ++j) {
                auto const br = decBBl(mIns[j], out.cnhHandleMovePlayerVa + j * 4u);
                if (br && br->isBl && br->target >= acLo && br->target <= acHi) {
                    if (std::find(seenBls.begin(), seenBls.end(), br->target) == seenBls.end()) {
                        seenBls.push_back(br->target);
                    }
                }
            }
            for (uintptr_t tgt : seenBls) {
                auto const [tsz, tins, tcnt] = img.getFuncInsns(tgt, 8u);
                if (!tins || tsz > 0x18u || tcnt < 2u) continue;
                auto const d0 = decLdrXUimm(tins[0]);
                if (d0 && d0->rn == 0 && d0->off == out.actorRotationOff && out.actorSetRotVa == 0) {
                    out.actorSetRotVa = tgt;
                } else if (d0 && d0->rn == 0 && d0->off == out.actorStateVectorOff && tcnt == 3u
                           && tins[2] == kInsnRet) {
                    auto const da = decAddXUimm(tins[1]);
                    if (da && da->imm == 0xC && out.actorGetPosPrevVa == 0) {
                        out.actorGetPosPrevVa = tgt;
                    } else if (da && da->imm == 0x18 && out.actorGetPosDeltaVa == 0) {
                        out.actorGetPosDeltaVa = tgt;
                    }
                } else if (tsz == 8u && tcnt >= 2u && out.actorSetPosVa == 0) {
                    auto const da = decAddXUimm(tins[0]);
                    auto const b2 = decBBl(tins[1], tgt + 4u);
                    if (da && da->rd == 0 && da->rn == 0 && da->imm == 8 && b2 && !b2->isBl) {
                        out.actorSetPosVa     = tgt;
                        out.actorSetPosImplVa = b2->target;
                    }
                }
            }
        }
    }

    // -------------------------------------------------------------------------
    // 7. World-Launch, Main-Menu & LevelListCache Anchors
    // -------------------------------------------------------------------------

    // W1) mscScreenModelOff. Resolve derived ticks with ScreenController below.
    {
        auto const allMsc     = img.resolveAllVtables("25MinecraftScreenController", &exactCache);
        int64_t    bestNegOff = 0;
        for (auto const& c : allMsc) {
            if (c.offToTop < 0 && c.slots.size() <= 4u && (-c.offToTop) >= 0x400) {
                int64_t const absOff = -c.offToTop;
                if (bestNegOff == 0 || absOff < bestNegOff) {
                    bestNegOff = absOff;
                }
            }
        }
        if (bestNegOff > 0) {
            out.mscScreenModelOff = static_cast<int32_t>(bestNegOff + 0x28);
        } else {
            addErr("MinecraftScreenController::mMinecraftScreenModel offset not found");
        }
    }

    auto const  wSubstrBatch    = img.findRodataCstrSubstrBatch({
        {"LibraryDeeplinkListener12_launchWorld", 32u },
        {"13MinecraftGame16_initOreUISystem",     128u},
    });
    auto const& launchWorldHits = wSubstrBatch[0];
    auto const& oreUiHits       = wSubstrBatch[1];

    // W2) MinecraftScreenModel::startLocalServerAsync & LevelSettings ctor/dtor
    {
        uintptr_t launchLamFn = 0;
        for (auto const& [va, ztsStr] : launchWorldHits) {
            (void)va;
            if (ztsStr.find("__func") == std::string::npos) continue;
            for (auto const& cand : img.resolvePrimaryVtable(ztsStr)) {
                if (cand.slots.size() > 6u && img.isText(cand.slots[6])) {
                    launchLamFn = cand.slots[6];
                    break;
                }
            }
            if (launchLamFn != 0) break;
        }
        if (launchLamFn != 0) {
            auto const [lSz, lIns, lCnt] = img.getFuncInsns(launchLamFn, 512u);
            (void)lSz;
            size_t splitIdx = lCnt;
            for (size_t j = 0; j < lCnt; ++j) {
                if (lIns[j] == 0x910003E2u) { // add x2, sp, #0 / mov x2, sp
                    splitIdx = j;
                    break;
                }
            }
            if (splitIdx < lCnt) {
                // Last BL before 0x910003E2 whose resolved target is a real function with funcSize >= 0x300
                for (size_t j = splitIdx; j-- > 0;) {
                    auto const br = decBBl(lIns[j], launchLamFn + j * 4u);
                    if (br && br->isBl) {
                        uintptr_t const tgt = img.resolveVeneer(br->target);
                        if (!img.isPltStub(tgt) && (img.ehStarts.empty() || img.funcBounds(tgt).first == tgt)
                            && img.funcSize(tgt) >= 0x300u) {
                            out.levelSettingsFromLevelDataCtorVa = tgt;
                            break;
                        }
                    }
                }
                if (out.levelSettingsFromLevelDataCtorVa != 0) {
                    auto const [cSz, cIns, cCnt] = img.getFuncInsns(out.levelSettingsFromLevelDataCtorVa, 32u);
                    (void)cSz;
                    for (size_t j = 0; j < cCnt; ++j) {
                        auto const br = decBBl(cIns[j], out.levelSettingsFromLevelDataCtorVa + j * 4u);
                        if (br && br->isBl) {
                            uintptr_t const tgt = img.resolveVeneer(br->target);
                            if (!img.isPltStub(tgt) && (img.ehStarts.empty() || img.funcBounds(tgt).first == tgt)
                                && img.funcSize(tgt) >= 0x150u) {
                                out.levelSettingsDefaultCtorVa = tgt;
                                break;
                            }
                        }
                    }
                }
                if (out.levelSettingsDefaultCtorVa == 0) {
                    addErr("LevelSettings::LevelSettings() default ctor not found");
                }

                // First BL after 0x910003E2 -> MinecraftScreenModel::startLocalServerAsync
                size_t slsIdx = lCnt;
                for (size_t j = splitIdx + 1u; j < lCnt; ++j) {
                    auto const br = decBBl(lIns[j], launchLamFn + j * 4u);
                    if (br && br->isBl) {
                        out.msmStartLocalServerAsyncVa = img.resolveVeneer(br->target);
                        slsIdx                         = j;
                        break;
                    }
                }
                if (out.msmStartLocalServerAsyncVa == 0) {
                    addErr("MinecraftScreenModel::startLocalServerAsync not found");
                }

                // Track stack offset passed in x3 before startLocalServerAsync, then find ~LevelSettings()
                if (slsIdx < lCnt) {
                    std::optional<std::pair<uint8_t, int32_t>> x3StackArg;
                    size_t const                               x3Start = (slsIdx > 12u) ? (slsIdx - 12u) : 0u;
                    for (size_t j = slsIdx; j-- > x3Start;) {
                        if (auto const add = decAddXUimm(lIns[j]);
                            add && add->rd == 3 && (add->rn == 31 || add->rn == 29)) {
                            x3StackArg = {add->rn, add->imm};
                            break;
                        }
                    }

                    uintptr_t firstBigDtor  = 0;
                    uintptr_t matchedX0Dtor = 0;
                    for (size_t j = slsIdx + 1u; j < lCnt; ++j) {
                        auto const br = decBBl(lIns[j], launchLamFn + j * 4u);
                        if (!br || !br->isBl) continue;
                        uintptr_t const tgt = img.resolveVeneer(br->target);
                        size_t const    fsz = img.funcSize(tgt);
                        if (fsz < 0x180u || fsz > 0x2000u) continue;
                        if (firstBigDtor == 0) firstBigDtor = tgt;
                        if (x3StackArg) {
                            size_t const kStart = (j > 6u) ? (j - 6u) : (slsIdx + 1u);
                            for (size_t k = j; k-- > kStart;) {
                                if (auto const add = decAddXUimm(lIns[k]); add && add->rd == 0
                                                                           && add->rn == x3StackArg->first
                                                                           && add->imm == x3StackArg->second) {
                                    matchedX0Dtor = tgt;
                                    break;
                                }
                            }
                            if (matchedX0Dtor != 0) break;
                        } else {
                            break;
                        }
                    }
                    out.levelSettingsDtorVa = (matchedX0Dtor != 0) ? matchedX0Dtor : firstBigDtor;
                    if (out.levelSettingsDtorVa == 0) {
                        addErr("LevelSettings::~LevelSettings() dtor not found");
                    }
                }
            } else {
                addErr("LibraryDeeplinkListener::_launchWorld lambda: 0x910003E2 anchor not found");
            }
        } else {
            addErr("LibraryDeeplinkListener::_launchWorld lambda not found");
        }
    }

    // W3) IGameServerStartup secondary vtable on MinecraftGame
    {
        auto const mgZtis   = img.findZtisExact("14IMinecraftGame", &exactCache);
        auto const igssZtis = img.findZtisExact("18IGameServerStartup", &exactCache);
        int64_t    igssOff  = -1;
        for (uintptr_t mgZti : mgZtis) {
            if (mgZti + 0x18u > img.relroRange.end) continue;
            uint32_t const baseCount = img.readRelroU32(mgZti + 0x14u);
            if (baseCount == 0 || baseCount > 64u) continue;
            if (mgZti + 0x18u + static_cast<uintptr_t>(baseCount) * 16u > img.relroRange.end) continue;
            for (uint32_t i = 0; i < baseCount; ++i) {
                uintptr_t const baseZti  = static_cast<uintptr_t>(img.readRelroU64(mgZti + 0x18u + i * 16u));
                int64_t const   offFlags = img.readRelroI64(mgZti + 0x20u + i * 16u);
                for (uintptr_t gZti : igssZtis) {
                    if (baseZti == gZti) {
                        igssOff = offFlags >> 8;
                        break;
                    }
                }
                if (igssOff >= 0) break;
            }
            if (igssOff >= 0) break;
        }
        if (igssOff >= 0) {
            auto const allMg = img.resolveAllVtables("13MinecraftGame", &exactCache);
            for (auto const& c : allMg) {
                if (c.offToTop == -igssOff && c.slots.size() >= 5u) {
                    out.mgGameServerStartupOff           = static_cast<int32_t>(igssOff);
                    out.vtableMinecraftGameServerStartup = c.vtable;
                    out.igssCanStartLocalServerVa        = c.slots[2];
                    out.igssStartLocalServerAsyncVa      = c.slots[3];
                    out.igssIsInServerVa                 = c.slots[4];
                    break;
                }
            }
            if (out.vtableMinecraftGameServerStartup == 0) {
                addErr("MinecraftGame: IGameServerStartup secondary vtable not found");
            }
        } else {
            addErr("IMinecraftGame -> IGameServerStartup base offset not found");
        }
    }

    // W4) MinecraftGame::getLevelListCache, getServerInstance, isInServer
    {
        auto decodeMgLambdaVcallSlot = [&](uintptr_t fn) -> int {
            auto const [ins4, cnt4] = img.getInsns(fn, 4u);
            if (cnt4 != 4u) return -1;
            auto const d0 = decLdrXUimm(ins4[0]);
            auto const d1 = decLdrXUimm(ins4[1]);
            auto const d2 = decLdrXUimm(ins4[2]);
            auto const b3 = decBrBlr(ins4[3]);
            if (d0 && d0->rn == 0 && d0->rt == 0 && d0->off == 8 && d1 && d1->rn == 0 && d1->off == 0 && d2
                && d2->rn == d1->rt && (d2->off % 8) == 0 && b3 && !b3->isBlr && b3->rn == d2->rt) {
                return d2->off / 8;
            }
            return -1;
        };

        auto decodeTwoInsnGetterOff = [&](uintptr_t fn) -> int32_t {
            auto const [ins2, cnt2] = img.getInsns(fn, 2u);
            if (cnt2 == 2u && ins2[1] == kInsnRet) {
                auto const d0 = decLdrXUimm(ins2[0]);
                if (d0 && d0->rt == 0 && d0->rn == 0) {
                    return d0->off;
                }
            }
            return -1;
        };

        auto endsWith = [](std::string_view s, std::string_view suf) noexcept {
            return s.size() >= suf.size() && s.substr(s.size() - suf.size()) == suf;
        };

        std::vector<std::string_view> oreUiZtsQueries;
        oreUiZtsQueries.reserve(oreUiHits.size());
        for (auto const& [va, zts] : oreUiHits) {
            (void)va;
            oreUiZtsQueries.push_back(zts);
        }
        RodataExactCache const oreUiExactCache = img.findRodataCstrExactBatch(oreUiZtsQueries);

        auto collectMgLambdaSlotsForSuffix = [&](std::string_view suffix, bool preferOreUi) {
            std::set<int> slots;
            auto          processHits = [&](std::vector<std::pair<uintptr_t, std::string>> const& hits,
                                   RodataExactCache const*                               cache) {
                for (auto const& [va, zts] : hits) {
                    (void)va;
                    if (zts.find("13MinecraftGame") == std::string::npos || !endsWith(zts, suffix)) continue;
                    for (auto const& cand : img.resolvePrimaryVtable(zts, cache)) {
                        if (cand.slots.size() > 6u && img.isText(cand.slots[6])) {
                            int const slot = decodeMgLambdaVcallSlot(cand.slots[6]);
                            if (slot >= 0 && static_cast<size_t>(slot) < mgSlots.size()) {
                                slots.insert(slot);
                            }
                        }
                    }
                }
            };
            if (preferOreUi) {
                processHits(oreUiHits, &oreUiExactCache);
            }
            if (slots.empty()) {
                processHits(img.findRodataCstrSubstr(suffix, 512u), nullptr);
            }
            return std::vector<int>(slots.begin(), slots.end());
        };

        auto const llcLamSlots = collectMgLambdaSlotsForSuffix("FR15ILevelListCachevEEE", true);
        if (llcLamSlots.size() == 1u) {
            out.mgGetLevelListCacheSlot = llcLamSlots[0];
            out.mgGetLevelListCacheVa   = mgSlots[static_cast<size_t>(llcLamSlots[0])];
            out.mgLevelListCacheOff     = decodeTwoInsnGetterOff(out.mgGetLevelListCacheVa);
        } else {
            addErr("MinecraftGame::getLevelListCache: expected 1 slot, got " + std::to_string(llcLamSlots.size()));
        }

        auto const siLamSlots = collectMgLambdaSlotsForSuffix("FP14ServerInstancevEEE", true);
        if (siLamSlots.size() == 1u) {
            out.mgGetServerInstanceSlot = siLamSlots[0];
            out.mgGetServerInstanceVa   = mgSlots[static_cast<size_t>(siLamSlots[0])];
            out.mgServerInstanceOff     = decodeTwoInsnGetterOff(out.mgGetServerInstanceVa);
        } else {
            addErr("MinecraftGame::getServerInstance: expected 1 slot, got " + std::to_string(siLamSlots.size()));
        }

        auto const boolLamSlots = collectMgLambdaSlotsForSuffix("EEFbvEEE", true);
        auto       extractX0Off = [&](uintptr_t fn) -> int32_t {
            auto const [sz, insns, cnt] = img.getFuncInsns(fn, 16u);
            (void)sz;
            if (!insns) return -1;
            for (size_t j = 0; j < std::min<size_t>(cnt, 8u); ++j) {
                if (auto const d = decLdrXUimm(insns[j]); d && d->rn == 0 && d->off >= 0x40) return d->off;
                if (auto const d = decLdrbUimm(insns[j]); d && d->rn == 0 && d->off >= 0x40) return d->off;
            }
            return -1;
        };

        std::vector<int> sameOffPairs;
        std::vector<int> allConsecPairs;
        for (size_t i = 0; i + 1u < boolLamSlots.size(); ++i) {
            int const s0 = boolLamSlots[i];
            int const s1 = boolLamSlots[i + 1u];
            if (s1 != s0 + 1) continue;
            allConsecPairs.push_back(s0);
            int32_t const o0 = extractX0Off(mgSlots[static_cast<size_t>(s0)]);
            int32_t const o1 = extractX0Off(mgSlots[static_cast<size_t>(s1)]);
            if (o0 >= 0 && o0 == o1) {
                sameOffPairs.push_back(s0);
            }
        }
        int chosenIsInServer = -1;
        if (sameOffPairs.size() == 1u) {
            chosenIsInServer = sameOffPairs[0];
        } else if (sameOffPairs.empty() && allConsecPairs.size() == 1u) {
            chosenIsInServer = allConsecPairs[0];
        }
        if (chosenIsInServer >= 0) {
            out.mgIsInServerSlot = chosenIsInServer;
            out.mgIsInServerVa   = mgSlots[static_cast<size_t>(chosenIsInServer)];
        } else {
            addErr(
                "MinecraftGame::isInServer: expected 1 consecutive pair (sameOff=" + std::to_string(sameOffPairs.size())
                + ", consec=" + std::to_string(allConsecPairs.size()) + ")"
            );
        }
    }

    // W5) LevelListCache vtable & slots
    if (!llcSlots.empty()) {
        // Find the unique short wrapper dispatching consecutive storage operations.
        // Its refresh companion must be a separate concrete forwarding implementation.
        for (size_t idx = 0; idx + 1u < llcSlots.size(); ++idx) {
            auto const del     = llcSlots[idx];
            auto const refresh = llcSlots[idx + 1u];
            if (!concreteEntry(del) || img.funcSize(del) > 0xa0u || del == refresh || !concreteEntry(refresh)) continue;
            auto const voffs     = img.extractBlrVoffs(del, 64u);
            bool       hasConsec = false;
            for (size_t i = 0; i + 1u < voffs.size(); ++i) {
                if (voffs[i + 1u] == voffs[i] + 8) {
                    hasConsec = true;
                    break;
                }
            }
            if (!hasConsec) continue;
            auto const [size, words, count] = img.getFuncInsns(refresh);
            bool forwards                   = !img.extractBlrVoffs(refresh).empty();
            for (size_t j = 0; !forwards && j < count; ++j) {
                auto const call = decBBl(words[j], refresh + j * 4u);
                if (call && img.isText(call->target) && (call->target < refresh || call->target >= refresh + size)) {
                    forwards = true;
                    break;
                }
                if (auto br = decBrBlr(words[j]); br && j > 0) {
                    auto const load = decLdrXUimm(words[j - 1u]);
                    if (load && load->rt == br->rn) {
                        forwards = true;
                        break;
                    }
                }
            }
            if (!forwards) continue;
            if (out.llcDeleteLevelSlot >= 0) {
                out.llcDeleteLevelSlot = out.llcRefreshLevelSlot = -1;
                break;
            }
            out.llcDeleteLevelSlot  = static_cast<int>(idx);
            out.llcRefreshLevelSlot = static_cast<int>(idx + 1u);
        }
        if (out.llcDeleteLevelSlot < 0) {
            addErr("LevelListCache::deleteLevel / refreshLevel slot validation failed");
        }

        auto isLssThunk = [&](uintptr_t fn, uint8_t expectedReg) -> bool {
            if (!img.isText(fn)) return false;
            auto const [ins4, cnt4] = img.getInsns(fn, 4u);
            if (cnt4 != 4u) return false;
            auto const d0 = decLdrXUimm(ins4[0]);
            auto const d1 = decLdrXUimm(ins4[1]);
            auto const d2 = decLdrXUimm(ins4[2]);
            auto const b3 = decBrBlr(ins4[3]);
            return d0 && d0->rn == 0 && d0->rt == 0 && d0->off > 0 && d1 && d1->rn == 0 && d1->off == 0 && d2
                && d2->rn == d1->rt && d2->rt == expectedReg && (d2->off % 8) == 0 && b3 && !b3->isBlr
                && b3->rn == expectedReg;
        };

        size_t const maxHasIdx = std::min<size_t>(18u, llcSlots.size() - 1u);
        for (size_t idx = 8u; idx < maxHasIdx; ++idx) {
            if (isLssThunk(llcSlots[idx + 1u], 3u) && img.isText(llcSlots[idx])
                && img.funcSize(llcSlots[idx]) <= 0x100u) {
                out.llcHasLevelWithIdSlot = static_cast<int>(idx);
                break;
            }
        }
        if (out.llcHasLevelWithIdSlot < 0) {
            addErr("LevelListCache::hasLevelWithId slot not found");
        }

        size_t const minBpIdx = (llcSlots.size() > 5u) ? (llcSlots.size() - 5u) : 0u;
        for (size_t idx = llcSlots.size(); idx-- > minBpIdx;) {
            if (isLssThunk(llcSlots[idx], 1u)) {
                out.llcGetBasePathSlot = static_cast<int>(idx);
                break;
            }
        }
        if (out.llcGetBasePathSlot < 0) {
            addErr("LevelListCache::getBasePath slot not found");
        }
    }

    // -------------------------------------------------------------------------
    // 8. Native Bedrock JSON UI Anchors (optional)
    // -------------------------------------------------------------------------
    if (!scSlots.empty() && !mscSlots.empty() && !hscSlots.empty()) {
        auto hasSelfVirtualCallAt =
            [&](uintptr_t fn, int32_t expectedVoff, bool& hasAnd0x30, bool& hasBl, bool& hasOrr) {
                hasAnd0x30                  = false;
                hasBl                       = false;
                hasOrr                      = false;
                bool hasSlotCall            = false;
                auto const [sz, insns, cnt] = img.getFuncInsns(fn, 512u);
                (void)sz;
                if (!insns) return false;
                for (size_t j = 0; j < cnt; ++j) {
                    uint32_t const w = insns[j];
                    if (auto const br = decBrBlr(w); br && br->isBlr) {
                        for (size_t k = j; k > 0 && j - k < 6u;) {
                            auto const prev = insns[--k];
                            if (prev == kInsnRet || decBrBlr(prev)) break;
                            if (auto dl = decLdrXUimm(prev); dl && dl->rt == br->rn) {
                                if (dl->off == expectedVoff) hasSlotCall = true;
                                break;
                            }
                        }
                    }
                    if (auto const br = decBBl(w, fn + j * 4u); br && br->isBl) {
                        hasBl = true;
                    }
                    if (isAndW0x30(w)) hasAnd0x30 = true;
                    if (isOrrWReg(w)) hasOrr = true;
                }
                return hasSlotCall;
            };

        auto hasTailCallTo = [&](uintptr_t fn, uintptr_t baseFn) -> bool {
            if (!img.isText(fn) || img.isPltStub(fn)) return false;
            auto const [sz, insns, cnt] = img.getFuncInsns(fn, 4096u);
            if (!insns) return false;
            uintptr_t const resolvedBase = img.resolveVeneer(baseFn);
            for (size_t j = 0; j < cnt; ++j) {
                auto const br = decBBl(insns[j], fn + j * 4u);
                if (!br || br->isBl) continue;
                if (br->target >= fn && br->target < fn + sz) continue;
                if (br->target == baseFn || img.resolveVeneer(br->target) == resolvedBase) {
                    return true;
                }
            }
            return false;
        };

        int bind4NoUaddlvSlot  = -1;
        int bind4NoUaddlvCount = 0;

        for (size_t i = 0; i < scSlots.size(); ++i) {
            uintptr_t const fn = scSlots[i];
            if (!img.isText(fn) || img.isPltStub(fn)) continue;
            size_t const  sz   = img.funcSize(fn);
            int32_t const voff = static_cast<int32_t>(i * 8u);

            bool       hasAnd0x30 = false;
            bool       hasBl      = false;
            bool       hasOrr     = false;
            bool const selfCall   = hasSelfVirtualCallAt(fn, voff, hasAnd0x30, hasBl, hasOrr);

            if (out.scHandleEventSlot < 0 && selfCall && hasAnd0x30 && hasBl && i < mscSlots.size()
                && mscSlots[i] == fn) {
                out.scHandleEventSlot = static_cast<int>(i);
                out.scHandleEventVa   = fn;
            }

            if (out.scTickSlot < 0 && selfCall && hasOrr && sz >= 0x40u && sz <= 0xc0u && i < mscSlots.size()
                && mscSlots[i] != fn && i < hscSlots.size() && hscSlots[i] != fn && img.isText(hscSlots[i])) {
                out.scTickSlot = static_cast<int>(i);
                out.hscTickVa  = hscSlots[i];
            }

            if (out.scBind4Slot < 0 && sz >= 0x100u && sz < 0x250u && i < mscSlots.size() && i < hscSlots.size()
                && hasTailCallTo(hscSlots[i], mscSlots[i]) && hasTailCallTo(mscSlots[i], fn)) {
                auto const [bSz, bIns, bCnt] = img.getFuncInsns(fn, 512u);
                (void)bSz;
                bool hasEorW   = false;
                bool hasUaddlv = false;
                for (size_t j = 0; j < bCnt; ++j) {
                    if (isEorWReg(bIns[j])) hasEorW = true;
                    if (isUaddlv(bIns[j])) hasUaddlv = true;
                }
                if (!hasEorW) {
                    if (hasUaddlv) {
                        out.scBind4Slot = static_cast<int>(i);
                        out.scBind4Va   = fn;
                    } else {
                        bind4NoUaddlvSlot = static_cast<int>(i);
                        ++bind4NoUaddlvCount;
                    }
                }
            }
        }

        if (out.scBind4Slot < 0 && bind4NoUaddlvCount == 1 && bind4NoUaddlvSlot >= 0) {
            out.scBind4Slot = bind4NoUaddlvSlot;
            out.scBind4Va   = scSlots[static_cast<size_t>(bind4NoUaddlvSlot)];
        }
    }

    // All primary overrides inherit the slot proven by ScreenController's
    // same-slot child dispatch, OR of tick results and independent HUD override.
    auto resolveScreenTick = [&](auto const& slots, int& slot, uintptr_t& va, char const* name) {
        auto const idx = static_cast<size_t>(out.scTickSlot);
        if (idx >= scSlots.size() || idx >= slots.size() || !concreteEntry(slots[idx])
            || img.funcSize(slots[idx]) < 0x80u || slots[idx] == scSlots[idx]) {
            addErr(std::string(name) + "::tick: no verified override");
            return;
        }
        slot = out.scTickSlot;
        va   = slots[idx];
    };
    resolveScreenTick(mscSlots, out.mscTickSlot, out.mscTickVa, "MinecraftScreenController");
    resolveScreenTick(smscSlots, out.smscTickSlot, out.smscTickVa, "StartMenuScreenController");

    if (out.scBind4Slot >= 0 && static_cast<size_t>(out.scBind4Slot) < mscSlots.size()
        && static_cast<size_t>(out.scBind4Slot) < hscSlots.size()) {
        std::unordered_map<uintptr_t, size_t> blCounts;
        auto                                  collectBls = [&](uintptr_t caller) {
            if (!img.isText(caller) || img.isPltStub(caller)) return;
            auto const [sz, insns, cnt] = img.getFuncInsns(caller, 4096u);
            (void)sz;
            if (!insns) return;
            for (size_t j = 0; j < cnt; ++j) {
                auto const br = decBBl(insns[j], caller + j * 4u);
                if (br && br->isBl) {
                    uintptr_t const tgt = img.resolveVeneer(br->target);
                    ++blCounts[tgt];
                }
            }
        };
        collectBls(mscSlots[static_cast<size_t>(out.scBind4Slot)]);
        collectBls(hscSlots[static_cast<size_t>(out.scBind4Slot)]);

#ifndef PLAYBACK_OFFLINE_ELF_LOADER
        uintptr_t const isBoolVa   = img.jsonIsBoolVa;
        uintptr_t const ctorBoolVa = img.jsonCtorBoolVa;
        uintptr_t const isStrVa    = img.jsonIsStringVa;
        uintptr_t const asStrVa    = img.jsonAsStringVa;
#else
        auto resolveJsonSym = [&](char const* name) -> uintptr_t {
            if (img.dynsymAddr == 0 || img.dynstrRange.start == 0 || img.jmprelRange.start == 0) return 0;
            std::string_view const target(name);
            for (uintptr_t p  = img.jmprelRange.start; p + sizeof(Elf64_Rela) <= img.jmprelRange.end;
                 p           += sizeof(Elf64_Rela)) {
                Elf64_Rela r{};
                std::memcpy(&r, reinterpret_cast<void const*>(p), sizeof(r));
                uint32_t const symIdx = static_cast<uint32_t>(r.r_info >> 32);
                Elf64_Sym      sym{};
                std::memcpy(
                    &sym,
                    reinterpret_cast<void const*>(img.dynsymAddr + static_cast<size_t>(symIdx) * sizeof(Elf64_Sym)),
                    sizeof(sym)
                );
                uintptr_t const strOff = img.dynstrRange.start + sym.st_name;
                if (strOff >= img.dynstrRange.end) continue;
                auto const*  s     = reinterpret_cast<char const*>(strOff);
                size_t const avail = static_cast<size_t>(img.dynstrRange.end - strOff);
                if (avail > target.size() && std::memcmp(s, target.data(), target.size()) == 0
                    && s[target.size()] == '\0') {
                    if (sym.st_shndx != SHN_UNDEF) {
                        uintptr_t const base = (sym.st_shndx == SHN_ABS) ? 0u : img.loadBias;
                        return (base + static_cast<uintptr_t>(sym.st_value)) & 0x00FFFFFFFFFFFFFFULL;
                    }
                    uintptr_t const gotVa = img.loadBias + static_cast<uintptr_t>(r.r_offset);
                    if (img.isReadableAddr(gotVa, sizeof(uintptr_t))) {
                        return static_cast<uintptr_t>(img.readRelroU64(gotVa)) & 0x00FFFFFFFFFFFFFFULL;
                    }
                }
            }
            return 0;
        };

        uintptr_t const isBoolVa   = resolveJsonSym("_ZNK4Json5Value6isBoolEv");
        uintptr_t const ctorBoolVa = resolveJsonSym("_ZN4Json5ValueC1Eb");
        uintptr_t const isStrVa    = resolveJsonSym("_ZNK4Json5Value8isStringEv");
        uintptr_t const asStrVa    = resolveJsonSym(
            "_ZNK4Json5Value8asStringERKNSt6__ndk112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEE"
        );
#endif

        size_t bestBoolCount = 0;
        size_t bestStrCount  = 0;

        for (auto const& [fn, callCount] : blCounts) {
            if (!img.isText(fn) || img.isPltStub(fn)) continue;
            size_t const fnSz = img.funcSize(fn);
            if (fnSz < 0x80u || fnSz > 0x350u) continue;

            auto const [sz, insns, cnt] = img.getFuncInsns(fn, 512u);
            (void)sz;
            if (!insns) continue;

            bool hasChangeVersionTouch = false;
            bool hasAdd8               = false;
            for (size_t j = 0; j < cnt; ++j) {
                uint32_t const w = insns[j];
                if (auto const dl = decLdrWUimm(w); dl && dl->rn != 31u && dl->off == 0x18) {
                    hasChangeVersionTouch = true;
                }
                if (auto const ds = decStrWUimm(w); ds && ds->rn != 31u && ds->off == 0x18) {
                    hasChangeVersionTouch = true;
                }
                if (auto const da = decAddXUimm(w); da && da->rn != 31u && da->rd != 31u && da->imm == 8) {
                    hasAdd8 = true;
                }
            }
            if (!hasChangeVersionTouch || !hasAdd8) continue;

            bool callsIsBool   = false;
            bool callsCtorBool = false;
            bool callsIsStr    = false;
            bool callsAsStr    = false;

            for (size_t j = 0; j < cnt; ++j) {
                auto const br = decBBl(insns[j], fn + j * 4u);
                if (!br) continue;
                if (!br->isBl && br->target >= fn && br->target < fn + fnSz) continue;
                uintptr_t const resolved = img.resolveCallTarget(br->target);
                if (isBoolVa != 0 && resolved == isBoolVa) callsIsBool = true;
                if (ctorBoolVa != 0 && resolved == ctorBoolVa) callsCtorBool = true;
                if (isStrVa != 0 && resolved == isStrVa) callsIsStr = true;
                if (asStrVa != 0 && resolved == asStrVa) callsAsStr = true;
            }

            if (callsIsBool && callsCtorBool && callCount > bestBoolCount) {
                bestBoolCount              = callCount;
                out.uiPropertyBagSetBoolVa = fn;
            }
            if (callsIsStr && callsAsStr && callCount >= 3u && callCount > bestStrCount) {
                bestStrCount                 = callCount;
                out.uiPropertyBagSetStringVa = fn;
            }
        }
    }

    if (msmSlots.size() >= 8u) {
        for (size_t i = 4u; i + 3u < msmSlots.size(); ++i) {
            uintptr_t const fn = msmSlots[i];
            if (!img.isText(fn) || img.isPltStub(fn) || img.funcSize(fn) < 0x200u) continue;
            auto const [sz, insns, cnt] = img.getFuncInsns(fn, 24u);
            (void)sz;
            if (!insns) continue;
            bool hasTbzW2 = false;
            for (size_t j = 0; j < cnt; ++j) {
                if (isTbzW2Bit0(insns[j])) {
                    hasTbzW2 = true;
                    break;
                }
            }
            if (!hasTbzW2) continue;

            bool threeShortGetters = true;
            for (size_t k = 1u; k <= 3u; ++k) {
                uintptr_t const gfn = msmSlots[i + k];
                size_t const    gsz = img.funcSize(gfn);
                if (!img.isText(gfn) || img.isPltStub(gfn) || gsz == 0u || gsz > 0x18u) {
                    threeShortGetters = false;
                    break;
                }
                auto const [gins, gcnt] = img.getInsns(gfn, 1u);
                if (gcnt != 1u || gins[0] != 0xF9401000u) {
                    threeShortGetters = false;
                    break;
                }
            }
            if (threeShortGetters) {
                out.msmLeaveScreenSlot = static_cast<int>(i);
                out.msmLeaveScreenVa   = fn;
                break;
            }
        }
    }

    // HUD name-tag: ActorRenderDispatcher::extractRenderTextObjects (optional).
    // Scan LevelRendererPlayer primary vtable slots for a `bl` preceded within 16 instructions by
    // `add x8, sp, #imm` (sret) and at least 6 single-precision `fmov sD, sN` register moves.
    if (!lrpSlots.empty()) {
        std::set<uintptr_t> hits;
        for (uintptr_t fn : lrpSlots) {
            if (!img.isText(fn) || img.isPltStub(fn)) continue;
            auto const [sz, insns, cnt] = img.getFuncInsns(fn, 4096u);
            (void)sz;
            if (!insns) continue;
            size_t pos = 0u;
            while (pos < cnt) {
                auto const idx = arm64decode::extractRenderTextObjectsCallIndex(insns, cnt, pos);
                if (!idx) break;
                if (auto const br = decBBl(insns[*idx], fn + (*idx) * 4u); br && br->isBl) {
                    uintptr_t const tgt = img.resolveVeneer(br->target);
                    if (img.isText(tgt) && !img.isPltStub(tgt)) {
                        hits.insert(tgt);
                    }
                }
                pos = *idx + 1u;
            }
        }
        if (hits.size() == 1u) {
            out.ardExtractRenderTextObjectsVa = *hits.begin();
        } else if (hits.empty()) {
            out.notes.push_back("ActorRenderDispatcher::extractRenderTextObjects not found");
        } else {
            out.notes.push_back("ActorRenderDispatcher::extractRenderTextObjects ambiguous");
        }
    }

    // Container keep-open: ContainerScreenController::_isStillValid slot + RTTI subclass VAs (optional).
    {
        auto const& cscSlots = getSlots("ContainerScreenController");
        if (out.scTickSlot >= 0 && !cscSlots.empty()) {
            size_t const tickIdx = static_cast<size_t>(out.scTickSlot);
            if (tickIdx < mscSlots.size()) {
                uintptr_t const mscTickFn = mscSlots[tickIdx];
                if (img.isText(mscTickFn) && !img.isPltStub(mscTickFn)) {
                    auto const [sz, insns, cnt] = img.getFuncInsns(mscTickFn, 1024u);
                    (void)sz;
                    if (auto const slot = arm64decode::firstSelfVirtualCallSlot(insns, cnt, 0u, cscSlots.size())) {
                        out.containerIsStillValidSlot = *slot;
                    }
                }
            }
            if (out.containerIsStillValidSlot < 0 && tickIdx < cscSlots.size()) {
                uintptr_t const cscTickFn = cscSlots[tickIdx];
                if (img.isText(cscTickFn) && !img.isPltStub(cscTickFn)) {
                    uintptr_t const mscTickResolved =
                        (tickIdx < mscSlots.size()) ? img.resolveVeneer(mscSlots[tickIdx]) : 0u;
                    uintptr_t const scTickResolved =
                        (tickIdx < scSlots.size()) ? img.resolveVeneer(scSlots[tickIdx]) : 0u;
                    auto const [sz, insns, cnt] = img.getFuncInsns(cscTickFn, 1024u);
                    (void)sz;
                    for (size_t j = 0u; insns && j < cnt; ++j) {
                        auto const br = decBBl(insns[j], cscTickFn + j * 4u);
                        if (!br || !br->isBl) continue;
                        uintptr_t const tgt = img.resolveVeneer(br->target);
                        if ((mscTickResolved != 0u && tgt == mscTickResolved)
                            || (scTickResolved != 0u && tgt == scTickResolved)) {
                            if (auto const slot =
                                    arm64decode::firstSelfVirtualCallSlot(insns, cnt, j + 1u, cscSlots.size())) {
                                out.containerIsStillValidSlot = *slot;
                            }
                            break;
                        }
                    }
                }
            }
            if (out.containerIsStillValidSlot < 0) {
                out.notes.push_back("ContainerScreenController::_isStillValid slot not found");
            }
        }

        if (out.containerIsStillValidSlot >= 0) {
            auto const cscIt = vtables.find("ContainerScreenController");
            if (cscIt != vtables.end() && cscIt->second.zti != 0u) {
                auto isPlausibleTiVptr = [&](uintptr_t vptr) noexcept {
                    return vptr != 0u && !img.isText(vptr) && !img.isRodata(vptr);
                };
                auto isValidZtsPtr = [&](uintptr_t ptr) noexcept {
                    if (!img.isRodata(ptr) || !img.isReadableAddr(ptr, 2u)) return false;
                    char const c = *reinterpret_cast<char const*>(ptr);
                    return (c >= '1' && c <= '9') || c == 'N';
                };

                size_t const           targetSlot = static_cast<size_t>(out.containerIsStillValidSlot);
                std::vector<uintptr_t> queue{cscIt->second.zti};
                std::set<uintptr_t>    visitedTi{cscIt->second.zti};
                std::set<uintptr_t>    uniqueVas;

                for (size_t qIdx = 0u; qIdx < queue.size(); ++qIdx) {
                    uintptr_t const curTi = queue[qIdx];
                    for (uintptr_t ref : img.findRelroRefs(curTi)) {
                        // Primary vtable for curTi: [offset_to_top == 0, curTi, slot0, ...]
                        if (ref >= img.relroRange.start + 8u && ref + 16u <= img.relroRange.end) {
                            int64_t const   offToTop = img.readRelroI64(ref - 8u);
                            uintptr_t const firstFn  = static_cast<uintptr_t>(img.readRelroU64(ref + 8u));
                            if (offToTop == 0 && img.isVtableSlotStrict(firstFn)) {
                                uintptr_t const vtVa = ref + 8u;
                                if (vtVa + (targetSlot + 1u) * 8u <= img.relroRange.end) {
                                    bool validVt = true;
                                    for (size_t s = 0u; s <= targetSlot; ++s) {
                                        uintptr_t const slotFn =
                                            static_cast<uintptr_t>(img.readRelroU64(vtVa + s * 8u));
                                        if (!img.isVtableSlotStrict(slotFn)) {
                                            validVt = false;
                                            break;
                                        }
                                    }
                                    if (validVt) {
                                        uintptr_t const fn =
                                            static_cast<uintptr_t>(img.readRelroU64(vtVa + targetSlot * 8u));
                                        if (img.isText(fn) && !img.isPltStub(fn)) {
                                            uniqueVas.insert(fn);
                                        }
                                    }
                                }
                            }
                        }

                        // Derived __si_class_type_info: [vptr, name, base_type == curTi]
                        if (ref >= img.relroRange.start + 0x10u && ref + 8u <= img.relroRange.end) {
                            uintptr_t const ti      = ref - 0x10u;
                            uintptr_t const vptr    = static_cast<uintptr_t>(img.readRelroU64(ti));
                            uintptr_t const namePtr = static_cast<uintptr_t>(img.readRelroU64(ti + 8u));
                            if (isPlausibleTiVptr(vptr) && isValidZtsPtr(namePtr) && visitedTi.insert(ti).second) {
                                queue.push_back(ti);
                            }
                        }

                        // Derived __vmi_class_type_info: [vptr, name, flags, base_count, base_info[k].base_type ==
                        // curTi]
                        for (uint32_t k = 0u; k < 16u; ++k) {
                            size_t const off = 0x18u + static_cast<size_t>(k) * 0x10u;
                            if (ref < img.relroRange.start + off) break;
                            uintptr_t const ti = ref - off;
                            if (ti + 0x18u > img.relroRange.end) continue;
                            uint32_t const flags     = img.readRelroU32(ti + 0x10u);
                            uint32_t const baseCount = img.readRelroU32(ti + 0x14u);
                            if (flags > 0x3u || baseCount <= k || baseCount > 16u) continue;
                            if (ti + 0x18u + static_cast<size_t>(baseCount) * 0x10u > img.relroRange.end) continue;
                            uintptr_t const vptr    = static_cast<uintptr_t>(img.readRelroU64(ti));
                            uintptr_t const namePtr = static_cast<uintptr_t>(img.readRelroU64(ti + 8u));
                            if (!isPlausibleTiVptr(vptr) || !isValidZtsPtr(namePtr)) continue;
                            bool basesValid = true;
                            for (uint32_t b = 0u; b < baseCount; ++b) {
                                uintptr_t const bTi = static_cast<uintptr_t>(
                                    img.readRelroU64(ti + 0x18u + static_cast<size_t>(b) * 0x10u)
                                );
                                if (bTi < img.relroRange.start || bTi + 0x10u > img.relroRange.end) {
                                    basesValid = false;
                                    break;
                                }
                            }
                            if (basesValid && visitedTi.insert(ti).second) {
                                queue.push_back(ti);
                            }
                        }
                    }
                }

                out.containerIsStillValidVas.assign(uniqueVas.begin(), uniqueVas.end());
                if (out.containerIsStillValidVas.empty()) {
                    out.notes.push_back("ContainerScreenController::_isStillValid VAs not found");
                }
            }
        }
    }

    // F) ScreenView::render & ParticleSystemEngine time anchors (optional; misses are notes).
    {
        out.steadyClockNowPltVa = img.findPltStubBySymbol("_ZNSt6__ndk16chrono12steady_clock3nowEv");
        if (out.steadyClockNowPltVa == 0) {
            out.notes.push_back("steady_clock::now PLT stub not found");
        }

        auto callsSteadyClockNow = [&](uintptr_t target) noexcept -> bool {
            if (out.steadyClockNowPltVa == 0 || !img.isText(target)) return false;
            if (target == out.steadyClockNowPltVa) return true;
            auto const [ins, cnt] = img.getInsns(target, 1u);
            if (cnt != 1u) return false;
            auto const hop = decBBl(ins[0], target);
            return hop.has_value() && !hop->isBl && hop->target == out.steadyClockNowPltVa;
        };

        // F1) UIScene::render -> ScreenView::render + ScreenView current-time offset.
        if (out.steadyClockNowPltVa != 0 && !uiSceneSlots.empty()) {
            struct ScreenViewRenderCand {
                int       slot = -1;
                uintptr_t va   = 0;
                int32_t   off  = -1;
            };
            std::vector<ScreenViewRenderCand> cands;
            for (size_t idx = 0; idx < uiSceneSlots.size(); ++idx) {
                uintptr_t const fn = uiSceneSlots[idx];
                if (!img.isText(fn) || img.isPltStub(fn)) continue;
                auto const [sz, insns, cnt] = img.getFuncInsns(fn, 512u);
                (void)sz;
                if (!insns || cnt < 3u) continue;
                bool matchedSlot = false;
                for (size_t i = 0; i < cnt && !matchedSlot; ++i) {
                    auto const ld0 = arm64decode::ldrX(insns[i]);
                    if (!ld0 || ld0->rt != 0u || ld0->rn == 31u || ld0->off <= 0) continue;
                    size_t const addEnd = std::min(cnt, i + 4u);
                    for (size_t j = i + 1u; j < addEnd && !matchedSlot; ++j) {
                        if (!arm64decode::isAddX1SpImm(insns[j])) continue;
                        size_t const blEnd = std::min(cnt, j + 4u);
                        for (size_t k = j + 1u; k < blEnd && !matchedSlot; ++k) {
                            auto const br = decBBl(insns[k], fn + k * 4u);
                            if (!br || !br->isBl || !img.isText(br->target)) continue;
                            uintptr_t const target = img.resolveVeneer(br->target);
                            if (!img.isText(target) || img.isPltStub(target)) continue;
                            auto const [tSz, tInsns, tCnt] = img.getFuncInsns(target, 4096u);
                            (void)tSz;
                            if (!tInsns || tCnt < 4u) continue;
                            for (size_t m = 2u; m < tCnt; ++m) {
                                auto const tBr = decBBl(tInsns[m], target + m * 4u);
                                if (!tBr || !tBr->isBl || !callsSteadyClockNow(tBr->target)) continue;
                                if (auto const off = arm64decode::screenViewCurrentTimeOffset(tInsns, tCnt, m)) {
                                    cands.push_back({static_cast<int>(idx), target, *off});
                                    matchedSlot = true;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            if (cands.size() == 1u) {
                out.uiSceneRenderSlot        = cands[0].slot;
                out.screenViewRenderVa       = cands[0].va;
                out.screenViewCurrentTimeOff = cands[0].off;
            } else {
                out.notes.push_back(
                    "UIScene::render / ScreenView::render: expected 1 candidate, got " + std::to_string(cands.size())
                );
            }
        }

        // F2) ParticleSystemEngine::tick mInitialized & mLastTickTime offsets.
        if (out.steadyClockNowPltVa != 0 && out.particleEngineTickVa != 0) {
            auto const [sz, insns, cnt] = img.getFuncInsns(out.particleEngineTickVa, 512u);
            (void)sz;
            bool resolved = false;
            if (insns && cnt > 0u) {
                for (size_t i = 0; i < cnt; ++i) {
                    auto const br = decBBl(insns[i], out.particleEngineTickVa + i * 4u);
                    if (!br || !br->isBl || !callsSteadyClockNow(br->target)) continue;
                    if (auto const offs = arm64decode::particleEngineTimeOffsets(insns, cnt, i)) {
                        out.particleEngineInitializedOff  = offs->initializedOff;
                        out.particleEngineLastTickTimeOff = offs->lastTickTimeOff;
                        resolved                          = true;
                        break;
                    }
                }
            }
            if (!resolved) {
                out.notes.push_back("ParticleSystemEngine::tick time offsets not found");
            }
        }
    }

    // G) Export frame / throttling (A5.1) & Solid Sky SceneClearPass (A5.5) anchors (optional;
    // misses append to out.notes, never out.errors).
    {
        // G1) GameRenderer::setLowFrequencyUIRender & offset from non-updateGraphics BL callers of
        // GameRenderer::renderCurrentFrame.
        if (out.gameRendererRenderCurrentFrameVa != 0) {
            std::set<uintptr_t>    callerFns;
            std::vector<uintptr_t> veneerTargets;
            if (auto it = branchCallerMap.find(out.gameRendererRenderCurrentFrameVa); it != branchCallerMap.end()) {
                for (BranchCallerHit const& hit : it->second) {
                    if (hit.isBl) {
                        uintptr_t const cf = img.funcBounds(hit.pc).first;
                        if (img.isText(cf) && cf != mgUpdateGraphicsBodyVa && cf != mcFrameUpdateVa) {
                            callerFns.insert(cf);
                        }
                    } else if (img.resolveVeneer(hit.pc) == out.gameRendererRenderCurrentFrameVa) {
                        veneerTargets.push_back(hit.pc);
                    }
                }
            }
            if (!veneerTargets.empty()) {
                auto const veneerCallers = img.findBranchCallersBatch(veneerTargets);
                for (auto const& [vPc, vHits] : veneerCallers) {
                    (void)vPc;
                    for (BranchCallerHit const& hit : vHits) {
                        if (!hit.isBl) continue;
                        uintptr_t const cf = img.funcBounds(hit.pc).first;
                        if (img.isText(cf) && cf != mgUpdateGraphicsBodyVa && cf != mcFrameUpdateVa) {
                            callerFns.insert(cf);
                        }
                    }
                }
            }

            std::set<std::pair<uintptr_t, int32_t>> lowFreqHits;
            for (uintptr_t callerFn : callerFns) {
                auto const [sz, insns, cnt] = img.getFuncInsns(callerFn, 4096u);
                (void)sz;
                if (!insns) continue;
                for (size_t i = 0u; i < cnt; ++i) {
                    auto const br = decBBl(insns[i], callerFn + i * 4u);
                    if (!br || !br->isBl) continue;
                    uintptr_t const tgt = img.resolveVeneer(br->target);
                    if (!img.isText(tgt) || img.isPltStub(tgt) || img.funcSize(tgt) != 8u) continue;
                    auto const [lIns, lCnt] = img.getInsns(tgt, 2u);
                    if (lCnt != 2u || lIns[1] != 0xD65F03C0u) continue;
                    auto const st = decStrbUimm(lIns[0]);
                    if (st && st->rt == 1u && st->rn == 0u && st->off > 0) {
                        lowFreqHits.emplace(tgt, st->off);
                    }
                }
            }
            if (lowFreqHits.size() == 1u) {
                out.gameRendererSetLowFreqUIRenderVa = lowFreqHits.begin()->first;
                out.gameRendererLowFreqUIRenderOff   = lowFreqHits.begin()->second;
            } else {
                out.notes.push_back(
                    "GameRenderer::setLowFrequencyUIRender: expected 1 candidate, got "
                    + std::to_string(lowFreqHits.size())
                );
            }
        }

        // G2) ClientInstance::setClientUpdateAndRenderThrottling & 3 field offsets.
        if (ciSlots.size() >= 4u) {
            struct ThrottlingCand {
                int       slot      = -1;
                uintptr_t va        = 0;
                int32_t   enabled   = -1;
                int32_t   tickFreq  = -1;
                int32_t   renderFrq = -1;
            };
            std::vector<ThrottlingCand> cands;
            for (size_t idx = 0u; idx + 3u < ciSlots.size(); ++idx) {
                uintptr_t const fn = img.resolveVeneer(ciSlots[idx]);
                if (!img.isText(fn) || img.isPltStub(fn) || img.funcSize(fn) != 16u) continue;
                auto const [ins, cnt] = img.getInsns(fn, 4u);
                if (cnt != 4u || ins[3] != 0xD65F03C0u) continue;

                int32_t offB = -1;
                int32_t offW = -1;
                int32_t offS = -1;
                for (size_t k = 0u; k < 3u; ++k) {
                    if (auto const sb = decStrbUimm(ins[k]); sb && sb->rt == 1u && sb->rn == 0u) {
                        offB = sb->off;
                    } else if (auto const sw = decStrWUimm(ins[k]); sw && sw->rt == 2u && sw->rn == 0u) {
                        offW = sw->off;
                    } else if (auto const ss = decStrSUimm(ins[k]); ss && ss->rt == 0u && ss->rn == 0u) {
                        offS = ss->off;
                    }
                }
                if (offB <= 0 || offW != offB + 4 || offS != offB + 8) continue;

                uintptr_t const g1 = img.resolveVeneer(ciSlots[idx + 1u]);
                uintptr_t const g2 = img.resolveVeneer(ciSlots[idx + 2u]);
                uintptr_t const g3 = img.resolveVeneer(ciSlots[idx + 3u]);
                if (!img.isText(g1) || !img.isText(g2) || !img.isText(g3)) continue;

                auto const [g1Ins, g1Cnt] = img.getInsns(g1, 2u);
                auto const [g2Ins, g2Cnt] = img.getInsns(g2, 2u);
                auto const [g3Ins, g3Cnt] = img.getInsns(g3, 2u);
                if (g1Cnt < 1u || g2Cnt != 2u || g3Cnt != 2u) continue;

                auto const ld1 = decLdrbUimm(g1Ins[0]);
                auto const ld2 = decLdrWUimm(g2Ins[0]);
                auto const ld3 = decLdrSUimm(g3Ins[0]);
                if (!ld1 || ld1->rn != 0u || ld1->off != offB) continue;
                if (!ld2 || ld2->rt != 0u || ld2->rn != 0u || ld2->off != offW || g2Ins[1] != 0xD65F03C0u) continue;
                if (!ld3 || ld3->rt != 0u || ld3->rn != 0u || ld3->off != offS || g3Ins[1] != 0xD65F03C0u) continue;
                if (img.funcSize(g2) != 8u || img.funcSize(g3) != 8u) continue;

                cands.push_back({static_cast<int>(idx), fn, offB, offW, offS});
            }
            if (cands.size() == 1u) {
                out.ciSetThrottlingSlot       = cands[0].slot;
                out.ciSetThrottlingVa         = cands[0].va;
                out.ciThrottlingEnabledOff    = cands[0].enabled;
                out.ciThrottlingTickFreqOff   = cands[0].tickFreq;
                out.ciThrottlingRenderFreqOff = cands[0].renderFrq;
            } else {
                out.notes.push_back(
                    "ClientInstance::setClientUpdateAndRenderThrottling: expected 1 candidate, got "
                    + std::to_string(cands.size())
                );
            }
        }

        // G3) Solid Sky SceneClearPass (`"[ClearColorDepth][Scene]"` -> create -> vtable[+0x30]
        // execute -> bgfx::setViewClear).
        auto decAddXSpImm = [](uint32_t w) noexcept -> std::optional<AddImmOp> {
            if ((w & 0xFF800000u) != 0x91000000u) return std::nullopt;
            uint8_t const rn = static_cast<uint8_t>((w >> 5) & 0x1Fu);
            if (rn != 31u) return std::nullopt;
            int32_t imm = static_cast<int32_t>((w >> 10) & 0xFFFu);
            if ((w & 0x00400000u) != 0u) imm <<= 12;
            return AddImmOp{static_cast<uint8_t>(w & 0x1Fu), rn, imm};
        };

        // Render graph closures store the vtable address point; slot 6 executes the pass.
        auto closureExecutors = [&](uintptr_t start, size_t limit, bool firstInPass = false) {
            std::set<uintptr_t> result;
            auto const [size, ins, count] = img.getFuncInsns(start, limit);
            (void)size;
            for (size_t i = 0; i + 2u < count; ++i) {
                auto const ad = decAdrp(ins[i], start + i * 4u);
                if (!ad) continue;
                for (size_t j = i + 1u; j < std::min(count, i + 8u); ++j) {
                    auto const add = decAddXUimm(ins[j]);
                    if (!add || add->rn != ad->rd) continue;
                    uintptr_t vt       = ad->page + static_cast<uintptr_t>(add->imm);
                    uint8_t   reg      = add->rd;
                    bool      adjusted = false;
                    for (size_t k = j + 1u; k < std::min(count, j + 8u); ++k) {
                        if (decBBl(ins[k], start + k * 4u)) break;
                        if (auto const adj = decAddXUimm(ins[k]);
                            !adjusted && adj && adj->rn == reg && (adj->imm == 8 || adj->imm == 16)) {
                            vt       += static_cast<uintptr_t>(adj->imm);
                            reg       = adj->rd;
                            adjusted  = true;
                            continue;
                        }
                        auto const st = decStrXUimm(ins[k]);
                        if (firstInPass) {
                            // Heap closures can pair the vptr with a capture; small closures live on the stack.
                            auto const pair = decStpXSigned(ins[k]);
                            if (!(st && st->rt == reg && (st->off == 0 || st->rn == 31u))
                                && !(pair && pair->rt1 == reg && (pair->off == 0 || pair->rn == 31u)))
                                continue;
                        } else if (!st || st->rt != reg || st->off != 0) continue;
                        if (vt < img.relroRange.start + 16u || vt + 0x38u > img.relroRange.end) break;
                        if (img.readRelroI64(vt - 16u) != 0) break;
                        auto const ti = static_cast<uintptr_t>(img.readRelroU64(vt - 8u)) & 0x00FFFFFFFFFFFFFFULL;
                        if (!img.isReadableAddr(ti, 16u)) break;
                        auto const raw  = static_cast<uintptr_t>(img.readRelroU64(vt + 0x30u)) & 0x00FFFFFFFFFFFFFFULL;
                        auto const exec = img.resolveVeneer(raw);
                        if (img.isText(exec) && !img.isPltStub(exec)) {
                            result.insert(exec);
                            if (firstInPass) return result;
                        }
                        break;
                    }
                    break;
                }
            }
            return result;
        };

        auto const clearXrefs = collectXrefs(hitsClearColorDepthScene);
        if (clearXrefs.size() != 1u) {
            out.notes.push_back(
                "SceneClearPass: expected 1 xref for [ClearColorDepth][Scene], got " + std::to_string(clearXrefs.size())
            );
        } else {
            uintptr_t const xrefPc      = clearXrefs[0];
            auto const [fnStart, fnEnd] = img.funcBounds(xrefPc);
            size_t const availCnt       = (fnEnd > xrefPc) ? static_cast<size_t>((fnEnd - xrefPc) / 4u) : 0u;
            auto const [xIns, xCnt]     = img.getInsns(xrefPc, std::min<size_t>(availCnt, 64u));
            uint8_t strReg              = 31u;
            size_t  strAddIdx           = 0u;
            if (xIns && xCnt >= 2u) {
                if (auto const ad = decAdrp(xIns[0], xrefPc)) {
                    for (size_t j = 1u; j < std::min<size_t>(xCnt, 16u); ++j) {
                        if (auto const add = decAddXUimm(xIns[j]); add && add->rn == ad->rd) {
                            strReg    = add->rd;
                            strAddIdx = j;
                            break;
                        }
                    }
                }
            }

            // Locate the std::string construction on the stack (`add x0, sp, #spOff; mov x1, strReg; bl`),
            // then follow forward to the first non-PLT BL passing `add x1, sp, #spOff` as x1.
            std::optional<int32_t> strSpOff;
            size_t                 ctorBlIdx = 0u;
            if (strReg != 31u) {
                for (size_t i = strAddIdx + 1u; i < xCnt; ++i) {
                    auto const br = decBBl(xIns[i], xrefPc + i * 4u);
                    if (!br || !br->isBl) continue;
                    size_t const           winStart = (i > 4u) ? (i - 4u) : (strAddIdx + 1u);
                    bool                   passStr  = (strReg == 1u);
                    std::optional<int32_t> spOff;
                    for (size_t k = winStart; k < i; ++k) {
                        if (decBBl(xIns[k], xrefPc + k * 4u)) {
                            passStr = (strReg == 1u);
                            spOff.reset();
                            continue;
                        }
                        if (auto const mv = decMovXReg(xIns[k]); mv && mv->dst == 1u && mv->src == strReg) {
                            passStr = true;
                        }
                        if (auto const add = decAddXSpImm(xIns[k]); add && add->rd == 0u) {
                            spOff = add->imm;
                        }
                    }
                    if (passStr && spOff) {
                        strSpOff  = *spOff;
                        ctorBlIdx = i;
                        break;
                    }
                }
            }

            if (strSpOff) {
                for (size_t i = ctorBlIdx + 1u; i < xCnt; ++i) {
                    auto const br = decBBl(xIns[i], xrefPc + i * 4u);
                    if (!br || !br->isBl) continue;
                    uintptr_t const tgt = img.resolveVeneer(br->target);
                    if (!img.isText(tgt) || img.isPltStub(tgt)) continue;
                    size_t const winStart = (i > 6u) ? (i - 6u) : (ctorBlIdx + 1u);
                    bool         passX1   = false;
                    for (size_t k = i; k-- > winStart;) {
                        if (decBBl(xIns[k], xrefPc + k * 4u)) break;
                        if (auto const add = decAddXSpImm(xIns[k]); add && add->rd == 1u && add->imm == *strSpOff) {
                            passX1 = true;
                            break;
                        }
                    }
                    if (passX1) {
                        out.sceneClearPassCreateVa = tgt;
                        break;
                    }
                }
            }

            if (out.sceneClearPassCreateVa == 0) {
                out.notes.push_back("SceneClearPass: create function BL not found after [ClearColorDepth][Scene]");
            } else {
                std::set<std::pair<uintptr_t, uintptr_t>> execAndClear;
                for (auto execVa : closureExecutors(out.sceneClearPassCreateVa, 1024u)) {
                    auto const [eSz, eIns, eCnt] = img.getFuncInsns(execVa, 256u);
                    (void)eSz;
                    std::set<uintptr_t> clearTargets;
                    for (size_t m = 0u; eIns && m < eCnt; ++m) {
                        auto const br = decBBl(eIns[m], execVa + m * 4u);
                        if (!br) continue;
                        uintptr_t const bt = img.resolveVeneer(br->target);
                        if (!img.isText(bt) || img.isPltStub(bt)) continue;
                        size_t const wStart = (m > 8u) ? (m - 8u) : 0u;
                        bool         hasS0  = false;
                        bool         hasW3  = false;
                        bool         hasW2  = false;
                        for (size_t p = m; p-- > wStart;) {
                            if (decBBl(eIns[p], execVa + p * 4u)) break;
                            if (auto const ls = decLdrSUimm(eIns[p]); ls && ls->rt == 0u) hasS0 = true;
                            if (auto const lb = decLdrbUimm(eIns[p]); lb && lb->rt == 3u) hasW3 = true;
                            if (auto const lw = decLdrWUimm(eIns[p]); lw && lw->rt == 2u) hasW2 = true;
                        }
                        if (hasS0 && hasW3 && hasW2) {
                            clearTargets.insert(bt);
                        }
                    }
                    if (clearTargets.size() == 1u) {
                        execAndClear.emplace(execVa, *clearTargets.begin());
                    }
                }
                if (execAndClear.size() == 1u) {
                    out.sceneClearPassExecuteVa = execAndClear.begin()->first;
                    out.bgfxSetViewClearVa      = execAndClear.begin()->second;
                } else {
                    out.notes.push_back(
                        "SceneClearPass: expected 1 (execute, bgfx::setViewClear) pair, got "
                        + std::to_string(execAndClear.size())
                    );
                }
            }
        }

        auto resolveLrcClosure = [&](auto const& hits, std::string_view label) -> uintptr_t {
            std::set<uintptr_t> candidates;
            auto const          refs = collectXrefs(hits);
            for (auto pc : refs) {
                auto const [start, end] = img.funcBounds(pc);
                if (end <= pc + 4u) continue;
                // Try inline construction, then the cold initializer's jump back to the pass.
                uintptr_t block = pc + 4u;
                for (unsigned path = 0; path < 2u; ++path) {
                    auto const [ins, count] = img.getInsns(block, std::min<size_t>(64u, (end - block) / 4u));
                    uintptr_t resume        = 0;
                    size_t    len           = 0;
                    for (; len < count; ++len) {
                        auto const at = block + len * 4u;
                        // LDARB starts the next static guard; TBZ alone also occurs in allocation checks.
                        if (ins[len] == kInsnRet || (ins[len] & 0xFFFFFC00u) == 0x08DFFC00u) break;
                        auto const br = decBBl(ins[len], at);
                        if (!br || br->isBl) continue;
                        if (br->target >= start && br->target < end) resume = br->target;
                        break;
                    }
                    auto found = closureExecutors(block, len, true);
                    if (!found.empty()) {
                        candidates.merge(found);
                        break;
                    }
                    if (!resume) break;
                    block = resume;
                }
            }
            if (candidates.size() == 1u) return *candidates.begin();
            out.notes.push_back(
                std::string(label) + ": expected 1 closure executor, got " + std::to_string(candidates.size())
            );
            return 0;
        };

        out.lrcRenderCloudsVa  = resolveLrcClosure(hitsLrcRenderClouds, kStrLrcRenderClouds);
        auto const skyLambdaVa = resolveLrcClosure(hitsLrcRenderSky, kStrLrcRenderSky);
        if (skyLambdaVa != 0) {
            auto const [start, end] = img.funcBounds(skyLambdaVa);
            auto const [ins, count] = img.getInsns(skyLambdaVa, end > skyLambdaVa ? (end - skyLambdaVa) / 4u : 0u);
            std::set<uintptr_t> targets;
            // Only the tail call before the first RET has the four-argument sky ABI.
            for (size_t i = 0; i < count && ins[i] != kInsnRet; ++i) {
                auto const br = decBBl(ins[i], skyLambdaVa + i * 4u);
                if (!br || br->isBl || (br->target >= start && br->target < end)) continue;
                auto const target = img.resolveVeneer(br->target);
                if (!img.isText(target) || img.isPltStub(target) || (target >= start && target < end)) continue;
                for (size_t d = 1; d <= 4u && d <= i; ++d) {
                    auto const w     = ins[i - d];
                    auto const pair  = decLdpXSigned(w);
                    auto const add   = decAddXSpImm(w);
                    auto const op    = w & 0xFFC003E0u;
                    bool const popSp = op == 0xA8C003E0u || op == 0x6CC003E0u; // LDP X/D pair, [SP], #imm
                    if ((pair && pair->rt1 == 29u && pair->rt2 == 30u) || popSp || (add && add->rd == 31u)) {
                        targets.insert(target);
                        break;
                    }
                }
            }
            if (targets.size() == 1u) {
                out.lrcRenderSkyVa = *targets.begin();
            } else {
                out.notes.push_back(
                    "Render sky: expected 1 downstream tail target, got " + std::to_string(targets.size())
                );
            }
        }
    }

    // H) Particle clearing (A5.2), RenderChunk cleanup/rebuild (A5.2b), and SoundSystemFMOD NRT
    // (A5.3) anchors (optional; misses append to out.notes, never out.errors).
    {
        // H1) Particle clearing: ParticleEngine::clear & ParticleSystemEngine::clear +
        // LevelRenderer member offsets.
        if (out.particleEngineClearVa == 0) {
            out.notes.push_back("ParticleEngine::clear not found");
        } else {
            std::vector<uintptr_t> blCallPcs;
            std::vector<uintptr_t> veneerTargets;
            if (auto it = branchCallerMap.find(out.particleEngineClearVa); it != branchCallerMap.end()) {
                for (BranchCallerHit const& hit : it->second) {
                    if (hit.isBl) {
                        blCallPcs.push_back(hit.pc);
                    } else if (img.resolveVeneer(hit.pc) == out.particleEngineClearVa) {
                        veneerTargets.push_back(hit.pc);
                    }
                }
            }
            if (!veneerTargets.empty()) {
                auto const veneerCallers = img.findBranchCallersBatch(veneerTargets);
                for (auto const& [vPc, vHits] : veneerCallers) {
                    (void)vPc;
                    for (BranchCallerHit const& hit : vHits) {
                        if (hit.isBl) blCallPcs.push_back(hit.pc);
                    }
                }
            }

            std::set<int32_t> peOffs;
            for (uintptr_t callPc : blCallPcs) {
                auto const [fnStart, fnEnd] = img.funcBounds(callPc);
                (void)fnEnd;
                if (!img.isText(fnStart) || callPc < fnStart + 4u) continue;
                auto const [prev, pCnt] = img.getInsns(callPc - 4u, 1u);
                if (pCnt != 1u) continue;
                auto const ld = decLdrXUimm(prev[0]);
                if (!ld || ld->rt != 0u || ld->rn < 19u || ld->rn > 28u || ld->off < 0x10) continue;

                // Verify NonOwnerPointer null/validity guard `[xR, #off - 0x10]` within the
                // preceding 32 instructions (covers release and assert-instrumented builds).
                bool         hasGuard = false;
                size_t const maxBack  = std::min<size_t>(32u, static_cast<size_t>((callPc - fnStart) / 4u));
                for (size_t k = 2u; k <= maxBack; ++k) {
                    auto const [wPtr, wCnt] = img.getInsns(callPc - k * 4u, 1u);
                    if (wCnt != 1u) break;
                    auto const guardLd = decLdrXUimm(wPtr[0]);
                    if (guardLd && guardLd->rn == ld->rn && guardLd->off == ld->off - 0x10) {
                        hasGuard = true;
                        break;
                    }
                }
                if (hasGuard) {
                    peOffs.insert(ld->off);
                }
            }
            if (peOffs.size() == 1u) {
                out.lrParticleEngineOff = *peOffs.begin();
            } else {
                out.notes.push_back(
                    "LevelRenderer->ParticleEngine offset: expected 1 candidate, got " + std::to_string(peOffs.size())
                );
            }
        }

        if (out.particleSystemEngineClearVa == 0) {
            out.notes.push_back("ParticleSystemEngine::clear not found");
        }

        if (out.particleEngineTickVa != 0) {
            auto const             tickCallers = img.findBranchCallersBatch({out.particleEngineTickVa});
            std::vector<uintptr_t> blCallPcs;
            std::vector<uintptr_t> veneerTargets;
            if (auto it = tickCallers.find(out.particleEngineTickVa); it != tickCallers.end()) {
                for (BranchCallerHit const& hit : it->second) {
                    if (hit.isBl) {
                        blCallPcs.push_back(hit.pc);
                    } else if (img.resolveVeneer(hit.pc) == out.particleEngineTickVa) {
                        veneerTargets.push_back(hit.pc);
                    }
                }
            }
            if (!veneerTargets.empty()) {
                auto const veneerCallers = img.findBranchCallersBatch(veneerTargets);
                for (auto const& [vPc, vHits] : veneerCallers) {
                    (void)vPc;
                    for (BranchCallerHit const& hit : vHits) {
                        if (hit.isBl) blCallPcs.push_back(hit.pc);
                    }
                }
            }

            std::set<int32_t> pseOffs;
            for (uintptr_t callPc : blCallPcs) {
                auto const [fnStart, fnEnd] = img.funcBounds(callPc);
                (void)fnEnd;
                if (!img.isText(fnStart) || callPc <= fnStart) continue;
                uint8_t      curReg  = 0u;
                size_t const maxBack = std::min<size_t>(24u, static_cast<size_t>((callPc - fnStart) / 4u));
                for (size_t k = 1u; k <= maxBack; ++k) {
                    uintptr_t const pc      = callPc - k * 4u;
                    auto const [wPtr, wCnt] = img.getInsns(pc, 1u);
                    if (wCnt != 1u) break;
                    uint32_t const w = wPtr[0];
                    if (curReg == 0u) {
                        if (auto const mv = decMovXReg(w); mv && mv->dst == 0u && mv->src >= 19u && mv->src <= 28u) {
                            curReg = mv->src;
                            continue;
                        }
                    }
                    if (auto const ld = decLdrXUimm(w);
                        ld && ld->rt == curReg && ld->rn >= 19u && ld->rn <= 28u && ld->off > 0) {
                        pseOffs.insert(ld->off);
                        break;
                    }
                    if (curReg == 0u && (decBBl(w, pc).has_value() || decBrBlr(w).has_value())) {
                        break;
                    }
                }
            }
            if (pseOffs.size() == 1u) {
                out.lrParticleSystemEngineOff = *pseOffs.begin();
            } else {
                out.notes.push_back(
                    "LevelRenderer->ParticleSystemEngine offset: expected 1 candidate, got "
                    + std::to_string(pseOffs.size())
                );
            }
        }

        // H2) RenderChunk cleanup & rebuild: RenderChunkShared::clearMeshData,
        // RenderChunkGeometry::reset, and RenderChunkShared::endRebuild.
        if (!lrcSlots.empty()) {
            std::set<uintptr_t> depth1;
            for (uintptr_t slotFn : lrcSlots) {
                uintptr_t const fn = img.resolveVeneer(slotFn);
                if (!img.isText(fn) || img.isPltStub(fn)) continue;
                auto const [sz, insns, cnt] = img.getFuncInsns(fn, 4096u);
                (void)sz;
                if (!insns) continue;
                for (size_t i = 0u; i < cnt; ++i) {
                    auto const br = decBBl(insns[i], fn + i * 4u);
                    if (!br || !br->isBl) continue;
                    uintptr_t const tgt = img.resolveVeneer(br->target);
                    if (img.isText(tgt) && !img.isPltStub(tgt)) depth1.insert(tgt);
                }
            }
            std::set<uintptr_t> depth2 = depth1;
            for (uintptr_t fn : depth1) {
                if (img.funcSize(fn) > 0x1000u) continue;
                auto const [sz, insns, cnt] = img.getFuncInsns(fn, 1024u);
                (void)sz;
                if (!insns) continue;
                for (size_t i = 0u; i < cnt; ++i) {
                    auto const br = decBBl(insns[i], fn + i * 4u);
                    if (!br || !br->isBl) continue;
                    uintptr_t const tgt = img.resolveVeneer(br->target);
                    if (img.isText(tgt) && !img.isPltStub(tgt)) depth2.insert(tgt);
                }
            }

            std::set<std::pair<uintptr_t, uintptr_t>> rcHits;
            for (uintptr_t cand : depth2) {
                auto const [cSz, cIns, cCnt] = img.getFuncInsns(cand, 256u);
                if (!cIns || cSz > 0x400u || cCnt < 8u) continue;
                std::unordered_map<uintptr_t, int> resetCounts;
                for (size_t i = 0u; i + 1u < cCnt; ++i) {
                    // `cbz x0, label` followed immediately by `bl <subtarget>`
                    if ((cIns[i] & 0xFF00001Fu) != 0xB4000000u) continue;
                    auto const br = decBBl(cIns[i + 1u], cand + (i + 1u) * 4u);
                    if (!br || !br->isBl) continue;
                    uintptr_t const sub = img.resolveVeneer(br->target);
                    if (img.isText(sub) && !img.isPltStub(sub)) {
                        ++resetCounts[sub];
                    }
                }
                for (auto const& [sub, count] : resetCounts) {
                    if (count == 4) {
                        rcHits.emplace(cand, sub);
                    }
                }
            }
            if (rcHits.size() == 1u) {
                out.renderChunkClearMeshDataVa = rcHits.begin()->first;
                out.renderChunkGeometryResetVa = rcHits.begin()->second;
            } else {
                out.notes.push_back(
                    "RenderChunkShared::clearMeshData / Geometry::reset: expected 1 candidate, got "
                    + std::to_string(rcHits.size())
                );
            }
        }

        if (out.renderChunkClearMeshDataVa != 0) {
            auto const          rcBuildXrefs = collectXrefs(hitsRenderChunkBuild);
            std::set<uintptr_t> visitedTables;
            std::set<uintptr_t> endRebuildCands;
            for (uintptr_t xrefPc : rcBuildXrefs) {
                auto const [insns, cnt] = img.getInsns(xrefPc, 1024u);
                if (!insns || cnt < 2u) continue;
                uintptr_t regVals[32]{};
                bool      regValid[32]{};
                for (size_t i = 0u; i < cnt; ++i) {
                    uintptr_t const pc = xrefPc + i * 4u;
                    if (auto const ad = decAdrp(insns[i], pc)) {
                        if (ad->rd < 31u) {
                            regVals[ad->rd]  = ad->page;
                            regValid[ad->rd] = true;
                        }
                        continue;
                    }
                    if (auto const add = decAddXUimm(insns[i]); add && add->rn < 31u && regValid[add->rn]) {
                        uintptr_t const addr = regVals[add->rn] + static_cast<uintptr_t>(add->imm);
                        if (add->rd < 31u) {
                            regVals[add->rd]  = addr;
                            regValid[add->rd] = true;
                        }
                        if ((addr & 7u) != 0u || addr < img.relroRange.start || addr + 8u > img.relroRange.end) {
                            continue;
                        }
                        if (!visitedTables.insert(addr).second) continue;

                        for (size_t k = 0u; k < 16u; ++k) {
                            uintptr_t const entryVa = addr + k * 8u;
                            if (entryVa + 8u > img.relroRange.end) break;
                            uintptr_t const rawFn =
                                static_cast<uintptr_t>(img.readRelroU64(entryVa)) & 0x00FFFFFFFFFFFFFFULL;
                            uintptr_t const slotFn = img.resolveVeneer(rawFn);
                            if (!img.isText(slotFn) || img.isPltStub(slotFn)) break;

                            auto const [fSz, fIns, fCnt] = img.getFuncInsns(slotFn, 4096u);
                            (void)fSz;
                            if (!fIns) continue;
                            for (size_t m = 0u; m < fCnt; ++m) {
                                auto const br = decBBl(fIns[m], slotFn + m * 4u);
                                if (!br || !br->isBl) continue;
                                uintptr_t const tgt = img.resolveVeneer(br->target);
                                if (!img.isText(tgt) || img.isPltStub(tgt)) continue;
                                uintptr_t const diff = (tgt >= out.renderChunkClearMeshDataVa)
                                                         ? (tgt - out.renderChunkClearMeshDataVa)
                                                         : (out.renderChunkClearMeshDataVa - tgt);
                                if (diff > 0x10000u) continue;

                                auto const [tSz, tIns, tCnt] = img.getFuncInsns(tgt, 128u);
                                (void)tSz;
                                for (size_t p = 0u; tIns && p < tCnt; ++p) {
                                    // LDAR / LDARB / LDARH: `size 001000 1 1 0 11111 1 11111 Rn Rt`
                                    if ((tIns[p] & 0x3FFFFC00u) == 0x08DFFC00u) {
                                        endRebuildCands.insert(tgt);
                                        break;
                                    }
                                }
                            }
                        }
                    }
                }
            }
            if (endRebuildCands.size() == 1u) {
                out.renderChunkEndRebuildVa = *endRebuildCands.begin();
            } else {
                out.notes.push_back(
                    "RenderChunkShared::endRebuild: expected 1 candidate, got " + std::to_string(endRebuildCands.size())
                );
            }
        }

        // H3) SoundSystemFMOD NRT anchors: FMOD::System::update thunk, SoundSystemFMOD::update +
        // mEnabled, and stream-pause busy-wait slot.
        if (!ssfSlots.empty()) {
            uintptr_t const fmodUpdatePlt      = img.findPltStubBySymbol("_ZN4FMOD6System6updateEv");
            uintptr_t const fmodGetPositionPlt = img.findPltStubBySymbol("_ZN4FMOD7Channel11getPositionEPjj");

            auto branchesToPlt = [&](uintptr_t target, uintptr_t pltVa) noexcept -> bool {
                if (pltVa == 0 || !img.isText(target)) return false;
                if (target == pltVa) return true;
                auto const [ins, cnt] = img.getInsns(target, 1u);
                if (cnt != 1u) return false;
                auto const hop = decBBl(ins[0], target);
                return hop.has_value() && !hop->isBl && hop->target == pltVa;
            };

            auto systemImport = [&](std::string_view name) {
                return img.findPltStubBySymbol(
                    "_ZN4FMOD6System" + std::to_string(name.size()) + std::string(name) + "E",
                    true
                );
            };
            std::array const outputImports{
                systemImport("getNumDrivers"),
                systemImport("getDriverInfo"),
                systemImport("setDriver"),
                systemImport("setOutput")
            };
            std::array const mixerImports{systemImport("mixerSuspend"), systemImport("mixerResume")};
            uintptr_t const  createSound = systemImport("createSound");

            // The mode may be spilled for the optional raw-format callback, then reloaded into w2.
            auto passesOpenMemory = [](uint32_t const* ins, size_t call) {
                uint32_t reg = 2;
                for (size_t i = call; i-- > 0 && call - i <= 96u;) {
                    uint32_t const w = ins[i];
                    if (auto const mov = decMovzW(w); mov && mov->rd == reg) return (mov->imm16 & 0x800u) != 0;
                    if ((w & 0xFFE00C1Fu) != 0xB8400002u && (w & 0xFFC0001Fu) != 0xB9400002u) continue;
                    // LDUR/LDR w2: match STUR/STR with the same base and displacement.
                    uint32_t const store = (w & ~0x1Fu) ^ 0x00400000u;
                    while (i > 0 && call - i <= 96u) {
                        if ((ins[--i] & ~0x1Fu) == store) {
                            reg = ins[i] & 0x1Fu;
                            break;
                        }
                    }
                    if (reg == 31u) return false;
                }
                return false;
            };
            auto callsMemoryCreator = [&](uintptr_t helper) {
                auto const [sz, ins, count] = img.getFuncInsns(helper, 1024u);
                (void)sz;
                for (size_t i = 0; ins && i < count; ++i) {
                    auto const br = decBBl(ins[i], helper + i * 4u);
                    if (!br || !br->isBl) continue;
                    uintptr_t const creator = img.resolveVeneer(br->target);
                    if (!img.isText(creator) || img.isPltStub(creator)) continue;
                    auto const [bytes, body, n] = img.getFuncInsns(creator, 1024u);
                    (void)bytes;
                    for (size_t j = 0; body && j < n; ++j) {
                        auto const call = decBBl(body[j], creator + j * 4u);
                        if (call && branchesToPlt(call->target, createSound) && passesOpenMemory(body, j)) return true;
                    }
                }
                return false;
            };

            using Candidates = std::vector<std::pair<int, uintptr_t>>;
            Candidates outputCands, enableCands, memoryCands;
            for (size_t idx = 0; idx < ssfSlots.size(); ++idx) {
                uintptr_t const fn = img.resolveVeneer(ssfSlots[idx]);
                if (!img.isText(fn) || img.isPltStub(fn)) continue;
                auto const [sz, ins, count] = img.getFuncInsns(fn, 2048u);
                (void)sz;
                std::array<bool, outputImports.size()> output{};
                std::array<bool, mixerImports.size()>  mixer{};
                bool checksData = false, emptyCallback = false, stackArg = false, firstCall = true;
                bool rawFormat = false;
                for (size_t i = 0; ins && i < count; ++i) {
                    uint32_t const w = ins[i];
                    if ((w & 0xFF00001Fu) == 0xB4000002u) checksData = true; // cbz x2
                    // Raw loaders save the incoming channel count (w4) and sound format (w6).
                    if ((w & 0xFFFFFFE0u) == 0x2A0403E0u || (w & 0xFFC003FFu) == 0xB90003E6u) rawFormat = true;
                    if (auto const st = decStrXUimm(w); st && st->rn == 31u && st->rt == 31u) emptyCallback = true;
                    if (auto const add = decAddXUimm(w); add && add->rd == 4u && add->rn == 31u) stackArg = true;
                    auto const br = decBBl(w, fn + i * 4u);
                    if (!br) continue;
                    for (size_t k = 0; k < output.size(); ++k)
                        output[k] = output[k] || branchesToPlt(br->target, outputImports[k]);
                    for (size_t k = 0; k < mixer.size(); ++k)
                        mixer[k] = mixer[k] || branchesToPlt(br->target, mixerImports[k]);
                    if (!br->isBl || !firstCall) continue;
                    firstCall = false;
                    // Both wrappers pass x0..x3 through. Only the non-raw overload passes an empty callable in x4.
                    if (!createSound || !checksData || rawFormat || !emptyCallback || !stackArg) continue;
                    uintptr_t const helper = img.resolveVeneer(br->target);
                    if (img.isText(helper) && !img.isPltStub(helper) && callsMemoryCreator(helper)) {
                        memoryCands.emplace_back(static_cast<int>(idx), fn);
                    }
                }
                if (std::all_of(output.begin(), output.end(), [](bool hit) { return hit; }))
                    outputCands.emplace_back(static_cast<int>(idx), fn);
                if (mixer[0] && mixer[1]) enableCands.emplace_back(static_cast<int>(idx), fn);
            }
            auto uniqueSlot = [&](Candidates const& matches, int& slot, uintptr_t& va, std::string const& name) {
                if (matches.size() == 1u) {
                    slot = matches.front().first;
                    va   = matches.front().second;
                } else {
                    out.notes.push_back(
                        "SoundSystemFMOD::" + name + ": expected 1 candidate, got " + std::to_string(matches.size())
                    );
                }
            };
            uniqueSlot(outputCands, out.ssfSetOutputDeviceSlot, out.ssfSetOutputDeviceVa, "setOutputDevice");
            uniqueSlot(enableCands, out.ssfEnableSlot, out.ssfEnableVa, "enable");
            uniqueSlot(memoryCands, out.ssfLoadFromMemorySlot, out.ssfLoadFromMemoryVa, "loadFromMemory");

            if (fmodUpdatePlt == 0) {
                out.notes.push_back("FMOD::System::update PLT stub not found");
            } else {
                struct ThunkCand {
                    int       slot = -1;
                    uintptr_t va   = 0;
                    int32_t   off  = -1;
                };
                std::vector<ThunkCand> thunkCands;
                for (size_t idx = 0u; idx < ssfSlots.size(); ++idx) {
                    uintptr_t const fn = img.resolveVeneer(ssfSlots[idx]);
                    if (!img.isText(fn) || img.isPltStub(fn) || img.funcSize(fn) > 0x20u) continue;
                    auto const [sz, insns, cnt] = img.getFuncInsns(fn, 8u);
                    (void)sz;
                    if (!insns || cnt < 3u) continue;
                    auto const ld0 = decLdrXUimm(insns[0]);
                    if (!ld0 || ld0->rt != 0u || ld0->rn != 0u || ld0->off <= 0) continue;
                    for (size_t i = 1u; i < cnt; ++i) {
                        auto const br = decBBl(insns[i], fn + i * 4u);
                        if (br && branchesToPlt(br->target, fmodUpdatePlt)) {
                            thunkCands.push_back({static_cast<int>(idx), fn, ld0->off});
                            break;
                        }
                    }
                }
                if (thunkCands.size() == 1u) {
                    out.ssfUpdateThunkSlot = thunkCands[0].slot;
                    out.ssfUpdateThunkVa   = thunkCands[0].va;
                    out.ssfFmodSystemOff   = thunkCands[0].off;
                } else {
                    out.notes.push_back(
                        "SoundSystemFMOD::updateThunk: expected 1 candidate, got " + std::to_string(thunkCands.size())
                    );
                }
            }

            if (out.ssfUpdateThunkSlot >= 0 && out.ssfFmodSystemOff >= 0) {
                int32_t const thunkVoff = out.ssfUpdateThunkSlot * 8;
                struct UpdateCand {
                    int       slot       = -1;
                    uintptr_t va         = 0;
                    int32_t   enabledOff = -1;
                };
                std::vector<UpdateCand> updCands;
                for (size_t idx = 0u; idx < ssfSlots.size(); ++idx) {
                    uintptr_t const fn = img.resolveVeneer(ssfSlots[idx]);
                    if (!img.isText(fn) || img.isPltStub(fn)) continue;
                    auto const [sz, insns, cnt] = img.getFuncInsns(fn, 1024u);
                    (void)sz;
                    if (!insns) continue;
                    bool callsThunk = false;
                    for (size_t i = 0u; i < cnt && !callsThunk; ++i) {
                        auto const br = decBrBlr(insns[i]);
                        if (!br || !br->isBlr) continue;
                        size_t const winStart = (i > 4u) ? (i - 4u) : 0u;
                        for (size_t k = i; k-- > winStart;) {
                            if (decBBl(insns[k], fn + k * 4u) || decBrBlr(insns[k]) || insns[k] == kInsnRet) break;
                            auto const ld = decLdrXUimm(insns[k]);
                            if (ld && ld->rt == br->rn && ld->off == thunkVoff) {
                                callsThunk = true;
                                break;
                            }
                        }
                    }
                    if (!callsThunk) continue;

                    // Double-guard prologue: `ldr xA, [x0, #ssfFmodSystemOff]; cbz xA; ldrb wB,
                    // [x0, #mEnabled]; ... cbz wB`.
                    int32_t      enabledOff  = -1;
                    size_t const prologueEnd = std::min<size_t>(cnt, 32u);
                    for (size_t p = 0u; p < prologueEnd && enabledOff < 0; ++p) {
                        auto const sysLd = decLdrXUimm(insns[p]);
                        if (!sysLd || sysLd->rn != 0u || sysLd->off != out.ssfFmodSystemOff) continue;
                        size_t const cbzEnd = std::min<size_t>(prologueEnd, p + 4u);
                        for (size_t q = p + 1u; q < cbzEnd && enabledOff < 0; ++q) {
                            if ((insns[q] & 0xFF000000u) != 0xB4000000u || (insns[q] & 0x1Fu) != sysLd->rt) continue;
                            size_t const enEnd = std::min<size_t>(prologueEnd, q + 6u);
                            for (size_t r = q + 1u; r < enEnd && enabledOff < 0; ++r) {
                                auto const enLd = decLdrbUimm(insns[r]);
                                if (!enLd || enLd->rn != 0u || enLd->off <= 0) continue;
                                size_t const cbzWEnd = std::min<size_t>(prologueEnd, r + 4u);
                                for (size_t s = r + 1u; s < cbzWEnd; ++s) {
                                    if ((insns[s] & 0xFF000000u) == 0x34000000u && (insns[s] & 0x1Fu) == enLd->rt) {
                                        enabledOff = enLd->off;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                    if (enabledOff >= 0) {
                        updCands.push_back({static_cast<int>(idx), fn, enabledOff});
                    }
                }
                if (updCands.size() == 1u) {
                    out.ssfUpdateSlot = updCands[0].slot;
                    out.ssfUpdateVa   = updCands[0].va;
                    out.ssfEnabledOff = updCands[0].enabledOff;
                } else {
                    out.notes.push_back(
                        "SoundSystemFMOD::update: expected 1 candidate, got " + std::to_string(updCands.size())
                    );
                }
            }

            if (fmodGetPositionPlt == 0) {
                out.notes.push_back("FMOD::Channel::getPosition PLT stub not found");
            } else {
                std::vector<std::pair<int, uintptr_t>> pauseCands;
                for (size_t idx = 0u; idx < ssfSlots.size(); ++idx) {
                    uintptr_t const fn = img.resolveVeneer(ssfSlots[idx]);
                    if (!img.isText(fn) || img.isPltStub(fn)) continue;
                    auto const [sz, insns, cnt] = img.getFuncInsns(fn, 1024u);
                    (void)sz;
                    if (!insns) continue;
                    for (size_t i = 0u; i < cnt; ++i) {
                        auto const br = decBBl(insns[i], fn + i * 4u);
                        if (br && branchesToPlt(br->target, fmodGetPositionPlt)) {
                            pauseCands.emplace_back(static_cast<int>(idx), fn);
                            break;
                        }
                    }
                }
                if (pauseCands.size() == 1u) {
                    out.ssfStreamPauseSlot = pauseCands[0].first;
                    out.ssfStreamPauseVa   = pauseCands[0].second;
                } else {
                    out.notes.push_back(
                        "SoundSystemFMOD::streamPause: expected 1 candidate, got " + std::to_string(pauseCands.size())
                    );
                }
            }
        }
    }

    // A5.4) Entity render & live pose (ActorRenderDispatcher::render6/5/3, Actor::getSpatialNetworkData)
    {
        auto const          ardXrefs = collectXrefs(hitsNoRendererFound);
        std::set<uintptr_t> r6Fns;
        for (uintptr_t xpc : ardXrefs) {
            uintptr_t const fn = img.funcBounds(xpc).first;
            if (img.isText(fn) && !img.isPltStub(fn)) {
                r6Fns.insert(fn);
            }
        }
        if (r6Fns.size() > 1u && out.vtableActorRenderDispatcher != 0) {
            auto const& ardSlots = getSlots("ActorRenderDispatcher");
            uintptr_t   ardMin   = UINTPTR_MAX;
            uintptr_t   ardMax   = 0;
            for (uintptr_t sfn : ardSlots) {
                if (img.isText(sfn) && !img.isPltStub(sfn)) {
                    ardMin = std::min(ardMin, sfn);
                    ardMax = std::max(ardMax, sfn);
                }
            }
            if (ardMin <= ardMax) {
                uintptr_t const     lo = (ardMin > 0x60000u) ? (ardMin - 0x60000u) : img.textRange.start;
                uintptr_t const     hi = ardMax + 0x60000u;
                std::set<uintptr_t> narrowed;
                for (uintptr_t fn : r6Fns) {
                    if (fn >= lo && fn <= hi) narrowed.insert(fn);
                }
                if (!narrowed.empty()) r6Fns = std::move(narrowed);
            }
        }
        if (r6Fns.size() == 1u) {
            uintptr_t const render6            = *r6Fns.begin();
            out.actorRenderDispatcherRender6Va = render6;

            std::set<uintptr_t> bCallers;
            std::set<uintptr_t> blCallers;
            auto                scanRender6Callers = [&](uintptr_t rangeLo, uintptr_t rangeHi) {
                if (rangeLo < img.textRange.start) rangeLo = img.textRange.start;
                if (rangeHi > img.textRange.end) rangeHi = img.textRange.end;
                if (rangeLo >= rangeHi) return;
                auto const*  words = reinterpret_cast<uint32_t const*>(rangeLo);
                size_t const count = static_cast<size_t>((rangeHi - rangeLo) / 4u);
                for (size_t i = 0u; i < count; ++i) {
                    uintptr_t const pc = rangeLo + i * 4u;
                    auto const      br = decBBl(words[i], pc);
                    if (!br || br->target != render6) continue;
                    uintptr_t const cfn = img.funcBounds(pc).first;
                    if (!img.isText(cfn) || img.isPltStub(cfn) || cfn == render6) continue;
                    if (br->isBl) {
                        blCallers.insert(cfn);
                    } else {
                        bCallers.insert(cfn);
                    }
                }
            };
            uintptr_t const nearLo = (render6 > 0x40000u) ? (render6 - 0x40000u) : img.textRange.start;
            uintptr_t const nearHi = render6 + 0x40000u;
            scanRender6Callers(nearLo, nearHi);
            if (bCallers.empty() || blCallers.empty()) {
                bCallers.clear();
                blCallers.clear();
                scanRender6Callers(img.textRange.start, img.textRange.end);
            }
            if (bCallers.size() == 1u) {
                out.actorRenderDispatcherRender5Va = *bCallers.begin();
            } else {
                out.notes.push_back(
                    "ActorRenderDispatcher::render5: expected 1 B caller, got " + std::to_string(bCallers.size())
                );
            }
            if (blCallers.size() == 1u) {
                out.actorRenderDispatcherRender3Va = *blCallers.begin();
            } else {
                out.notes.push_back(
                    "ActorRenderDispatcher::render3: expected 1 BL caller, got " + std::to_string(blCallers.size())
                );
            }
        } else {
            out.notes.push_back(
                "ActorRenderDispatcher::render6: expected 1 candidate, got " + std::to_string(r6Fns.size())
            );
        }

        if (cnhHandleAddItemActorVa != 0) {
            auto const [hSz, hIns, hCnt] = img.getFuncInsns(cnhHandleAddItemActorVa, 512u);
            (void)hSz;
            std::set<std::pair<uintptr_t, int32_t>> spatialCands;
            for (size_t i = 0u; hIns && i < hCnt; ++i) {
                auto const br = decBBl(hIns[i], cnhHandleAddItemActorVa + i * 4u);
                if (!br || !br->isBl) continue;
                uintptr_t const tgt = img.resolveVeneer(br->target);
                if (!img.isText(tgt) || img.isPltStub(tgt)) continue;
                auto const [tSt, tEn] = img.funcBounds(tgt);
                if (tSt != tgt || (tEn - tSt) != 8u) continue;
                auto const [tIns, tCnt] = img.getInsns(tgt, 2u);
                if (!tIns || tCnt != 2u || tIns[1] != kInsnRet) continue;
                auto const ld = decLdrXUimm(tIns[0]);
                if (ld && ld->rt == 0u && ld->rn == 0u && ld->off > 0) {
                    spatialCands.emplace(tgt, ld->off);
                }
            }
            if (spatialCands.size() == 1u) {
                out.actorGetSpatialNetworkDataVa = spatialCands.begin()->first;
                out.actorSpatialNetworkDataOff   = spatialCands.begin()->second;
            } else {
                out.notes.push_back(
                    "Actor::getSpatialNetworkData: expected 1 candidate, got " + std::to_string(spatialCands.size())
                );
            }
        } else {
            out.notes.push_back("CNH::handle(AddItemActorPacket) not resolved");
        }

        std::set<int32_t> catOffCands;
        for (uintptr_t fn : acSlots) {
            if (!img.isText(fn)) continue;
            auto const [fSz, fIns, fCnt] = img.getFuncInsns(fn, 2048u);
            (void)fSz;
            for (size_t i = 0u; fIns && i + 4u < fCnt; ++i) {
                uintptr_t const pc  = fn + i * 4u;
                auto const      cbz = decCbzX(fIns[i], pc);
                if (!cbz || cbz->reg == 31u) continue;
                auto const ld1 = decLdrWUimm(fIns[i + 1u]);
                if (!ld1 || ld1->rt == 31u || ld1->rn == 31u || ld1->off <= 0) continue;
                auto const tbz = decTbzBit0W(fIns[i + 2u], pc + 8u, false);
                if (!tbz || tbz->reg != ld1->rt || tbz->target != cbz->target) continue;
                auto const ld2 = decLdrbUimm(fIns[i + 3u]);
                if (!ld2 || ld2->rt != ld1->rt || ld2->rn != cbz->reg || ld2->off != ld1->off) continue;
                auto const tbnz = decTbzBit0W(fIns[i + 4u], pc + 16u, true);
                if (!tbnz || tbnz->reg != ld1->rt || tbnz->target != cbz->target) continue;
                catOffCands.insert(ld1->off);
            }
        }
        if (catOffCands.size() == 1u) {
            out.actorCategoriesOff = *catOffCands.begin();
        } else {
            out.notes.push_back("Actor::mCategories: expected 1 candidate, got " + std::to_string(catOffCands.size()));
        }
    }

    // A5.4b) SubChunk reset & LevelChunk deserializers
    {
        if (out.subChunkStateGetVa != 0) {
            uintptr_t const memsetPlt = img.findPltStubBySymbol("memset");
            uintptr_t const scanLo =
                (out.subChunkStateGetVa > 0x20000u) ? (out.subChunkStateGetVa - 0x20000u) : img.textRange.start;
            uintptr_t const scanHi = std::min(img.textRange.end, out.subChunkStateGetVa + 0x20000u);

            std::unordered_map<uintptr_t, int> resetLightHits;
            if (scanLo + 16u < scanHi) {
                auto const*  words = reinterpret_cast<uint32_t const*>(scanLo);
                size_t const count = static_cast<size_t>((scanHi - scanLo) / 4u);
                for (size_t i = 0u; i + 4u < count; ++i) {
                    // mov w1, #0xff (0x52801fe1); mov w2, #0x800 (0x52810002)
                    if (words[i] != 0x52801FE1u || words[i + 1u] != 0x52810002u) continue;
                    bool callsMemset = false;
                    for (size_t k = 2u; k <= 4u && i + k < count; ++k) {
                        uintptr_t const bpc = scanLo + (i + k) * 4u;
                        auto const      br  = decBBl(words[i + k], bpc);
                        if (!br) continue;
                        uintptr_t const tgt = img.resolveVeneer(br->target);
                        if ((memsetPlt != 0 && tgt == memsetPlt) || (memsetPlt == 0 && img.isPltStub(tgt))) {
                            callsMemset = true;
                            break;
                        }
                    }
                    if (!callsMemset) continue;
                    uintptr_t const fn = img.funcBounds(scanLo + i * 4u).first;
                    if (img.isText(fn) && !img.isPltStub(fn)) {
                        ++resetLightHits[fn];
                    }
                }
            }

            std::vector<uintptr_t> rlCands;
            for (auto const& [fn, hitCnt] : resetLightHits) {
                if (hitCnt < 2) continue;
                auto const [fSz, fIns, fCnt] = img.getFuncInsns(fn, 128u);
                (void)fSz;
                bool hasLdr8  = false;
                bool hasLdr10 = false;
                for (size_t j = 0u; fIns && j < fCnt; ++j) {
                    if (fIns[j] == 0xF9400660u) hasLdr8 = true;  // ldr x0, [x19, #8]
                    if (fIns[j] == 0xF9400A60u) hasLdr10 = true; // ldr x0, [x19, #0x10]
                }
                if (hasLdr8 && hasLdr10) {
                    rlCands.push_back(fn);
                }
            }
            if (rlCands.size() == 1u) {
                out.subChunkResetLightsVa = rlCands[0];

                uintptr_t const rlLo = (out.subChunkResetLightsVa > 0x20000u) ? (out.subChunkResetLightsVa - 0x20000u)
                                                                              : img.textRange.start;
                uintptr_t const rlHi = std::min(img.textRange.end, out.subChunkResetLightsVa + 0x20000u);
                std::set<uintptr_t> callers;
                if (rlLo < rlHi) {
                    auto const*  words = reinterpret_cast<uint32_t const*>(rlLo);
                    size_t const count = static_cast<size_t>((rlHi - rlLo) / 4u);
                    for (size_t i = 0u; i < count; ++i) {
                        uintptr_t const pc = rlLo + i * 4u;
                        auto const      br = decBBl(words[i], pc);
                        if (!br) continue;
                        if (img.resolveVeneer(br->target) == out.subChunkResetLightsVa) {
                            uintptr_t const cfn = img.funcBounds(pc).first;
                            if (img.isText(cfn) && !img.isPltStub(cfn) && cfn != out.subChunkResetLightsVa) {
                                callers.insert(cfn);
                            }
                        }
                    }
                }
                std::set<uintptr_t> resetCands;
                std::set<uintptr_t> uniformCands;
                for (uintptr_t cfn : callers) {
                    auto const [cSz, cIns, cCnt] = img.getFuncInsns(cfn, 256u);
                    (void)cSz;
                    bool hasCbzX1     = false;
                    bool hasStrXzr38  = false;
                    bool hasLdrbOff64 = false;
                    for (size_t j = 0u; cIns && j < cCnt; ++j) {
                        if ((cIns[j] & 0xFF00001Fu) == 0xB4000001u) hasCbzX1 = true;
                        if (cIns[j] == 0xF9001E7Fu) hasStrXzr38 = true;
                        if (auto const lb = decLdrbUimm(cIns[j]); lb && lb->rn == 0u && lb->off == 0x64) {
                            hasLdrbOff64 = true;
                        }
                    }
                    if (hasCbzX1 && hasStrXzr38) {
                        resetCands.insert(cfn);
                    } else if (hasLdrbOff64) {
                        uniformCands.insert(cfn);
                    }
                }
                if (resetCands.size() == 1u) {
                    out.subChunkResetVa = *resetCands.begin();
                } else {
                    out.notes.push_back(
                        "SubChunk::reset: expected 1 candidate, got " + std::to_string(resetCands.size())
                    );
                }
                if (uniformCands.size() == 1u) {
                    out.subChunkSetBlocksToUniformVa = *uniformCands.begin();
                } else {
                    out.notes.push_back(
                        "SubChunk::setBlocksToUniform: expected 1 candidate, got " + std::to_string(uniformCands.size())
                    );
                }
            } else {
                out.notes.push_back(
                    "SubChunk::resetLights: expected 1 candidate, got " + std::to_string(rlCands.size())
                );
            }
        } else {
            out.notes.push_back("SubChunk::resetLights skipped: subChunkStateGetVa unresolved");
        }

        if (out.cnhHandleLevelChunkVa != 0) {
            auto const [lcSz, lcIns, lcCnt] = img.getFuncInsns(out.cnhHandleLevelChunkVa, 1024u);
            (void)lcSz;
            std::set<uintptr_t> visitedTables;
            uintptr_t           regVals[32]{};
            bool                regValid[32]{};
            for (size_t i = 0u; lcIns && i < lcCnt; ++i) {
                uintptr_t const pc = out.cnhHandleLevelChunkVa + i * 4u;
                if (auto const ad = decAdrp(lcIns[i], pc)) {
                    if (ad->rd < 31u) {
                        regVals[ad->rd]  = ad->page;
                        regValid[ad->rd] = true;
                    }
                    continue;
                }
                if (auto const add = decAddXUimm(lcIns[i]); add && add->rn < 31u && regValid[add->rn]) {
                    uintptr_t const addr = regVals[add->rn] + static_cast<uintptr_t>(add->imm);
                    if (add->rd < 31u) {
                        regVals[add->rd]  = addr;
                        regValid[add->rd] = true;
                    }
                    if ((addr & 7u) == 0u && addr >= img.relroRange.start && addr + 0x38u <= img.relroRange.end) {
                        visitedTables.insert(addr);
                    }
                }
            }

            std::set<uintptr_t>                     deserSubChunkCands;
            std::set<uintptr_t>                     deserBiomesCands;
            std::set<uintptr_t>                     deserBorderCands;
            std::set<std::pair<uintptr_t, int32_t>> getSubChunkCands;

            auto hasSmaddlOrUmaddl = [](uint32_t const* ins, size_t cnt, int32_t* outStride) -> bool {
                int32_t movzImm[32];
                std::fill(std::begin(movzImm), std::end(movzImm), -1);
                for (size_t i = 0u; ins && i < cnt; ++i) {
                    uint32_t const w = ins[i];
                    if (auto const mz = decMovzW(w); mz && mz->rd < 31u) {
                        movzImm[mz->rd] = static_cast<int32_t>(mz->imm16);
                    }
                    if ((w & 0xFF608000u) == 0x9B200000u && ((w >> 10) & 0x1Fu) != 31u) {
                        if (outStride) {
                            uint8_t const rn = static_cast<uint8_t>((w >> 5) & 0x1Fu);
                            uint8_t const rm = static_cast<uint8_t>((w >> 16) & 0x1Fu);
                            int32_t const s1 = (rn < 31u) ? movzImm[rn] : -1;
                            int32_t const s2 = (rm < 31u) ? movzImm[rm] : -1;
                            if (s2 >= 0x20 && s2 <= 0x400) {
                                *outStride = s2;
                            } else if (s1 >= 0x20 && s1 <= 0x400) {
                                *outStride = s1;
                            }
                        }
                        return true;
                    }
                }
                return false;
            };

            for (uintptr_t vtAddr : visitedTables) {
                uintptr_t const rawFn =
                    static_cast<uintptr_t>(img.readRelroU64(vtAddr + 0x30u)) & 0x00FFFFFFFFFFFFFFULL;
                uintptr_t const slot6 = img.resolveVeneer(rawFn);
                if (!img.isText(slot6) || img.isPltStub(slot6)) continue;

                auto const [lSz, lIns, lCnt] = img.getFuncInsns(slot6, 1024u);
                (void)lSz;
                if (!lIns) continue;

                for (size_t j = 0u; j < lCnt; ++j) {
                    auto const br = decBBl(lIns[j], slot6 + j * 4u);
                    if (!br || !br->isBl) continue;
                    uintptr_t const tgt = img.resolveVeneer(br->target);
                    if (!img.isText(tgt) || img.isPltStub(tgt)) continue;

                    // 1) deserializeSubChunk: preceded by mov x3,xzr; mov x4,xzr; mov x5,xzr
                    if (j >= 3u) {
                        bool hasX3 = false;
                        bool hasX4 = false;
                        bool hasX5 = false;
                        for (size_t k = (j >= 5u ? j - 5u : 0u); k < j; ++k) {
                            if (lIns[k] == 0xAA1F03E3u) hasX3 = true;
                            if (lIns[k] == 0xAA1F03E4u) hasX4 = true;
                            if (lIns[k] == 0xAA1F03E5u) hasX5 = true;
                        }
                        if (hasX3 && hasX4 && hasX5) {
                            deserSubChunkCands.insert(tgt);
                            // 2) deserializeBiomes: next BL within 16 insns preceded by mov w2, #1
                            size_t const bEnd = std::min(lCnt, j + 16u);
                            for (size_t k = j + 1u; k < bEnd; ++k) {
                                auto const br2 = decBBl(lIns[k], slot6 + k * 4u);
                                if (!br2 || !br2->isBl) continue;
                                if (lIns[k - 1u] == 0x52800022u) {
                                    uintptr_t const bt = img.resolveVeneer(br2->target);
                                    if (img.isText(bt) && !img.isPltStub(bt)) {
                                        deserBiomesCands.insert(bt);
                                    }
                                }
                                break;
                            }
                        }
                    }

                    // 3) deserializeBorderBlocks: small function (0x40..0x100) with and #0xff + strb w, [x, x]
                    auto const [tSt, tEn] = img.funcBounds(tgt);
                    size_t const tLen     = (tEn > tSt) ? static_cast<size_t>(tEn - tSt) : 0u;
                    if (tSt == tgt && tLen >= 0x40u && tLen <= 0x100u) {
                        auto const [tIns, tCnt] = img.getInsns(tgt, tLen / 4u);
                        bool hasAndFf           = false;
                        bool hasStrbReg         = false;
                        for (size_t k = 0u; tIns && k < tCnt; ++k) {
                            if ((tIns[k] & 0xFFFFFC00u) == 0x92401C00u) hasAndFf = true;
                            if ((tIns[k] & 0xFFE0FC00u) == 0x38206800u) hasStrbReg = true;
                        }
                        if (hasAndFf && hasStrbReg) {
                            deserBorderCands.insert(tgt);
                        }
                    }

                    // 4) getSubChunks -> next FDE getSubChunk + subChunkStride
                    if (tSt == tgt && tLen >= 0x40u && tLen <= 0x200u) {
                        auto const [gIns, gCnt] = img.getInsns(tgt, tLen / 4u);
                        if (hasSmaddlOrUmaddl(gIns, gCnt, nullptr)) {
                            uintptr_t const nextFn = tEn;
                            if (img.isText(nextFn) && !img.isPltStub(nextFn)) {
                                auto const [nSz, nIns, nCnt] = img.getFuncInsns(nextFn, 128u);
                                (void)nSz;
                                int32_t stride = -1;
                                if (hasSmaddlOrUmaddl(nIns, nCnt, &stride) && stride > 0) {
                                    getSubChunkCands.emplace(nextFn, stride);
                                }
                            }
                        }
                    }
                }
            }

            if (deserSubChunkCands.size() == 1u) {
                out.levelChunkDeserializeSubChunkVa = *deserSubChunkCands.begin();
            } else {
                out.notes.push_back(
                    "LevelChunk::deserializeSubChunk: expected 1 candidate, got "
                    + std::to_string(deserSubChunkCands.size())
                );
            }
            if (deserBiomesCands.size() == 1u) {
                out.levelChunkDeserializeBiomesVa = *deserBiomesCands.begin();
            } else {
                out.notes.push_back(
                    "LevelChunk::deserializeBiomes: expected 1 candidate, got "
                    + std::to_string(deserBiomesCands.size())
                );
            }
            if (deserBorderCands.size() == 1u) {
                out.levelChunkDeserializeBorderBlocksVa = *deserBorderCands.begin();
            } else {
                out.notes.push_back(
                    "LevelChunk::deserializeBorderBlocks: expected 1 candidate, got "
                    + std::to_string(deserBorderCands.size())
                );
            }
            if (getSubChunkCands.size() == 1u) {
                out.levelChunkGetSubChunkVa = getSubChunkCands.begin()->first;
                out.subChunkStride          = getSubChunkCands.begin()->second;
            } else {
                out.notes.push_back(
                    "LevelChunk::getSubChunk: expected 1 candidate, got " + std::to_string(getSubChunkCands.size())
                );
            }
        } else {
            out.notes.push_back("LevelChunk deserializers skipped: cnhHandleLevelChunkVa unresolved");
        }
    }

    // A5.6) ResourcePackRepository & accessors (optional)
    {
        if (!rprBindVts.empty() && !mgSlots.empty()) {
            auto const bindXrefs   = collectXrefs(rprBindVts);
            auto const mgSlotCands = resolveBindPmfVtableSlot(img, rprBindVts, bindXrefs, mgSlots.size());
            if (mgSlotCands.size() == 1u) {
                int const       slot = *mgSlotCands.begin();
                uintptr_t const fn   = mgSlots[static_cast<size_t>(slot)];
                if (img.isText(fn)) {
                    out.mgGetResourcePackRepoSlot = slot;
                    out.mgGetResourcePackRepoVa   = fn;
                    auto const [ins2, cnt2]       = img.getInsns(fn, 2u);
                    if (cnt2 == 2u && ins2[1] == kInsnRet) {
                        if (auto const d0 = decLdrXUimm(ins2[0]); d0 && d0->rt == 0u && d0->rn == 0u) {
                            out.mgResourcePackRepoOff = d0->off;
                        }
                    }
                    if (out.mgResourcePackRepoOff < 0) {
                        out.notes.push_back("MinecraftGame::mResourcePackRepository offset not decoded");
                    }
                }
            } else {
                out.notes.push_back(
                    "MinecraftGame::getResourcePackRepository: expected 1 slot, got "
                    + std::to_string(mgSlotCands.size())
                );
            }
        } else {
            out.notes.push_back("MinecraftGame::getResourcePackRepository: bind RTTI vtable absent");
        }

        if (out.mgGetResourcePackRepoSlot >= 0 && out.ciMinecraftGameOff >= 0 && !ciSlots.empty()) {
            int32_t const    wantVoff = out.mgGetResourcePackRepoSlot * 8;
            std::vector<int> ciCands;
            for (size_t idx = 0u; idx < ciSlots.size(); ++idx) {
                uintptr_t const fn = ciSlots[idx];
                if (!img.isText(fn)) continue;
                auto const [ins4, cnt4] = img.getInsns(fn, 4u);
                if (cnt4 != 4u) continue;
                auto const d0 = decLdrXUimm(ins4[0]);
                auto const d1 = decLdrXUimm(ins4[1]);
                auto const d2 = decLdrXUimm(ins4[2]);
                auto const b3 = decBrBlr(ins4[3]);
                if (d0 && d0->rt == 0u && d0->rn == 0u && d0->off == out.ciMinecraftGameOff && d1 && d1->rn == 0u
                    && d1->off == 0 && d2 && d2->rn == d1->rt && d2->off == wantVoff && b3 && !b3->isBlr
                    && b3->rn == d2->rt) {
                    ciCands.push_back(static_cast<int>(idx));
                }
            }
            if (ciCands.size() == 1u) {
                out.ciGetResourcePackRepoSlot = ciCands[0];
                out.ciGetResourcePackRepoVa   = ciSlots[static_cast<size_t>(ciCands[0])];
            } else {
                out.notes.push_back(
                    "ClientInstance::getResourcePackRepository: expected 1 slot, got " + std::to_string(ciCands.size())
                );
            }
        }

        auto const& rprSlots = getSlots("ResourcePackRepository");
        if (out.vtableResourcePackRepository != 0 && !rprSlots.empty()) {
            std::vector<RprSlotInfo> slotInfos;
            slotInfos.reserve(rprSlots.size());
            std::unordered_map<int, std::vector<int>> tailCallers;
            std::vector<int>                          loadedCands;
            for (size_t s = 0u; s < rprSlots.size(); ++s) {
                if (matchesRprIsResourcePackLoaded(img, rprSlots[s])) loadedCands.push_back(static_cast<int>(s));
                slotInfos.push_back(analyzeRprSlot(img, rprSlots[s], rprSlots.size()));
                std::set<int> uniqBr(slotInfos.back().brSlots.begin(), slotInfos.back().brSlots.end());
                for (int tgt : uniqBr) {
                    tailCallers[tgt].push_back(static_cast<int>(s));
                }
            }

            if (loadedCands.size() == 1u) {
                out.rprIsResourcePackLoadedSlot = loadedCands[0];
                out.rprIsResourcePackLoadedVa   = rprSlots[static_cast<size_t>(loadedCands[0])];
            } else {
                out.notes.push_back(
                    "ResourcePackRepository::isResourcePackLoaded: expected 1 slot, got "
                    + std::to_string(loadedCands.size())
                );
            }

            std::vector<int> refreshCands;
            for (auto const& [tgtSlot, callers] : tailCallers) {
                if (callers.size() < 2u) continue;
                int smallSingleBlr = 0;
                for (int cs : callers) {
                    auto const& ci = slotInfos[static_cast<size_t>(cs)];
                    if (ci.size > 0u && ci.size <= 0x48u && ci.blrSlots.size() == 1u) {
                        ++smallSingleBlr;
                    }
                }
                if (smallSingleBlr >= 2) {
                    refreshCands.push_back(tgtSlot);
                }
            }

            if (refreshCands.size() == 1u) {
                out.rprRefreshPacksSlot = refreshCands[0];
                out.rprRefreshPacksVa   = rprSlots[static_cast<size_t>(refreshCands[0])];

                struct WorldPackPair {
                    int     wrapperSlot  = -1;
                    int     subSlot      = -1;
                    int32_t worldPathOff = -1;
                };
                std::vector<WorldPackPair> worldPackCands;
                for (int cs : tailCallers[out.rprRefreshPacksSlot]) {
                    auto const& ci = slotInfos[static_cast<size_t>(cs)];
                    if (ci.size == 0u || ci.size > 0x48u || ci.blrSlots.size() != 1u) continue;
                    int const   subSlot = ci.blrSlots[0];
                    auto const& si      = slotInfos[static_cast<size_t>(subSlot)];
                    if (!si.readsX2BeforeFirstCall && si.x0ThisAddOffs.size() == 1u) {
                        worldPackCands.push_back(WorldPackPair{cs, subSlot, si.x0ThisAddOffs[0]});
                    }
                }
                if (worldPackCands.size() == 1u) {
                    out.rprAddWorldResourcePacksSlot = worldPackCands[0].wrapperSlot;
                    out.rprAddWorldResourcePacksVa   = rprSlots[static_cast<size_t>(worldPackCands[0].wrapperSlot)];
                    out.rprAddWorldPackSourceSlot    = worldPackCands[0].subSlot;
                    out.rprAddWorldPackSourceVa      = rprSlots[static_cast<size_t>(worldPackCands[0].subSlot)];
                    out.rprCurrentWorldPathOff       = worldPackCands[0].worldPathOff;
                } else {
                    out.notes.push_back(
                        "ResourcePackRepository::addWorldResourcePacks/addWorldPackSource: expected 1 pair, got "
                        + std::to_string(worldPackCands.size())
                    );
                }
            } else {
                out.notes.push_back(
                    "ResourcePackRepository::refreshPacks: expected 1 slot, got " + std::to_string(refreshCands.size())
                );
            }

            if (out.rprCurrentWorldPathOff >= 0) {
                std::vector<int> removeCands;
                for (size_t s = 0u; s < slotInfos.size(); ++s) {
                    auto const& si = slotInfos[s];
                    if (si.hasAnyIndirectBranch || si.x0ThisAddOffs.size() < 2u) continue;
                    if (std::find(si.x0ThisAddOffs.begin(), si.x0ThisAddOffs.end(), out.rprCurrentWorldPathOff)
                        != si.x0ThisAddOffs.end()) {
                        removeCands.push_back(static_cast<int>(s));
                    }
                }
                if (removeCands.size() == 1u) {
                    out.rprRemovePacksLoadedFromWorldSlot = removeCands[0];
                    out.rprRemovePacksLoadedFromWorldVa   = rprSlots[static_cast<size_t>(removeCands[0])];
                } else {
                    out.notes.push_back(
                        "ResourcePackRepository::removePacksLoadedFromWorld: expected 1 slot, got "
                        + std::to_string(removeCands.size())
                    );
                }
            }
        }
    }

    resolveGlExport(img, out, bgfxGlSlots);
    resolvePhase1ChunkMovePacketAnchors(img, out);
    resolvePhase1PlayerGamePacketAnchors(img, out);
    resolvePhase2EnvActorPacketAnchors(img, out);
    resolvePhase2UiContainerPacketAnchors(img, out);
    resolveRemapCorePacketAnchors(img, out);
    resolveRemapExtPacketAnchors(img, out);

    out.majorLine = detectMajorLine(out);

    auto const t1 = std::chrono::steady_clock::now();
    out.resolveMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    if (emitLogs) {
        logAnchorStats(out);
    }
    return out;
}

} // namespace

// One row per counted anchor. Unresolved means the field still holds its default:
// int / int32_t slots and offsets are -1; uintptr_t / size_t pointers, vtables and int slot counts are 0.
// The two lists exist so each predicate compares against the field's own default.
#define PLAYBACK_ANCHOR_PTR_FIELDS(X)                                                                                  \
    X(vtableClientInstance)                                                                                            \
    X(vtableMinecraftGame)                                                                                             \
    X(vtableMinecraft)                                                                                                 \
    X(vtableLevel)                                                                                                     \
    X(vtableServerLevel)                                                                                               \
    X(vtableMultiPlayerLevel)                                                                                          \
    X(vtableDimension)                                                                                                 \
    X(vtableTheEndDimension)                                                                                           \
    X(vtableLocalPlayer)                                                                                               \
    X(vtablePlayer)                                                                                                    \
    X(vtableServerPlayer)                                                                                              \
    X(vtableActor)                                                                                                     \
    X(vtableSceneStack)                                                                                                \
    X(vtableBlockSource)                                                                                               \
    X(vtableStringByteInput)                                                                                           \
    X(vtableCompoundTag)                                                                                               \
    X(vtableItemStack)                                                                                                 \
    X(vtableItemStackBase)                                                                                             \
    X(vtableOptions)                                                                                                   \
    X(vtableLevelRenderer)                                                                                             \
    X(vtableLevelRendererPlayer)                                                                                       \
    X(vtableLevelRendererCamera)                                                                                       \
    X(vtableLoopbackPacketSender)                                                                                      \
    X(vtableReadOnlyBinaryStream)                                                                                      \
    X(vtableBinaryStream)                                                                                              \
    X(vtableNetEventCallback)                                                                                          \
    X(vtableClientNetworkHandler)                                                                                      \
    X(vtableSoundSystemFMOD)                                                                                           \
    X(vtableBgfxRendererContextGL)                                                                                     \
    X(vtablePacket)                                                                                                    \
    X(vtableGuiData)                                                                                                   \
    X(ciSlotCount)                                                                                                     \
    X(mgSlotCount)                                                                                                     \
    X(mcSlotCount)                                                                                                     \
    X(levelSlotCount)                                                                                                  \
    X(serverLevelSlotCount)                                                                                            \
    X(clientLevelSlotCount)                                                                                            \
    X(dimensionSlotCount)                                                                                              \
    X(theEndDimensionSlotCount)                                                                                        \
    X(lpSlotCount)                                                                                                     \
    X(playerSlotCount)                                                                                                 \
    X(serverPlayerSlotCount)                                                                                           \
    X(actorSlotCount)                                                                                                  \
    X(sceneStackSlotCount)                                                                                             \
    X(blockSourceSlotCount)                                                                                            \
    X(optionsSlotCount)                                                                                                \
    X(lrSlotCount)                                                                                                     \
    X(lrpSlotCount)                                                                                                    \
    X(lrcSlotCount)                                                                                                    \
    X(lpsSlotCount)                                                                                                    \
    X(necSlotCount)                                                                                                    \
    X(cnhSlotCount)                                                                                                    \
    X(ssfSlotCount)                                                                                                    \
    X(bgfxGlSlotCount)                                                                                                 \
    X(mscSlotCount)                                                                                                    \
    X(smscSlotCount)                                                                                                   \
    X(msmSlotCount)                                                                                                    \
    X(llcSlotCount)                                                                                                    \
    X(ciUpdateVa)                                                                                                      \
    X(scopedItemRegistryCtorVa)                                                                                        \
    X(scopedItemRegistryDtorVa)                                                                                        \
    X(itemRegistryGetVa)                                                                                               \
    X(weakPtrReleaseWeakVa)                                                                                            \
    X(ciGetLocalPlayerVa)                                                                                              \
    X(ciGetMinecraftGameVa)                                                                                            \
    X(ciGetLevelVa)                                                                                                    \
    X(ciGetLevelConstVa)                                                                                               \
    X(mcGetLevelVa)                                                                                                    \
    X(ciIsLeaveGameDoneVa)                                                                                             \
    X(ciGetOptionsVa)                                                                                                  \
    X(ciGetOptionsConstVa)                                                                                             \
    X(ciGetLevelRendererVa)                                                                                            \
    X(ciSetCameraEntityVa)                                                                                             \
    X(ciGetCameraEntityVa)                                                                                             \
    X(ciSetCameraTargetEntityVa)                                                                                       \
    X(ciGetCameraTargetEntityVa)                                                                                       \
    X(ciIsInGameVa)                                                                                                    \
    X(ciIsShowingMenuVa)                                                                                               \
    X(ciIsProgressScreenVa)                                                                                            \
    X(ciIsWorldLoadingProgressScreenVa)                                                                                \
    X(ciRequestLeaveGameVa)                                                                                            \
    X(ciRequestLeaveGameAsyncVa)                                                                                       \
    X(ciGetGuiDataVa)                                                                                                  \
    X(ciOnGameEventNotificationVa)                                                                                     \
    X(clientInstanceOnTickVa)                                                                                          \
    X(mcUpdateVa)                                                                                                      \
    X(mcUpdateGraphicsVa)                                                                                              \
    X(mcOuterUpdateVa)                                                                                                 \
    X(mcSetSimTimePauseVa)                                                                                             \
    X(mcSetSimTimeScaleVa)                                                                                             \
    X(mcGetSimPausedVa)                                                                                                \
    X(timerGetTimeScaleVa)                                                                                             \
    X(timerSetTimeScaleVa)                                                                                             \
    X(timerAdvanceTimeVa)                                                                                              \
    X(subChunkStateGetVa)                                                                                              \
    X(subChunkStateSetVa)                                                                                              \
    X(levelTickVa)                                                                                                     \
    X(levelSetTimeVa)                                                                                                  \
    X(levelSetSimPausedVa)                                                                                             \
    X(clientLevelGetDimensionVa)                                                                                       \
    X(serverLevelGetOrCreateDimensionVa)                                                                               \
    X(serverLevelGetPlayerByUuidVa)                                                                                    \
    X(serverPlayerChangeDimensionVa)                                                                                   \
    X(levelRequestPlayerChangeDimensionVa)                                                                             \
    X(serverLevelSubTickVa)                                                                                            \
    X(clientLevelTickVa)                                                                                               \
    X(sceneStackGetTopScreenNameVa)                                                                                    \
    X(ciGetCurrentSceneStackVa)                                                                                        \
    X(sceneStackSchedulePopVa)                                                                                         \
    X(sceneStackGetScheduledPopCountVa)                                                                                \
    X(levelFetchEntityVa)                                                                                              \
    X(levelGetRuntimeEntityVa)                                                                                         \
    X(blockSourceSetBlockVa)                                                                                           \
    X(blockSourceSetExtraBlockVa)                                                                                      \
    X(compoundTagDeletingDtorVa)                                                                                       \
    X(nbtIoReadVa)                                                                                                     \
    X(tryGetBlockFromNbtVa)                                                                                            \
    X(itemStackDtorVa)                                                                                                 \
    X(itemStackBaseLoadVa)                                                                                             \
    X(itemStackFromTagVa)                                                                                              \
    X(actorSetArmorVa)                                                                                                 \
    X(actorSetCarriedItemVa)                                                                                           \
    X(actorSetOffhandSlotVa)                                                                                           \
    X(actorGetDimensionBlockSourceVa)                                                                                  \
    X(dimGetBlockSourceVa)                                                                                             \
    X(blockSourceGetBlockEntityVa)                                                                                     \
    X(blockSourceClipVa)                                                                                               \
    X(hitResultWeakRefReleaseVa)                                                                                       \
    X(actorGetPositionVa)                                                                                              \
    X(actorGetYawLeafVa)                                                                                               \
    X(actorGetInterpolatedRotationVa)                                                                                  \
    X(actorTeleportToVa)                                                                                               \
    X(playerTeleportToVa)                                                                                              \
    X(localPlayerTeleportToVa)                                                                                         \
    X(lpLocalPlayerTurnVa)                                                                                             \
    X(lpApplyTurnDeltaVa)                                                                                              \
    X(dimensionGetIdVa)                                                                                                \
    X(dimensionTypeGetterVa)                                                                                           \
    X(actorLerpMotionVa)                                                                                               \
    X(actorSetPosVa)                                                                                                   \
    X(actorSetPosImplVa)                                                                                               \
    X(actorSetRotVa)                                                                                                   \
    X(actorGetPosPrevVa)                                                                                               \
    X(actorGetPosDeltaVa)                                                                                              \
    X(lrGetLevelRendererPlayerVa)                                                                                      \
    X(lrcCameraPosUpdaterVa)                                                                                           \
    X(lrpPreRenderUpdateVa)                                                                                            \
    X(lrcRenderVa)                                                                                                     \
    X(lrpGetFovVa)                                                                                                     \
    X(lrpSetupCameraVa)                                                                                                \
    X(lrRenderLevelVa)                                                                                                 \
    X(particleEngineTickVa)                                                                                            \
    X(itemInHandRendererTickVa)                                                                                        \
    X(optionsSetPlayerViewPerspectiveVa)                                                                               \
    X(optionsGetPlayerViewPerspectiveVa)                                                                               \
    X(optionsGetHideHudVa)                                                                                             \
    X(optionsSetHideHudVa)                                                                                             \
    X(vtableMinecraftScreenController)                                                                                 \
    X(vtableStartMenuScreenController)                                                                                 \
    X(vtableMinecraftScreenModel)                                                                                      \
    X(mscTickVa)                                                                                                       \
    X(smscTickVa)                                                                                                      \
    X(msmStartLocalServerAsyncVa)                                                                                      \
    X(levelSettingsDefaultCtorVa)                                                                                      \
    X(levelSettingsFromLevelDataCtorVa)                                                                                \
    X(levelSettingsDtorVa)                                                                                             \
    X(vtableMinecraftGameServerStartup)                                                                                \
    X(igssCanStartLocalServerVa)                                                                                       \
    X(igssStartLocalServerAsyncVa)                                                                                     \
    X(igssIsInServerVa)                                                                                                \
    X(mgGetLevelListCacheVa)                                                                                           \
    X(mgGetServerInstanceVa)                                                                                           \
    X(mgIsInServerVa)                                                                                                  \
    X(vtableLevelListCache)                                                                                            \
    X(loopbackSendVa)                                                                                                  \
    X(loopbackSendToServerVa)                                                                                          \
    X(loopbackSendToClientVa)                                                                                          \
    X(mcPacketsCreatePacketVa)                                                                                         \
    X(cnhHandleMovePlayerVa)                                                                                           \
    X(cnhHandleLevelChunkVa)                                                                                           \
    X(cnhHandleSetTimeVa)                                                                                              \
    X(cnhHandleStartGameVa)                                                                                            \
    X(cnhHandleAddActorVa)                                                                                             \
    X(cnhHandleAddPlayerVa)                                                                                            \
    X(vtableScreenController)                                                                                          \
    X(scSlotCount)                                                                                                     \
    X(vtablePauseScreenController)                                                                                     \
    X(pscSlotCount)                                                                                                    \
    X(vtableHudScreenController)                                                                                       \
    X(hscSlotCount)                                                                                                    \
    X(scHandleEventVa)                                                                                                 \
    X(scBind4Va)                                                                                                       \
    X(hscTickVa)                                                                                                       \
    X(uiPropertyBagSetBoolVa)                                                                                          \
    X(uiPropertyBagSetStringVa)                                                                                        \
    X(msmLeaveScreenVa)                                                                                                \
    X(theEndDimensionTickVa)                                                                                           \
    X(worldClockSetStoppedVa)                                                                                          \
    X(dimensionGetTimeOfDayVa)                                                                                         \
    X(lrpTickRainVa)                                                                                                   \
    X(vtableRemotePlayer)                                                                                              \
    X(vtableActorRenderDispatcher)                                                                                     \
    X(ardExtractRenderTextObjectsVa)                                                                                   \
    X(vtableContainerScreenController)                                                                                 \
    X(vtableUIScene)                                                                                                   \
    X(steadyClockNowPltVa)                                                                                             \
    X(screenViewRenderVa)                                                                                              \
    X(gameRendererRenderCurrentFrameVa)                                                                                \
    X(gameRendererSetLowFreqUIRenderVa)                                                                                \
    X(ciSetThrottlingVa)                                                                                               \
    X(sceneClearPassCreateVa)                                                                                          \
    X(sceneClearPassExecuteVa)                                                                                         \
    X(bgfxSetViewClearVa)                                                                                              \
    X(lrcRenderSkyVa)                                                                                                  \
    X(lrcRenderCloudsVa)                                                                                               \
    X(vtableParticleEngine)                                                                                            \
    X(particleEngineClearVa)                                                                                           \
    X(vtableParticleSystemEngine)                                                                                      \
    X(particleSystemEngineClearVa)                                                                                     \
    X(renderChunkClearMeshDataVa)                                                                                      \
    X(renderChunkGeometryResetVa)                                                                                      \
    X(renderChunkEndRebuildVa)                                                                                         \
    X(ssfUpdateThunkVa)                                                                                                \
    X(ssfUpdateVa)                                                                                                     \
    X(ssfStreamPauseVa)                                                                                                \
    X(ssfSetOutputDeviceVa)                                                                                            \
    X(ssfEnableVa)                                                                                                     \
    X(ssfLoadFromMemoryVa)                                                                                             \
    X(actorRenderDispatcherRender6Va)                                                                                  \
    X(actorRenderDispatcherRender5Va)                                                                                  \
    X(actorRenderDispatcherRender3Va)                                                                                  \
    X(actorGetSpatialNetworkDataVa)                                                                                    \
    X(subChunkResetLightsVa)                                                                                           \
    X(subChunkResetVa)                                                                                                 \
    X(subChunkSetBlocksToUniformVa)                                                                                    \
    X(levelChunkDeserializeSubChunkVa)                                                                                 \
    X(levelChunkDeserializeBiomesVa)                                                                                   \
    X(levelChunkDeserializeBorderBlocksVa)                                                                             \
    X(levelChunkGetSubChunkVa)                                                                                         \
    X(mgGetResourcePackRepoVa)                                                                                         \
    X(ciGetResourcePackRepoVa)                                                                                         \
    X(vtableResourcePackRepository)                                                                                    \
    X(rprRefreshPacksVa)                                                                                               \
    X(rprIsResourcePackLoadedVa)                                                                                       \
    X(rprAddWorldPackSourceVa)                                                                                         \
    X(rprAddWorldResourcePacksVa)                                                                                      \
    X(rprRemovePacksLoadedFromWorldVa)                                                                                 \
    X(mgSetRenderingSizeVa)                                                                                            \
    X(mgSetUiSizeVa)                                                                                                   \
    X(ciGetViewportInfoVa)                                                                                             \
    X(ciSetViewportInfoVa)                                                                                             \
    X(bgfxGlUpdateResolutionVa)                                                                                        \
    X(bgfxGlContextResizeVa)                                                                                           \
    X(bgfxGlSubmitVa)

#define PLAYBACK_ANCHOR_INT_FIELDS(X)                                                                                  \
    X(ciUpdateSlot)                                                                                                    \
    X(ciGetLocalPlayerSlot)                                                                                            \
    X(ciGetMinecraftGameSlot)                                                                                          \
    X(ciMinecraftGameOff)                                                                                              \
    X(ciGetLevelSlot)                                                                                                  \
    X(ciGetLevelConstSlot)                                                                                             \
    X(mcLevelOff)                                                                                                      \
    X(ciIsLeaveGameDoneSlot)                                                                                           \
    X(levelIsLeaveGameDoneSlot)                                                                                        \
    X(ciMinecraftOff)                                                                                                  \
    X(ciGetOptionsSlot)                                                                                                \
    X(ciGetOptionsConstSlot)                                                                                           \
    X(ciOptionsOff)                                                                                                    \
    X(ciGetLevelRendererSlot)                                                                                          \
    X(ciLevelRendererOff)                                                                                              \
    X(ciSetCameraEntitySlot)                                                                                           \
    X(ciGetCameraEntitySlot)                                                                                           \
    X(ciCameraEntityOff)                                                                                               \
    X(ciSetCameraTargetEntitySlot)                                                                                     \
    X(ciGetCameraTargetEntitySlot)                                                                                     \
    X(ciCameraTargetEntityOff)                                                                                         \
    X(ciIsInGameSlot)                                                                                                  \
    X(ciIsShowingMenuSlot)                                                                                             \
    X(ciIsProgressScreenSlot)                                                                                          \
    X(ciIsWorldLoadingProgressScreenSlot)                                                                              \
    X(ciRequestLeaveGameSlot)                                                                                          \
    X(ciRequestLeaveGameAsyncSlot)                                                                                     \
    X(ciGetGuiDataSlot)                                                                                                \
    X(ciGuiDataOff)                                                                                                    \
    X(guiDataScaleOff)                                                                                                 \
    X(ciOnGameEventNotificationSlot)                                                                                   \
    X(mcSetSimTimePauseSlot)                                                                                           \
    X(mcSetSimTimeScaleSlot)                                                                                           \
    X(mcGetSimPausedSlot)                                                                                              \
    X(mcSimTimerOff)                                                                                                   \
    X(timerTimeScaleOff)                                                                                               \
    X(timerTicksPerSecondOff)                                                                                          \
    X(timerTicksOff)                                                                                                   \
    X(timerAlphaOff)                                                                                                   \
    X(timerPassedTimeOff)                                                                                              \
    X(levelTickSlot)                                                                                                   \
    X(levelSetTimeSlot)                                                                                                \
    X(levelSetSimPausedSlot)                                                                                           \
    X(levelTimeManagerOff)                                                                                             \
    X(clientLevelGetDimensionSlot)                                                                                     \
    X(serverLevelGetOrCreateDimensionSlot)                                                                             \
    X(serverLevelGetPlayerByUuidSlot)                                                                                  \
    X(serverPlayerChangeDimensionSlot)                                                                                 \
    X(levelRequestPlayerChangeDimensionSlot)                                                                           \
    X(dimensionWaitComponentStride)                                                                                    \
    X(userEntityIdComponentStride)                                                                                     \
    X(userEntityIdUuidOff)                                                                                             \
    X(dimensionWeatherOff)                                                                                             \
    X(weatherRainTargetOff)                                                                                            \
    X(weatherLightningTargetOff)                                                                                       \
    X(serverLevelSubTickSlot)                                                                                          \
    X(sceneStackGetTopScreenNameSlot)                                                                                  \
    X(ciGetCurrentSceneStackSlot)                                                                                      \
    X(sceneStackSchedulePopSlot)                                                                                       \
    X(sceneStackGetScheduledPopCountSlot)                                                                              \
    X(levelFetchEntitySlot)                                                                                            \
    X(levelGetRuntimeEntitySlot)                                                                                       \
    X(blockSourceSetBlockSlot)                                                                                         \
    X(blockSourceSetExtraBlockSlot)                                                                                    \
    X(actorSetArmorSlot)                                                                                               \
    X(actorSetCarriedItemSlot)                                                                                         \
    X(actorSetOffhandSlotSlot)                                                                                         \
    X(dimGetBlockSourceSlot)                                                                                           \
    X(dimBlockSourceOff)                                                                                               \
    X(blockSourceGetBlockEntitySlot)                                                                                   \
    X(blockSourceClipParamsSlot)                                                                                       \
    X(blockSourceClipSlot)                                                                                             \
    X(actorGetPositionSlot)                                                                                            \
    X(actorStateVectorOff)                                                                                             \
    X(actorGetYawLeafSlot)                                                                                             \
    X(actorGetInterpolatedRotationSlot)                                                                                \
    X(actorRotationOff)                                                                                                \
    X(actorTeleportToSlot)                                                                                             \
    X(actorDimensionOff)                                                                                               \
    X(dimensionGetIdSlot)                                                                                              \
    X(dimensionIdOff)                                                                                                  \
    X(actorLerpMotionSlot)                                                                                             \
    X(lrLevelRendererPlayerOff)                                                                                        \
    X(lrcCameraPosUpdaterSlot)                                                                                         \
    X(lrcCameraPosOff)                                                                                                 \
    X(lrcCameraTargetPosOff)                                                                                           \
    X(lrpPreRenderUpdateSlot)                                                                                          \
    X(lrcRenderSlot)                                                                                                   \
    X(optionsSetPlayerViewPerspectiveSlot)                                                                             \
    X(optionsGetPlayerViewPerspectiveSlot)                                                                             \
    X(optIdHideHud)                                                                                                    \
    X(optionsGetHideHudSlot)                                                                                           \
    X(optionsSetHideHudSlot)                                                                                           \
    X(mscTickSlot)                                                                                                     \
    X(smscTickSlot)                                                                                                    \
    X(mscScreenModelOff)                                                                                               \
    X(mgGameServerStartupOff)                                                                                          \
    X(mgGetLevelListCacheSlot)                                                                                         \
    X(mgLevelListCacheOff)                                                                                             \
    X(mgGetServerInstanceSlot)                                                                                         \
    X(mgServerInstanceOff)                                                                                             \
    X(mgIsInServerSlot)                                                                                                \
    X(llcDeleteLevelSlot)                                                                                              \
    X(llcRefreshLevelSlot)                                                                                             \
    X(llcHasLevelWithIdSlot)                                                                                           \
    X(llcGetBasePathSlot)                                                                                              \
    X(loopbackIsInitializedSlot)                                                                                       \
    X(loopbackSendSlot)                                                                                                \
    X(loopbackSendToServerSlot)                                                                                        \
    X(loopbackSendToClientSlot)                                                                                        \
    X(packetGetIdSlot)                                                                                                 \
    X(packetGetNameSlot)                                                                                               \
    X(packetGetSerializationModeSlot)                                                                                  \
    X(packetSetSerializationModeSlot)                                                                                  \
    X(packetWriteWithModeSlot)                                                                                         \
    X(packetWriteWithCtxSlot)                                                                                          \
    X(packetWriteSlot)                                                                                                 \
    X(packetReadWithCtxSlot)                                                                                           \
    X(packetReadWithCtxImplSlot)                                                                                       \
    X(packetReadSlot)                                                                                                  \
    X(packetReadImplSlot)                                                                                              \
    X(packetHandlerOff)                                                                                                \
    X(dispatcherHandleSlot)                                                                                            \
    X(necMovePlayerSlot)                                                                                               \
    X(necLevelChunkSlot)                                                                                               \
    X(necSetTimeSlot)                                                                                                  \
    X(necStartGameSlot)                                                                                                \
    X(necAddActorSlot)                                                                                                 \
    X(necAddPlayerSlot)                                                                                                \
    X(necPlayerAuthInputSlot)                                                                                          \
    X(scTickSlot)                                                                                                      \
    X(scHandleEventSlot)                                                                                               \
    X(scBind4Slot)                                                                                                     \
    X(msmLeaveScreenSlot)                                                                                              \
    X(theEndDimensionTickSlot)                                                                                         \
    X(theEndDimensionDragonFightOff)                                                                                   \
    X(tickTimeManagerClockCtrlOff)                                                                                     \
    X(tickTimeManagerClockRegistryOff)                                                                                 \
    X(worldClockRegistryKeysOff)                                                                                       \
    X(worldClockRegistryValuesOff)                                                                                     \
    X(worldClockStoppedFlagOff)                                                                                        \
    X(dimensionGetTimeOfDaySlot)                                                                                       \
    X(lrpTickRainSlot)                                                                                                 \
    X(containerIsStillValidSlot)                                                                                       \
    X(uiSceneRenderSlot)                                                                                               \
    X(screenViewCurrentTimeOff)                                                                                        \
    X(particleEngineInitializedOff)                                                                                    \
    X(particleEngineLastTickTimeOff)                                                                                   \
    X(mgGameRendererOff)                                                                                               \
    X(gameRendererLowFreqUIRenderOff)                                                                                  \
    X(ciSetThrottlingSlot)                                                                                             \
    X(ciThrottlingEnabledOff)                                                                                          \
    X(ciThrottlingTickFreqOff)                                                                                         \
    X(ciThrottlingRenderFreqOff)                                                                                       \
    X(lrParticleEngineOff)                                                                                             \
    X(lrParticleSystemEngineOff)                                                                                       \
    X(ssfUpdateThunkSlot)                                                                                              \
    X(ssfFmodSystemOff)                                                                                                \
    X(ssfUpdateSlot)                                                                                                   \
    X(ssfEnabledOff)                                                                                                   \
    X(ssfStreamPauseSlot)                                                                                              \
    X(ssfSetOutputDeviceSlot)                                                                                          \
    X(ssfEnableSlot)                                                                                                   \
    X(ssfLoadFromMemorySlot)                                                                                           \
    X(actorSpatialNetworkDataOff)                                                                                      \
    X(actorCategoriesOff)                                                                                              \
    X(subChunkStride)                                                                                                  \
    X(mgGetResourcePackRepoSlot)                                                                                       \
    X(mgResourcePackRepoOff)                                                                                           \
    X(ciGetResourcePackRepoSlot)                                                                                       \
    X(rprRefreshPacksSlot)                                                                                             \
    X(rprIsResourcePackLoadedSlot)                                                                                     \
    X(rprAddWorldPackSourceSlot)                                                                                       \
    X(rprCurrentWorldPathOff)                                                                                          \
    X(rprAddWorldResourcePacksSlot)                                                                                    \
    X(rprRemovePacksLoadedFromWorldSlot)                                                                               \
    X(bgfxGlSubmitSlot)                                                                                                \
    X(bgfxRenderFrameResolutionOff)                                                                                    \
    X(bgfxRenderFrameWidthOff)                                                                                         \
    X(mgSetRenderingSizeSlot)                                                                                          \
    X(mgSetUiSizeSlot)                                                                                                 \
    X(ciGetViewportInfoSlot)                                                                                           \
    X(ciSetViewportInfoSlot)                                                                                           \
    X(ciViewportInfoOff)                                                                                               \
    X(bgfxRenderFrameFlagsOff)                                                                                         \
    X(bgfxGlBackBufferFboOff)                                                                                          \
    X(bgfxGlMsaaBackBufferFboOff)                                                                                      \
    X(bgfxRenderFrameHeightOff)

struct AnchorRow {
    std::string_view name;
    bool (*resolved)(AndroidGameAnchors const&) noexcept;
};

#define PLAYBACK_PTR_ROW(field) {#field, [](AndroidGameAnchors const& a) noexcept { return a.field != 0; }},
#define PLAYBACK_SIG_ROW(field) {#field, [](AndroidGameAnchors const& a) noexcept { return a.field != -1; }},

constexpr AnchorRow kAnchorRows[] = {
    PLAYBACK_ANCHOR_PTR_FIELDS(PLAYBACK_PTR_ROW) PLAYBACK_ANCHOR_INT_FIELDS(PLAYBACK_SIG_ROW){
                                                                                              "containerIsStillValidVas",
                                                                                              [](AndroidGameAnchors const& a) noexcept { return !a.containerIsStillValidVas.empty(); }
    },
};

#undef PLAYBACK_PTR_ROW
#undef PLAYBACK_SIG_ROW

namespace {

void logAnchorStats(AndroidGameAnchors const& anchors) {
    AnchorSummary const summary = summarizeAnchors(anchors);
    ports::logInfo(
        "[AnchorStats] total={} resolved={} missing={}",
        summary.total,
        summary.resolved,
        summary.total - summary.resolved
    );

    constexpr size_t kLineCap = 240;
    std::string      line     = "[AnchorStats] missing: ";
    bool             any      = false;
    for (std::string_view const name : summary.missing) {
        size_t const extra = name.size() + (any ? 1u : 0u);
        if (line.size() + extra > kLineCap && any) {
            ports::logInfo("{}", line);
            line = "[AnchorStats] missing: ";
            any  = false;
        }
        if (any) line.push_back(',');
        line.append(name);
        any = true;
    }
    if (any || summary.missing.empty()) ports::logInfo("{}", line);
}

} // namespace

#undef PLAYBACK_ANCHOR_PTR_FIELDS
#undef PLAYBACK_ANCHOR_INT_FIELDS

AnchorSummary summarizeAnchors(AndroidGameAnchors const& anchors) {
    AnchorSummary summary;
    summary.total = std::size(kAnchorRows);
    summary.missing.reserve(summary.total);
    for (AnchorRow const& row : kAnchorRows) {
        // Intentionally unresolved (header): the dimension id is a DimensionTypeComponent, not an
        // Actor field. Keep the field, but do not count it as a missing anchor.
        if (row.name == "actorDimensionOff") {
            --summary.total;
            continue;
        }
        if (row.resolved(anchors)) {
            ++summary.resolved;
        } else {
            summary.missing.push_back(row.name);
        }
    }
    return summary;
}

bool AndroidGameAnchors::hasCoreCameraHooks() const noexcept {
    return mcpeFound && vtableClientInstance != 0 && vtableLevel != 0 && vtableLocalPlayer != 0 && vtableActor != 0
        && vtableLevelRenderer != 0 && vtableLevelRendererPlayer != 0 && vtableOptions != 0 && ciUpdateSlot >= 0
        && ciGetLocalPlayerSlot >= 0 && ciGetLevelSlot >= 0 && ciGetOptionsSlot >= 0 && ciGetLevelRendererSlot >= 0
        && ciSetCameraEntitySlot >= 0 && ciGetCameraEntitySlot >= 0 && ciIsInGameSlot >= 0 && levelTickSlot >= 0
        && mcSetSimTimePauseSlot >= 0 && mcSetSimTimeScaleSlot >= 0 && mcSimTimerOff >= 0 && timerTimeScaleOff >= 0
        && actorGetPositionSlot >= 0 && actorStateVectorOff >= 0 && actorGetInterpolatedRotationSlot >= 0
        && actorRotationOff >= 0 && actorTeleportToSlot >= 0 && actorLerpMotionSlot >= 0
        && lrLevelRendererPlayerOff >= 0 && lrcCameraPosOff >= 0 && lrcCameraTargetPosOff >= 0
        && optionsSetPlayerViewPerspectiveSlot >= 0 && optionsGetPlayerViewPerspectiveSlot >= 0
        && lrpPreRenderUpdateSlot >= 0 && lrcRenderSlot >= 0;
}

bool AndroidGameAnchors::hasPacketHooks() const noexcept {
    return mcpeFound && vtableLoopbackPacketSender != 0 && vtableClientNetworkHandler != 0
        && vtableReadOnlyBinaryStream != 0 && vtableBinaryStream != 0 && loopbackSendSlot >= 0
        && loopbackSendToServerSlot >= 0 && packetGetIdSlot >= 0 && packetGetNameSlot >= 0
        && packetWriteWithModeSlot >= 0 && packetWriteSlot >= 0 && packetReadSlot >= 0 && packetReadImplSlot >= 0
        && packetHandlerOff >= 0 && dispatcherHandleSlot >= 0 && necMovePlayerSlot >= 0 && necLevelChunkSlot >= 0
        && necSetTimeSlot >= 0 && necStartGameSlot >= 0 && necAddActorSlot >= 0 && necAddPlayerSlot >= 0
        && mcPacketsCreatePacketVa != 0;
}

bool AndroidGameAnchors::hasPhase1PacketLayouts() const noexcept {
    return mcpeFound && hasPacketHooks() && packets.hasPhase1PacketLayouts();
}

bool AndroidGameAnchors::hasPhase2PacketLayouts() const noexcept {
    return mcpeFound && hasPacketHooks() && packets.hasPhase2PacketLayouts();
}

bool AndroidGameAnchors::hasPacketReplayHooks() const noexcept {
    return mcpeFound && mcPacketsCreatePacketVa != 0 && vtableClientNetworkHandler != 0 && vtableBinaryStream != 0
        && vtableReadOnlyBinaryStream != 0 && packetGetIdSlot >= 0 && packetWriteSlot >= 0 && packetReadSlot >= 0
        && packetHandlerOff >= 0 && dispatcherHandleSlot >= 0 && serverLevelSubTickVa != 0;
}

bool AndroidGameAnchors::hasWorldLaunchHooks() const noexcept {
    return mcpeFound && mscTickVa != 0 && mscScreenModelOff >= 0 && msmStartLocalServerAsyncVa != 0
        && levelSettingsDefaultCtorVa != 0 && levelSettingsDtorVa != 0 && ciRequestLeaveGameAsyncVa != 0
        && ciIsLeaveGameDoneVa != 0 && mgGetLevelListCacheVa != 0 && mgGetServerInstanceVa != 0 && mgIsInServerVa != 0
        && llcDeleteLevelSlot >= 0 && llcGetBasePathSlot >= 0 && packets.hasLevelSettingsLaunchLayout();
}

bool AndroidGameAnchors::hasWorldTimeHooks() const noexcept {
    return mcpeFound && levelSetTimeSlot >= 0 && levelSetTimeVa != 0 && levelSetTimeSlot < levelSlotCount
        && ciGetLevelSlot >= 0;
}

bool AndroidGameAnchors::hasLevelSimPauseHooks() const noexcept {
    return mcpeFound && ciGetLevelSlot >= 0 && levelSetSimPausedSlot >= 0 && levelSetSimPausedVa != 0
        && levelSetSimPausedSlot < levelSlotCount;
}

bool AndroidGameAnchors::hasLocalDimensionHooks() const noexcept {
    // The DimensionType getter is the reader. ciGetLocalPlayer is how the game thread reaches the
    // Actor pointer the getter consumes unchanged.
    return mcpeFound && ciGetLocalPlayerVa != 0 && dimensionTypeGetterVa != 0;
}

bool AndroidGameAnchors::hasDimensionTeleportHooks() const noexcept {
    return mcpeFound && vtableServerPlayer && serverLevelSubTickVa && serverLevelGetOrCreateDimensionSlot >= 0
        && serverLevelGetOrCreateDimensionVa && serverLevelGetPlayerByUuidSlot >= 0 && serverLevelGetPlayerByUuidVa
        && serverPlayerChangeDimensionSlot >= 0 && serverPlayerChangeDimensionVa
        && levelRequestPlayerChangeDimensionSlot >= 0 && levelRequestPlayerChangeDimensionVa
        && userEntityIdComponentStride > 0 && userEntityIdUuidOff >= 0 && ciGetLocalPlayerVa;
}

bool AndroidGameAnchors::hasDimensionAckHooks() const noexcept {
    return mcpeFound && ciGetLocalPlayerVa && dimensionWaitComponentStride > 0 && loopbackSendToServerVa
        && mcPacketsCreatePacketVa && packets.hasPlayerActionPacketLayout();
}

bool AndroidGameAnchors::requestPlayerChangeDimension(
    void*                level,
    void*                player,
    int32_t              fromDim,
    int32_t              toDim,
    std::array<float, 3> fromPos,
    std::array<float, 3> toPos
) const {
    if (!level || !player || !hasDimensionTeleportHooks()) return false;
    struct ChangeDimensionRequest {
        int32_t              state, fromDim, toDim;
        std::array<float, 3> fromPos, toPos;
        bool                 usePortal, respawn;
        uint16_t             reserved;
        uint64_t             agentTag;
    };
    static_assert(sizeof(ChangeDimensionRequest) == 48);
    ChangeDimensionRequest request{0, fromDim, toDim, fromPos, toPos, false, false, 0, 0};
    using RequestFn = void (*)(void*, void*, ChangeDimensionRequest*);
    reinterpret_cast<RequestFn>(levelRequestPlayerChangeDimensionVa)(level, player, &request);
    return true;
}

bool AndroidGameAnchors::hasDimensionTransitionScreenHooks() const noexcept {
    return mcpeFound && ciIsProgressScreenVa != 0 && ciIsWorldLoadingProgressScreenVa != 0;
}

bool AndroidGameAnchors::hasSeekFreezeHooks() const noexcept { return mcpeFound && mcUpdateGraphicsVa != 0; }

bool AndroidGameAnchors::hasScreenPreviewHooks() const noexcept {
    return mcpeFound && ciGetCurrentSceneStackVa && sceneStackGetTopScreenNameVa && sceneStackSchedulePopVa
        && sceneStackGetScheduledPopCountVa && sceneStackSchedulePopSlot >= 0
        && sceneStackGetScheduledPopCountSlot >= 0;
}

bool AndroidGameAnchors::hasBlockRaycastHooks() const noexcept {
    return mcpeFound && ciGetLocalPlayerVa && actorGetDimensionBlockSourceVa && vtableBlockSource
        && dimGetBlockSourceSlot >= 0 && dimGetBlockSourceVa && dimBlockSourceOff >= 0 && blockSourceClipParamsSlot >= 0
        && blockSourceClipSlot >= 0 && blockSourceClipVa && hitResultWeakRefReleaseVa;
}

bool AndroidGameAnchors::hasPersistentBlockHooks() const noexcept {
    return mcpeFound && ciGetLocalPlayerVa && actorGetDimensionBlockSourceVa && vtableBlockSource
        && vtableStringByteInput && vtableCompoundTag && compoundTagDeletingDtorVa && nbtIoReadVa
        && tryGetBlockFromNbtVa && blockSourceSetBlockSlot >= 0 && blockSourceSetBlockVa
        && blockSourceSetExtraBlockSlot >= 0 && blockSourceSetExtraBlockVa;
}

bool AndroidGameAnchors::hasItemRegistryScopeAnchors() const noexcept {
    return scopedItemRegistryCtorVa && scopedItemRegistryDtorVa && itemRegistryGetVa && weakPtrReleaseWeakVa;
}

bool AndroidGameAnchors::hasPersistentItemHooks() const noexcept {
    return mcpeFound && ciGetLevelVa && levelGetRuntimeEntitySlot >= 0 && levelGetRuntimeEntityVa && vtableActor
        && vtableStringByteInput && vtableCompoundTag && compoundTagDeletingDtorVa && nbtIoReadVa && vtableItemStack
        && vtableItemStackBase && itemStackDtorVa && itemStackBaseLoadVa && itemStackFromTagVa && actorSetArmorSlot >= 0
        && actorSetArmorVa && actorSetCarriedItemSlot >= 0 && actorSetCarriedItemVa && actorSetOffhandSlotSlot >= 0
        && actorSetOffhandSlotVa;
}

bool AndroidGameAnchors::hasExportFrameHooks() const noexcept {
    return mcpeFound && mgGameRendererOff >= 0 && gameRendererRenderCurrentFrameVa != 0
        && gameRendererSetLowFreqUIRenderVa != 0 && gameRendererLowFreqUIRenderOff >= 0 && ciSetThrottlingSlot >= 0
        && ciSetThrottlingVa != 0 && ciThrottlingEnabledOff >= 0 && ciThrottlingTickFreqOff >= 0
        && ciThrottlingRenderFreqOff >= 0;
}

bool AndroidGameAnchors::hasSolidSkyHooks() const noexcept {
    return mcpeFound && sceneClearPassCreateVa != 0 && sceneClearPassExecuteVa != 0 && bgfxSetViewClearVa != 0
        && lrcRenderSkyVa != 0 && lrcRenderCloudsVa != 0;
}

bool AndroidGameAnchors::hasParticleClearHooks() const noexcept {
    return mcpeFound && vtableParticleEngine != 0 && particleEngineClearVa != 0 && lrParticleEngineOff >= 0
        && vtableParticleSystemEngine != 0 && particleSystemEngineClearVa != 0 && lrParticleSystemEngineOff >= 0;
}

bool AndroidGameAnchors::hasRenderChunkHooks() const noexcept {
    return mcpeFound && renderChunkClearMeshDataVa != 0 && renderChunkGeometryResetVa != 0
        && renderChunkEndRebuildVa != 0;
}

bool AndroidGameAnchors::hasFmodNrtHooks() const noexcept {
    return mcpeFound && vtableSoundSystemFMOD != 0 && ssfUpdateThunkSlot >= 0 && ssfUpdateThunkVa != 0
        && ssfFmodSystemOff >= 0 && ssfUpdateSlot >= 0 && ssfUpdateVa != 0 && ssfEnabledOff >= 0
        && ssfStreamPauseSlot >= 0 && ssfStreamPauseVa != 0;
}

bool AndroidGameAnchors::hasFullFmodExportHooks() const noexcept {
    return ssfUpdateVa && ssfUpdateThunkVa && ssfStreamPauseVa && ssfEnableVa && ssfSetOutputDeviceVa
        && ssfFmodSystemOff >= 0;
}

bool AndroidGameAnchors::hasEntityRenderHooks() const noexcept {
    return mcpeFound && actorRenderDispatcherRender6Va != 0 && actorRenderDispatcherRender5Va != 0
        && actorRenderDispatcherRender3Va != 0 && actorGetSpatialNetworkDataVa != 0 && actorSpatialNetworkDataOff >= 0;
}

bool AndroidGameAnchors::hasSubChunkDirectHooks() const noexcept {
    return mcpeFound && subChunkStateGetVa != 0 && subChunkStateSetVa != 0 && subChunkResetLightsVa != 0
        && subChunkResetVa != 0 && subChunkSetBlocksToUniformVa != 0 && levelChunkDeserializeSubChunkVa != 0
        && levelChunkDeserializeBiomesVa != 0 && levelChunkDeserializeBorderBlocksVa != 0
        && levelChunkGetSubChunkVa != 0 && subChunkStride > 0;
}

bool AndroidGameAnchors::hasResourcePackRepoHooks() const noexcept {
    return mcpeFound && mgGetResourcePackRepoSlot >= 0 && mgGetResourcePackRepoVa != 0 && mgResourcePackRepoOff >= 0
        && ciGetResourcePackRepoSlot >= 0 && ciGetResourcePackRepoVa != 0 && vtableResourcePackRepository != 0
        && rprRefreshPacksSlot >= 0 && rprRefreshPacksVa != 0 && rprIsResourcePackLoadedSlot >= 0
        && rprIsResourcePackLoadedVa != 0 && rprAddWorldPackSourceSlot >= 0 && rprAddWorldPackSourceVa != 0
        && rprCurrentWorldPathOff >= 0 && rprAddWorldResourcePacksSlot >= 0 && rprAddWorldResourcePacksVa != 0
        && rprRemovePacksLoadedFromWorldSlot >= 0 && rprRemovePacksLoadedFromWorldVa != 0;
}

bool AndroidGameAnchors::exportViewportReady() const noexcept {
    return mcpeFound && mgSetRenderingSizeVa && mgSetRenderingSizeSlot >= 0 && mgSetUiSizeVa && mgSetUiSizeSlot >= 0
        && ciGetViewportInfoVa && ciSetViewportInfoVa && ciGetViewportInfoSlot >= 0
        && ciSetViewportInfoSlot == ciGetViewportInfoSlot + 1 && ciViewportInfoOff >= 0;
}

bool AndroidGameAnchors::bgfxOffscreenExportReady() const noexcept {
    return bgfxExportResizeReady() && bgfxRenderFrameFlagsOff >= 0 && bgfxGlUpdateResolutionVa && bgfxGlContextResizeVa
        && bgfxGlBackBufferFboOff >= 0 && bgfxGlMsaaBackBufferFboOff >= 0;
}

bool AndroidGameAnchors::bgfxExportResizeReady() const noexcept {
    return mcpeFound && bgfxGlSubmitVa != 0 && bgfxRenderFrameResolutionOff >= 0 && bgfxRenderFrameWidthOff >= 0
        && bgfxRenderFrameHeightOff >= 0;
}

std::string AndroidGameAnchors::toJson() const {
    std::ostringstream os;
    os << "{\n";
    os << "  \"mcpeFound\": " << (mcpeFound ? "true" : "false") << ",\n";
    os << "  \"mcpePath\": \"" << jsonEscape(mcpePath) << "\",\n";
    os << "  \"buildIdHex\": \"" << jsonEscape(buildIdHex) << "\",\n";
    os << "  \"majorLine\": \"" << jsonEscape(majorLine) << "\",\n";
    os << "  \"imageSize\": " << imageSize << ",\n";
    os << "  \"resolveMs\": " << resolveMs << ",\n";
    os << "  \"hasCoreCameraHooks\": " << (hasCoreCameraHooks() ? "true" : "false") << ",\n";
    os << "  \"hasPacketHooks\": " << (hasPacketHooks() ? "true" : "false") << ",\n";
    os << "  \"hasPacketReplayHooks\": " << (hasPacketReplayHooks() ? "true" : "false") << ",\n";
    os << "  \"phase1PacketLayouts\": " << (hasPhase1PacketLayouts() ? "true" : "false") << ",\n";
    os << "  \"phase2PacketLayouts\": " << (hasPhase2PacketLayouts() ? "true" : "false") << ",\n";
    os << "  \"hasWorldLaunchHooks\": " << (hasWorldLaunchHooks() ? "true" : "false") << ",\n";
    os << "  \"levelSettingsLaunchLayout\": " << (packets.hasLevelSettingsLaunchLayout() ? "true" : "false") << ",\n";
    os << "  \"levelSettingsSeedOff\": " << packets.levelSettingsSeedOff << ",\n";
    os << "  \"levelSettingsGameTypeOff\": " << packets.levelSettingsGameTypeOff << ",\n";
    os << "  \"levelSettingsForceGameTypeOff\": " << packets.levelSettingsForceGameTypeOff << ",\n";
    os << "  \"levelSettingsGeneratorOff\": " << packets.levelSettingsGeneratorOff << ",\n";
    os << "  \"levelSettingsImmutableWorldOff\": " << packets.levelSettingsImmutableWorldOff << ",\n";
    os << "  \"levelSettingsMultiplayerIntentOff\": " << packets.levelSettingsMultiplayerIntentOff << ",\n";
    os << "  \"levelSettingsLanBroadcastIntentOff\": " << packets.levelSettingsLanBroadcastIntentOff << ",\n";
    os << "  \"levelSettingsDaylightCycleOff\": " << packets.levelSettingsDaylightCycleOff << ",\n";
    os << "  \"levelSettingsDisablePlayerInteractionsOff\": " << packets.levelSettingsDisablePlayerInteractionsOff
       << ",\n";
    os << "  \"levelSettingsDefaultSpawnOff\": " << packets.levelSettingsDefaultSpawnOff << ",\n";
    os << "  \"hasWorldTimeHooks\": " << (hasWorldTimeHooks() ? "true" : "false") << ",\n";
    os << "  \"hasLevelSimPauseHooks\": " << (hasLevelSimPauseHooks() ? "true" : "false") << ",\n";
    os << "  \"hasLocalDimensionHooks\": " << (hasLocalDimensionHooks() ? "true" : "false") << ",\n";
    os << "  \"hasDimensionTeleportHooks\": " << (hasDimensionTeleportHooks() ? "true" : "false") << ",\n";
    os << "  \"hasDimensionAckHooks\": " << (hasDimensionAckHooks() ? "true" : "false") << ",\n";
    os << "  \"hasDimensionTransitionScreenHooks\": " << (hasDimensionTransitionScreenHooks() ? "true" : "false")
       << ",\n";
    os << "  \"hasSeekFreezeHooks\": " << (hasSeekFreezeHooks() ? "true" : "false") << ",\n";
    os << "  \"hasScreenPreviewHooks\": " << (hasScreenPreviewHooks() ? "true" : "false") << ",\n";
    os << "  \"hasBlockRaycastHooks\": " << (hasBlockRaycastHooks() ? "true" : "false") << ",\n";
    os << "  \"hasPersistentBlockHooks\": " << (hasPersistentBlockHooks() ? "true" : "false") << ",\n";
    os << "  \"hasPersistentItemHooks\": " << (hasPersistentItemHooks() ? "true" : "false") << ",\n";
    os << "  \"hasItemRegistryScopeAnchors\": " << (hasItemRegistryScopeAnchors() ? "true" : "false") << ",\n";
    os << "  \"hasExportFrameHooks\": " << (hasExportFrameHooks() ? "true" : "false") << ",\n";
    os << "  \"hasSolidSkyHooks\": " << (hasSolidSkyHooks() ? "true" : "false") << ",\n";
    os << "  \"hasParticleClearHooks\": " << (hasParticleClearHooks() ? "true" : "false") << ",\n";
    os << "  \"hasRenderChunkHooks\": " << (hasRenderChunkHooks() ? "true" : "false") << ",\n";
    os << "  \"hasFmodNrtHooks\": " << (hasFmodNrtHooks() ? "true" : "false") << ",\n";
    os << "  \"hasFullFmodExportHooks\": " << (hasFullFmodExportHooks() ? "true" : "false") << ",\n";
    os << "  \"hasEntityRenderHooks\": " << (hasEntityRenderHooks() ? "true" : "false") << ",\n";
    os << "  \"hasSubChunkDirectHooks\": " << (hasSubChunkDirectHooks() ? "true" : "false") << ",\n";
    os << "  \"hasResourcePackRepoHooks\": " << (hasResourcePackRepoHooks() ? "true" : "false") << ",\n";
    os << "  \"bgfxExportResizeReady\": " << (bgfxExportResizeReady() ? "true" : "false") << ",\n";
    os << "  \"bgfxOffscreenExportReady\": " << (bgfxOffscreenExportReady() ? "true" : "false") << ",\n";
    os << "  \"exportViewportReady\": " << (exportViewportReady() ? "true" : "false") << ",\n";
    os << "  \"mgSetUiSizeTakesScale\": " << (mgSetUiSizeTakesScale ? "true" : "false") << ",\n";
    os << "  \"optIdHideHud\": " << optIdHideHud << ",\n";
    os << "  \"vtables\": {\n";
    os << "    \"ClientInstance\": " << formatRvaHex(vtableClientInstance, loadBias) << ",\n";
    os << "    \"MinecraftGame\": " << formatRvaHex(vtableMinecraftGame, loadBias) << ",\n";
    os << "    \"Minecraft\": " << formatRvaHex(vtableMinecraft, loadBias) << ",\n";
    os << "    \"Level\": " << formatRvaHex(vtableLevel, loadBias) << ",\n";
    os << "    \"ServerLevel\": " << formatRvaHex(vtableServerLevel, loadBias) << ",\n";
    os << "    \"MultiPlayerLevel\": " << formatRvaHex(vtableMultiPlayerLevel, loadBias) << ",\n";
    os << "    \"Dimension\": " << formatRvaHex(vtableDimension, loadBias) << ",\n";
    os << "    \"TheEndDimension\": " << formatRvaHex(vtableTheEndDimension, loadBias) << ",\n";
    os << "    \"LocalPlayer\": " << formatRvaHex(vtableLocalPlayer, loadBias) << ",\n";
    os << "    \"Player\": " << formatRvaHex(vtablePlayer, loadBias) << ",\n";
    os << "    \"ServerPlayer\": " << formatRvaHex(vtableServerPlayer, loadBias) << ",\n";
    os << "    \"Actor\": " << formatRvaHex(vtableActor, loadBias) << ",\n";
    os << "    \"SceneStack\": " << formatRvaHex(vtableSceneStack, loadBias) << ",\n";
    os << "    \"BlockSource\": " << formatRvaHex(vtableBlockSource, loadBias) << ",\n";
    os << "    \"StringByteInput\": " << formatRvaHex(vtableStringByteInput, loadBias) << ",\n";
    os << "    \"CompoundTag\": " << formatRvaHex(vtableCompoundTag, loadBias) << ",\n";
    os << "    \"ItemStack\": " << formatRvaHex(vtableItemStack, loadBias) << ",\n";
    os << "    \"ItemStackBase\": " << formatRvaHex(vtableItemStackBase, loadBias) << ",\n";
    os << "    \"Options\": " << formatRvaHex(vtableOptions, loadBias) << ",\n";
    os << "    \"LevelRenderer\": " << formatRvaHex(vtableLevelRenderer, loadBias) << ",\n";
    os << "    \"LevelRendererPlayer\": " << formatRvaHex(vtableLevelRendererPlayer, loadBias) << ",\n";
    os << "    \"LevelRendererCamera\": " << formatRvaHex(vtableLevelRendererCamera, loadBias) << ",\n";
    os << "    \"LoopbackPacketSender\": " << formatRvaHex(vtableLoopbackPacketSender, loadBias) << ",\n";
    os << "    \"ReadOnlyBinaryStream\": " << formatRvaHex(vtableReadOnlyBinaryStream, loadBias) << ",\n";
    os << "    \"BinaryStream\": " << formatRvaHex(vtableBinaryStream, loadBias) << ",\n";
    os << "    \"NetEventCallback\": " << formatRvaHex(vtableNetEventCallback, loadBias) << ",\n";
    os << "    \"ClientNetworkHandler\": " << formatRvaHex(vtableClientNetworkHandler, loadBias) << ",\n";
    os << "    \"SoundSystemFMOD\": " << formatRvaHex(vtableSoundSystemFMOD, loadBias) << ",\n";
    os << "    \"BgfxRendererContextGL\": " << formatRvaHex(vtableBgfxRendererContextGL, loadBias) << ",\n";
    os << "    \"MinecraftScreenController\": " << formatRvaHex(vtableMinecraftScreenController, loadBias) << ",\n";
    os << "    \"StartMenuScreenController\": " << formatRvaHex(vtableStartMenuScreenController, loadBias) << ",\n";
    os << "    \"ScreenController\": " << formatRvaHex(vtableScreenController, loadBias) << ",\n";
    os << "    \"PauseScreenController\": " << formatRvaHex(vtablePauseScreenController, loadBias) << ",\n";
    os << "    \"HudScreenController\": " << formatRvaHex(vtableHudScreenController, loadBias) << ",\n";
    os << "    \"MinecraftScreenModel\": " << formatRvaHex(vtableMinecraftScreenModel, loadBias) << ",\n";
    os << "    \"MinecraftGameServerStartup\": " << formatRvaHex(vtableMinecraftGameServerStartup, loadBias) << ",\n";
    os << "    \"LevelListCache\": " << formatRvaHex(vtableLevelListCache, loadBias) << ",\n";
    os << "    \"RemotePlayer\": " << formatRvaHex(vtableRemotePlayer, loadBias) << ",\n";
    os << "    \"ActorRenderDispatcher\": " << formatRvaHex(vtableActorRenderDispatcher, loadBias) << ",\n";
    os << "    \"ContainerScreenController\": " << formatRvaHex(vtableContainerScreenController, loadBias) << ",\n";
    os << "    \"UIScene\": " << formatRvaHex(vtableUIScene, loadBias) << ",\n";
    os << "    \"ParticleEngine\": " << formatRvaHex(vtableParticleEngine, loadBias) << ",\n";
    os << "    \"ParticleSystemEngine\": " << formatRvaHex(vtableParticleSystemEngine, loadBias) << ",\n";
    os << "    \"ResourcePackRepository\": " << formatRvaHex(vtableResourcePackRepository, loadBias) << "\n";
    os << "  },\n";
    os << "  \"slots\": {\n";
    os << "    \"ciUpdate\": " << ciUpdateSlot << ",\n";
    os << "    \"ciGetLocalPlayer\": " << ciGetLocalPlayerSlot << ",\n";
    os << "    \"ciGetMinecraftGame\": " << ciGetMinecraftGameSlot << ",\n";
    os << "    \"ciGetLevel\": " << ciGetLevelSlot << ",\n";
    os << "    \"ciGetOptions\": " << ciGetOptionsSlot << ",\n";
    os << "    \"ciGetLevelRenderer\": " << ciGetLevelRendererSlot << ",\n";
    os << "    \"ciSetCameraEntity\": " << ciSetCameraEntitySlot << ",\n";
    os << "    \"ciGetCameraEntity\": " << ciGetCameraEntitySlot << ",\n";
    os << "    \"ciIsInGame\": " << ciIsInGameSlot << ",\n";
    os << "    \"ciIsShowingMenu\": " << ciIsShowingMenuSlot << ",\n";
    os << "    \"ciIsProgressScreen\": " << ciIsProgressScreenSlot << ",\n";
    os << "    \"ciIsWorldLoadingProgressScreen\": " << ciIsWorldLoadingProgressScreenSlot << ",\n";
    os << "    \"ciRequestLeaveGame\": " << ciRequestLeaveGameSlot << ",\n";
    os << "    \"mcSetSimTimePause\": " << mcSetSimTimePauseSlot << ",\n";
    os << "    \"mcSetSimTimeScale\": " << mcSetSimTimeScaleSlot << ",\n";
    os << "    \"mcGetSimPaused\": " << mcGetSimPausedSlot << ",\n";
    os << "    \"levelTick\": " << levelTickSlot << ",\n";
    os << "    \"levelSetTime\": " << levelSetTimeSlot << ",\n";
    os << "    \"levelSetSimPaused\": " << levelSetSimPausedSlot << ",\n";
    os << "    \"clientLevelGetDimension\": " << clientLevelGetDimensionSlot << ",\n";
    os << "    \"serverPlayerSlotCount\": " << serverPlayerSlotCount << ",\n";
    os << "    \"serverLevelGetOrCreateDimension\": " << serverLevelGetOrCreateDimensionSlot << ",\n";
    os << "    \"serverLevelGetPlayerByUuid\": " << serverLevelGetPlayerByUuidSlot << ",\n";
    os << "    \"serverPlayerChangeDimension\": " << serverPlayerChangeDimensionSlot << ",\n";
    os << "    \"levelRequestPlayerChangeDimension\": " << levelRequestPlayerChangeDimensionSlot << ",\n";
    os << "    \"serverLevelSubTick\": " << serverLevelSubTickSlot << ",\n";
    os << "    \"sceneStackGetTopScreenName\": " << sceneStackGetTopScreenNameSlot << ",\n";
    os << "    \"ciGetCurrentSceneStack\": " << ciGetCurrentSceneStackSlot << ",\n";
    os << "    \"sceneStackSchedulePop\": " << sceneStackSchedulePopSlot << ",\n";
    os << "    \"sceneStackGetScheduledPopCount\": " << sceneStackGetScheduledPopCountSlot << ",\n";
    os << "    \"levelFetchEntity\": " << levelFetchEntitySlot << ",\n";
    os << "    \"levelGetRuntimeEntity\": " << levelGetRuntimeEntitySlot << ",\n";
    os << "    \"blockSourceSetBlock\": " << blockSourceSetBlockSlot << ",\n";
    os << "    \"blockSourceSetExtraBlock\": " << blockSourceSetExtraBlockSlot << ",\n";
    os << "    \"actorSetArmor\": " << actorSetArmorSlot << ",\n";
    os << "    \"actorSetCarriedItem\": " << actorSetCarriedItemSlot << ",\n";
    os << "    \"actorSetOffhandSlot\": " << actorSetOffhandSlotSlot << ",\n";
    os << "    \"dimGetBlockSource\": " << dimGetBlockSourceSlot << ",\n";
    os << "    \"blockSourceSlotCount\": " << blockSourceSlotCount << ",\n";
    os << "    \"blockSourceGetBlockEntity\": " << blockSourceGetBlockEntitySlot << ",\n";
    os << "    \"blockSourceClipParams\": " << blockSourceClipParamsSlot << ",\n";
    os << "    \"blockSourceClip\": " << blockSourceClipSlot << ",\n";
    os << "    \"dimensionGetId\": " << dimensionGetIdSlot << ",\n";
    os << "    \"dimensionGetTimeOfDay\": " << dimensionGetTimeOfDaySlot << ",\n";
    os << "    \"theEndDimensionTick\": " << theEndDimensionTickSlot << ",\n";
    os << "    \"actorGetPosition\": " << actorGetPositionSlot << ",\n";
    os << "    \"actorGetInterpolatedRotation\": " << actorGetInterpolatedRotationSlot << ",\n";
    os << "    \"actorTeleportTo\": " << actorTeleportToSlot << ",\n";
    os << "    \"actorLerpMotion\": " << actorLerpMotionSlot << ",\n";
    os << "    \"lrpPreRenderUpdate\": " << lrpPreRenderUpdateSlot << ",\n";
    os << "    \"lrpTickRain\": " << lrpTickRainSlot << ",\n";
    os << "    \"lrcRender\": " << lrcRenderSlot << ",\n";
    os << "    \"optionsSetPlayerViewPerspective\": " << optionsSetPlayerViewPerspectiveSlot << ",\n";
    os << "    \"optionsGetPlayerViewPerspective\": " << optionsGetPlayerViewPerspectiveSlot << ",\n";
    os << "    \"optionsSetHideHud\": " << optionsSetHideHudSlot << ",\n";
    os << "    \"optionsGetHideHud\": " << optionsGetHideHudSlot << ",\n";
    os << "    \"loopbackSend\": " << loopbackSendSlot << ",\n";
    os << "    \"loopbackSendToServer\": " << loopbackSendToServerSlot << ",\n";
    os << "    \"loopbackSendToClient\": " << loopbackSendToClientSlot << ",\n";
    os << "    \"packetGetId\": " << packetGetIdSlot << ",\n";
    os << "    \"packetGetName\": " << packetGetNameSlot << ",\n";
    os << "    \"packetGetSerializationMode\": " << packetGetSerializationModeSlot << ",\n";
    os << "    \"packetSetSerializationMode\": " << packetSetSerializationModeSlot << ",\n";
    os << "    \"packetWriteWithMode\": " << packetWriteWithModeSlot << ",\n";
    os << "    \"packetWriteWithCtx\": " << packetWriteWithCtxSlot << ",\n";
    os << "    \"packetWrite\": " << packetWriteSlot << ",\n";
    os << "    \"packetReadWithCtx\": " << packetReadWithCtxSlot << ",\n";
    os << "    \"packetReadWithCtxImpl\": " << packetReadWithCtxImplSlot << ",\n";
    os << "    \"packetRead\": " << packetReadSlot << ",\n";
    os << "    \"packetReadImpl\": " << packetReadImplSlot << ",\n";
    os << "    \"dispatcherHandle\": " << dispatcherHandleSlot << ",\n";
    os << "    \"necMovePlayer\": " << necMovePlayerSlot << ",\n";
    os << "    \"necLevelChunk\": " << necLevelChunkSlot << ",\n";
    os << "    \"necSetTime\": " << necSetTimeSlot << ",\n";
    os << "    \"necStartGame\": " << necStartGameSlot << ",\n";
    os << "    \"necAddActor\": " << necAddActorSlot << ",\n";
    os << "    \"necAddPlayer\": " << necAddPlayerSlot << ",\n";
    os << "    \"mscTick\": " << mscTickSlot << ",\n";
    os << "    \"smscTick\": " << smscTickSlot << ",\n";
    os << "    \"scTick\": " << scTickSlot << ",\n";
    os << "    \"scHandleEvent\": " << scHandleEventSlot << ",\n";
    os << "    \"scBind4\": " << scBind4Slot << ",\n";
    os << "    \"msmLeaveScreen\": " << msmLeaveScreenSlot << ",\n";
    os << "    \"mgGetLevelListCache\": " << mgGetLevelListCacheSlot << ",\n";
    os << "    \"mgGetServerInstance\": " << mgGetServerInstanceSlot << ",\n";
    os << "    \"mgIsInServer\": " << mgIsInServerSlot << ",\n";
    os << "    \"llcDeleteLevel\": " << llcDeleteLevelSlot << ",\n";
    os << "    \"llcRefreshLevel\": " << llcRefreshLevelSlot << ",\n";
    os << "    \"llcHasLevelWithId\": " << llcHasLevelWithIdSlot << ",\n";
    os << "    \"llcGetBasePath\": " << llcGetBasePathSlot << ",\n";
    os << "    \"containerIsStillValid\": " << containerIsStillValidSlot << ",\n";
    os << "    \"uiSceneRender\": " << uiSceneRenderSlot << ",\n";
    os << "    \"ciSetThrottling\": " << ciSetThrottlingSlot << ",\n";
    os << "    \"ssfUpdateThunk\": " << ssfUpdateThunkSlot << ",\n";
    os << "    \"ssfUpdate\": " << ssfUpdateSlot << ",\n";
    os << "    \"ssfStreamPause\": " << ssfStreamPauseSlot << ",\n";
    os << "    \"ssfSetOutputDevice\": " << ssfSetOutputDeviceSlot << ",\n";
    os << "    \"ssfEnable\": " << ssfEnableSlot << ",\n";
    os << "    \"ssfLoadFromMemory\": " << ssfLoadFromMemorySlot << ",\n";
    os << "    \"mgGetResourcePackRepo\": " << mgGetResourcePackRepoSlot << ",\n";
    os << "    \"ciGetResourcePackRepo\": " << ciGetResourcePackRepoSlot << ",\n";
    os << "    \"rprRefreshPacks\": " << rprRefreshPacksSlot << ",\n";
    os << "    \"rprIsResourcePackLoaded\": " << rprIsResourcePackLoadedSlot << ",\n";
    os << "    \"rprAddWorldPackSource\": " << rprAddWorldPackSourceSlot << ",\n";
    os << "    \"rprAddWorldResourcePacks\": " << rprAddWorldResourcePacksSlot << ",\n";
    os << "    \"rprRemovePacksLoadedFromWorld\": " << rprRemovePacksLoadedFromWorldSlot << ",\n";
    os << "    \"mgSetRenderingSize\": " << mgSetRenderingSizeSlot << ",\n";
    os << "    \"mgSetUiSize\": " << mgSetUiSizeSlot << ",\n";
    os << "    \"ciGetViewportInfo\": " << ciGetViewportInfoSlot << ",\n";
    os << "    \"ciSetViewportInfo\": " << ciSetViewportInfoSlot << ",\n";
    os << "    \"bgfxGlSubmit\": " << bgfxGlSubmitSlot << "\n";
    os << "  },\n";
    os << "  \"offsets\": {\n";
    os << "    \"dimBlockSourceOff\": " << formatSignedHex(dimBlockSourceOff) << ",\n";
    os << "    \"ciMinecraftOff\": " << formatSignedHex(ciMinecraftOff) << ",\n";
    os << "    \"ciMinecraftGameOff\": " << formatSignedHex(ciMinecraftGameOff) << ",\n";
    os << "    \"ciOptionsOff\": " << formatSignedHex(ciOptionsOff) << ",\n";
    os << "    \"ciLevelRendererOff\": " << formatSignedHex(ciLevelRendererOff) << ",\n";
    os << "    \"ciCameraEntityOff\": " << formatSignedHex(ciCameraEntityOff) << ",\n";
    os << "    \"mcSimTimerOff\": " << formatSignedHex(mcSimTimerOff) << ",\n";
    os << "    \"timerInlined\": " << (timerInlined ? "true" : "false") << ",\n";
    os << "    \"timerTimeScaleOff\": " << formatSignedHex(timerTimeScaleOff) << ",\n";
    os << "    \"timerTicksPerSecondOff\": " << formatSignedHex(timerTicksPerSecondOff) << ",\n";
    os << "    \"timerTicksOff\": " << formatSignedHex(timerTicksOff) << ",\n";
    os << "    \"timerAlphaOff\": " << formatSignedHex(timerAlphaOff) << ",\n";
    os << "    \"timerPassedTimeOff\": " << formatSignedHex(timerPassedTimeOff) << ",\n";
    os << "    \"actorStateVectorOff\": " << formatSignedHex(actorStateVectorOff) << ",\n";
    os << "    \"actorDimensionOff\": " << formatSignedHex(actorDimensionOff) << ",\n";
    os << "    \"dimensionIdOff\": " << formatSignedHex(dimensionIdOff) << ",\n";
    os << "    \"theEndDimensionDragonFightOff\": " << formatSignedHex(theEndDimensionDragonFightOff) << ",\n";
    os << "    \"levelTimeManagerOff\": " << formatSignedHex(levelTimeManagerOff) << ",\n";
    os << "    \"tickTimeManagerClockCtrlOff\": " << formatSignedHex(tickTimeManagerClockCtrlOff) << ",\n";
    os << "    \"tickTimeManagerClockRegistryOff\": " << formatSignedHex(tickTimeManagerClockRegistryOff) << ",\n";
    os << "    \"worldClockRegistryKeysOff\": " << formatSignedHex(worldClockRegistryKeysOff) << ",\n";
    os << "    \"worldClockRegistryValuesOff\": " << formatSignedHex(worldClockRegistryValuesOff) << ",\n";
    os << "    \"worldClockStoppedFlagOff\": " << formatSignedHex(worldClockStoppedFlagOff) << ",\n";
    os << "    \"dimensionWeatherOff\": " << formatSignedHex(dimensionWeatherOff) << ",\n";
    os << "    \"weatherRainTargetOff\": " << formatSignedHex(weatherRainTargetOff) << ",\n";
    os << "    \"weatherLightningTargetOff\": " << formatSignedHex(weatherLightningTargetOff) << ",\n";
    os << "    \"actorRotationOff\": " << formatSignedHex(actorRotationOff) << ",\n";
    os << "    \"lrLevelRendererPlayerOff\": " << formatSignedHex(lrLevelRendererPlayerOff) << ",\n";
    os << "    \"lrcCameraPosOff\": " << formatSignedHex(lrcCameraPosOff) << ",\n";
    os << "    \"lrcCameraTargetPosOff\": " << formatSignedHex(lrcCameraTargetPosOff) << ",\n";
    os << "    \"mscScreenModelOff\": " << formatSignedHex(mscScreenModelOff) << ",\n";
    os << "    \"mgGameServerStartupOff\": " << formatSignedHex(mgGameServerStartupOff) << ",\n";
    os << "    \"mgLevelListCacheOff\": " << formatSignedHex(mgLevelListCacheOff) << ",\n";
    os << "    \"mgServerInstanceOff\": " << formatSignedHex(mgServerInstanceOff) << ",\n";
    os << "    \"packetHandlerOff\": " << formatSignedHex(packetHandlerOff) << ",\n";
    os << "    \"screenViewCurrentTimeOff\": " << formatSignedHex(screenViewCurrentTimeOff) << ",\n";
    os << "    \"particleEngineInitializedOff\": " << formatSignedHex(particleEngineInitializedOff) << ",\n";
    os << "    \"particleEngineLastTickTimeOff\": " << formatSignedHex(particleEngineLastTickTimeOff) << ",\n";
    os << "    \"mgGameRendererOff\": " << formatSignedHex(mgGameRendererOff) << ",\n";
    os << "    \"gameRendererLowFreqUIRenderOff\": " << formatSignedHex(gameRendererLowFreqUIRenderOff) << ",\n";
    os << "    \"ciThrottlingEnabledOff\": " << formatSignedHex(ciThrottlingEnabledOff) << ",\n";
    os << "    \"ciThrottlingTickFreqOff\": " << formatSignedHex(ciThrottlingTickFreqOff) << ",\n";
    os << "    \"ciThrottlingRenderFreqOff\": " << formatSignedHex(ciThrottlingRenderFreqOff) << ",\n";
    os << "    \"lrParticleEngineOff\": " << formatSignedHex(lrParticleEngineOff) << ",\n";
    os << "    \"lrParticleSystemEngineOff\": " << formatSignedHex(lrParticleSystemEngineOff) << ",\n";
    os << "    \"ssfFmodSystemOff\": " << formatSignedHex(ssfFmodSystemOff) << ",\n";
    os << "    \"ssfEnabledOff\": " << formatSignedHex(ssfEnabledOff) << ",\n";
    os << "    \"actorSpatialNetworkDataOff\": " << formatSignedHex(actorSpatialNetworkDataOff) << ",\n";
    os << "    \"actorCategoriesOff\": " << formatSignedHex(actorCategoriesOff) << ",\n";
    os << "    \"subChunkStride\": " << formatSignedHex(subChunkStride) << ",\n";
    os << "    \"dimensionWaitComponentStride\": " << formatSignedHex(dimensionWaitComponentStride) << ",\n";
    os << "    \"userEntityIdComponentStride\": " << formatSignedHex(userEntityIdComponentStride) << ",\n";
    os << "    \"userEntityIdUuidOff\": " << formatSignedHex(userEntityIdUuidOff) << ",\n";
    os << "    \"mgResourcePackRepoOff\": " << formatSignedHex(mgResourcePackRepoOff) << ",\n";
    os << "    \"rprCurrentWorldPathOff\": " << formatSignedHex(rprCurrentWorldPathOff) << ",\n";
    os << "    \"bgfxRenderFrameResolutionOff\": " << formatSignedHex(bgfxRenderFrameResolutionOff) << ",\n";
    os << "    \"bgfxRenderFrameWidthOff\": " << formatSignedHex(bgfxRenderFrameWidthOff) << ",\n";
    os << "    \"ciViewportInfoOff\": " << formatSignedHex(ciViewportInfoOff) << ",\n";
    os << "    \"bgfxRenderFrameFlagsOff\": " << formatSignedHex(bgfxRenderFrameFlagsOff) << ",\n";
    os << "    \"bgfxGlBackBufferFboOff\": " << formatSignedHex(bgfxGlBackBufferFboOff) << ",\n";
    os << "    \"bgfxGlMsaaBackBufferFboOff\": " << formatSignedHex(bgfxGlMsaaBackBufferFboOff) << ",\n";
    os << "    \"bgfxRenderFrameHeightOff\": " << formatSignedHex(bgfxRenderFrameHeightOff) << "\n";
    os << "  },\n";
    os << "  \"rvas\": {\n";
    os << "    \"ciGetCurrentSceneStack\": " << formatRvaHex(ciGetCurrentSceneStackVa, loadBias) << ",\n";
    os << "    \"sceneStackSchedulePop\": " << formatRvaHex(sceneStackSchedulePopVa, loadBias) << ",\n";
    os << "    \"sceneStackGetScheduledPopCount\": " << formatRvaHex(sceneStackGetScheduledPopCountVa, loadBias)
       << ",\n";
    os << "    \"levelFetchEntity\": " << formatRvaHex(levelFetchEntityVa, loadBias) << ",\n";
    os << "    \"levelSetSimPaused\": " << formatRvaHex(levelSetSimPausedVa, loadBias) << ",\n";
    os << "    \"levelGetRuntimeEntity\": " << formatRvaHex(levelGetRuntimeEntityVa, loadBias) << ",\n";
    os << "    \"blockSourceSetBlock\": " << formatRvaHex(blockSourceSetBlockVa, loadBias) << ",\n";
    os << "    \"blockSourceSetExtraBlock\": " << formatRvaHex(blockSourceSetExtraBlockVa, loadBias) << ",\n";
    os << "    \"compoundTagDeletingDtor\": " << formatRvaHex(compoundTagDeletingDtorVa, loadBias) << ",\n";
    os << "    \"nbtIoRead\": " << formatRvaHex(nbtIoReadVa, loadBias) << ",\n";
    os << "    \"tryGetBlockFromNbt\": " << formatRvaHex(tryGetBlockFromNbtVa, loadBias) << ",\n";
    os << "    \"itemStackDtor\": " << formatRvaHex(itemStackDtorVa, loadBias) << ",\n";
    os << "    \"itemStackBaseLoad\": " << formatRvaHex(itemStackBaseLoadVa, loadBias) << ",\n";
    os << "    \"itemStackFromTag\": " << formatRvaHex(itemStackFromTagVa, loadBias) << ",\n";
    os << "    \"actorSetArmor\": " << formatRvaHex(actorSetArmorVa, loadBias) << ",\n";
    os << "    \"actorSetCarriedItem\": " << formatRvaHex(actorSetCarriedItemVa, loadBias) << ",\n";
    os << "    \"actorSetOffhandSlot\": " << formatRvaHex(actorSetOffhandSlotVa, loadBias) << ",\n";
    os << "    \"actorGetDimensionBlockSource\": " << formatRvaHex(actorGetDimensionBlockSourceVa, loadBias) << ",\n";
    os << "    \"dimGetBlockSource\": " << formatRvaHex(dimGetBlockSourceVa, loadBias) << ",\n";
    os << "    \"blockSourceGetBlockEntity\": " << formatRvaHex(blockSourceGetBlockEntityVa, loadBias) << ",\n";
    os << "    \"blockSourceClip\": " << formatRvaHex(blockSourceClipVa, loadBias) << ",\n";
    os << "    \"hitResultWeakRefRelease\": " << formatRvaHex(hitResultWeakRefReleaseVa, loadBias) << ",\n";
    os << "    \"serverLevelSubTick\": " << formatRvaHex(serverLevelSubTickVa, loadBias) << ",\n";
    os << "    \"loopbackSendToClient\": " << formatRvaHex(loopbackSendToClientVa, loadBias) << ",\n";
    os << "    \"mcPacketsCreatePacket\": " << formatRvaHex(mcPacketsCreatePacketVa, loadBias) << ",\n";
    os << "    \"mscTick\": " << formatRvaHex(mscTickVa, loadBias) << ",\n";
    os << "    \"smscTick\": " << formatRvaHex(smscTickVa, loadBias) << ",\n";
    os << "    \"msmStartLocalServerAsync\": " << formatRvaHex(msmStartLocalServerAsyncVa, loadBias) << ",\n";
    os << "    \"levelSettingsDefaultCtor\": " << formatRvaHex(levelSettingsDefaultCtorVa, loadBias) << ",\n";
    os << "    \"levelSettingsFromLevelDataCtor\": " << formatRvaHex(levelSettingsFromLevelDataCtorVa, loadBias)
       << ",\n";
    os << "    \"levelSettingsDtor\": " << formatRvaHex(levelSettingsDtorVa, loadBias) << ",\n";
    os << "    \"igssCanStartLocalServer\": " << formatRvaHex(igssCanStartLocalServerVa, loadBias) << ",\n";
    os << "    \"igssStartLocalServerAsync\": " << formatRvaHex(igssStartLocalServerAsyncVa, loadBias) << ",\n";
    os << "    \"igssIsInServer\": " << formatRvaHex(igssIsInServerVa, loadBias) << ",\n";
    os << "    \"mgGetLevelListCache\": " << formatRvaHex(mgGetLevelListCacheVa, loadBias) << ",\n";
    os << "    \"mgGetServerInstance\": " << formatRvaHex(mgGetServerInstanceVa, loadBias) << ",\n";
    os << "    \"mgIsInServer\": " << formatRvaHex(mgIsInServerVa, loadBias) << ",\n";
    os << "    \"optionsGetHideHud\": " << formatRvaHex(optionsGetHideHudVa, loadBias) << ",\n";
    os << "    \"optionsSetHideHud\": " << formatRvaHex(optionsSetHideHudVa, loadBias) << ",\n";
    os << "    \"lpLocalPlayerTurn\": " << formatRvaHex(lpLocalPlayerTurnVa, loadBias) << ",\n";
    os << "    \"lpApplyTurnDelta\": " << formatRvaHex(lpApplyTurnDeltaVa, loadBias) << ",\n";
    os << "    \"dimensionTypeGetter\": " << formatRvaHex(dimensionTypeGetterVa, loadBias) << ",\n";
    os << "    \"clientLevelGetDimension\": " << formatRvaHex(clientLevelGetDimensionVa, loadBias) << ",\n";
    os << "    \"serverLevelGetOrCreateDimension\": " << formatRvaHex(serverLevelGetOrCreateDimensionVa, loadBias)
       << ",\n";
    os << "    \"serverLevelGetPlayerByUuid\": " << formatRvaHex(serverLevelGetPlayerByUuidVa, loadBias) << ",\n";
    os << "    \"serverPlayerChangeDimension\": " << formatRvaHex(serverPlayerChangeDimensionVa, loadBias) << ",\n";
    os << "    \"levelRequestPlayerChangeDimension\": " << formatRvaHex(levelRequestPlayerChangeDimensionVa, loadBias)
       << ",\n";
    os << "    \"mcUpdateGraphics\": " << formatRvaHex(mcUpdateGraphicsVa, loadBias) << ",\n";
    os << "    \"scopedItemRegistryCtor\": " << formatRvaHex(scopedItemRegistryCtorVa, loadBias) << ",\n";
    os << "    \"scopedItemRegistryDtor\": " << formatRvaHex(scopedItemRegistryDtorVa, loadBias) << ",\n";
    os << "    \"itemRegistryGet\": " << formatRvaHex(itemRegistryGetVa, loadBias) << ",\n";
    os << "    \"weakPtrReleaseWeak\": " << formatRvaHex(weakPtrReleaseWeakVa, loadBias) << ",\n";
    os << "    \"mcOuterUpdate\": " << formatRvaHex(mcOuterUpdateVa, loadBias) << ",\n";
    os << "    \"timerAdvanceTime\": " << formatRvaHex(timerAdvanceTimeVa, loadBias) << ",\n";
    os << "    \"particleEngineTick\": " << formatRvaHex(particleEngineTickVa, loadBias) << ",\n";
    os << "    \"subChunkStateGet\": " << formatRvaHex(subChunkStateGetVa, loadBias) << ",\n";
    os << "    \"subChunkStateSet\": " << formatRvaHex(subChunkStateSetVa, loadBias) << ",\n";
    os << "    \"clientInstanceOnTick\": " << formatRvaHex(clientInstanceOnTickVa, loadBias) << ",\n";
    os << "    \"itemInHandRendererTick\": " << formatRvaHex(itemInHandRendererTickVa, loadBias) << ",\n";
    os << "    \"scHandleEvent\": " << formatRvaHex(scHandleEventVa, loadBias) << ",\n";
    os << "    \"scBind4\": " << formatRvaHex(scBind4Va, loadBias) << ",\n";
    os << "    \"hscTick\": " << formatRvaHex(hscTickVa, loadBias) << ",\n";
    os << "    \"uiPropertyBagSetBool\": " << formatRvaHex(uiPropertyBagSetBoolVa, loadBias) << ",\n";
    os << "    \"uiPropertyBagSetString\": " << formatRvaHex(uiPropertyBagSetStringVa, loadBias) << ",\n";
    os << "    \"msmLeaveScreen\": " << formatRvaHex(msmLeaveScreenVa, loadBias) << ",\n";
    os << "    \"theEndDimensionTick\": " << formatRvaHex(theEndDimensionTickVa, loadBias) << ",\n";
    os << "    \"worldClockSetStopped\": " << formatRvaHex(worldClockSetStoppedVa, loadBias) << ",\n";
    os << "    \"dimensionGetTimeOfDay\": " << formatRvaHex(dimensionGetTimeOfDayVa, loadBias) << ",\n";
    os << "    \"lrpTickRain\": " << formatRvaHex(lrpTickRainVa, loadBias) << ",\n";
    os << "    \"ardExtractRenderTextObjects\": " << formatRvaHex(ardExtractRenderTextObjectsVa, loadBias) << ",\n";
    os << "    \"steadyClockNowPlt\": " << formatRvaHex(steadyClockNowPltVa, loadBias) << ",\n";
    os << "    \"screenViewRender\": " << formatRvaHex(screenViewRenderVa, loadBias) << ",\n";
    os << "    \"gameRendererRenderCurrentFrame\": " << formatRvaHex(gameRendererRenderCurrentFrameVa, loadBias)
       << ",\n";
    os << "    \"gameRendererSetLowFreqUIRender\": " << formatRvaHex(gameRendererSetLowFreqUIRenderVa, loadBias)
       << ",\n";
    os << "    \"ciSetThrottling\": " << formatRvaHex(ciSetThrottlingVa, loadBias) << ",\n";
    os << "    \"sceneClearPassCreate\": " << formatRvaHex(sceneClearPassCreateVa, loadBias) << ",\n";
    os << "    \"sceneClearPassExecute\": " << formatRvaHex(sceneClearPassExecuteVa, loadBias) << ",\n";
    os << "    \"bgfxSetViewClear\": " << formatRvaHex(bgfxSetViewClearVa, loadBias) << ",\n";
    os << "    \"lrcRenderSky\": " << formatRvaHex(lrcRenderSkyVa, loadBias) << ",\n";
    os << "    \"lrcRenderClouds\": " << formatRvaHex(lrcRenderCloudsVa, loadBias) << ",\n";
    os << "    \"particleEngineClear\": " << formatRvaHex(particleEngineClearVa, loadBias) << ",\n";
    os << "    \"particleSystemEngineClear\": " << formatRvaHex(particleSystemEngineClearVa, loadBias) << ",\n";
    os << "    \"renderChunkClearMeshData\": " << formatRvaHex(renderChunkClearMeshDataVa, loadBias) << ",\n";
    os << "    \"renderChunkGeometryReset\": " << formatRvaHex(renderChunkGeometryResetVa, loadBias) << ",\n";
    os << "    \"renderChunkEndRebuild\": " << formatRvaHex(renderChunkEndRebuildVa, loadBias) << ",\n";
    os << "    \"ssfUpdateThunk\": " << formatRvaHex(ssfUpdateThunkVa, loadBias) << ",\n";
    os << "    \"ssfUpdate\": " << formatRvaHex(ssfUpdateVa, loadBias) << ",\n";
    os << "    \"ssfStreamPause\": " << formatRvaHex(ssfStreamPauseVa, loadBias) << ",\n";
    os << "    \"ssfSetOutputDevice\": " << formatRvaHex(ssfSetOutputDeviceVa, loadBias) << ",\n";
    os << "    \"ssfEnable\": " << formatRvaHex(ssfEnableVa, loadBias) << ",\n";
    os << "    \"ssfLoadFromMemory\": " << formatRvaHex(ssfLoadFromMemoryVa, loadBias) << ",\n";
    os << "    \"actorRenderDispatcherRender6\": " << formatRvaHex(actorRenderDispatcherRender6Va, loadBias) << ",\n";
    os << "    \"actorRenderDispatcherRender5\": " << formatRvaHex(actorRenderDispatcherRender5Va, loadBias) << ",\n";
    os << "    \"actorRenderDispatcherRender3\": " << formatRvaHex(actorRenderDispatcherRender3Va, loadBias) << ",\n";
    os << "    \"actorGetSpatialNetworkData\": " << formatRvaHex(actorGetSpatialNetworkDataVa, loadBias) << ",\n";
    os << "    \"subChunkResetLights\": " << formatRvaHex(subChunkResetLightsVa, loadBias) << ",\n";
    os << "    \"subChunkReset\": " << formatRvaHex(subChunkResetVa, loadBias) << ",\n";
    os << "    \"subChunkSetBlocksToUniform\": " << formatRvaHex(subChunkSetBlocksToUniformVa, loadBias) << ",\n";
    os << "    \"levelChunkDeserializeSubChunk\": " << formatRvaHex(levelChunkDeserializeSubChunkVa, loadBias) << ",\n";
    os << "    \"levelChunkDeserializeBiomes\": " << formatRvaHex(levelChunkDeserializeBiomesVa, loadBias) << ",\n";
    os << "    \"levelChunkDeserializeBorderBlocks\": " << formatRvaHex(levelChunkDeserializeBorderBlocksVa, loadBias)
       << ",\n";
    os << "    \"levelChunkGetSubChunk\": " << formatRvaHex(levelChunkGetSubChunkVa, loadBias) << ",\n";
    os << "    \"mgGetResourcePackRepo\": " << formatRvaHex(mgGetResourcePackRepoVa, loadBias) << ",\n";
    os << "    \"ciGetResourcePackRepo\": " << formatRvaHex(ciGetResourcePackRepoVa, loadBias) << ",\n";
    os << "    \"rprRefreshPacks\": " << formatRvaHex(rprRefreshPacksVa, loadBias) << ",\n";
    os << "    \"rprIsResourcePackLoaded\": " << formatRvaHex(rprIsResourcePackLoadedVa, loadBias) << ",\n";
    os << "    \"rprAddWorldPackSource\": " << formatRvaHex(rprAddWorldPackSourceVa, loadBias) << ",\n";
    os << "    \"rprAddWorldResourcePacks\": " << formatRvaHex(rprAddWorldResourcePacksVa, loadBias) << ",\n";
    os << "    \"rprRemovePacksLoadedFromWorld\": " << formatRvaHex(rprRemovePacksLoadedFromWorldVa, loadBias) << ",\n";
    os << "    \"bgfxGlSubmit\": " << formatRvaHex(bgfxGlSubmitVa, loadBias) << ",\n";
    os << "    \"mgSetRenderingSize\": " << formatRvaHex(mgSetRenderingSizeVa, loadBias) << ",\n";
    os << "    \"mgSetUiSize\": " << formatRvaHex(mgSetUiSizeVa, loadBias) << ",\n";
    os << "    \"ciGetViewportInfo\": " << formatRvaHex(ciGetViewportInfoVa, loadBias) << ",\n";
    os << "    \"ciSetViewportInfo\": " << formatRvaHex(ciSetViewportInfoVa, loadBias) << ",\n";
    os << "    \"bgfxGlUpdateResolution\": " << formatRvaHex(bgfxGlUpdateResolutionVa, loadBias) << ",\n";
    os << "    \"bgfxGlContextResize\": " << formatRvaHex(bgfxGlContextResizeVa, loadBias) << ",\n";
    os << "    \"containerIsStillValid\": [";
    for (size_t i = 0; i < containerIsStillValidVas.size(); ++i) {
        if (i > 0) os << ", ";
        os << formatRvaHex(containerIsStillValidVas[i], loadBias);
    }
    os << "]\n";
    os << "  },\n";
    os << "  \"errors\": [";
    for (size_t i = 0; i < errors.size(); ++i) {
        if (i > 0) os << ", ";
        os << "\"" << jsonEscape(errors[i]) << "\"";
    }
    os << "]\n";
    os << "}";
    return os.str();
}

std::string AndroidGameAnchors::summaryString() const {
    char buf[1280];
    std::snprintf(
        buf,
        sizeof(buf),
        "mcpe=%s line=%s build=%s ms=%.1f coreCam=%d pkt=%d world=%d errs=%zu "
        "[CI=%d Lv=%d LP=%d Opt=%s] [tick=%d glr=%d lrcPos=0x%x simTimer=0x%x(inl=%d) nec(mp=%d,lcp=%d)] "
        "[mscOff=0x%x igssOff=0x%x mg(llc=%d,si=%d,iis=%d) llc(del=%d,has=%d,bp=%d) pkt(w=%d,r=%d/%d,h=0x%x)] "
        "hasLevelSimPauseHooks=%d levelSetSimPausedSlot=%d levelSetSimPausedVa=0x%llx "
        "phase1PacketLayouts=%d phase2PacketLayouts=%d levelSettingsLaunchLayout=%d "
        "levelSettingsSeedOff=%d levelSettingsGameTypeOff=%d levelSettingsForceGameTypeOff=%d "
        "levelSettingsGeneratorOff=%d levelSettingsImmutableWorldOff=%d levelSettingsMultiplayerIntentOff=%d "
        "levelSettingsLanBroadcastIntentOff=%d levelSettingsDaylightCycleOff=%d "
        "levelSettingsDisablePlayerInteractionsOff=%d levelSettingsDefaultSpawnOff=%d",
        mcpeFound ? "1" : "0",
        majorLine.c_str(),
        buildIdHex.empty() ? "none" : buildIdHex.substr(0, std::min<size_t>(12u, buildIdHex.size())).c_str(),
        resolveMs,
        hasCoreCameraHooks() ? 1 : 0,
        hasPacketHooks() ? 1 : 0,
        hasWorldLaunchHooks() ? 1 : 0,
        errors.size(),
        ciSlotCount,
        levelSlotCount,
        lpSlotCount,
        optionsRttiClass.c_str(),
        levelTickSlot,
        ciGetLevelRendererSlot,
        static_cast<unsigned int>(std::max(0, lrcCameraPosOff)),
        static_cast<unsigned int>(std::max(0, mcSimTimerOff)),
        timerInlined ? 1 : 0,
        necMovePlayerSlot,
        necLevelChunkSlot,
        static_cast<unsigned int>(std::max(0, mscScreenModelOff)),
        static_cast<unsigned int>(std::max(0, mgGameServerStartupOff)),
        mgGetLevelListCacheSlot,
        mgGetServerInstanceSlot,
        mgIsInServerSlot,
        llcDeleteLevelSlot,
        llcHasLevelWithIdSlot,
        llcGetBasePathSlot,
        packetWriteSlot,
        packetReadSlot,
        packetReadImplSlot,
        static_cast<unsigned int>(std::max(0, packetHandlerOff)),
        hasLevelSimPauseHooks() ? 1 : 0,
        levelSetSimPausedSlot,
        static_cast<unsigned long long>(levelSetSimPausedVa),
        hasPhase1PacketLayouts() ? 1 : 0,
        hasPhase2PacketLayouts() ? 1 : 0,
        packets.hasLevelSettingsLaunchLayout() ? 1 : 0,
        packets.levelSettingsSeedOff,
        packets.levelSettingsGameTypeOff,
        packets.levelSettingsForceGameTypeOff,
        packets.levelSettingsGeneratorOff,
        packets.levelSettingsImmutableWorldOff,
        packets.levelSettingsMultiplayerIntentOff,
        packets.levelSettingsLanBroadcastIntentOff,
        packets.levelSettingsDaylightCycleOff,
        packets.levelSettingsDisablePlayerInteractionsOff,
        packets.levelSettingsDefaultSpawnOff
    );
    return std::string(buf);
}

namespace {

struct AnchorPrefetchState {
    std::mutex         mutex;
    std::thread        worker;
    bool               active = false;
    bool               ready  = false;
    AndroidGameAnchors result{};

    ~AnchorPrefetchState() {
        if (worker.joinable()) {
            worker.join();
        }
    }
};

AnchorPrefetchState& anchorPrefetchState() {
    static AnchorPrefetchState sState;
    return sState;
}

} // namespace

AndroidGameAnchors resolveAndroidGameAnchors() {
#ifndef PLAYBACK_OFFLINE_ELF_LOADER
    RuntimeImage img;
    ::dl_iterate_phdr(phdrCallback, &img);
    return resolveFromRuntimeImage(img);
#else
    AndroidGameAnchors out;
    out.errors.push_back(
        "resolveAndroidGameAnchors() requires Android runtime; use resolveAndroidGameAnchorsFromFile()"
    );
    return out;
#endif
}

void prefetchAndroidGameAnchorsAsync() {
#ifndef PLAYBACK_OFFLINE_ELF_LOADER
    auto& state = anchorPrefetchState();
    {
        std::lock_guard lock(state.mutex);
        if (state.active || state.ready) {
            return;
        }
    }

    RuntimeImage img;
    ::dl_iterate_phdr(phdrCallback, &img);
    if (!img.found) {
        return;
    }

    unsigned int const hw = std::thread::hardware_concurrency();
    img.maxWorkerThreads  = std::max<size_t>(1u, hw > 2u ? hw - 1u : 1u);

    std::lock_guard lock(state.mutex);
    if (state.active || state.ready) {
        return;
    }
    if (state.worker.joinable()) {
        state.worker.join();
    }
    state.active = true;
    state.ready  = false;
    state.result = AndroidGameAnchors{};
    state.worker = std::thread([img = std::move(img)]() mutable {
        AndroidGameAnchors resolved = resolveFromRuntimeImage(img, /*emitLogs=*/false);
        auto&              st       = anchorPrefetchState();
        std::lock_guard    wlock(st.mutex);
        if (st.active) {
            st.result = std::move(resolved);
            st.ready  = true;
            st.active = false;
        }
    });
#endif
}

void cancelAndroidGameAnchorsPrefetch() {
    auto&       state = anchorPrefetchState();
    std::thread toJoin;
    {
        std::lock_guard lock(state.mutex);
        toJoin       = std::move(state.worker);
        state.active = false;
        state.ready  = false;
        state.result = AndroidGameAnchors{};
    }
    if (toJoin.joinable()) {
        toJoin.join();
    }
}

AndroidGameAnchors takeOrResolveAndroidGameAnchors(double* outMainWaitMs, bool* outPrefetched) {
    auto&              state = anchorPrefetchState();
    std::thread        toJoin;
    AndroidGameAnchors prefetchedResult;
    bool               hadPrefetch = false;

    auto const waitStart = std::chrono::steady_clock::now();
    {
        std::lock_guard lock(state.mutex);
        toJoin = std::move(state.worker);
    }
    if (toJoin.joinable()) {
        toJoin.join();
    }
    {
        std::lock_guard lock(state.mutex);
        if (state.ready) {
            prefetchedResult = std::move(state.result);
            hadPrefetch      = true;
        }
        state.active = false;
        state.ready  = false;
        state.result = AndroidGameAnchors{};
    }
    auto const waitEnd = std::chrono::steady_clock::now();

    if (hadPrefetch && prefetchedResult.mcpeFound) {
        logAnchorStats(prefetchedResult);
        if (outMainWaitMs) {
            *outMainWaitMs = std::chrono::duration<double, std::milli>(waitEnd - waitStart).count();
        }
        if (outPrefetched) {
            *outPrefetched = true;
        }
        return prefetchedResult;
    }

    auto const         syncStart  = std::chrono::steady_clock::now();
    AndroidGameAnchors syncResult = resolveAndroidGameAnchors();
    auto const         syncEnd    = std::chrono::steady_clock::now();
    if (outMainWaitMs) {
        *outMainWaitMs = std::chrono::duration<double, std::milli>(syncEnd - syncStart).count();
    }
    if (outPrefetched) {
        *outPrefetched = false;
    }
    return syncResult;
}

AndroidGameAnchors const& cachedAndroidGameAnchors() {
    static std::once_flag     once;
    static AndroidGameAnchors cached;
    std::call_once(once, []() { cached = resolveAndroidGameAnchors(); });
    return cached;
}

#ifdef PLAYBACK_OFFLINE_ELF_LOADER
AndroidGameAnchors resolveAndroidGameAnchorsFromFile(std::string const& elfPath) {
    MappedElfImage mapped;
    RuntimeImage   img;
    std::string    err;
    if (!loadOfflineElf64(elfPath, mapped, img, err)) {
        AndroidGameAnchors out;
        out.mcpePath = elfPath;
        out.errors.push_back(std::move(err));
        return out;
    }
    return resolveFromRuntimeImage(img);
}
#endif

} // namespace playback::platform::android
