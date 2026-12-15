#include <backend/comptime_vm.hpp>
#include <backend/isel.hpp>
#include <backend/const_eval.hpp>

#include <algorithm>
#include <cstring>
#include <limits>
#include <iostream>
#include <fstream>
#include <cstdlib>

namespace Backend {

ComptimeVM::ComptimeVM() {
    memory_.resize(16 * 1024 * 1024, 0);
}

void ComptimeVM::addFunction(std::string name, std::shared_ptr<MFunction> fn) {
    functions_[name] = fn;
}

// addr .. addr+size lies inside the VM's memory. Written so it cannot wrap:
// `addr + size > memory_.size()` let an address near 2^64 through.
static bool rangeInside(std::uint64_t addr, std::uint64_t size, std::uint64_t limit) {
    return size <= limit && addr <= limit - size;
}

bool ComptimeVM::readMem(std::uint64_t addr, void* dst, std::size_t size) {
    if (!rangeInside(addr, size, memory_.size())) return false;
    std::memcpy(dst, memory_.data() + addr, size);
    return true;
}

bool ComptimeVM::writeMem(std::uint64_t addr, const void* src, std::size_t size) {
    if (!rangeInside(addr, size, memory_.size())) return false;
    std::memcpy(memory_.data() + addr, src, size);
    return true;
}

// --- interpreter -----------------------------------------------------------
//
// Executes selected Machine IR the way the x86-64 lowering would run it:
// every integer operation is 64-bit (narrow values are canonicalized by explicit
// Ext / sized loads and stores), Cmp and FCmp set the x86 flags and every
// condition code is derived from them, frame slots are laid out by size and
// alignment, and call/return follow the System V register convention the
// comptime selector uses. Anything the interpreter does not model fails the run
// (kUnsupportedError) instead of being skipped, and the caller then leaves the
// call to run at run time: folding must never produce a value the compiled
// code would not.

namespace {

std::uint64_t alignUp64(std::uint64_t v, std::uint64_t a) {
    return a <= 1 ? v : (v + a - 1) & ~(a - 1);
}

std::uint64_t extendLow(std::uint64_t v, unsigned width, bool isSigned) {
    switch (width) {
        case 1: return isSigned ? static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int8_t>(v)))
                                : (v & 0xFFu);
        case 2: return isSigned ? static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int16_t>(v)))
                                : (v & 0xFFFFu);
        case 4: return isSigned ? static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(v)))
                                : (v & 0xFFFFFFFFu);
        default: return v;
    }
}

double bitsToDouble(std::uint64_t b) { double d; std::memcpy(&d, &b, 8); return d; }
float bitsToFloat(std::uint64_t b) {
    std::uint32_t u = static_cast<std::uint32_t>(b);
    float f; std::memcpy(&f, &u, 4); return f;
}
std::uint64_t doubleToBits(double d) { std::uint64_t b; std::memcpy(&b, &d, 8); return b; }
std::uint64_t floatToBits(float f) { std::uint32_t u; std::memcpy(&u, &f, 4); return u; }

}  // namespace

bool ComptimeVM::fail(std::string& errorOut, const std::string& what) {
    errorOut = std::string(kUnsupportedError) + ": " + what;
    return false;
}

bool ComptimeVM::readOp(const StackFrame& f, const MOperand& op, std::uint64_t& out,
                        std::string& errorOut) {
    switch (op.kind) {
        case OperandKind::Imm:
            out = static_cast<std::uint64_t>(op.imm);
            return true;
        case OperandKind::VirtReg:
            if (op.vreg >= f.vregs.size()) return fail(errorOut, "vreg out of range");
            out = f.vregs[op.vreg];
            return true;
        case OperandKind::PhysReg:
            if (op.xmm != XmmReg::None) {
                auto it = f.xmm.find(static_cast<int>(op.xmm));
                out = it == f.xmm.end() ? 0 : it->second;
            } else {
                auto it = f.gpr.find(static_cast<int>(op.phys));
                out = it == f.gpr.end() ? 0 : it->second;
            }
            return true;
        default:
            return fail(errorOut, "operand kind");
    }
}

bool ComptimeVM::writeOp(StackFrame& f, const MOperand& op, std::uint64_t v,
                         std::string& errorOut) {
    switch (op.kind) {
        case OperandKind::VirtReg:
            if (op.vreg >= f.vregs.size()) return fail(errorOut, "vreg out of range");
            f.vregs[op.vreg] = v;
            return true;
        case OperandKind::PhysReg:
            if (op.xmm != XmmReg::None) f.xmm[static_cast<int>(op.xmm)] = v;
            else f.gpr[static_cast<int>(op.phys)] = v;
            return true;
        default:
            return fail(errorOut, "destination kind");
    }
}

bool ComptimeVM::slotAddress(const StackFrame& f, std::uint32_t slot, std::uint64_t& out,
                             std::string& errorOut) {
    if (slot >= f.slotAddr.size()) return fail(errorOut, "frame slot out of range");
    out = f.slotAddr[slot];
    return true;
}

bool ComptimeVM::load(std::uint64_t addr, unsigned width, std::uint64_t& out,
                      std::string& errorOut) {
    if (width == 0 || width > 8) return fail(errorOut, "load width");
    std::uint64_t v = 0;
    if (addr < kNullGuard || !readMem(addr, &v, width)) return fail(errorOut, "load out of bounds");
    out = v;
    return true;
}

