#include <backend/elf_exe_writer.hpp>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <vector>

namespace Backend {

namespace {

namespace fs = std::filesystem;

// --- ELF64 constants (elf.h names) -------------------------------------------
constexpr std::uint16_t ET_EXEC = 2;
constexpr std::uint16_t ET_DYN = 3;
constexpr std::uint16_t EM_X86_64 = 62;

constexpr std::uint32_t PT_LOAD = 1;
constexpr std::uint32_t PT_DYNAMIC = 2;
constexpr std::uint32_t PT_INTERP = 3;
constexpr std::uint32_t PT_PHDR = 6;
constexpr std::uint32_t PT_GNU_STACK = 0x6474E551;

constexpr std::uint32_t PF_X = 1;
constexpr std::uint32_t PF_W = 2;
constexpr std::uint32_t PF_R = 4;

constexpr std::uint32_t SHT_PROGBITS = 1;
constexpr std::uint32_t SHT_STRTAB = 3;
constexpr std::uint32_t SHT_RELA = 4;
constexpr std::uint32_t SHT_HASH = 5;
constexpr std::uint32_t SHT_DYNAMIC = 6;
constexpr std::uint32_t SHT_NOBITS = 8;
constexpr std::uint32_t SHT_DYNSYM = 11;

constexpr std::uint64_t SHF_WRITE = 0x1;
constexpr std::uint64_t SHF_ALLOC = 0x2;
constexpr std::uint64_t SHF_EXECINSTR = 0x4;

constexpr std::uint8_t STB_GLOBAL = 1;
constexpr std::uint8_t STT_FUNC = 2;

constexpr std::uint32_t R_X86_64_GLOB_DAT = 6;
constexpr std::uint32_t R_X86_64_RELATIVE = 8;

constexpr std::int64_t DT_NULL = 0;
constexpr std::int64_t DT_NEEDED = 1;
constexpr std::int64_t DT_HASH = 4;
constexpr std::int64_t DT_STRTAB = 5;
constexpr std::int64_t DT_SYMTAB = 6;
constexpr std::int64_t DT_RELA = 7;
constexpr std::int64_t DT_RELASZ = 8;
constexpr std::int64_t DT_RELAENT = 9;
constexpr std::int64_t DT_STRSZ = 10;
constexpr std::int64_t DT_SYMENT = 11;
constexpr std::int64_t DT_SONAME = 14;
constexpr std::int64_t DT_DEBUG = 21;
constexpr std::int64_t DT_RUNPATH = 29;
constexpr std::int64_t DT_FLAGS = 30;
constexpr std::int64_t DT_RELACOUNT = 0x6FFFFFF9;
constexpr std::int64_t DT_FLAGS_1 = 0x6FFFFFFB;
constexpr std::uint64_t DF_BIND_NOW = 0x8;
constexpr std::uint64_t DF_1_NOW = 0x1;
constexpr std::uint64_t DF_1_PIE = 0x08000000;

constexpr std::uint64_t kPage = 0x1000;
constexpr std::uint64_t kEhdrSize = 64;
constexpr std::uint64_t kPhdrSize = 56;
constexpr std::uint64_t kShdrSize = 64;
// Each import's stub: jmp qword [rip + got] (6 bytes) + ud2, padded to 8.
constexpr std::uint64_t kStubSize = 8;

std::uint64_t alignUp(std::uint64_t v, std::uint64_t a) {
    return a <= 1 ? v : (v + a - 1) & ~(a - 1);
}

void w16(std::vector<std::uint8_t>& b, std::size_t off, std::uint16_t v) {
    for (int i = 0; i < 2; ++i) b[off + i] = (v >> (8 * i)) & 0xFF;
}
void w32(std::vector<std::uint8_t>& b, std::size_t off, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) b[off + i] = (v >> (8 * i)) & 0xFF;
}
void w64(std::vector<std::uint8_t>& b, std::size_t off, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) b[off + i] = (v >> (8 * i)) & 0xFF;
}
std::uint16_t r16(const std::vector<std::uint8_t>& b, std::size_t off) {
    return static_cast<std::uint16_t>(b[off] | (b[off + 1] << 8));
}
std::uint32_t r32(const std::vector<std::uint8_t>& b, std::size_t off) {
    std::uint32_t v = 0;
    for (int i = 3; i >= 0; --i) v = (v << 8) | b[off + i];
    return v;
}
std::uint64_t r64(const std::vector<std::uint8_t>& b, std::size_t off) {
    std::uint64_t v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | b[off + i];
    return v;
}

