// Compiles every ```ecx example in AGENTS.md, so the language reference cannot
// drift from the compiler.
//
//   insty_doc_examples <insty> <AGENTS.md> <work dir>
//
// Each block is written to its own file and built for x86_64_linux with the
// built-in linker: as an executable when it defines `fun main`, otherwise as an
// object (-c). A block without a `module` line gets `module main` prepended, so
// short snippets stay short. The fence's info string can adjust that:
//
//   ```ecx                       build as described above
//   ```ecx target=<name|file>    build for another target
//   ```ecx flags=a,b             extra compiler flags, comma separated
//   ```ecx check                 front end + semantic analysis only (--check)
//   ```ecx fails=E2002           must fail, and the output must name that code
//   ```ecx skip                  not compiled (for deliberately partial code)
//
// Exit status is the number of failing blocks; each failure prints the block's
// line number in AGENTS.md and the compiler's output.

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

struct Block {
    int line = 0;  // 1-based line of the opening fence
    std::string info;
    std::string code;
};

std::vector<Block> extractBlocks(const std::string& text) {
    std::vector<Block> blocks;
    std::istringstream in(text);
    std::string line;
    int lineNo = 0;
    Block* open = nullptr;
    std::string fence;
    while (std::getline(in, line)) {
        ++lineNo;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::size_t indent = line.find_first_not_of(' ');
        std::string trimmed = indent == std::string::npos ? "" : line.substr(indent);
        if (open) {
            if (trimmed.rfind(fence, 0) == 0 && trimmed.find_first_not_of('`') == std::string::npos) {
                open = nullptr;
                continue;
            }
            open->code += line + "\n";
            continue;
        }
        if (trimmed.rfind("```", 0) != 0) continue;
        std::size_t ticks = trimmed.find_first_not_of('`');
        std::string info = ticks == std::string::npos ? "" : trimmed.substr(ticks);
        fence = trimmed.substr(0, ticks == std::string::npos ? trimmed.size() : ticks);
        std::string lang = info.substr(0, info.find(' '));
        if (lang == "ecx") {
            blocks.push_back(Block{lineNo, info.size() > 3 ? info.substr(4) : "", ""});
            open = &blocks.back();
        } else {
            // Some other fenced block: skip to its close.
            while (std::getline(in, line)) {
                ++lineNo;
                if (!line.empty() && line.back() == '\r') line.pop_back();
                std::size_t i2 = line.find_first_not_of(' ');
                std::string t2 = i2 == std::string::npos ? "" : line.substr(i2);
                if (t2.rfind(fence, 0) == 0 && t2.find_first_not_of('`') == std::string::npos) break;
            }
        }
    }
    return blocks;
}

std::string optionValue(const std::string& info, const std::string& key) {
    std::istringstream words(info);
    std::string word;
    while (words >> word) {
        if (word == key) return "1";
        if (word.rfind(key + "=", 0) == 0) return word.substr(key.size() + 1);
    }
    return "";
}

std::string quote(const std::string& s) {
    return "\"" + s + "\"";
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 4) {
        std::cerr << "usage: insty_doc_examples <insty> <AGENTS.md> <work dir>\n";
        return 2;
    }
    const std::string insty = argv[1];
    const fs::path doc = argv[2];
    const fs::path work = argv[3];
    fs::create_directories(work);

    std::ifstream f(doc, std::ios::binary);
    if (!f) {
        std::cerr << "cannot read " << doc << "\n";
        return 2;
    }
    std::stringstream ss;
    ss << f.rdbuf();
    const std::vector<Block> blocks = extractBlocks(ss.str());

    int failures = 0;
    int built = 0;
    for (const Block& b : blocks) {
        if (!optionValue(b.info, "skip").empty()) continue;
        const std::string name = "doc_line" + std::to_string(b.line);
        const fs::path src = work / (name + ".ins");
        const fs::path out = work / name;
        const fs::path log = work / (name + ".log");
        const fs::path objs = work / (name + "_objs");
        {
            std::ofstream o(src, std::ios::binary);
            if (b.code.find("module ") == std::string::npos) o << "module main\n";
            o << b.code;
        }

        std::string target = optionValue(b.info, "target");
        if (target.empty()) target = "x86_64_linux";
        if (target.find(".toml") != std::string::npos && fs::path(target).is_relative()) {
            target = (doc.parent_path() / target).string();
        }
        std::string cmd = quote(insty) + " --target " + quote(target);
        std::string flags = optionValue(b.info, "flags");
        for (std::size_t p = 0; !flags.empty() && p != std::string::npos;) {
            std::size_t comma = flags.find(',', p);
            cmd += " " + flags.substr(p, comma == std::string::npos ? std::string::npos : comma - p);
            p = comma == std::string::npos ? comma : comma + 1;
        }
        if (!optionValue(b.info, "check").empty()) {
            cmd += " --check";
        } else if (b.code.find("fun main(") != std::string::npos ||
                   b.code.find("] main(") != std::string::npos) {
            cmd += " -o " + quote(out.string());
        } else {
            cmd += " -c --objects-dir " + quote(objs.string());
        }
        cmd += " " + quote(src.string()) + " > " + quote(log.string()) + " 2>&1";
#if defined(_WIN32)
        cmd = "\"" + cmd + "\"";  // cmd.exe strips one outer pair of quotes
#endif
        const int rc = std::system(cmd.c_str());
        ++built;

        std::ifstream l(log, std::ios::binary);
        std::stringstream output;
        output << l.rdbuf();

        const std::string expectFail = optionValue(b.info, "fails");
        bool ok;
        if (!expectFail.empty()) {
            ok = rc != 0 && output.str().find(expectFail) != std::string::npos;
        } else {
            ok = rc == 0;
        }
        if (!ok) {
            ++failures;
            std::cerr << doc.string() << ":" << b.line << ": example "
                      << (expectFail.empty() ? "failed to compile"
                                             : "was expected to fail with " + expectFail)
                      << "\n  " << cmd << "\n"
                      << output.str() << "\n";
        }
    }
    std::cout << built << " examples compiled, " << failures << " failed\n";
    return failures;
}
