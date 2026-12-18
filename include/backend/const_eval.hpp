#pragma once

// Shared helpers for laying out module-level global variables.
//
// Both backends need the same two answers about a global: how much storage it
// occupies, and whether its initializer folds to a constant that can be baked
// into the emitted image. The x86-64 path uses them to fill .data/.bss; the wasm
// path uses them to build data segments. They live here so the two agree by
// construction -- a global initialized to `1 << 12` must land on the same bytes
// whichever backend runs.

#include <cstdint>
#include <functional>
#include <string>

#include <extra/ast.hpp>
#include <extra/type_system.hpp>
#include <utilities/int128.hpp>

namespace Backend {

struct SizeAlign {
    std::uint64_t size = 8;
    unsigned align = 8;
};

// Byte size and alignment of a global's type. Mirrors the selector's scalar /
// pointer / array rules; structs fall back to the 8/8 default. Pointers and text
// are 8 bytes and slices 16, matching the selector's 64-bit address model.
SizeAlign scalarSizeAlign(Types::TypeRef type);

// Folds a scalar integer initializer at compile time. Handles the forms that
// appear in real initializers: integer and bool literals, unary `+ - ! ~`, the
// binary arithmetic/bitwise operators, and shifts. Returns true and writes the
// value when the expression is constant; false for anything else, which the
// caller should zero-initialize instead.
//
// This is what lets `i32 HANDLE = 0 - 11` or `u32 MASK = 1 << 12` hold the right
// bytes rather than becoming zero.
bool evalConstInt(const AST::ExprAST* expr, Utilities::Int128& out);

// As above, asking `resolve` for any leaf it does not know itself (a name: an
// enum variant, an earlier constant global).
using ConstLeafResolver = std::function<bool(const AST::ExprAST*, Utilities::Int128&)>;
bool evalConstInt(const AST::ExprAST* expr, Utilities::Int128& out,
                  const ConstLeafResolver& resolve);

// A global's initializer that is data known at compile time but not an integer:
// a float, or bytes placed in .rodata that the global points at (a string
// literal or @embedFile for `text`, @embedBytes or b"..." for a `u8[]` slice).
struct StaticInit {
    bool isFloat = false;
    double floatValue = 0.0;
    bool hasBlob = false;
    std::string blob;       // the pointed-at bytes
    bool nulTerminated = false;
    bool isSlice = false;   // { ptr, len } rather than a bare pointer
};

// Folds such an initializer for a global of `type`. Returns false when `expr`
// is not one; `err` is set when it is one that cannot be used (a file that
// does not open).
bool evalStaticInit(const AST::ExprAST* expr, Types::TypeRef type, StaticInit& out,
                    std::string& err);

}  // namespace Backend
