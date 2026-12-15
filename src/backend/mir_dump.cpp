// `--dump-mir`: the backend's per-function state as text, the oracle for the
// self-hosted backend (selfhost/): each function as instruction selection made
// it, after mir_opt, and after register allocation.
//
// Every field is printed, so two dumps are equal exactly when the passes
// produced the same thing. One line per instruction:
//
//   <Opcode> <operand>... w=<width> s=<signed> sc=<scale> c=<cond> [clob=<regs>]
//
// operands: `u:`/`d:`/`ud:` role, then v<N> (virtual register, `=reg` once
// assigned), a physical register, #<imm>, slot<N>, @"symbol" or L<N>.

#include <backend/mir_dump.hpp>

#include <cstdio>

namespace Backend {

namespace {

const char* kOpcodeNames[] = {
    "MovRR", "MovRI", "Load", "Store", "StoreOutgoing", "Ext", "Lea", "LeaSlot",
    "LeaDisp", "LoadInd", "StoreInd", "LeaIndex", "Add", "Sub", "IMul", "And", "Or",
    "Xor", "Cmp", "Neg", "Not", "SetCC", "Shl", "Shr", "Div", "Mod", "UMulHi", "Jmp",
    "Jcc", "Call", "CallImport", "CallIndirect", "Syscall", "Ret", "Fence",
    "AtomicXAdd", "AtomicCmpXchg", "AsmFixed", "RepMovsb", "RepStosb", "AsmBlock",
    "FLoad", "FStore", "FLoadInd", "FStoreInd", "FStoreOutgoing", "FMovRR", "FConst",
    "FAdd", "FSub", "FMul", "FDiv", "FNeg", "FCmp", "CvtI2F", "CvtF2I", "CvtF2F",
    "CvtF16ToF32", "CvtF32ToF16", "StoreXmmLo16", "FMovToGpr", "FMovFromGpr",
    "PXorRR", "AesEncRR",
};
static_assert(sizeof(kOpcodeNames) / sizeof(kOpcodeNames[0]) ==
                  static_cast<std::size_t>(MOpcode::AesEncRR) + 1,
              "kOpcodeNames must list every MOpcode, in order");

const char* kCondNames[] = {"EQ", "NE", "LT", "LE", "GT", "GE", "ULT", "ULE", "UGT", "UGE",
                            "P", "NP"};

const char* kGprNames[] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
                           "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"};

std::string gpr(PhysReg r) {
    if (r == PhysReg::None) return "-";
    const unsigned i = static_cast<unsigned>(r);
    return i < 16 ? kGprNames[i] : "?" + std::to_string(i);
}

std::string xmm(XmmReg r) {
    if (r == XmmReg::None) return "-";
    return "xmm" + std::to_string(static_cast<unsigned>(r));
}

std::string quote(const std::string& s) {
    std::string q = "\"";
    for (unsigned char c : s) {
        if (c == '\\') q += "\\\\";
        else if (c == '"') q += "\\\"";
        else if (c < 0x20 || c >= 0x7f) {
            char buf[5];
            std::snprintf(buf, sizeof buf, "\\x%02x", c);
            q += buf;
        } else {
            q.push_back(static_cast<char>(c));
        }
    }
    return q + "\"";
}

std::string operand(const MOperand& o) {
    std::string s;
    switch (o.role) {
        case OperandRole::Use: s = "u:"; break;
        case OperandRole::Def: s = "d:"; break;
        case OperandRole::UseDef: s = "ud:"; break;
    }
    switch (o.kind) {
        case OperandKind::None: return s + "-";
        case OperandKind::VirtReg:
            s += "v" + std::to_string(o.vreg);
            if (o.phys != PhysReg::None) s += "=" + gpr(o.phys);
            if (o.xmm != XmmReg::None) s += "=" + xmm(o.xmm);
            return s;
        case OperandKind::PhysReg:
            return s + (o.xmm != XmmReg::None ? xmm(o.xmm) : gpr(o.phys));
        case OperandKind::Imm: return s + "#" + std::to_string(o.imm);
        case OperandKind::FrameSlot: return s + "slot" + std::to_string(o.frameSlot);
        case OperandKind::Symbol: return s + "@" + quote(o.symbol);
        case OperandKind::Label: return s + "L" + std::to_string(o.label);
    }
    return s + "?";
}

const char* linkageName(MFunction::Linkage l) {
    switch (l) {
        case MFunction::Linkage::Default: return "Default";
        case MFunction::Linkage::Internal: return "Internal";
        case MFunction::Linkage::External: return "External";
        case MFunction::Linkage::Weak: return "Weak";
        case MFunction::Linkage::LinkOnce: return "LinkOnce";
    }
    return "?";
}

}  // namespace