struct StrTab {
    std::vector<std::uint8_t> bytes{0};
    std::map<std::string, std::uint32_t> seen;
    std::uint32_t add(const std::string& s) {
        if (s.empty()) return 0;
        auto it = seen.find(s);
        if (it != seen.end()) return it->second;
        std::uint32_t off = static_cast<std::uint32_t>(bytes.size());
        bytes.insert(bytes.end(), s.begin(), s.end());
        bytes.push_back(0);
        seen[s] = off;
        return off;
    }
};

// The classic SysV ELF hash (DT_HASH). mlibc's loader and glibc both accept it.
std::uint32_t elfHash(const std::string& name) {
    std::uint32_t h = 0;
    for (unsigned char c : name) {
        h = (h << 4) + c;
        std::uint32_t g = h & 0xF0000000u;
        if (g) h ^= g >> 24;
        h &= ~g;
    }
    return h;
}

// One output section. Chunks are grouped into the three loaded segments.
struct Chunk {
    std::string name;
    std::uint32_t type = SHT_PROGBITS;
    std::uint64_t flags = SHF_ALLOC;
    std::vector<std::uint8_t> bytes;
    std::uint64_t nobitsSize = 0;  // SHT_NOBITS only
    std::uint64_t align = 1;
    std::uint64_t entsize = 0;
    const Chunk* link = nullptr;
    std::uint32_t info = 0;
    std::uint64_t vaddr = 0;
    std::uint64_t fileOff = 0;

    bool nobits() const { return type == SHT_NOBITS; }
    std::uint64_t size() const { return nobits() ? nobitsSize : bytes.size(); }
};

struct Segment {
    std::uint32_t flags = PF_R;
    std::vector<Chunk*> chunks;
    bool holdsHeaders = false;
    std::uint64_t fileOff = 0;
    std::uint64_t vaddr = 0;
    std::uint64_t fileSize = 0;
    std::uint64_t memSize = 0;
    bool empty() const {
        if (holdsHeaders) return false;
        for (const Chunk* c : chunks) {
            if (c->size() != 0) return false;
        }
        return true;
    }
};

// Symbols the built-in linker defines itself, standing in for what a linker
// script would export. Declared in a program as `extern fun` and used by
// address (`&__ins_bss_start`).
bool isSyntheticSymbol(const std::string& name) {
    static const std::set<std::string> names = {
        "__ins_image_start",  "__ins_image_end",
        "__ins_text_start",   "__ins_text_end",
        "__ins_rodata_start", "__ins_rodata_end",
        "__ins_data_start",   "__ins_data_end",
        "__ins_bss_start",    "__ins_bss_end",
    };
    return names.count(name) != 0;
}

}  // namespace

