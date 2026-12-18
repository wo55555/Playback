#pragma once

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace playback::platform::android::anchors_detail {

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

inline constexpr uint32_t PT_LOAD         = 1u;
inline constexpr uint32_t PT_DYNAMIC      = 2u;
inline constexpr uint32_t PT_NOTE         = 4u;
inline constexpr uint32_t PT_GNU_EH_FRAME = 0x6474e550u;
inline constexpr uint32_t PT_GNU_RELRO    = 0x6474e552u;

inline constexpr uint32_t PF_X = 1u;
inline constexpr uint32_t PF_W = 2u;
inline constexpr uint32_t PF_R = 4u;

inline constexpr int64_t DT_NULL           = 0;
inline constexpr int64_t DT_PLTRELSZ       = 2;
inline constexpr int64_t DT_STRTAB         = 5;
inline constexpr int64_t DT_SYMTAB         = 6;
inline constexpr int64_t DT_RELA           = 7;
inline constexpr int64_t DT_RELASZ         = 8;
inline constexpr int64_t DT_RELAENT        = 9;
inline constexpr int64_t DT_STRSZ          = 10;
inline constexpr int64_t DT_SYMENT         = 11;
inline constexpr int64_t DT_JMPREL         = 23;
inline constexpr int64_t DT_RELRSZ         = 35;
inline constexpr int64_t DT_RELR           = 36;
inline constexpr int64_t DT_RELRENT        = 37;
inline constexpr int64_t DT_ANDROID_RELA   = 0x60000011;
inline constexpr int64_t DT_ANDROID_RELASZ = 0x60000012;

inline constexpr uint32_t R_AARCH64_ABS64     = 257u;
inline constexpr uint32_t R_AARCH64_GLOB_DAT  = 1025u;
inline constexpr uint32_t R_AARCH64_JUMP_SLOT = 1026u;
inline constexpr uint32_t R_AARCH64_RELATIVE  = 1027u;

inline constexpr uint16_t SHN_UNDEF     = 0u;
inline constexpr uint16_t SHN_ABS       = 0xfff1u;
inline constexpr uint8_t  STT_FUNC      = 2u;
inline constexpr uint8_t  STT_GNU_IFUNC = 10u;

#endif // PLAYBACK_OFFLINE_ELF_LOADER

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

[[nodiscard]] size_t anchorWorkerCount(size_t maxWorkers = 8u) noexcept;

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

    [[nodiscard]] size_t workerCount(size_t maxWorkers = 8u) const noexcept;

    std::vector<uintptr_t>                     ehStarts;
    std::vector<std::pair<uint64_t, uint32_t>> relroSorted;

    void parseEhFrameHdr();

    void buildRelroIndex();

    [[nodiscard]] bool isText(uintptr_t va) const noexcept;

    [[nodiscard]] bool isRodata(uintptr_t va) const noexcept;

    [[nodiscard]] bool isInAllExec(uintptr_t va) const noexcept;

    [[nodiscard]] bool isPureVirtual(uintptr_t va) const noexcept;

    [[nodiscard]] bool isVtableSlotStrict(uintptr_t va) const noexcept;

    [[nodiscard]] uint32_t readRelroU32(uintptr_t va) const noexcept;

    [[nodiscard]] uint64_t readRelroU64(uintptr_t va) const noexcept;

    [[nodiscard]] int64_t readRelroI64(uintptr_t va) const noexcept;

    [[nodiscard]] bool isPltStub(uintptr_t va) const noexcept;

    [[nodiscard]] size_t funcSize(uintptr_t fnVa) const noexcept;

    [[nodiscard]] uintptr_t resolveVeneer(uintptr_t va) const noexcept;

    [[nodiscard]] bool isReadableAddr(uintptr_t va, size_t len) const noexcept;

    [[nodiscard]] uintptr_t resolveCallTarget(uintptr_t targetVa) const noexcept;

    // Locate the ARM64 .plt stub VA for a dynamically imported symbol via .rela.plt (DT_JMPREL).
    [[nodiscard]] uintptr_t findPltStubBySymbol(std::string_view symbolName, bool prefix = false) const noexcept;

    [[nodiscard]] std::pair<uintptr_t, uintptr_t> funcBounds(uintptr_t pc) const noexcept;

    [[nodiscard]] std::pair<uint32_t const*, size_t> getInsns(uintptr_t startVa, size_t maxCount) const noexcept;

    [[nodiscard]] std::tuple<size_t, uint32_t const*, size_t>
    getFuncInsns(uintptr_t fnVa, size_t maxInsns = 2048) const noexcept;

    [[nodiscard]] std::vector<uintptr_t> findRelroRefs(uintptr_t targetVa) const;

    [[nodiscard]] std::vector<uintptr_t> findRodataCstrExact(std::string_view s) const;

    [[nodiscard]] RodataExactCache findRodataCstrExactBatch(std::vector<std::string_view> const& queries) const;

    [[nodiscard]] std::vector<uintptr_t> findRodataCstrTail(std::string_view s) const;

    struct RodataSubstrQuery {
        std::string_view sub;
        size_t           limit = 32u;
    };

    [[nodiscard]] RodataExactCache findRodataCstrTailBatch(std::vector<std::string_view> const& queries) const;

    [[nodiscard]] std::vector<std::vector<std::pair<uintptr_t, std::string>>>
    findRodataCstrSubstrBatch(std::vector<RodataSubstrQuery> const& queries) const;

    [[nodiscard]] std::vector<std::pair<uintptr_t, std::string>>
    findRodataCstrSubstr(std::string_view sub, size_t limit = 32) const;

    [[nodiscard]] std::optional<std::string> readRodataCstr(uintptr_t va, size_t maxLen = 160) const;

    [[nodiscard]] std::vector<int32_t> extractBlrVoffs(uintptr_t fnVa, size_t maxInsns = 64) const;

    // Single-pass batch ADRP+ADD xref scanner across .text
    [[nodiscard]] std::unordered_map<uintptr_t, std::vector<uintptr_t>>
    findAdrpAddXrefsBatch(std::vector<uintptr_t> const& targetVas, size_t window = 16) const;

    // Single-pass batch B and BL caller scanner across .text
    [[nodiscard]] std::unordered_map<uintptr_t, std::vector<BranchCallerHit>>
    findBranchCallersBatch(std::vector<uintptr_t> const& targetVas) const;

    // Resolves all Itanium RTTI vtables (offset_to_top <= 0) using strict slot validation.
    [[nodiscard]] std::vector<VtableCandidate> resolveAllVtables(
        std::string_view        ztsName,
        RodataExactCache const* exactCache        = nullptr,
        bool                    allowTailFallback = true
    ) const;

    // Resolves primary Itanium RTTI vtable (offset_to_top == 0) using strict slot validation.
    [[nodiscard]] std::vector<VtableCandidate> resolvePrimaryVtable(
        std::string_view        ztsName,
        RodataExactCache const* exactCache        = nullptr,
        bool                    allowTailFallback = true
    ) const;

    [[nodiscard]] std::vector<uintptr_t>
    findZtisExact(std::string_view ztsName, RodataExactCache const* exactCache = nullptr) const;

    // Resolves the first matching ZTS candidate among alternates.
    [[nodiscard]] std::pair<std::string, std::optional<VtableCandidate>> resolvePrimaryFromAlternates(
        std::initializer_list<char const*> ztsCandidates,
        RodataExactCache const*            exactCache = nullptr
    ) const;
};

} // namespace playback::platform::android::anchors_detail
