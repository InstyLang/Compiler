#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <backend/machine_ir.hpp>
#include <extra/type_system.hpp>
#include <extra/ast.hpp>
#include <sema/sema.hpp>

namespace Backend {

class InstructionSelector;

struct VmValue {
    enum class Kind { Integer, Float, None };
    Kind kind = Kind::None;
    std::uint64_t i = 0;
    double f = 0.0;

    static VmValue fromInt(std::uint64_t v) {
        VmValue val; val.kind = Kind::Integer; val.i = v; return val;
    }
    static VmValue fromFloat(double v) {
        VmValue val; val.kind = Kind::Float; val.f = v; return val;
    }
};

class ComptimeVM {
public:
    // errorOut of a run that exceeded the step budget. Not a compile error: the
    // call is left to run at run time instead of being folded.
    static constexpr const char* kStepLimitError =
        "comptime VM: execution step limit exceeded";
    // Prefix of errorOut when the function calls something the VM was not given
    // (a function that is not comptime). Also not a compile error.
    static constexpr const char* kUnresolvableCallError = "comptime VM: unresolvable call to";
    // Prefix of errorOut when the function uses something the VM does not model.
    static constexpr const char* kUnsupportedError = "comptime VM: unsupported";
    bool hasFunction(const std::string& name) const { return functions_.count(name) != 0; }

    ComptimeVM();

    // Register an MFunction by symbol/name so calls can dispatch to it
    void addFunction(std::string name, std::shared_ptr<MFunction> fn);

    // Execute an entry function with given arguments, returning result
    VmValue execute(const std::string& name, const std::vector<VmValue>& args, std::string& errorOut);

    // Access emulated sandbox memory
    std::uint8_t* memory() { return memory_.data(); }
    std::size_t memorySize() const { return memory_.size(); }

    // Helpers to read/write memory
    bool readMem(std::uint64_t addr, void* dst, std::size_t size);
    bool writeMem(std::uint64_t addr, const void* src, std::size_t size);

    // Evaluate a constant expression to a VmValue
    static bool evalConstExpr(const AST::ExprAST* expr, VmValue& out);

    // Fold all compile-time function calls in an AST
    static bool foldComptimeCalls(AST::ProgramRoot& program, const Sema::SemaResult& sema,
                                  InstructionSelector& isel, std::string& errorOut);

private:
    struct StackFrame {
        std::shared_ptr<MFunction> fn;
        std::vector<std::uint64_t> vregs;      // integer value or float bit pattern
        std::unordered_map<int, std::uint64_t> gpr;  // PhysReg -> value
        std::unordered_map<int, std::uint64_t> xmm;  // XmmReg -> bit pattern
        std::vector<std::uint64_t> slotAddr;   // VM address of each frame slot
        std::uint64_t outgoingBase = 0;        // where this frame's calls put stack args
        std::uint64_t incomingBase = 0;        // where this frame's own stack args are
        std::uint64_t savedSp = 0;
        bool zf = false, sf = false, cf = false, of = false, pf = false;  // x86 flags
    };

    static constexpr std::uint64_t kNullGuard = 4096;       // no valid address below
    static constexpr std::uint64_t kStackLimit = 64 * 1024; // frames stay above this
    static constexpr std::size_t kStepLimit = 1000000;      // across all frames
    static constexpr int kMaxDepth = 2000;

    std::unordered_map<std::string, std::shared_ptr<MFunction>> functions_;
    std::vector<std::uint8_t> memory_;
    std::uint64_t sp_ = 0;
    std::size_t steps_ = 0;
    int depth_ = 0;

    bool enterFrame(StackFrame& f, const std::shared_ptr<MFunction>& fn,
                    std::uint64_t incomingBase, std::string& errorOut);
    bool runFrame(StackFrame& f, std::string& errorOut);
    bool readOp(const StackFrame& f, const MOperand& op, std::uint64_t& out, std::string& errorOut);
    bool writeOp(StackFrame& f, const MOperand& op, std::uint64_t v, std::string& errorOut);
    bool slotAddress(const StackFrame& f, std::uint32_t slot, std::uint64_t& out, std::string& errorOut);
    bool load(std::uint64_t addr, unsigned width, std::uint64_t& out, std::string& errorOut);
    bool store(std::uint64_t addr, unsigned width, std::uint64_t v, std::string& errorOut);
    static bool condHolds(const StackFrame& f, Cond c);
    static bool fail(std::string& errorOut, const std::string& what);
};

} // namespace Backend
