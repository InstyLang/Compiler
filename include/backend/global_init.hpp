#pragma once

// Folds a module-level global's initializer into the bytes of its storage.
//
// A global has no code that runs before main, so its initializer must be known
// when the image is built: integers and bools (constant expressions, enum
// variants, earlier constant globals), floats, `text` from a string literal or
// @embedFile, `u8[]` from @embedBytes or b"...", and structs and fixed arrays
// made of those. Pointers to bytes (strings, embedded files) are returned as
// blobs: the backend places each one and writes its address at `offset`.
//
// Both backends use this, so a global holds the same bytes whichever one runs.

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include <extra/ast.hpp>
#include <extra/type_system.hpp>
#include <utilities/int128.hpp>

namespace Sema { struct SemaResult; }

namespace Backend {

class InstructionSelector;

struct GlobalBlob {
    std::uint64_t offset = 0;   // where in the global the blob's address goes
    std::string bytes;          // the pointed-at bytes (a NUL already appended)
};

struct FoldedGlobal {
    std::vector<std::uint8_t> bytes;
    std::vector<GlobalBlob> blobs;
};

class GlobalFolder {
public:
    GlobalFolder(const Sema::SemaResult& sema, const InstructionSelector& isel)
        : sema_(sema), isel_(isel) {}

    // Folds `init` for a global of `type` and `size` bytes. Returns false when it
    // cannot be known at build time; `err` then says why (and names the part).
    bool fold(const AST::ExprAST* init, Types::TypeRef type, std::uint64_t size,
              FoldedGlobal& out, std::string& err);

    // Records a folded global so later initializers may name it.
    void remember(const std::string& name, Types::TypeRef type, const FoldedGlobal& g);

private:
    bool foldInto(const AST::ExprAST* e, Types::TypeRef t, std::uint64_t off,
                  FoldedGlobal& out, std::string& err);
    bool evalInt(const AST::ExprAST* e, Utilities::Int128& value);
    bool foldInt(const AST::ExprAST* e, Types::TypeRef t, std::uint64_t off,
                 FoldedGlobal& out);

    const Sema::SemaResult& sema_;
    const InstructionSelector& isel_;
    struct Known {
        Types::TypeRef type = nullptr;
        FoldedGlobal value;
    };
    std::unordered_map<std::string, Known> known_;
};

// The error for a global whose initializer did not fold (`why` from fold).
std::string globalInitError(const AST::VariableDeclarationExpr& decl, const std::string& why);

}  // namespace Backend