std::string dumpInst(const MInst& in) {
    const unsigned op = static_cast<unsigned>(in.op);
    std::string s = op < sizeof(kOpcodeNames) / sizeof(kOpcodeNames[0])
                        ? kOpcodeNames[op]
                        : "Op" + std::to_string(op);
    for (const auto& o : in.operands) s += " " + operand(o);
    s += " w=" + std::to_string(in.width) + " s=" + (in.isSigned ? "1" : "0") +
         " sc=" + std::to_string(in.scale) + " c=" +
         kCondNames[static_cast<unsigned>(in.cond) % 12];
    if (!in.clobbers.empty()) {
        s += " clob=";
        for (std::size_t i = 0; i < in.clobbers.size(); ++i) {
            if (i) s += ",";
            s += gpr(in.clobbers[i]);
        }
    }
    return s;
}

std::string dumpMFunction(const MFunction& fn, const std::string& stage) {
    std::string out = "## " + stage + " " + fn.name() + "\n";
    out += "attrs abi=" + std::string(fn.abi() == Abi::Win64 ? "win64" : "sysv") +
           " naked=" + (fn.naked ? "1" : "0") + " section=" + quote(fn.customSection) +
           " linkage=" + linkageName(fn.linkage) + " exported=" + (fn.exported ? "1" : "0") +
           " vregs=" + std::to_string(fn.numVRegs()) +
           " maxOutgoing=" + std::to_string(fn.maxOutgoingArgBytes()) + "\n";
    std::string classes;
    for (VReg v = 0; v < fn.numVRegs(); ++v) {
        classes.push_back(fn.vregClass(v) == RegClass::XMM ? 'X' : 'G');
    }
    out += "classes " + classes + "\n";
    for (const auto& sl : fn.frameSlots()) {
        out += "slot " + std::to_string(sl.index) + " size=" + std::to_string(sl.size) +
               " align=" + std::to_string(sl.align) + " spill=" + (sl.isSpill ? "1" : "0") +
               " incoming=" + (sl.isIncoming ? "1" : "0") +
               " rbp=" + std::to_string(sl.rbpOffset) + "\n";
    }
    for (const auto& c : fn.stringConstants()) {
        out += "string " + quote(c.symbol) + " align=" + std::to_string(c.align) +
               " nul=" + (c.appendNul ? "1" : "0") + " " + quote(c.bytes) + "\n";
    }
    for (std::size_t i = 0; i < fn.asmBlocks.size(); ++i) {
        out += "asm " + std::to_string(i) + " insts=" +
               std::to_string(fn.asmBlocks[i].insts.size()) + "\n";
    }
    const auto& blocks = fn.blocks();
    for (std::size_t b = 0; b < blocks.size(); ++b) {
        out += "block " + std::to_string(b) + " " + quote(blocks[b].label) + "\n";
        for (const auto& in : blocks[b].insts) out += "  " + dumpInst(in) + "\n";
    }
    return out;
}

std::string dumpAllocation(const MFunction& fn, const Allocation& a) {
    std::string out = "## ra " + fn.name() + "\nspilled=" + (a.anySpilled ? "1" : "0") + "\n";
    const std::size_t n = fn.numVRegs();
    for (std::size_t v = 0; v < n; ++v) {
        std::string where;
        if (v < a.vregToPhys.size() && a.vregToPhys[v] != PhysReg::None) where = gpr(a.vregToPhys[v]);
        if (v < a.vregToXmm.size() && a.vregToXmm[v] != XmmReg::None) {
            where += (where.empty() ? "" : "+") + xmm(a.vregToXmm[v]);
        }
        if (v < a.vregToSlot.size() && a.vregToSlot[v] != 0xFFFFFFFFu) {
            where += (where.empty() ? "" : "+") + std::string("slot") +
                     std::to_string(a.vregToSlot[v]);
        }
        out += "v" + std::to_string(v) + " " + (where.empty() ? "-" : where) + "\n";
    }
    return out;
}

namespace {
std::ostream* g_dump = nullptr;
}

void setMirDump(std::ostream* out) { g_dump = out; }
std::ostream* mirDump() { return g_dump; }

}  // namespace Backend
