
#include <iostream>
#include <string>
#include <vector>

#include <compiler/driver.hpp>
#include <utilities/config.hpp>
#include <utilities/target.hpp>
#include <utilities/utils.hpp>

namespace {

void printUsage() {
    std::cout <<
        "Usage: insty [options] <input.ins ...>\n"
        "\n"
        "Output modes:\n"
        "  (default)              build an executable (built-in linker)\n"
        "  -c                     compile to object files only\n"
        "  --emit-tokens          print the token stream\n"
        "  --dump-ast             print the parse tree (every node and field)\n"
        "  --dump-sema            check, printing each module's typed tree and tables\n"
        "  --emit-ast             parse + semantic-check, print summary\n"
        "  --check                parse + semantic-check only\n"
        "\n"
        "Options:\n"
        "  -o <path>              output file\n"
        "  --objects-dir <dir>    directory for emitted object files\n"
        "  -L, --module-path <dir>  extra module search directory (repeatable)\n"
        "  --target <name|.toml>  target (default x86_64_linux)\n"
        "  --freestanding         no libc / no hosted runtime assumptions\n"
        "  --no-std               do not auto-resolve the std library\n"
        "  --runtime-start        emit the platform _start shim (freestanding)\n"
        "  --allocator <mode>     none | runtime | external\n"
        "  --panic <mode>         abort | handler\n"
        "  --panic-handler <sym>  panic handler symbol\n"
        "  --entry <symbol>       entry symbol\n"
        "  --base-address <addr>  ELF: virtual address of the image (e.g. 0x100000)\n"
        "  --load-address <addr>  ELF: physical load address (higher-half kernels)\n"
        "  --stack-size <bytes>   Windows PE: main-thread stack reserve (e.g. 8M; default 1M)\n"
        "  --linker <path>        link with an external linker instead of the built-in one\n"
        "  --linker-script <file> linker script (-T); implies an external linker\n"
        "  --sysroot <dir>        where lib(...) shared libraries are looked up\n"
        "  --output-format <fmt>  executable|elf|raw-binary|pe|uefi\n"
        "  --raw-binary           emit a flat binary\n"
        "  --multiboot2           put a Multiboot2 header at the start of the image\n"
        "  -O0 -O1 -O2 -O3        optimization level\n"
        "  --no-bounds-check      do not check slice/array indexing (checked by default)\n"
        "  --overflow-check       trap on integer overflow (default at -O0 only)\n"
        "  --no-overflow-check    let integer arithmetic wrap\n"
        "  --dump-mir             also print each function's Machine IR per backend pass\n"
    "  -v, --verbose          verbose output\n"
    "  -h, --help             show this help\n";
}

bool needsValue(const std::string& flag, int& i, int argc, char** argv, std::string& out) {
    if (i + 1 >= argc) {
        std::cerr << "error: " << flag << " requires a value\n";
        return false;
    }
    out = argv[++i];
    return true;
}

}

