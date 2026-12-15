#pragma once

// `--dump-mir` (see src/backend/mir_dump.cpp): the backend's per-function
// state as text, for comparing the self-hosted backend with this one.

#include <ostream>
#include <string>

#include <backend/machine_ir.hpp>
#include <backend/regalloc.hpp>

namespace Backend {

std::string dumpInst(const MInst& in);
// `stage` names the point in the pipeline ("isel", "opt", "ra").
std::string dumpMFunction(const MFunction& fn, const std::string& stage);
std::string dumpAllocation(const MFunction& fn, const Allocation& a);

// Where emitFunctionBody prints each function (null: nowhere).
void setMirDump(std::ostream* out);
std::ostream* mirDump();

}  // namespace Backend