bool ComptimeVM::store(std::uint64_t addr, unsigned width, std::uint64_t v,
                       std::string& errorOut) {
    if (width == 0 || width > 8) return fail(errorOut, "store width");
    if (addr < kNullGuard || !writeMem(addr, &v, width)) return fail(errorOut, "store out of bounds");
    return true;
}

bool ComptimeVM::enterFrame(StackFrame& f, const std::shared_ptr<MFunction>& fn,
                            std::uint64_t incomingBase, std::string& errorOut) {
    f.fn = fn;
    f.vregs.assign(fn->numVRegs(), 0);
    f.incomingBase = incomingBase;
    f.savedSp = sp_;
    // Lay out the frame: each slot at its own aligned offset (a slot is as big
    // as its type -- an array, a struct, a 16-byte i128 temp), then the
    // outgoing-argument area this function's calls write their stack args to.
    std::uint64_t size = 0;
    std::vector<std::uint64_t> offsets(fn->frameSlots().size(), 0);
    for (const auto& s : fn->frameSlots()) {
        if (s.isIncoming) continue;
        size = alignUp64(size, s.align ? s.align : 8);
        offsets[s.index] = size;
        size += s.size ? s.size : 8;
    }
    size = alignUp64(size, 16);
    const std::uint64_t outgoing = alignUp64(static_cast<std::uint64_t>(
                                                 std::max<std::int64_t>(fn->maxOutgoingArgBytes(), 0)), 16);
    const std::uint64_t total = size + outgoing + 16;
    if (total > sp_ || sp_ - total < kStackLimit) return fail(errorOut, "stack exhausted");
    sp_ -= total;
    const std::uint64_t base = sp_;
    std::memset(memory_.data() + base, 0, total);
    f.outgoingBase = base + size;
    f.slotAddr.assign(fn->frameSlots().size(), 0);
    for (const auto& s : fn->frameSlots()) {
        if (s.isIncoming) {
            // [rbp + 16 + shadow + 8k] is the caller's [rsp + shadow + 8k].
            f.slotAddr[s.index] = incomingBase + static_cast<std::uint64_t>(s.rbpOffset - 16);
        } else {
            f.slotAddr[s.index] = base + offsets[s.index];
        }
    }
    return true;
}

bool ComptimeVM::condHolds(const StackFrame& f, Cond c) {
    switch (c) {
        case Cond::EQ:  return f.zf;
        case Cond::NE:  return !f.zf;
        case Cond::LT:  return f.sf != f.of;
        case Cond::LE:  return f.zf || f.sf != f.of;
        case Cond::GT:  return !f.zf && f.sf == f.of;
        case Cond::GE:  return f.sf == f.of;
        case Cond::ULT: return f.cf;
        case Cond::ULE: return f.cf || f.zf;
        case Cond::UGT: return !f.cf && !f.zf;
        case Cond::UGE: return !f.cf;
        case Cond::P:   return f.pf;
        case Cond::NP:  return !f.pf;
    }
    return false;
}

VmValue ComptimeVM::execute(const std::string& name, const std::vector<VmValue>& args,
                            std::string& errorOut) {
    auto it = functions_.find(name);
    if (it == functions_.end()) {
        errorOut = std::string(kUnresolvableCallError) + " '" + name + "'";
        return {};
    }
    steps_ = 0;
    depth_ = 0;
    sp_ = memory_.size();

    // The caller's side of the call: System V argument registers, then 8-byte
    // stack slots in the entry frame's incoming area.
    static const PhysReg kGp[] = {PhysReg::RDI, PhysReg::RSI, PhysReg::RDX,
                                  PhysReg::RCX, PhysReg::R8, PhysReg::R9};
    static const XmmReg kXmm[] = {XmmReg::XMM0, XmmReg::XMM1, XmmReg::XMM2, XmmReg::XMM3,
                                  XmmReg::XMM4, XmmReg::XMM5, XmmReg::XMM6, XmmReg::XMM7};
    StackFrame f;
    std::size_t gp = 0, xm = 0, stack = 0;
    std::vector<std::uint64_t> stackArgs;
    for (const auto& a : args) {
        if (a.kind == VmValue::Kind::Float) {
            if (xm < 8) f.xmm[static_cast<int>(kXmm[xm++])] = doubleToBits(a.f);
            else stackArgs.push_back(doubleToBits(a.f));
        } else {
            if (gp < 6) f.gpr[static_cast<int>(kGp[gp++])] = a.i;
            else stackArgs.push_back(a.i);
        }
    }
    (void)stack;
    const std::uint64_t argArea = alignUp64(stackArgs.size() * 8, 16) + 16;
    sp_ -= argArea;
    const std::uint64_t incoming = sp_;
    for (std::size_t k = 0; k < stackArgs.size(); ++k) {
        std::memcpy(memory_.data() + incoming + 8 * k, &stackArgs[k], 8);
    }

    if (!enterFrame(f, it->second, incoming, errorOut)) return {};
    if (!runFrame(f, errorOut)) return {};
    VmValue out = VmValue::fromInt(f.gpr[static_cast<int>(PhysReg::RAX)]);
    out.f = bitsToDouble(f.xmm[static_cast<int>(XmmReg::XMM0)]);
    return out;
}

