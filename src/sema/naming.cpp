// Insty's naming rule: no snake_case. Values and functions are camelCase,
// types PascalCase, constants `C` + PascalCase (`CMaxLen`, `CEFISuccess`).
// An underscore inside a name (after any leading ones) is error E2036, with the
// spelling it should have as the hint. Leading underscores are left to compiler
// internals, and extern declarations keep the C names they must link against.

#include <sema/checker.hpp>

#include <cctype>
#include <set>
#include <string>
#include <vector>

namespace Sema {

namespace {

// Kept upper case inside a constant's name: `EFI_SUCCESS` -> `CEFISuccess`.
const std::set<std::string>& acronyms() {
    static const std::set<std::string> s = {
        "EFI", "UEFI", "GUID", "ID", "URL", "HTTP", "HTTPS", "HTTP2", "HTTP3", "CPU", "GPU",
        "IO", "OS", "UTF", "ASCII", "ABI", "ELF", "PE", "COFF", "API", "TCP", "UDP", "IP",
        "DNS", "RGB", "RGBA", "BGR", "BGRA", "LZ4", "CRC", "MMIO", "PCI", "ACPI", "USB", "BOM", "EOF", "NUL",
        "GOP", "BLT", "XMM", "GPR", "SSE", "AVX", "RAX", "RBX", "RCX", "RDX", "RSI", "RDI",
        "RSP", "RBP", "MIR", "AST", "IR", "VM", "WASI", "WASM", "DLL", "TLS", "SIMD", "JSON",
        "UTF8", "UTF16", "MS", "X86", "X64", "PLT", "RIP", "FD", "PID", "TID", "MAC", "IPV4",
        "IPV6", "TTY", "PTY", "UI", "GL", "SDL", "GLFW", "PNG", "JPEG", "SQL", "CSV", "XML",
        "HTML", "CSS", "JS", "UUID", "SHA", "SHA256", "MD5", "AES", "RNG", "NAN", "INF",
        "BSS", "RO", "RW", "WM", "RTC", "TSC", "NMI", "IRQ", "DMA", "LBA", "MBR", "GPT",
        "FAT", "FAT32", "ESP", "INITRD", "EDID"};
    return s;
}

std::vector<std::string> parts(const std::string& name) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : name) {
        if (c == '_') {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

bool allUpper(const std::string& s) {
    bool letter = false;
    for (char c : s) {
        if (std::islower(static_cast<unsigned char>(c))) return false;
        if (std::isalpha(static_cast<unsigned char>(c))) letter = true;
    }
    return letter;
}

std::string capitalized(const std::string& p, bool keepAcronyms) {
    if (p.empty()) return p;
    if (p == "VREG") return "VReg";
    if (p == "SYSV") return "SysV";
    if (p == "WIN64") return "Win64";
    if (keepAcronyms && allUpper(p) && acronyms().count(p)) return p;
    std::string out = p;
    if (allUpper(p)) {
        for (auto& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    return out;
}

}  // namespace

bool isSnakeCaseName(const std::string& name) {
    std::size_t i = 0;
    while (i < name.size() && name[i] == '_') ++i;
    if (i > 0) return false;  // compiler internals and placeholders
    return name.find('_') != std::string::npos;
}

std::string suggestedName(const std::string& name, bool isType) {
    const std::vector<std::string> ps = parts(name);
    if (ps.empty()) return name;
    std::string out;
    if (allUpper(name)) {
        for (const auto& p : ps) out += capitalized(p, true);
        return isType ? out : "C" + out;
    }
    out = ps[0];
    for (std::size_t i = 1; i < ps.size(); ++i) {
        // `a1_0` would read as `a10`: an `N` keeps the two numbers apart.
        if (std::isdigit(static_cast<unsigned char>(ps[i - 1].back())) &&
            std::isdigit(static_cast<unsigned char>(ps[i][0]))) {
            out += 'N';
        }
        out += capitalized(ps[i], false);
    }
    if (isType) out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    return out;
}

void Checker::checkName(const std::string& name, const std::string& what,
                        const AST::ExprAST* at, bool isType) {
    if (!isSnakeCaseName(name)) return;
    if (!reportedNames_.insert({at, name}).second) return;
    emit("E2036", what + " '" + name + "' is snake_case, which Insty does not use", at,
         "call it '" + suggestedName(name, isType) +
             "' (camelCase; types PascalCase, constants C + PascalCase)");
}

}  // namespace Sema
