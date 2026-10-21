#pragma once

// Built-in ELF linker: writes a finished x86-64 ELF executable straight from the
// whole-program MachineCode, the way PeWriter does for Windows. No external
// linker, no crt objects, no sysroot are involved.
//
// Three shapes come out of the same layout code:
//  - static   : ET_EXEC, no PT_INTERP. Linux syscall programs and kernels.
//  - dynamic  : PT_INTERP + .dynamic. Every symbol the program references but
//               does not define is imported from the DT_NEEDED libraries through
//               a GOT slot the loader fills at startup (BIND_NOW, no lazy PLT).
//  - raw      : the loaded image as a flat file, no ELF headers (--raw-binary).

#include <cstdint>
#include <string>
#include <vector>

#include <backend/machine_code.hpp>

namespace Backend {

struct ElfExeOptions {
    // Symbol the program starts at (e_entry). Must be a defined function.
    std::string entrySymbol = "_start";
    // Virtual address of the first loaded byte. Ignored for PIE (always 0).
    std::uint64_t baseAddress = 0x400000;
    // Physical address of the first loaded byte (p_paddr). Defaults to the
    // virtual address; a higher-half kernel sets it to where it is loaded.
    bool hasLoadAddress = false;
    std::uint64_t loadAddress = 0;
    // Position-independent executable (ET_DYN). Requires `interpreter`.
    bool pie = false;
    // PT_INTERP path. Empty => static executable.
    std::string interpreter;
    // DT_NEEDED entries, already resolved to SONAMEs, in load order.
    std::vector<std::string> needed;
    // DT_RUNPATH, or empty.
    std::string runpath;
    // Emit the loaded image as a flat binary instead of an ELF file.
    bool rawBinary = false;
    // Place a Multiboot2 header at the start of the image.
    bool multiboot2 = false;
};

class ElfExeWriter {
public:
    static bool write(const MachineCode& code, const std::string& path,
                      const ElfExeOptions& options, std::string& errorOut);
};

// Maps a `lib("name")` directive to the SONAME written as DT_NEEDED. A value
// that already names a shared object ("libfoo.so.3") is used as-is. Otherwise
// `lib<name>.so` is looked up in `searchDirs` and its own DT_SONAME is used;
// failing that, a table of well-known glibc-world SONAMEs (`glibcNames`), and
// finally plain `lib<name>.so`.
std::string elfSonameFor(const std::string& lib,
                         const std::vector<std::string>& searchDirs,
                         bool glibcNames);

}  // namespace Backend