bool ComptimeVM::runFrame(StackFrame& f, std::string& errorOut) {
    const MFunction& fn = *f.fn;
    if (++depth_ > kMaxDepth) {
        errorOut = kStepLimitError;
        return false;
    }
    std::uint32_t block = 0;
    std::size_t pc = 0;
    while (block < fn.blocks().size()) {
        const auto& insts = fn.blocks()[block].insts;
        if (pc >= insts.size()) {
            ++block;  // fall through to the next block
            pc = 0;
            continue;
        }
        if (++steps_ > kStepLimit) {
            errorOut = kStepLimitError;
            return false;
        }
        const MInst& inst = insts[pc++];
        const auto& ops = inst.operands;
        auto need = [&](std::size_t n) { return ops.size() >= n; };
        std::uint64_t a = 0, b = 0;
        switch (inst.op) {
            case MOpcode::MovRR:
            case MOpcode::MovRI:
                if (!need(2) || !readOp(f, ops[1], a, errorOut) || !writeOp(f, ops[0], a, errorOut))
                    return need(2) ? false : fail(errorOut, "mov");
                break;
            case MOpcode::Ext:
                if (!need(1) || !readOp(f, ops[0], a, errorOut)) return fail(errorOut, "ext");
                if (!writeOp(f, ops[0], extendLow(a, inst.width, inst.isSigned), errorOut)) return false;
                break;
            case MOpcode::Load:
            case MOpcode::FLoad: {
                std::uint64_t addr = 0;
                if (!need(2) || ops[1].kind != OperandKind::FrameSlot) return fail(errorOut, "load");
                if (!slotAddress(f, ops[1].frameSlot, addr, errorOut)) return false;
                if (!load(addr, inst.width, a, errorOut)) return false;
                if (inst.op == MOpcode::Load) a = extendLow(a, inst.width, inst.isSigned);
                if (!writeOp(f, ops[0], a, errorOut)) return false;
                break;
            }
            case MOpcode::Store:
            case MOpcode::FStore: {
                std::uint64_t addr = 0;
                if (!need(2) || ops[0].kind != OperandKind::FrameSlot) return fail(errorOut, "store");
                if (!slotAddress(f, ops[0].frameSlot, addr, errorOut)) return false;
                if (!readOp(f, ops[1], a, errorOut)) return false;
                if (!store(addr, inst.width, a, errorOut)) return false;
                break;
            }
            case MOpcode::StoreOutgoing:
            case MOpcode::FStoreOutgoing:
                if (!need(2) || !readOp(f, ops[1], a, errorOut)) return fail(errorOut, "outgoing");
                if (!store(f.outgoingBase + static_cast<std::uint64_t>(ops[0].imm),
                           inst.op == MOpcode::StoreOutgoing ? 8 : inst.width, a, errorOut))
                    return false;
                break;
            case MOpcode::LeaSlot: {
                std::uint64_t addr = 0;
                if (!need(2) || ops[1].kind != OperandKind::FrameSlot) return fail(errorOut, "leaslot");
                if (!slotAddress(f, ops[1].frameSlot, addr, errorOut)) return false;
                if (!writeOp(f, ops[0], addr, errorOut)) return false;
                break;
            }
            case MOpcode::LeaDisp:
                if (!need(3) || !readOp(f, ops[1], a, errorOut)) return fail(errorOut, "leadisp");
                if (!writeOp(f, ops[0], a + static_cast<std::uint64_t>(ops[2].imm), errorOut)) return false;
                break;
            case MOpcode::LeaIndex:
                if (!need(4) || !readOp(f, ops[1], a, errorOut) || !readOp(f, ops[2], b, errorOut))
                    return fail(errorOut, "leaindex");
                if (!writeOp(f, ops[0], a + b * (inst.scale ? inst.scale : 1) +
                                            static_cast<std::uint64_t>(ops[3].imm), errorOut))
                    return false;
                break;
            case MOpcode::LoadInd:
            case MOpcode::FLoadInd: {
                if (!need(3) || !readOp(f, ops[1], a, errorOut)) return fail(errorOut, "loadind");
                std::uint64_t v = 0;
                if (!load(a + static_cast<std::uint64_t>(ops[2].imm), inst.width, v, errorOut)) return false;
                if (inst.op == MOpcode::LoadInd) v = extendLow(v, inst.width, inst.isSigned);
                if (!writeOp(f, ops[0], v, errorOut)) return false;
                break;
            }
            case MOpcode::StoreInd:
            case MOpcode::FStoreInd:
                if (!need(3) || !readOp(f, ops[0], a, errorOut) || !readOp(f, ops[2], b, errorOut))
                    return fail(errorOut, "storeind");
                if (!store(a + static_cast<std::uint64_t>(ops[1].imm), inst.width, b, errorOut)) return false;
                break;
            case MOpcode::Add: case MOpcode::Sub: case MOpcode::IMul:
            case MOpcode::And: case MOpcode::Or: case MOpcode::Xor:
            case MOpcode::Shl: case MOpcode::Shr: {
                if (!need(2) || !readOp(f, ops[0], a, errorOut) || !readOp(f, ops[1], b, errorOut))
                    return fail(errorOut, "binop");
                std::uint64_t r = 0;
                switch (inst.op) {
                    case MOpcode::Add: r = a + b; break;
                    case MOpcode::Sub: r = a - b; break;
                    case MOpcode::IMul: r = a * b; break;
                    case MOpcode::And: r = a & b; break;
                    case MOpcode::Or: r = a | b; break;
                    case MOpcode::Xor: r = a ^ b; break;
                    case MOpcode::Shl: r = a << (b & 63); break;
                    default:  // Shr
                        r = inst.isSigned
                            ? static_cast<std::uint64_t>(static_cast<std::int64_t>(a) >> (b & 63))
                            : a >> (b & 63);
                        break;
                }
                if (!writeOp(f, ops[0], r, errorOut)) return false;
                break;
            }
            case MOpcode::Neg:
            case MOpcode::Not:
                if (!need(1) || !readOp(f, ops[0], a, errorOut)) return fail(errorOut, "unop");
                if (!writeOp(f, ops[0], inst.op == MOpcode::Neg ? (0 - a) : ~a, errorOut)) return false;
                break;
            case MOpcode::Div:
            case MOpcode::Mod: {
                if (!need(3) || !readOp(f, ops[1], a, errorOut) || !readOp(f, ops[2], b, errorOut))
                    return fail(errorOut, "div");
                // A divide fault at run time is not something to fold.
                if (b == 0) return fail(errorOut, "division by zero");
                std::uint64_t r = 0;
                if (inst.isSigned) {
                    const auto sa = static_cast<std::int64_t>(a);
                    const auto sb = static_cast<std::int64_t>(b);
                    if (sa == std::numeric_limits<std::int64_t>::min() && sb == -1) return fail(errorOut, "division overflow");
                    r = static_cast<std::uint64_t>(inst.op == MOpcode::Div ? sa / sb : sa % sb);
                } else {
                    r = inst.op == MOpcode::Div ? a / b : a % b;
                }
                if (!writeOp(f, ops[0], r, errorOut)) return false;
                break;
            }
            case MOpcode::UMulHi: {
                if (!need(3) || !readOp(f, ops[1], a, errorOut) || !readOp(f, ops[2], b, errorOut))
                    return fail(errorOut, "umulhi");
                const Utilities::UInt128 p = Utilities::UInt128(a) * Utilities::UInt128(b);
                if (!writeOp(f, ops[0], (p >> 64).low64(), errorOut)) return false;
                break;
            }
            case MOpcode::Cmp: {
                if (!need(2) || !readOp(f, ops[0], a, errorOut) || !readOp(f, ops[1], b, errorOut))
                    return fail(errorOut, "cmp");
                // cmp a, b: the flags of a - b on 64 bits.
                const std::uint64_t r = a - b;
                f.zf = r == 0;
                f.sf = (r >> 63) != 0;
                f.cf = a < b;
                f.of = (((a ^ b) & (a ^ r)) >> 63) != 0;
                f.pf = false;
                break;
            }
            case MOpcode::FCmp: {
                if (!need(2) || !readOp(f, ops[0], a, errorOut) || !readOp(f, ops[1], b, errorOut))
                    return fail(errorOut, "fcmp");
                double x, y;
                if (inst.width == 4) { x = bitsToFloat(a); y = bitsToFloat(b); }
                else if (inst.width == 8) { x = bitsToDouble(a); y = bitsToDouble(b); }
                else return fail(errorOut, "fcmp width");
                // ucomis*: unordered -> ZF=PF=CF=1; less -> CF; equal -> ZF.
                const bool unordered = x != x || y != y;
                f.zf = unordered || x == y;
                f.pf = unordered;
                f.cf = unordered || x < y;
                f.sf = false;
                f.of = false;
                break;
            }
            case MOpcode::SetCC:
                if (!need(1) || !writeOp(f, ops[0], condHolds(f, inst.cond) ? 1 : 0, errorOut))
                    return fail(errorOut, "setcc");
                break;
            case MOpcode::Jmp:
                if (!need(1) || ops[0].kind != OperandKind::Label) return fail(errorOut, "jmp");
                block = ops[0].label;
                pc = 0;
                break;
            case MOpcode::Jcc:
                if (!need(1) || ops[0].kind != OperandKind::Label) return fail(errorOut, "jcc");
                if (condHolds(f, inst.cond)) {
                    block = ops[0].label;
                    pc = 0;
                }
                break;
            case MOpcode::Ret:
                // Selected code has already moved the result into RAX/XMM0; a
                // hand-built `Ret v` carries it as an operand instead.
                if (!ops.empty()) {
                    if (!readOp(f, ops[0], a, errorOut)) return false;
                    f.gpr[static_cast<int>(PhysReg::RAX)] = a;
                }
                sp_ = f.savedSp;
                --depth_;
                return true;
            case MOpcode::Call: {
                if (!need(1) || ops[0].kind != OperandKind::Symbol) return fail(errorOut, "call");
                const std::string& callee = ops[0].symbol;
                auto fit = functions_.find(callee);
                if (fit == functions_.end()) {
                    errorOut = std::string(kUnresolvableCallError) + " '" + callee + "'";
                    return false;
                }
                StackFrame sub;
                sub.gpr = f.gpr;  // argument registers
                sub.xmm = f.xmm;
                if (!enterFrame(sub, fit->second, f.outgoingBase, errorOut)) return false;
                if (!runFrame(sub, errorOut)) return false;
                // Results: RAX(:RDX) and XMM0(:XMM1).
                for (PhysReg r : {PhysReg::RAX, PhysReg::RDX}) {
                    f.gpr[static_cast<int>(r)] = sub.gpr[static_cast<int>(r)];
                }
                for (XmmReg r : {XmmReg::XMM0, XmmReg::XMM1}) {
                    f.xmm[static_cast<int>(r)] = sub.xmm[static_cast<int>(r)];
                }
                break;
            }
            case MOpcode::RepMovsb:
            case MOpcode::RepStosb: {
                const std::uint64_t dst = f.gpr[static_cast<int>(PhysReg::RDI)];
                const std::uint64_t n = f.gpr[static_cast<int>(PhysReg::RCX)];
                if (dst < kNullGuard || !rangeInside(dst, n, memory_.size()))
                    return fail(errorOut, "rep out of bounds");
                if (inst.op == MOpcode::RepMovsb) {
                    const std::uint64_t src = f.gpr[static_cast<int>(PhysReg::RSI)];
                    if (src < kNullGuard || !rangeInside(src, n, memory_.size())) return fail(errorOut, "rep out of bounds");
                    std::memmove(memory_.data() + dst, memory_.data() + src, n);
                } else {
                    std::memset(memory_.data() + dst, static_cast<int>(f.gpr[static_cast<int>(PhysReg::RAX)] & 0xFF), n);
                }
                break;
            }
            case MOpcode::Fence:
                break;
            case MOpcode::AsmFixed:
                if (!need(1) || ops[0].imm != 0) return fail(errorOut, "inline asm");
                break;  // nop
            // --- floating point (bits in vregs; width 8 = f64, 4 = f32) ---
            case MOpcode::FMovRR:
            case MOpcode::FMovToGpr:
            case MOpcode::FMovFromGpr:
                if (!need(2) || !readOp(f, ops[1], a, errorOut) || !writeOp(f, ops[0], a, errorOut))
                    return fail(errorOut, "fmov");
                break;
            case MOpcode::FConst:
                if (!need(2) || (inst.width != 4 && inst.width != 8)) return fail(errorOut, "fconst");
                a = static_cast<std::uint64_t>(ops[1].imm);
                if (inst.width == 4) a &= 0xFFFFFFFFu;
                if (!writeOp(f, ops[0], a, errorOut)) return false;
                break;
            case MOpcode::FAdd: case MOpcode::FSub: case MOpcode::FMul: case MOpcode::FDiv: {
                if (!need(2) || !readOp(f, ops[0], a, errorOut) || !readOp(f, ops[1], b, errorOut))
                    return fail(errorOut, "fbinop");
                std::uint64_t r = 0;
                if (inst.width == 8) {
                    const double x = bitsToDouble(a), y = bitsToDouble(b);
                    double z = 0;
                    switch (inst.op) {
                        case MOpcode::FAdd: z = x + y; break;
                        case MOpcode::FSub: z = x - y; break;
                        case MOpcode::FMul: z = x * y; break;
                        default: z = x / y; break;
                    }
                    r = doubleToBits(z);
                } else if (inst.width == 4) {
                    const float x = bitsToFloat(a), y = bitsToFloat(b);
                    float z = 0;
                    switch (inst.op) {
                        case MOpcode::FAdd: z = x + y; break;
                        case MOpcode::FSub: z = x - y; break;
                        case MOpcode::FMul: z = x * y; break;
                        default: z = x / y; break;
                    }
                    r = floatToBits(z);
                } else {
                    return fail(errorOut, "float width");
                }
                if (!writeOp(f, ops[0], r, errorOut)) return false;
                break;
            }
            case MOpcode::FNeg:
                if (!need(1) || !readOp(f, ops[0], a, errorOut)) return fail(errorOut, "fneg");
                if (inst.width == 8) a ^= 0x8000000000000000ull;
                else if (inst.width == 4) a ^= 0x80000000ull;
                else return fail(errorOut, "float width");
                if (!writeOp(f, ops[0], a, errorOut)) return false;
                break;
            case MOpcode::CvtI2F: {
                if (!need(2) || !readOp(f, ops[1], a, errorOut)) return fail(errorOut, "cvti2f");
                std::uint64_t r = 0;
                if (inst.width == 8) {
                    r = doubleToBits(inst.isSigned ? static_cast<double>(static_cast<std::int64_t>(a))
                                                   : static_cast<double>(a));
                } else if (inst.width == 4) {
                    r = floatToBits(inst.isSigned ? static_cast<float>(static_cast<std::int64_t>(a))
                                                  : static_cast<float>(a));
                } else {
                    return fail(errorOut, "float width");
                }
                if (!writeOp(f, ops[0], r, errorOut)) return false;
                break;
            }
            case MOpcode::CvtF2I: {
                if (!need(2) || !readOp(f, ops[1], a, errorOut)) return fail(errorOut, "cvtf2i");
                double x;
                if (inst.width == 8) x = bitsToDouble(a);
                else if (inst.width == 4) x = bitsToFloat(a);
                else return fail(errorOut, "float width");
                // Out of range (and NaN) differs between targets: not folded.
                std::uint64_t r = 0;
                if (inst.isSigned) {
                    if (!(x > -9223372036854775809.0 && x < 9223372036854775808.0))
                        return fail(errorOut, "float to integer out of range");
                    r = static_cast<std::uint64_t>(static_cast<std::int64_t>(x));
                } else {
                    if (!(x > -1.0 && x < 18446744073709551616.0))
                        return fail(errorOut, "float to integer out of range");
                    r = static_cast<std::uint64_t>(x);
                }
                if (!writeOp(f, ops[0], r, errorOut)) return false;
                break;
            }
            case MOpcode::CvtF2F: {
                if (!need(2) || !readOp(f, ops[1], a, errorOut)) return fail(errorOut, "cvtf2f");
                std::uint64_t r = 0;
                if (inst.width == 8) r = doubleToBits(static_cast<double>(bitsToFloat(a)));
                else if (inst.width == 4) r = floatToBits(static_cast<float>(bitsToDouble(a)));
                else return fail(errorOut, "float width");
                if (!writeOp(f, ops[0], r, errorOut)) return false;
                break;
            }
            default:
                return fail(errorOut, "opcode " + std::to_string(static_cast<int>(inst.op)));
        }
    }
    // Ran off the end of the function without a Ret.
    sp_ = f.savedSp;
    --depth_;
    return true;
}

