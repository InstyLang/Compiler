#include <backend/global_init.hpp>

#include <cstring>

#include <backend/const_eval.hpp>
#include <backend/isel.hpp>
#include <sema/checker.hpp>
#include <utilities/int128.hpp>

namespace Backend {

namespace {

bool isIntLike(Types::TypeRef t) {
    return t && (t->kind == Types::Kind::Int || t->kind == Types::Kind::Bool ||
                 t->kind == Types::Kind::Pointer || t->kind == Types::Kind::Enum);
}

std::string describe(const AST::ExprAST* e) {
    if (!e) return "nothing";
    switch (e->nodeType()) {
        case AST::NodeType::FunctionCall: return "a function call";
        case AST::NodeType::NewExpression: return "a 'new'";
        case AST::NodeType::StringLiteral: return "an interpolated string";
        case AST::NodeType::IdentifierExpr:
            return "'" + static_cast<const AST::IdentifierExpr*>(e)->name +
                   "', which is not a constant known before it";
        default: return "an expression that is not a constant";
    }
}

}  // namespace

bool GlobalFolder::evalInt(const AST::ExprAST* e, Utilities::Int128& value) {
    // Names: an enum variant (bare, or `Enum.Variant`) or an earlier global
    // that folded to an integer.
    ConstLeafResolver resolve = [this](const AST::ExprAST* leaf, Utilities::Int128& v) {
        auto variant = [this](const std::string* enumName, const std::string& name,
                              Utilities::Int128& v) {
            for (const auto& en : sema_.enums) {
                if (enumName && en.name != *enumName) continue;
                auto it = en.variants.find(name);
                if (it != en.variants.end()) {
                    v = static_cast<std::int64_t>(it->second);
                    return true;
                }
            }
            return false;
        };
        if (leaf->nodeType() == AST::NodeType::IdentifierExpr) {
            const std::string& name = static_cast<const AST::IdentifierExpr*>(leaf)->name;
            auto k = known_.find(name);
            if (k != known_.end() && isIntLike(k->second.type) &&
                k->second.value.blobs.empty()) {
                const auto& b = k->second.value.bytes;
                std::uint64_t raw = 0;
                std::memcpy(&raw, b.data(), b.size() < 8 ? b.size() : 8);
                // Sign-extend a signed integer narrower than 64 bits.
                const Types::TypeRef kt = k->second.type;
                const std::size_t n = b.size() < 8 ? b.size() : 8;
                if (kt->kind == Types::Kind::Int && kt->isSigned && n < 8 && n > 0 &&
                    (raw >> (8 * n - 1)) & 1) {
                    raw |= ~std::uint64_t{0} << (8 * n);
                }
                v = static_cast<std::int64_t>(raw);
                return true;
            }
            return variant(nullptr, name, v);
        }
        if (leaf->nodeType() == AST::NodeType::MemberAccess) {
            const auto* m = static_cast<const AST::MemberAccessExpr*>(leaf);
            auto obj = AST::ast_cast<AST::IdentifierExpr>(m->object);
            auto prop = AST::ast_cast<AST::IdentifierExpr>(m->property);
            if (obj && prop && !m->computed) return variant(&obj->name, prop->name, v);
        }
        return false;
    };
    return evalConstInt(e, value, resolve);
}

bool GlobalFolder::foldInt(const AST::ExprAST* e, Types::TypeRef t, std::uint64_t off,
                           FoldedGlobal& out) {
    Utilities::Int128 value{};
    if (!evalInt(e, value)) return false;
    const unsigned size = isel_.sizeOf(t) ? isel_.sizeOf(t) : 8;
    const Utilities::UInt128 raw(value);
    for (unsigned b = 0; b < size && b < 16; ++b) {
        out.bytes[off + b] = static_cast<std::uint8_t>((raw >> (8 * b)).low64() & 0xFF);
    }
    return true;
}

bool GlobalFolder::foldInto(const AST::ExprAST* e, Types::TypeRef t, std::uint64_t off,
                            FoldedGlobal& out, std::string& err) {
    if (!e || !t) return false;

    if (isIntLike(t)) {
        if (foldInt(e, t, off, out)) return true;
        err = describe(e);
        return false;
    }

    if (t->kind == Types::Kind::Float || t->kind == Types::Kind::Text ||
        t->kind == Types::Kind::Slice) {
        StaticInit st;
        if (!evalStaticInit(e, t, st, err)) {
            if (!err.empty()) return false;
            // A float from an integer expression that names constants.
            Utilities::Int128 iv{};
            if (t->kind != Types::Kind::Float || !evalInt(e, iv)) {
                err = describe(e);
                return false;
            }
            st.isFloat = true;
            st.floatValue = static_cast<double>(static_cast<std::int64_t>(iv));
        }
        if (st.isFloat) {
            if (isel_.sizeOf(t) == 4) {
                const float f = static_cast<float>(st.floatValue);
                std::memcpy(&out.bytes[off], &f, 4);
            } else {
                std::memcpy(&out.bytes[off], &st.floatValue, 8);
            }
            return true;
        }
        std::string blob = st.blob;
        if (st.nulTerminated) blob.push_back('\0');
        out.blobs.push_back({off, std::move(blob)});
        if (st.isSlice) {
            const std::uint64_t len = st.blob.size();
            std::memcpy(&out.bytes[off + 8], &len, 8);
        }
        return true;
    }

    if (t->kind == Types::Kind::Struct || t->kind == Types::Kind::Class) {
        if (e->nodeType() != AST::NodeType::StructInstantiation) {
            err = describe(e);
            return false;
        }
        const auto* lit = static_cast<const AST::StructInstantiation*>(e);
        for (const auto& fv : lit->fieldValues) {
            std::int64_t fieldOff = 0;
            Types::TypeRef fieldTy = nullptr;
            if (!isel_.fieldOffset(t, fv.name, fieldOff, fieldTy)) {
                err = "field '" + fv.name + "'";
                return false;
            }
            if (!foldInto(fv.value.get(), fieldTy, off + static_cast<std::uint64_t>(fieldOff),
                          out, err)) {
                err = "field '" + fv.name + "': " + err;
                return false;
            }
        }
        return true;
    }

    if (t->kind == Types::Kind::Array) {
        if (e->nodeType() != AST::NodeType::ArrayLiteral) {
            err = describe(e);
            return false;
        }
        const auto* lit = static_cast<const AST::ArrayLiteral*>(e);
        const std::uint64_t stride = isel_.sizeOf(t->element);
        if (t->arrayLength > 0 &&
            lit->elements.size() > static_cast<std::uint64_t>(t->arrayLength)) {
            err = "more elements than the array holds";
            return false;
        }
        for (std::size_t i = 0; i < lit->elements.size(); ++i) {
            if (!foldInto(lit->elements[i].get(), t->element, off + i * stride, out, err)) {
                err = "element " + std::to_string(i) + ": " + err;
                return false;
            }
        }
        return true;
    }

    err = describe(e);
    return false;
}

bool GlobalFolder::fold(const AST::ExprAST* init, Types::TypeRef type, std::uint64_t size,
                        FoldedGlobal& out, std::string& err) {
    out.bytes.assign(static_cast<std::size_t>(size < 16 ? 16 : size), 0);
    out.blobs.clear();
    const bool ok = foldInto(init, type, 0, out, err);
    out.bytes.resize(static_cast<std::size_t>(size));
    return ok;
}

void GlobalFolder::remember(const std::string& name, Types::TypeRef type,
                            const FoldedGlobal& g) {
    known_[name] = Known{type, g};
}

std::string globalInitError(const AST::VariableDeclarationExpr& decl, const std::string& why) {
    return "E2035: line " + std::to_string(decl.range.startLine) + ":" +
           std::to_string(decl.range.startColumn) + ": the module-level '" +
           decl.identifier + "' must start with a value known when the program is built, "
           "but its initializer has " + why +
           " (nothing runs before main: set it there instead)";
}

}  // namespace Backend
