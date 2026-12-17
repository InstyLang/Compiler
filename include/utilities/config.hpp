#pragma once


#include <string>
#include <vector>

#include <utilities/runtime.hpp>
#include <utilities/target.hpp>

namespace Config {

enum class OutputMode {
    Check,
    EmitTokens,
    EmitAst,
    DumpAst,
    DumpSema,
    Object,
    Executable
};

struct CompilerConfig {
    std::vector<std::string> inputs;
    std::string outputFile;
    std::string objectsDir;

    OutputMode mode = OutputMode::Executable;

    Targeting::TargetSpec target = Targeting::defaultTargetSpec();
#if defined(__INSTANTOS__)
    // Built to run inside Zandex: its own programs are the default.
    std::string targetName = "x86_64_instantos";
#else
    std::string targetName = "x86_64_linux";
#endif

    bool freestanding = false;
    bool noStd = false;
    bool runtimeStart = false;
    bool multiboot2 = false;
    bool rawBinary = false;
    bool verbose = false;
    // Slice/array indexing traps when out of range (`--no-bounds-check` off).
    bool boundsCheck = true;
    // Integer + - * and negation trap on overflow: -1 means "at -O0 only".
    int overflowCheck = -1;
    // `--dump-mir`: print each function's Machine IR as the backend runs.
    bool dumpMir = false;
    int optLevel = 0;

    Runtime::AllocatorMode allocatorMode = Runtime::AllocatorMode::None;
    Runtime::PanicStrategy panicStrategy = Runtime::PanicStrategy::Abort;
    std::string panicHandler;

    std::string entrySymbol;
    std::string linkerPath;
    std::string linkerScript;
    std::string sysroot;
    std::string outputFormat;
    // Built-in ELF linker: virtual / physical address of the first loaded byte.
    // Empty => the target spec's, then the default for the target.
    std::string baseAddress;
    std::string loadAddress;

    std::vector<std::string> moduleSearchPaths;
    std::string stdLibDir;

    Runtime::Options runtimeOptions() const {
        Runtime::Options options;
        options.freestanding = freestanding;
        options.emitPlatformStart = !freestanding || runtimeStart;
        options.allocatorMode = allocatorMode;
        options.panicStrategy = panicStrategy;
        options.panicHandler = panicHandler;
        return options;
    }
};

}