bool ComptimeVM::evalConstExpr(const AST::ExprAST* expr, VmValue& out) {
    if (!expr) return false;
    Utilities::Int128 iVal{};
    if (evalConstInt(expr, iVal)) {
        out = VmValue::fromInt(iVal.low64());
        return true;
    }
    if (expr->nodeType() == AST::NodeType::FloatLiteral) {
        out = VmValue::fromFloat(static_cast<const AST::FloatLiteral*>(expr)->value);
        return true;
    }
    return false;
}

namespace {

// Call nodes replaced by their folded value. Sema's tables (types, call
// targets) are keyed by node address and outlive this pass, so a freed call's
// address must not be handed to a later node: it would inherit the call's
// entries (a literal typed as something else), and which node got which
// address varied from run to run. They are kept for the life of the process.
std::vector<AST::NodePtr>& retainedNodes() {
    static std::vector<AST::NodePtr> nodes;
    return nodes;
}

bool foldExprInPlace(AST::NodePtr& node, const Sema::SemaResult& sema,
                     InstructionSelector& isel, ComptimeVM& vm, std::string& errorOut);

bool foldNodeList(AST::NodeList& list, const Sema::SemaResult& sema,
                  InstructionSelector& isel, ComptimeVM& vm, std::string& errorOut) {
    for (auto& item : list) {
        if (!foldExprInPlace(item, sema, isel, vm, errorOut)) return false;
    }
    return true;
}

bool foldExprInPlace(AST::NodePtr& node, const Sema::SemaResult& sema,
                     InstructionSelector& isel, ComptimeVM& vm, std::string& errorOut) {
    if (!node) return true;

    if (node->nodeType() == AST::NodeType::FunctionCall) {
        auto* call = static_cast<AST::FunctionCallExpr*>(node.get());
        for (auto& arg : call->arguments) {
            if (!foldExprInPlace(arg, sema, isel, vm, errorOut)) return false;
        }

        auto itTarget = sema.callTargets.find(call);
        if (itTarget != sema.callTargets.end()) {
            const std::string& targetSymbol = itTarget->second;
            for (const auto& fi : sema.functions) {
                const std::string& sym = fi.mangledName.empty() ? fi.name : fi.mangledName;
                if (sym == targetSymbol && fi.isComptime) {
                    std::vector<VmValue> args;
                    bool allConst = true;
                    for (const auto& arg : call->arguments) {
                        VmValue v;
                        if (!ComptimeVM::evalConstExpr(arg.get(), v)) {
                            allConst = false;
                            break;
                        }
                        args.push_back(v);
                    }

                    // If not all arguments are compile-time constants, leave as a normal runtime call!
                    if (!allConst) {
                        return true;
                    }
                    // The VM produces one scalar. A call returning anything else
                    // (a struct, text, a slice, i128) stays a run-time call.
                    Types::TypeRef retTy = sema.typeOf(call);
                    const bool scalarResult =
                        retTy && (retTy->isFloat() || retTy->kind == Types::Kind::Bool ||
                                  (retTy->isInteger() && retTy->bitWidth <= 64));
                    if (!scalarResult || (retTy->isFloat() && retTy->bitWidth != 64)) {
                        return true;
                    }
                    // Arguments go in as integers or f64; an f32/f16 parameter
                    // would need its own bit pattern.
                    if (fi.paramTypes.size() != args.size()) return true;
                    for (std::size_t pi = 0; pi < args.size(); ++pi) {
                        Types::TypeRef pt = fi.paramTypes[pi];
                        const bool okParam =
                            pt && ((pt->isInteger() && pt->bitWidth <= 64) ||
                                   pt->kind == Types::Kind::Bool ||
                                   (pt->isFloat() && pt->bitWidth == 64));
                        if (!okParam) return true;
                        if (pt->isFloat() && args[pi].kind != VmValue::Kind::Float) {
                            args[pi] = VmValue::fromFloat(
                                static_cast<double>(static_cast<std::int64_t>(args[pi].i)));
                        }
                        if (!pt->isFloat() && args[pi].kind == VmValue::Kind::Float) return true;
                    }

                    // Load the function and every comptime function it calls,
                    // transitively (f2 calling f1). Only comptime functions run in
                    // the compiler; a call to anything else leaves this call to
                    // run at run time.
                    std::vector<const Sema::FunctionInfo*> work{&fi};
                    while (!work.empty()) {
                        const Sema::FunctionInfo* cur = work.back();
                        work.pop_back();
                        const std::string sym = cur->mangledName.empty() ? cur->name
                                                                         : cur->mangledName;
                        if (vm.hasFunction(sym)) continue;
                        std::string selErr;
                        auto mfn = isel.select(*cur, selErr);
                        if (!mfn) {
                            errorOut = "could not compile comptime function '" + cur->name +
                                       "': " + selErr;
                            return false;
                        }
                        for (const auto& block : mfn->blocks()) {
                            for (const auto& inst : block.insts) {
                                if (inst.op != MOpcode::Call || inst.operands.empty() ||
                                    inst.operands[0].kind != OperandKind::Symbol) {
                                    continue;
                                }
                                const std::string& callee = inst.operands[0].symbol;
                                for (const auto& other : sema.functions) {
                                    const std::string& os = other.mangledName.empty()
                                                                ? other.name : other.mangledName;
                                    if (os == callee && other.isComptime && other.decl &&
                                        other.decl->hasBody && !vm.hasFunction(os)) {
                                        work.push_back(&other);
                                    }
                                }
                            }
                        }
                        vm.addFunction(sym, std::move(mfn));
                    }

                    // A run the VM cannot finish -- too long, a call to a
                    // non-comptime function, an operation it does not model, a
                    // division by zero -- leaves the call to run at run time,
                    // where it does whatever the compiled code does.
                    std::string vmErr;
                    VmValue res = vm.execute(targetSymbol, args, vmErr);
                    if (!vmErr.empty()) {
                        return true;
                    }

                    if (retTy && retTy->isFloat()) {
                        auto fl = std::make_shared<AST::FloatLiteral>();
                        fl->value = res.f;
                        fl->raw = std::to_string(res.f);
                        fl->range = call->range;
                        retainedNodes().push_back(node);
                        node = fl;
                    } else {
                        // The VM hands back a whole register. Reduce it to the
                        // declared result type, as the compiled call would: an
                        // i32/u8 result is sign/zero-extended from its width and a
                        // bool is 0 or 1. The literal replaces the call untyped,
                        // so its value has to be the exact integer.
                        std::uint64_t raw = res.i;
                        bool negative = false;
                        if (retTy && retTy->kind == Types::Kind::Bool) {
                            raw = (raw & 0xFF) != 0 ? 1 : 0;
                        } else if (retTy && retTy->isInteger()) {
                            const int w = retTy->bitWidth;
                            if (w > 0 && w < 64) {
                                const std::uint64_t mask = (std::uint64_t(1) << w) - 1;
                                raw &= mask;
                                if (retTy->isSigned && (raw >> (w - 1)) != 0) {
                                    raw |= ~mask;
                                    negative = true;
                                }
                            } else if (retTy->isSigned) {
                                negative = (raw >> 63) != 0;
                            }
                        }
                        auto il = std::make_shared<AST::IntegerLiteral>();
                        il->value = negative
                            ? Utilities::Int128(static_cast<std::int64_t>(raw))
                            : Utilities::Int128(raw);
                        il->raw = negative ? std::to_string(static_cast<std::int64_t>(raw))
                                           : std::to_string(raw);
                        il->range = call->range;
                        retainedNodes().push_back(node);
                        node = il;
                    }
                    return true;
                }
            }
        }
        return true;
    }

    // Every child expression and statement list, so a call is folded wherever
    // it appears (a condition `f(3) != x`, a cast, a loop body, a method...).
    // A comptime function's own body is left alone: it may be called with
    // run-time arguments too.
    auto fold = [&](AST::NodePtr& child) {
        return foldExprInPlace(child, sema, isel, vm, errorOut);
    };
    auto foldList = [&](AST::NodeList& list) {
        return foldNodeList(list, sema, isel, vm, errorOut);
    };
    auto foldMethods = [&](std::vector<AST::Method>& methods) {
        for (auto& m : methods) {
            if (!foldList(m.body)) return false;
        }
        return true;
    };
    switch (node->nodeType()) {
        case AST::NodeType::FunctionDeclaration: {
            auto* f = static_cast<AST::FunctionDeclaration*>(node.get());
            if (f->isComptime) return true;
            return foldList(f->body);
        }
        case AST::NodeType::ClassDeclaration:
            return foldMethods(static_cast<AST::ClassDeclaration*>(node.get())->methods);
        case AST::NodeType::ImplBlock:
            return foldMethods(static_cast<AST::ImplBlock*>(node.get())->methods);
        case AST::NodeType::VariableDeclaration: {
            auto* v = static_cast<AST::VariableDeclarationExpr*>(node.get());
            return fold(v->initialValue) && foldList(v->constructorArgs);
        }
        case AST::NodeType::AssignmentExpr: {
            auto* a = static_cast<AST::AssignmentExpr*>(node.get());
            return fold(a->target) && fold(a->value);
        }
        case AST::NodeType::IfStatement: {
            auto* i = static_cast<AST::IfStatement*>(node.get());
            return fold(i->condition) && foldList(i->consequent) && foldList(i->alternate);
        }
        case AST::NodeType::WhileLoop: {
            auto* w = static_cast<AST::WhileLoop*>(node.get());
            return fold(w->condition) && foldList(w->body);
        }
        case AST::NodeType::InfiniteLoop:
            return foldList(static_cast<AST::InfiniteLoop*>(node.get())->body);
        case AST::NodeType::ForLoop: {
            auto* f = static_cast<AST::ForLoop*>(node.get());
            return fold(f->iterable) && fold(f->rangeStart) && fold(f->rangeEnd) &&
                   foldList(f->body);
        }
        case AST::NodeType::WhenStatement: {
            auto* w = static_cast<AST::WhenStatement*>(node.get());
            return fold(w->condition) && foldList(w->consequent);
        }
        case AST::NodeType::SwitchStatement: {
            auto* sw = static_cast<AST::SwitchStatement*>(node.get());
            if (!fold(sw->subject)) return false;
            for (auto& arm : sw->arms) {
                if (!foldList(arm.body)) return false;
            }
            return true;
        }
        case AST::NodeType::ReturnStatement:
            return fold(static_cast<AST::ReturnStatement*>(node.get())->returnValue);
        case AST::NodeType::UnsafeBlock:
            return foldList(static_cast<AST::UnsafeBlock*>(node.get())->body);
        case AST::NodeType::CompileTimeIf: {
            auto* c = static_cast<AST::CompileTimeIfExpr*>(node.get());
            for (auto& b : c->branches) {
                if (!foldList(b.body)) return false;
            }
            return true;
        }
        case AST::NodeType::DestructureStatement:
            return fold(static_cast<AST::DestructureStatement*>(node.get())->value);
        case AST::NodeType::StringLiteral:
            return foldList(static_cast<AST::StringLiteral*>(node.get())->exprParts);
        case AST::NodeType::UnaryExpr:
            return fold(static_cast<AST::UnaryExpr*>(node.get())->operand);
        case AST::NodeType::BinaryOperation: {
            auto* b = static_cast<AST::BinaryOperationExpr*>(node.get());
            return fold(b->lhs) && fold(b->rhs);
        }
        case AST::NodeType::EqualityCheck: {
            auto* e = static_cast<AST::EqualityCheckExpr*>(node.get());
            return fold(e->left) && fold(e->right);
        }
        case AST::NodeType::LogicalOperation: {
            auto* l = static_cast<AST::LogicalOperationExpr*>(node.get());
            return fold(l->left) && fold(l->right);
        }
        case AST::NodeType::ShiftOperation: {
            auto* sh = static_cast<AST::ShiftOperationExpr*>(node.get());
            return fold(sh->lhs) && fold(sh->rhs);
        }
        case AST::NodeType::BuiltinCall:
            return foldList(static_cast<AST::BuiltinCallExpr*>(node.get())->arguments);
        case AST::NodeType::CastExpr:
            return fold(static_cast<AST::CastExpr*>(node.get())->expression);
        case AST::NodeType::AddressOfExpr:
            return true;  // `&f(1)` needs the call's storage; leave it alone
        case AST::NodeType::DereferenceExpr:
            return fold(static_cast<AST::DereferenceExpr*>(node.get())->operand);
        case AST::NodeType::MemberAccess: {
            auto* m = static_cast<AST::MemberAccessExpr*>(node.get());
            // `x[f(1)]` folds the index; the object stays an lvalue.
            return m->computed ? fold(m->property) : true;
        }
        case AST::NodeType::SliceExpr: {
            auto* sl = static_cast<AST::SliceExpr*>(node.get());
            return fold(sl->start) && fold(sl->end);
        }
        case AST::NodeType::ArrayLiteral:
            return foldList(static_cast<AST::ArrayLiteral*>(node.get())->elements);
        case AST::NodeType::TupleLiteral:
            return foldList(static_cast<AST::TupleLiteral*>(node.get())->elements);
        case AST::NodeType::ObjectLiteral:
            return foldList(static_cast<AST::ObjectLiteral*>(node.get())->properties);
        case AST::NodeType::ObjectProperty:
            return fold(static_cast<AST::ObjectProperty*>(node.get())->value);
        case AST::NodeType::StructInstantiation: {
            auto* si = static_cast<AST::StructInstantiation*>(node.get());
            for (auto& fv : si->fieldValues) {
                if (!fold(fv.value)) return false;
            }
            return true;
        }
        case AST::NodeType::NewExpression: {
            auto* n = static_cast<AST::NewExpression*>(node.get());
            return fold(n->arraySize) && foldList(n->arguments);
        }
        default:
            break;
    }
    return true;
}

} // namespace

bool ComptimeVM::foldComptimeCalls(AST::ProgramRoot& program, const Sema::SemaResult& sema,
                                   InstructionSelector& isel, std::string& errorOut) {
    if (sema.comptimeCalls.empty()) return true;

    ComptimeVM vm;
    return foldNodeList(program.body, sema, isel, vm, errorOut);
}

} // namespace Backend
