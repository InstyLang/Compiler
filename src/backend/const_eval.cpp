#include <backend/const_eval.hpp>

#include <fstream>
#include <iterator>
#include <string>

#include <utilities/int128.hpp>

namespace Backend {

SizeAlign scalarSizeAlign(Types::TypeRef t) {
    if (!t) return {8, 8};
    switch (t->kind) {
        case Types::Kind::Int:
        case Types::Kind::Float:
        // A C-style enum carries its declared underlying width (registered by
        // TypeContext::registerEnumUnderlying), so it sizes like the integer it is
        // rather than falling through to the 8-byte default below.
        case Types::Kind::Enum: {
            unsigned bytes = t->bitWidth > 0 ? static_cast<unsigned>(t->bitWidth) / 8 : 8;
            if (bytes == 0) bytes = 1;
            return {bytes, bytes};
        }
        case Types::Kind::Bool:
            return {1, 1};
        case Types::Kind::Pointer:
        case Types::Kind::Text:
            return {8, 8};
        case Types::Kind::Slice:
            return {16, 8};
        case Types::Kind::Any:
            return {24, 8};
        case Types::Kind::Object:
            return {8, 8};
        case Types::Kind::Closure:
            return {8, 8};
        case Types::Kind::Array: {
            SizeAlign el = scalarSizeAlign(t->element);
            std::uint64_t n =
                t->arrayLength > 0 ? static_cast<std::uint64_t>(t->arrayLength) : 0;
            return {el.size * n, el.align};
        }
        default:
            return {8, 8};
    }
}

bool evalConstInt(const AST::ExprAST* e, Utilities::Int128& out) {
    return evalConstInt(e, out, ConstLeafResolver{});
}

bool evalConstInt(const AST::ExprAST* e, Utilities::Int128& out,
                  const ConstLeafResolver& resolve) {
    if (!e) return false;
    switch (e->nodeType()) {
        case AST::NodeType::IntegerLiteral:
            out = static_cast<const AST::IntegerLiteral*>(e)->value;
            return true;
        case AST::NodeType::BoolLiteral:
            out = static_cast<const AST::BoolLiteral*>(e)->value ? 1 : 0;
            return true;
        case AST::NodeType::UnaryExpr: {
            const auto* u = static_cast<const AST::UnaryExpr*>(e);
            Utilities::Int128 v{};
            if (!evalConstInt(u->operand.get(), v, resolve)) return false;
            if (u->op == "-") { out = -v; return true; }
            if (u->op == "+") { out = v; return true; }
            if (u->op == "!") { out = (v == 0) ? 1 : 0; return true; }
            if (u->op == "~") { out = ~v; return true; }
            return false;
        }
        case AST::NodeType::BinaryOperation: {
            const auto* b = static_cast<const AST::BinaryOperationExpr*>(e);
            Utilities::Int128 l{}, r{};
            if (!evalConstInt(b->lhs.get(), l, resolve)) return false;
            if (!evalConstInt(b->rhs.get(), r, resolve)) return false;
            const std::string& op = b->op;
            // The wrapping forms fold the same: the value is truncated to the
            // global's width when it is written.
            if (op == "+" || op == "+%") { out = l + r; return true; }
            if (op == "-" || op == "-%") { out = l - r; return true; }
            if (op == "*" || op == "*%") { out = l * r; return true; }
            // Divide/modulo in 64 bits: constant initializers never need more
            // than 64-bit precision here. A divisor whose low word is zero is
            // reported as non-constant rather than dividing by zero.
            if (op == "/") {
                const std::int64_t rn = static_cast<std::int64_t>(r);
                if (r == 0 || rn == 0) return false;
                out = static_cast<std::int64_t>(l) / rn;
                return true;
            }
            if (op == "%") {
                const std::int64_t rn = static_cast<std::int64_t>(r);
                if (r == 0 || rn == 0) return false;
                out = static_cast<std::int64_t>(l) % rn;
                return true;
            }
            if (op == "&") { out = l & r; return true; }
            if (op == "|") { out = l | r; return true; }
            if (op == "^") { out = l ^ r; return true; }
            return false;
        }
        case AST::NodeType::ShiftOperation: {
            const auto* s = static_cast<const AST::ShiftOperationExpr*>(e);
            Utilities::Int128 l{}, r{};
            if (!evalConstInt(s->lhs.get(), l, resolve)) return false;
            if (!evalConstInt(s->rhs.get(), r, resolve)) return false;
            if (r < 0 || r >= 128) return false;
            if (s->op == "<<") { out = l << static_cast<unsigned>(r.low64()); return true; }
            if (s->op == ">>") { out = l >> static_cast<unsigned>(r.low64()); return true; }
            return false;
        }
        case AST::NodeType::CastExpr: {
            // The value is written at the global's width, which truncates it.
            const auto* c = static_cast<const AST::CastExpr*>(e);
            return evalConstInt(c->expression.get(), out, resolve);
        }
        default:
            return resolve ? resolve(e, out) : false;
    }
}

namespace {
bool readWholeFile(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

}  // namespace

bool evalStaticInit(const AST::ExprAST* e, Types::TypeRef type, StaticInit& out,
                    std::string& err) {
    if (!e || !type) return false;
    if (type->kind == Types::Kind::Float) {
        if (e->nodeType() == AST::NodeType::FloatLiteral) {
            out.isFloat = true;
            out.floatValue = static_cast<const AST::FloatLiteral*>(e)->value;
            return true;
        }
        if (e->nodeType() == AST::NodeType::UnaryExpr) {
            const auto* u = static_cast<const AST::UnaryExpr*>(e);
            StaticInit inner;
            if ((u->op == "-" || u->op == "+") &&
                evalStaticInit(u->operand.get(), type, inner, err) && inner.isFloat) {
                out.isFloat = true;
                out.floatValue = u->op == "-" ? -inner.floatValue : inner.floatValue;
                return true;
            }
        }
        Utilities::Int128 iv{};
        if (evalConstInt(e, iv)) {
            out.isFloat = true;
            out.floatValue = static_cast<double>(static_cast<std::int64_t>(iv));
            return true;
        }
        return false;
    }
    const bool wantText = type->kind == Types::Kind::Text;
    const bool wantSlice = type->kind == Types::Kind::Slice;
    if (!wantText && !wantSlice) return false;
    if (e->nodeType() == AST::NodeType::StringLiteral) {
        const auto* lit = static_cast<const AST::StringLiteral*>(e);
        if (lit->hasInterpolation) return false;
        out.hasBlob = true;
        out.blob = lit->value;
        out.nulTerminated = !lit->isByte;
        out.isSlice = wantSlice;
        return true;
    }
    if (e->nodeType() == AST::NodeType::BuiltinCall) {
        const auto* call = static_cast<const AST::BuiltinCallExpr*>(e);
        if (call->name != "embedFile" && call->name != "embedBytes") return false;
        auto path = call->arguments.empty() ? nullptr
            : AST::ast_cast<AST::StringLiteral>(call->arguments[0]);
        if (!path) return false;
        if (!readWholeFile(call->embedFileFor(path->value), out.blob)) {
            err = "backend: @" + call->name + " could not open '" + call->embedFileFor(path->value) + "'";
            return false;
        }
        out.hasBlob = true;
        out.nulTerminated = call->name == "embedFile";
        out.isSlice = wantSlice;
        return true;
    }
    return false;
}

}  // namespace Backend
