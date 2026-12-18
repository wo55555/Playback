#include "playback/platform/android/mc/anchors/ElfImage.h"

#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/anchors/RuntimeImage.h"

#ifndef PLAYBACK_OFFLINE_ELF_LOADER
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#else
#include <fstream>
#endif

#include <cstring>
#include <string_view>
#include <utility>

namespace playback::platform::android::anchors_detail {

namespace {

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
    img->cxaPureVirtual    = resolveExtSym("__cxa_pure_virtual");
    img->cxaDeletedVirtual = resolveExtSym("__cxa_deleted_virtual");
    img->jsonIsBoolVa      = mc::stripTag(resolveExtSym("_ZNK4Json5Value6isBoolEv"));
    img->jsonCtorBoolVa    = mc::stripTag(resolveExtSym("_ZN4Json5ValueC1Eb"));
    img->jsonIsStringVa    = mc::stripTag(resolveExtSym("_ZNK4Json5Value8isStringEv"));
    img->jsonAsStringVa    = mc::stripTag(
        resolveExtSym("_ZNK4Json5Value8asStringERKNSt6__ndk112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEE")
    );

    return 0;
}

#else // PLAYBACK_OFFLINE_ELF_LOADER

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

#endif // PLAYBACK_OFFLINE_ELF_LOADER

} // namespace

#ifndef PLAYBACK_OFFLINE_ELF_LOADER

void locateRuntimeImage(RuntimeImage& img) { ::dl_iterate_phdr(phdrCallback, &img); }

#else // PLAYBACK_OFFLINE_ELF_LOADER


bool MappedElfImage::allocateAligned(size_t spanSize) {
    storage.assign(spanSize + 65536u, 0u);
    uintptr_t const raw = reinterpret_cast<uintptr_t>(storage.data());
    uintptr_t const aln = (raw + 65535u) & ~uintptr_t{65535u};
    ptr                 = reinterpret_cast<uint8_t*>(aln);
    size                = spanSize;
    return ptr != nullptr;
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

} // namespace playback::platform::android::anchors_detail