int main(int argc, char** argv) {
    Config::CompilerConfig config;
    config.stdLibDir = Utilities::executableDirectory() + "/libs";

    bool sawObjectOnly = false;
    bool sawExplicitMode = false;
    std::string allocatorMode;
    std::string panicMode;
    std::string stackSize;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        std::string value;

        if (arg == "-h" || arg == "--help") {
            printUsage();
            return 0;
        } else if (arg == "-c") {
            sawObjectOnly = true;
        } else if (arg == "--emit-tokens") {
            config.mode = Config::OutputMode::EmitTokens;
            sawExplicitMode = true;
        } else if (arg == "--dump-ast") {
            config.mode = Config::OutputMode::DumpAst;
            sawExplicitMode = true;
        } else if (arg == "--dump-sema") {
            config.mode = Config::OutputMode::DumpSema;
            sawExplicitMode = true;
        } else if (arg == "--emit-ast") {
            config.mode = Config::OutputMode::EmitAst;
            sawExplicitMode = true;
        } else if (arg == "--check") {
            config.mode = Config::OutputMode::Check;
            sawExplicitMode = true;
        } else if (arg == "-o") {
            if (!needsValue(arg, i, argc, argv, config.outputFile)) return 2;
        } else if (arg == "--objects-dir") {
            if (!needsValue(arg, i, argc, argv, config.objectsDir)) return 2;
        } else if (arg == "--target") {
            if (!needsValue(arg, i, argc, argv, value)) return 2;
            config.targetName = value;
        } else if (arg == "--freestanding") {
            config.freestanding = true;
        } else if (arg == "--no-std") {
            config.noStd = true;
        } else if (arg == "--runtime-start") {
            config.runtimeStart = true;
        } else if (arg == "--allocator") {
            if (!needsValue(arg, i, argc, argv, allocatorMode)) return 2;
        } else if (arg == "--panic") {
            if (!needsValue(arg, i, argc, argv, panicMode)) return 2;
        } else if (arg == "--panic-handler") {
            if (!needsValue(arg, i, argc, argv, config.panicHandler)) return 2;
        } else if (arg == "--entry") {
            if (!needsValue(arg, i, argc, argv, config.entrySymbol)) return 2;
        } else if (arg == "--linker") {
            if (!needsValue(arg, i, argc, argv, config.linkerPath)) return 2;
        } else if (arg == "--linker-script") {
            if (!needsValue(arg, i, argc, argv, config.linkerScript)) return 2;
        } else if (arg == "--sysroot") {
            if (!needsValue(arg, i, argc, argv, config.sysroot)) return 2;
        } else if (arg == "--output-format") {
            if (!needsValue(arg, i, argc, argv, config.outputFormat)) return 2;
        } else if (arg == "--base-address") {
            if (!needsValue(arg, i, argc, argv, config.baseAddress)) return 2;
        } else if (arg == "--load-address") {
            if (!needsValue(arg, i, argc, argv, config.loadAddress)) return 2;
        } else if (arg == "--stack-size") {
            if (!needsValue(arg, i, argc, argv, stackSize)) return 2;
        } else if (arg == "--raw-binary") {
            config.rawBinary = true;
        } else if (arg == "--multiboot2") {
            config.multiboot2 = true;
        } else if (arg == "-O0") {
            config.optLevel = 0;
        } else if (arg == "-O1") {
            config.optLevel = 1;
        } else if (arg == "-O2") {
            config.optLevel = 2;
        } else if (arg == "-O3") {
            config.optLevel = 3;
        } else if (arg == "-v" || arg == "--verbose") {
            config.verbose = true;
        } else if (arg == "--bounds-check") {
            config.boundsCheck = true;
        } else if (arg == "--no-bounds-check") {
            config.boundsCheck = false;
        } else if (arg == "--overflow-check") {
            config.overflowCheck = 1;
        } else if (arg == "--no-overflow-check") {
            config.overflowCheck = 0;
        } else if (arg == "--dump-mir") {
            config.dumpMir = true;
        } else if (arg == "-L" || arg == "--module-path") {
            if (!needsValue(arg, i, argc, argv, value)) return 2;
            config.moduleSearchPaths.push_back(value);
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "error: unknown option '" << arg << "'\n";
            return 2;
        } else {
            config.inputs.push_back(arg);
        }
    }

    if (config.inputs.empty() && config.mode != Config::OutputMode::Check) {
        std::cerr << "error: no input files\n";
        printUsage();
        return 2;
    }

    if (!sawExplicitMode) {
        config.mode = sawObjectOnly ? Config::OutputMode::Object
                                    : Config::OutputMode::Executable;
    }

    std::string targetError;
    auto target = Targeting::loadTargetSpec(config.targetName, targetError);
    if (!target) {
        std::cerr << "error: " << (targetError.empty() ? "unsupported target" : targetError)
                  << " (" << Targeting::supportedTargetList() << ")\n";
        return 2;
    }
    config.target = *target;

    // Only a Windows PE records a stack size: Linux takes the main thread's
    // stack from the process rlimit (`ulimit -s`), UEFI from the firmware.
    if (!stackSize.empty()) {
        std::uint64_t bytes = 0;
        if (!Targeting::parseByteSize(stackSize, bytes) || bytes < 0x10000) {
            std::cerr << "error: --stack-size '" << stackSize
                      << "' is not a size of at least 64K (e.g. 8M, 0x800000)\n";
            return 2;
        }
        if (!config.target.isWindowsLike || config.target.isEfi) {
            std::cerr << "error: --stack-size is only supported for Windows PE targets; "
                         "elsewhere the OS (Linux: `ulimit -s`) or firmware sets it\n";
            return 2;
        }
        config.target.stackSize = bytes;
    }

    if (config.target.isCustom && config.target.isFreestandingExecutable()) {
        config.freestanding = true;
    }

    if (!allocatorMode.empty()) {
        if (allocatorMode == "none") {
            config.allocatorMode = Runtime::AllocatorMode::None;
        } else if (allocatorMode == "runtime") {
            config.allocatorMode = Runtime::AllocatorMode::Runtime;
        } else if (allocatorMode == "external") {
            config.allocatorMode = Runtime::AllocatorMode::External;
        } else {
            std::cerr << "error: --allocator must be none, runtime, or external\n";
            return 2;
        }
    }

    std::string targetPanic = config.target.panicStrategy;
    if (panicMode.empty()) {
        panicMode = targetPanic;
    }
    if (panicMode == "handler") {
        config.panicStrategy = Runtime::PanicStrategy::Handler;
        if (config.panicHandler.empty()) {
            config.panicHandler = config.target.panicHandler;
        }
    } else if (panicMode == "abort" || panicMode.empty()) {
        config.panicStrategy = Runtime::PanicStrategy::Abort;
    } else {
        std::cerr << "error: --panic must be abort or handler\n";
        return 2;
    }

    if (config.entrySymbol.empty()) {
        config.entrySymbol = config.target.entrySymbol;
    }

    Driver::CompilerDriver driver(std::move(config));
    return driver.run();
}