bool ElfExeWriter::write(const MachineCode& code, const std::string& path,
                         const ElfExeOptions& opt, std::string& errorOut) {
    const bool dynamic = !opt.interpreter.empty();
    const bool pie = opt.pie;
    if (pie && !dynamic) {
        errorOut = "ELF linker: a position-independent executable needs a dynamic loader";
        return false;
    }
    if (opt.rawBinary && (dynamic || opt.multiboot2)) {
        errorOut = dynamic ? "ELF linker: a raw binary cannot import from shared libraries"
                           : "ELF linker: --multiboot2 needs an ELF image, not --raw-binary";
        return false;
    }
    const std::uint64_t base = pie ? 0 : opt.baseAddress;
    if (!opt.rawBinary && base % kPage != 0) {
        errorOut = "ELF linker: base address must be page aligned (0x1000)";
        return false;
    }

    // --- imports: referenced, undefined, not ours to define -------------------
    std::vector<std::uint32_t> imports;  // symbol indices, first-reference order
    std::map<std::uint32_t, std::size_t> importSlot;
    for (const Relocation& r : code.relocations) {
        if (r.symbol >= code.symbols.size()) {
            errorOut = "ELF linker: relocation references out-of-range symbol";
            return false;
        }
        const Symbol& s = code.symbols[r.symbol];
        if (s.defined || isSyntheticSymbol(s.name)) continue;
        if (!s.dll.empty() || r.kind == RelocKind::ImportCall32) {
            errorOut = "ELF linker: '" + s.name + "' is a dll(\"" + s.dll +
                       "\") import, which only Windows targets can resolve; use lib(...) on ELF";
            return false;
        }
        if (importSlot.count(r.symbol)) continue;
        importSlot[r.symbol] = imports.size();
        imports.push_back(r.symbol);
    }
    if (!dynamic && !imports.empty()) {
        std::string names;
        for (std::size_t i = 0; i < imports.size() && i < 8; ++i) {
            names += (i ? ", " : "") + code.symbols[imports[i]].name;
        }
        if (imports.size() > 8) names += ", ...";
        errorOut = "ELF linker: unresolved symbol(s): " + names +
                   ". A static executable cannot import; tag the extern with lib(\"name\") "
                   "to load it from a shared library";
        return false;
    }

    // RELATIVE relocations a PIE needs: one per absolute 64-bit address.
    std::size_t relativeCount = 0;
    if (pie) {
        for (const Relocation& r : code.relocations) {
            if (r.kind == RelocKind::Abs64) ++relativeCount;
        }
    }

    // --- chunks -------------------------------------------------------------
    Chunk multiboot{".multiboot2_header"};
    Chunk interp{".interp"};
    Chunk hash{".hash", SHT_HASH};
    Chunk dynsym{".dynsym", SHT_DYNSYM};
    Chunk dynstr{".dynstr", SHT_STRTAB};
    Chunk rela{".rela.dyn", SHT_RELA};
    Chunk rodata{".rodata"};
    Chunk text{".text", SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR};
    std::vector<Chunk> extra;
    Chunk plt{".plt", SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR};
    Chunk got{".got", SHT_PROGBITS, SHF_ALLOC | SHF_WRITE};
    Chunk dyn{".dynamic", SHT_DYNAMIC, SHF_ALLOC | SHF_WRITE};
    Chunk data{".data", SHT_PROGBITS, SHF_ALLOC | SHF_WRITE};
    Chunk bss{".bss", SHT_NOBITS, SHF_ALLOC | SHF_WRITE};

    text.bytes = code.text.bytes;
    text.align = code.text.alignment;
    extra.reserve(code.extraText.size());
    for (const Section& s : code.extraText) {
        Chunk c{s.name, SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR};
        c.bytes = s.bytes;
        c.align = s.alignment;
        extra.push_back(std::move(c));
    }
    rodata.bytes = code.rodata.bytes;
    rodata.align = code.rodata.alignment;
    data.bytes = code.data.bytes;
    data.align = code.data.alignment;
    bss.nobitsSize = code.bss.bssSize;
    bss.align = code.bss.alignment;

    if (opt.multiboot2) {
        // Multiboot2 header: magic, architecture (0 = i386 protected mode),
        // header length, checksum, then the terminating tag (type 0, size 8).
        constexpr std::uint32_t kMagic = 0xE85250D6u;
        constexpr std::uint32_t kLen = 24;
        multiboot.bytes.assign(kLen, 0);
        w32(multiboot.bytes, 0, kMagic);
        w32(multiboot.bytes, 4, 0);
        w32(multiboot.bytes, 8, kLen);
        w32(multiboot.bytes, 12, static_cast<std::uint32_t>(0u - (kMagic + kLen)));
        w32(multiboot.bytes, 20, 8);
        multiboot.align = 8;
    }

    StrTab dstr;
    std::vector<std::uint32_t> neededOff;
    std::uint32_t runpathOff = 0;
    std::size_t dynEntries = 0;
    if (dynamic) {
        interp.bytes.assign(opt.interpreter.begin(), opt.interpreter.end());
        interp.bytes.push_back(0);

        for (const auto& lib : opt.needed) neededOff.push_back(dstr.add(lib));
        if (!opt.runpath.empty()) runpathOff = dstr.add(opt.runpath);

        // .dynsym: null symbol, then one undefined global function per import.
        const std::size_t nsym = imports.size() + 1;
        dynsym.bytes.assign(nsym * 24, 0);
        dynsym.align = 8;
        dynsym.entsize = 24;
        dynsym.info = 1;  // index of the first non-local symbol
        std::vector<std::string> symNames(nsym);
        for (std::size_t i = 0; i < imports.size(); ++i) {
            const std::string& name = code.symbols[imports[i]].name;
            symNames[i + 1] = name;
            const std::size_t e = (i + 1) * 24;
            w32(dynsym.bytes, e + 0, dstr.add(name));
            dynsym.bytes[e + 4] = static_cast<std::uint8_t>((STB_GLOBAL << 4) | STT_FUNC);
        }
        dynstr.bytes = dstr.bytes;

        // .hash: nbucket, nchain, buckets[], chains[].
        const std::uint32_t nbucket = static_cast<std::uint32_t>(std::max<std::size_t>(1, nsym));
        hash.bytes.assign((2 + nbucket + nsym) * 4, 0);
        hash.align = 8;
        hash.entsize = 4;
        w32(hash.bytes, 0, nbucket);
        w32(hash.bytes, 4, static_cast<std::uint32_t>(nsym));
        for (std::size_t i = 1; i < nsym; ++i) {
            const std::uint32_t b = elfHash(symNames[i]) % nbucket;
            const std::size_t bucketOff = (2 + b) * 4;
            // Prepend to the bucket's chain.
            w32(hash.bytes, (2 + nbucket + i) * 4, r32(hash.bytes, bucketOff));
            w32(hash.bytes, bucketOff, static_cast<std::uint32_t>(i));
        }

        rela.bytes.assign((relativeCount + imports.size()) * 24, 0);
        rela.align = 8;
        rela.entsize = 24;

        plt.bytes.assign(imports.size() * kStubSize, 0);
        plt.align = 16;
        got.bytes.assign(imports.size() * 8, 0);
        got.align = 8;
        got.entsize = 8;

        dynEntries = neededOff.size() + (runpathOff ? 1 : 0) +
                     5 /*HASH STRTAB SYMTAB STRSZ SYMENT*/ +
                     (rela.size() ? 3 : 0) + (relativeCount ? 1 : 0) +
                     3 /*FLAGS FLAGS_1 DEBUG*/ + 1 /*NULL*/;
        dyn.bytes.assign(dynEntries * 16, 0);
        dyn.align = 8;
        dyn.entsize = 16;

        hash.link = &dynsym;
        dynsym.link = &dynstr;
        rela.link = &dynsym;
        dyn.link = &dynstr;
    }

    // --- segments -----------------------------------------------------------
    Segment segR{PF_R}, segX{PF_R | PF_X}, segW{PF_R | PF_W};
    segR.holdsHeaders = !opt.rawBinary;
    segR.chunks = {&multiboot, &interp, &hash, &dynsym, &dynstr, &rela, &rodata};
    segX.chunks.push_back(&text);
    for (Chunk& c : extra) segX.chunks.push_back(&c);
    segX.chunks.push_back(&plt);
    segW.chunks = {&got, &dyn, &data, &bss};

    // A flat binary starts with code, as a boot loader jumping to the first
    // byte expects; an ELF file starts with its own headers.
    std::vector<Segment*> segs = opt.rawBinary
                                     ? std::vector<Segment*>{&segX, &segR, &segW}
                                     : std::vector<Segment*>{&segR, &segX, &segW};
    std::vector<Segment*> loaded;
    for (Segment* s : segs) {
        if (!s->empty()) loaded.push_back(s);
    }

    const std::size_t phnum = opt.rawBinary ? 0
                              : loaded.size() + 1 /*GNU_STACK*/ +
                                    (dynamic ? 3 /*PHDR INTERP DYNAMIC*/ : 0);
    const std::uint64_t headersSize = opt.rawBinary ? 0 : kEhdrSize + phnum * kPhdrSize;

    // --- layout -------------------------------------------------------------
    // ELF: each segment starts on a fresh page, with file offset == vaddr - base
    // so the loader can map it directly. Raw: sections pack back to back.
    std::uint64_t cur = 0;
    for (Segment* s : segs) {
        std::uint64_t segAlign = opt.rawBinary ? 1 : kPage;
        if (opt.rawBinary) {
            for (const Chunk* c : s->chunks) segAlign = std::max(segAlign, c->align);
        }
        const bool first = s == loaded.front();
        s->fileOff = first ? 0 : alignUp(cur, segAlign);
        s->vaddr = base + s->fileOff;
        std::uint64_t off = s->fileOff + (s->holdsHeaders ? headersSize : 0);
        std::uint64_t fileEnd = off;
        std::uint64_t memEnd = off;
        for (Chunk* c : s->chunks) {
            if (c->nobits()) {
                c->fileOff = fileEnd;
                c->vaddr = base + alignUp(memEnd, c->align);
                if (c->size()) memEnd = c->vaddr - base + c->size();
                continue;
            }
            off = alignUp(off, c->align);
            c->fileOff = off;
            c->vaddr = base + off;
            off += c->size();
            fileEnd = off;
            memEnd = off;
        }
        s->fileSize = fileEnd - s->fileOff;
        s->memSize = memEnd - s->fileOff;
        if (!s->empty()) cur = fileEnd;
    }
    const std::uint64_t imageEnd = segW.empty() ? base + cur : segW.vaddr + segW.memSize;

    auto chunkFor = [&](const Symbol& s) -> const Chunk* {
        if (!s.customSection.empty()) {
            for (std::size_t i = 0; i < code.extraText.size(); ++i) {
                if (code.extraText[i].name == s.customSection) return &extra[i];
            }
            return nullptr;
        }
        switch (s.section) {
            case SectionKind::Text: return &text;
            case SectionKind::RoData: return &rodata;
            case SectionKind::Data: return &data;
            case SectionKind::Bss: return &bss;
        }
        return nullptr;
    };
    auto syntheticAddr = [&](const std::string& n) -> std::uint64_t {
        const Chunk* lastX = extra.empty() ? &text : &extra.back();
        if (n == "__ins_image_start") return base;
        if (n == "__ins_image_end") return imageEnd;
        if (n == "__ins_text_start") return text.vaddr;
        if (n == "__ins_text_end") return lastX->vaddr + lastX->size();
        if (n == "__ins_rodata_start") return rodata.vaddr;
        if (n == "__ins_rodata_end") return rodata.vaddr + rodata.size();
        if (n == "__ins_data_start") return data.vaddr;
        if (n == "__ins_data_end") return data.vaddr + data.size();
        if (n == "__ins_bss_start") return bss.vaddr;
        return bss.vaddr + bss.size();  // __ins_bss_end
    };
    auto symAddr = [&](std::uint32_t idx, std::uint64_t& out) -> bool {
        const Symbol& s = code.symbols[idx];
        if (s.defined) {
            const Chunk* c = chunkFor(s);
            if (!c) {
                errorOut = "ELF linker: symbol '" + s.name + "' is in unknown section '" +
                           s.customSection + "'";
                return false;
            }
            out = c->vaddr + s.offset;
            return true;
        }
        if (isSyntheticSymbol(s.name)) {
            out = syntheticAddr(s.name);
            return true;
        }
        auto it = importSlot.find(idx);
        if (it == importSlot.end()) {
            errorOut = "ELF linker: unresolved symbol '" + s.name + "'";
            return false;
        }
        out = plt.vaddr + it->second * kStubSize;  // the import's stub
        return true;
    };

    // --- relocations --------------------------------------------------------
    std::vector<std::uint64_t> relativeAt;  // PIE: sites holding an absolute address
    std::vector<std::uint64_t> relativeVal;
    for (const Relocation& r : code.relocations) {
        Chunk* site = nullptr;
        if (!r.customSection.empty()) {
            for (std::size_t i = 0; i < code.extraText.size(); ++i) {
                if (code.extraText[i].name == r.customSection) site = &extra[i];
            }
        } else {
            switch (r.section) {
                case SectionKind::Text: site = &text; break;
                case SectionKind::RoData: site = &rodata; break;
                case SectionKind::Data: site = &data; break;
                case SectionKind::Bss: break;
            }
        }
        if (!site) {
            errorOut = "ELF linker: relocation in a section that holds no bytes";
            return false;
        }
        std::uint64_t target = 0;
        if (!symAddr(r.symbol, target)) return false;
        target += static_cast<std::uint64_t>(r.addend);
        const std::uint64_t place = site->vaddr + r.offset;
        const std::string& symName = code.symbols[r.symbol].name;

        switch (r.kind) {
            case RelocKind::Rel32:
            case RelocKind::RipData32: {
                const std::int64_t disp =
                    static_cast<std::int64_t>(target) - static_cast<std::int64_t>(place + 4);
                if (disp < INT32_MIN || disp > INT32_MAX) {
                    errorOut = "ELF linker: '" + symName + "' is out of 32-bit PC-relative range";
                    return false;
                }
                w32(site->bytes, r.offset, static_cast<std::uint32_t>(disp));
                break;
            }
            case RelocKind::Abs64:
                w64(site->bytes, r.offset, target);
                if (pie) {
                    relativeAt.push_back(place);
                    relativeVal.push_back(target);
                }
                break;
            case RelocKind::Addr32:
                if (pie) {
                    errorOut = "ELF linker: a 32-bit absolute address of '" + symName +
                               "' cannot be relocated in a position-independent executable";
                    return false;
                }
                if (target > UINT32_MAX) {
                    errorOut = "ELF linker: address of '" + symName +
                               "' does not fit the 32-bit absolute relocation";
                    return false;
                }
                w32(site->bytes, r.offset, static_cast<std::uint32_t>(target));
                break;
            case RelocKind::Addr32NB:
                w32(site->bytes, r.offset, static_cast<std::uint32_t>(target - base));
                break;
            default:
                errorOut = "ELF linker: unsupported relocation kind against '" + symName + "'";
                return false;
        }
    }

    // --- dynamic tables -----------------------------------------------------
    if (dynamic) {
        for (std::size_t i = 0; i < imports.size(); ++i) {
            const std::uint64_t stub = plt.vaddr + i * kStubSize;
            const std::uint64_t slot = got.vaddr + i * 8;
            const std::size_t o = i * kStubSize;
            plt.bytes[o + 0] = 0xFF;  // jmp qword [rip + disp32]
            plt.bytes[o + 1] = 0x25;
            w32(plt.bytes, o + 2, static_cast<std::uint32_t>(
                                      static_cast<std::int64_t>(slot) -
                                      static_cast<std::int64_t>(stub + 6)));
            plt.bytes[o + 6] = 0x0F;  // ud2: never reached
            plt.bytes[o + 7] = 0x0B;
        }
        std::size_t e = 0;
        for (std::size_t i = 0; i < relativeAt.size(); ++i, e += 24) {
            w64(rela.bytes, e + 0, relativeAt[i]);
            w64(rela.bytes, e + 8, R_X86_64_RELATIVE);
            w64(rela.bytes, e + 16, relativeVal[i]);
        }
        for (std::size_t i = 0; i < imports.size(); ++i, e += 24) {
            w64(rela.bytes, e + 0, got.vaddr + i * 8);
            w64(rela.bytes, e + 8, (static_cast<std::uint64_t>(i + 1) << 32) | R_X86_64_GLOB_DAT);
            w64(rela.bytes, e + 16, 0);
        }

        std::size_t d = 0;
        auto put = [&](std::int64_t tag, std::uint64_t val) {
            w64(dyn.bytes, d, static_cast<std::uint64_t>(tag));
            w64(dyn.bytes, d + 8, val);
            d += 16;
        };
        for (std::uint32_t off : neededOff) put(DT_NEEDED, off);
        if (runpathOff) put(DT_RUNPATH, runpathOff);
        put(DT_HASH, hash.vaddr);
        put(DT_STRTAB, dynstr.vaddr);
        put(DT_SYMTAB, dynsym.vaddr);
        put(DT_STRSZ, dynstr.size());
        put(DT_SYMENT, 24);
        if (rela.size()) {
            put(DT_RELA, rela.vaddr);
            put(DT_RELASZ, rela.size());
            put(DT_RELAENT, 24);
        }
        if (relativeCount) put(DT_RELACOUNT, relativeCount);
        put(DT_FLAGS, DF_BIND_NOW);
        put(DT_FLAGS_1, DF_1_NOW | (pie ? DF_1_PIE : 0));
        put(DT_DEBUG, 0);
        put(DT_NULL, 0);
    }

    // --- entry --------------------------------------------------------------
    std::uint64_t entry = 0;
    {
        const std::int64_t idx = code.findSymbol(opt.entrySymbol);
        const bool ok = idx >= 0 && code.symbols[idx].defined &&
                        code.symbols[idx].section == SectionKind::Text;
        if (ok) {
            if (!symAddr(static_cast<std::uint32_t>(idx), entry)) return false;
        } else if (!opt.rawBinary) {
            errorOut = "ELF linker: entry symbol '" + opt.entrySymbol +
                       "' is not a defined function (set it with --entry or the target's `entry`)";
            return false;
        }
    }

    // --- raw binary: just the loaded bytes ----------------------------------
    std::vector<std::uint8_t> out;
    if (opt.rawBinary) {
        std::uint64_t end = 0;
        for (Segment* s : loaded) end = std::max(end, s->fileOff + s->fileSize);
        out.assign(end, 0);
        for (Segment* s : loaded) {
            for (const Chunk* c : s->chunks) {
                if (!c->nobits() && c->size()) {
                    std::memcpy(out.data() + c->fileOff, c->bytes.data(), c->bytes.size());
                }
            }
        }
    } else {
        // --- section headers (for tools; the loader only reads segments) -----
        std::vector<const Chunk*> shChunks;
        for (Segment* s : segs) {
            for (const Chunk* c : s->chunks) {
                if (c->size()) shChunks.push_back(c);
            }
        }
        StrTab shstr;
        std::vector<std::uint32_t> shName;
        for (const Chunk* c : shChunks) shName.push_back(shstr.add(c->name));
        const std::uint32_t shstrName = shstr.add(".shstrtab");
        auto shIndex = [&](const Chunk* c) -> std::uint32_t {
            for (std::size_t i = 0; i < shChunks.size(); ++i) {
                if (shChunks[i] == c) return static_cast<std::uint32_t>(i + 1);
            }
            return 0;
        };

        std::uint64_t fileEnd = 0;
        for (Segment* s : loaded) fileEnd = std::max(fileEnd, s->fileOff + s->fileSize);
        const std::uint64_t shstrOff = fileEnd;
        const std::uint64_t shOff = alignUp(shstrOff + shstr.bytes.size(), 8);
        const std::size_t shnum = shChunks.size() + 2;  // null + chunks + .shstrtab
        out.assign(shOff + shnum * kShdrSize, 0);

        for (Segment* s : loaded) {
            for (const Chunk* c : s->chunks) {
                if (!c->nobits() && c->size()) {
                    std::memcpy(out.data() + c->fileOff, c->bytes.data(), c->bytes.size());
                }
            }
        }
        std::memcpy(out.data() + shstrOff, shstr.bytes.data(), shstr.bytes.size());

        // ELF header.
        out[0] = 0x7F; out[1] = 'E'; out[2] = 'L'; out[3] = 'F';
        out[4] = 2;  // ELFCLASS64
        out[5] = 1;  // ELFDATA2LSB
        out[6] = 1;  // EV_CURRENT
        out[7] = 0;  // ELFOSABI_SYSV
        w16(out, 16, pie ? ET_DYN : ET_EXEC);
        w16(out, 18, EM_X86_64);
        w32(out, 20, 1);
        w64(out, 24, entry);
        w64(out, 32, kEhdrSize);
        w64(out, 40, shOff);
        w32(out, 48, 0);
        w16(out, 52, kEhdrSize);
        w16(out, 54, kPhdrSize);
        w16(out, 56, static_cast<std::uint16_t>(phnum));
        w16(out, 58, kShdrSize);
        w16(out, 60, static_cast<std::uint16_t>(shnum));
        w16(out, 62, static_cast<std::uint16_t>(shnum - 1));

        // Program headers.
        std::size_t p = kEhdrSize;
        auto phdr = [&](std::uint32_t type, std::uint32_t flags, std::uint64_t off,
                        std::uint64_t vaddr, std::uint64_t filesz, std::uint64_t memsz,
                        std::uint64_t align) {
            // PT_GNU_STACK describes no memory, so it has no address to move.
            const std::uint64_t paddr = opt.hasLoadAddress && type != PT_GNU_STACK
                                            ? vaddr - base + opt.loadAddress
                                            : vaddr;
            w32(out, p + 0, type);
            w32(out, p + 4, flags);
            w64(out, p + 8, off);
            w64(out, p + 16, vaddr);
            w64(out, p + 24, paddr);
            w64(out, p + 32, filesz);
            w64(out, p + 40, memsz);
            w64(out, p + 48, align);
            p += kPhdrSize;
        };
        if (dynamic) {
            const std::uint64_t phSize = phnum * kPhdrSize;
            phdr(PT_PHDR, PF_R, kEhdrSize, base + kEhdrSize, phSize, phSize, 8);
            phdr(PT_INTERP, PF_R, interp.fileOff, interp.vaddr, interp.size(), interp.size(), 1);
        }
        for (Segment* s : loaded) {
            phdr(PT_LOAD, s->flags, s->fileOff, s->vaddr, s->fileSize, s->memSize, kPage);
        }
        if (dynamic) {
            phdr(PT_DYNAMIC, PF_R | PF_W, dyn.fileOff, dyn.vaddr, dyn.size(), dyn.size(), 8);
        }
        phdr(PT_GNU_STACK, PF_R | PF_W, 0, 0, 0, 0, 16);

        // Section headers.
        std::size_t sh = shOff + kShdrSize;  // index 0 stays all-zero
        for (std::size_t i = 0; i < shChunks.size(); ++i, sh += kShdrSize) {
            const Chunk* c = shChunks[i];
            w32(out, sh + 0, shName[i]);
            w32(out, sh + 4, c->type);
            w64(out, sh + 8, c->flags);
            w64(out, sh + 16, c->vaddr);
            w64(out, sh + 24, c->fileOff);
            w64(out, sh + 32, c->size());
            w32(out, sh + 40, c->link ? shIndex(c->link) : 0);
            w32(out, sh + 44, c->info);
            w64(out, sh + 48, c->align);
            w64(out, sh + 56, c->entsize);
        }
        w32(out, sh + 0, shstrName);
        w32(out, sh + 4, SHT_STRTAB);
        w64(out, sh + 24, shstrOff);
        w64(out, sh + 32, shstr.bytes.size());
        w64(out, sh + 48, 1);
    }

    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f.is_open()) {
        errorOut = "ELF linker: cannot open '" + path + "'";
        return false;
    }
    f.write(reinterpret_cast<const char*>(out.data()), static_cast<std::streamsize>(out.size()));
    if (!f.good()) {
        errorOut = "ELF linker: failed writing '" + path + "'";
        return false;
    }
    f.close();
#if !defined(_WIN32)
    std::error_code ec;
    fs::permissions(path,
                    fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                    fs::perm_options::add, ec);
#endif
    return true;
}

namespace {

// Reads DT_SONAME out of a shared object, or "" if it is not an ELF64 file with
// one (glibc's libc.so, for instance, is a text linker script).
std::string readSoname(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return "";
    std::vector<std::uint8_t> b((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
    if (b.size() < kEhdrSize || b[0] != 0x7F || b[1] != 'E' || b[2] != 'L' || b[3] != 'F' ||
        b[4] != 2) {
        return "";
    }
    const std::uint64_t shoff = r64(b, 40);
    const std::uint16_t shentsize = r16(b, 58);
    const std::uint16_t shnum = r16(b, 60);
    if (shentsize != kShdrSize || shoff + std::uint64_t(shnum) * kShdrSize > b.size()) return "";
    for (std::uint16_t i = 0; i < shnum; ++i) {
        const std::size_t sh = shoff + std::size_t(i) * kShdrSize;
        if (r32(b, sh + 4) != SHT_DYNAMIC) continue;
        const std::uint64_t off = r64(b, sh + 24);
        const std::uint64_t size = r64(b, sh + 32);
        const std::uint32_t link = r32(b, sh + 40);
        if (link >= shnum || off + size > b.size()) return "";
        const std::size_t strSh = shoff + std::size_t(link) * kShdrSize;
        const std::uint64_t strOff = r64(b, strSh + 24);
        const std::uint64_t strSize = r64(b, strSh + 32);
        for (std::uint64_t e = off; e + 16 <= off + size; e += 16) {
            const std::int64_t tag = static_cast<std::int64_t>(r64(b, e));
            if (tag == DT_NULL) break;
            if (tag != DT_SONAME) continue;
            const std::uint64_t at = strOff + r64(b, e + 8);
            if (at >= strOff + strSize || at >= b.size()) return "";
            std::string name;
            for (std::uint64_t k = at; k < b.size() && b[k]; ++k) name.push_back(char(b[k]));
            return name;
        }
    }
    return "";
}

}  // namespace

std::string elfSonameFor(const std::string& lib, const std::vector<std::string>& searchDirs,
                         bool glibcNames) {
    if (lib.find(".so") != std::string::npos) return lib;
    const std::string file = "lib" + lib + ".so";
    for (const auto& dir : searchDirs) {
        std::error_code ec;
        const fs::path candidate = fs::path(dir) / file;
        if (!fs::exists(candidate, ec)) continue;
        std::string soname = readSoname(candidate);
        if (!soname.empty()) return soname;
    }
    if (glibcNames) {
        // The runtime names of common libraries on glibc distributions, for
        // builds that cannot see the libraries (cross-compiling from Windows).
        static const std::map<std::string, std::string> known = {
            {"c", "libc.so.6"},           {"m", "libm.so.6"},
            {"dl", "libdl.so.2"},         {"pthread", "libpthread.so.0"},
            {"rt", "librt.so.1"},         {"z", "libz.so.1"},
            {"X11", "libX11.so.6"},       {"Xext", "libXext.so.6"},
            {"Xrandr", "libXrandr.so.2"}, {"Xi", "libXi.so.6"},
            {"Xcursor", "libXcursor.so.1"},
            {"xcb", "libxcb.so.1"},       {"xkbcommon", "libxkbcommon.so.0"},
            {"wayland-client", "libwayland-client.so.0"},
            {"wayland-cursor", "libwayland-cursor.so.0"},
            {"wayland-egl", "libwayland-egl.so.1"},
            {"EGL", "libEGL.so.1"},       {"GL", "libGL.so.1"},
            {"GLESv2", "libGLESv2.so.2"}, {"vulkan", "libvulkan.so.1"},
            {"asound", "libasound.so.2"}, {"pulse", "libpulse.so.0"},
            {"udev", "libudev.so.1"},     {"drm", "libdrm.so.2"},
            {"gbm", "libgbm.so.1"},
        };
        auto it = known.find(lib);
        if (it != known.end()) return it->second;
    }
    return file;
}

}  // namespace Backend
