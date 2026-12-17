// Null safety: `T?` types, `null`, `x!!`, `x?.rest`, `x ?: y` and smart casts.
//
// `T?` is a struct `{ T __val; bool __has }` (TypeContext::optionalType, its
// StructInfo made here), so values of it are laid out, copied, passed and
// returned like any struct; isel destroys `__val` only when `__has` is set.
// Programs never name the two fields: the checker reaches them through
// MemberAccessExpr nodes it makes itself (`optionalPart`).

#include <sema/checker.hpp>

namespace Sema {

Types::TypeRef Checker::optionalOf(Types::TypeRef t, const AST::ExprAST* at) {
    if (!t || t->isError()) return types_.errorType();
    if (t->isVoid() || Types::TypeContext::isOptional(t) || isNullType(t)) {
        emit("E2032", "'" + types_.toString(t) + "?' is not a type", at,
             t->isVoid() ? "void has no value to be optional"
                         : "an optional of an optional is the optional itself");
        return types_.errorType();
    }
    const std::string name = mangleGenericInstance("__opt", {types_.toString(t)});
    Types::TypeRef opt = types_.optionalType(t, name);
    types_.registerNamed(name, Types::Kind::Struct);
    for (const auto& s : result_.structs) {
        if (s.name == name) return opt;
    }
    StructInfo si;
    si.name = name;
    si.fields.emplace_back("__val", t);
    si.fields.emplace_back("__has", types_.boolType());
    result_.structs.push_back(std::move(si));
    return opt;
}

Types::TypeRef Checker::nullType() {
    return types_.namedType(Types::Kind::Struct, "__null");
}

bool Checker::isNullType(Types::TypeRef t) {
    return t && t->kind == Types::Kind::Struct && !t->element && t->name == "__null";
}

bool Checker::isNullLiteral(const AST::NodePtr& n) {
    return n && n->nodeType() == AST::NodeType::IdentifierExpr &&
           static_cast<const AST::IdentifierExpr&>(*n).name == "null" &&
           !lookupLocal("null");
}

std::shared_ptr<AST::MemberAccessExpr> Checker::optionalPartOf(const AST::NodePtr& subject,
                                                               int part) {
    auto prop = std::make_shared<AST::IdentifierExpr>();
    prop->name = part == 3 ? "__has" : "__val";
    if (subject) prop->range = subject->range;
    auto m = std::make_shared<AST::MemberAccessExpr>();
    m->object = subject;
    m->property = prop;
    m->optionalPart = part;
    if (subject) m->range = subject->range;
    return m;
}

// `x == null` / `x != null` on an optional: `!x.__has` / `x.__has`.
bool Checker::rewriteNullCompare(AST::NodePtr& slot) {
    auto* eq = static_cast<AST::EqualityCheckExpr*>(slot.get());
    if (eq->op != "==" && eq->op != "!=") return false;
    const bool leftNull = isNullLiteral(eq->left);
    const bool rightNull = isNullLiteral(eq->right);
    if (!leftNull && !rightNull) {
        // `x == v` with x a T? and v a T: `x?.(__it == v) ?: false`
        // (`!=`: `?: true`). Two optionals compare the same way, payloads
        // equal or both null.
        Types::TypeRef lt = checkExpr(eq->left);
        Types::TypeRef rt = checkExpr(eq->right);
        const bool lo = Types::TypeContext::isOptional(lt);
        const bool ro = Types::TypeContext::isOptional(rt);
        if (lo == ro || !lt || !rt || lt->isError() || rt->isError()) {
            if (lo && ro) {
                emit("E2006", "two optionals cannot be compared with '" + eq->op + "'", eq,
                     "compare their values: `a != null && b != null && a!! == b!!`");
            }
            return false;
        }
        AST::NodePtr opt = lo ? eq->left : eq->right;
        AST::NodePtr val = lo ? eq->right : eq->left;
        auto it = std::make_shared<AST::IdentifierExpr>();
        it->name = "__it";
        it->range = opt->range;
        auto inner = std::make_shared<AST::EqualityCheckExpr>();
        inner->op = eq->op;
        inner->left = lo ? AST::NodePtr(it) : val;
        inner->right = lo ? val : AST::NodePtr(it);
        inner->range = eq->range;
        auto safe = std::make_shared<AST::OptionalExpr>();
        safe->op = "?.";
        safe->subject = opt;
        safe->binder = "__it";
        safe->body = inner;
        safe->range = eq->range;
        auto fallback = std::make_shared<AST::BoolLiteral>();
        fallback->value = eq->op == "!=";
        fallback->range = eq->range;
        auto elvis = std::make_shared<AST::OptionalExpr>();
        elvis->op = "?:";
        elvis->subject = safe;
        elvis->body = fallback;
        elvis->range = eq->range;
        replaceNode(slot, elvis);
        return true;
    }
    if (leftNull && rightNull) {
        auto lit = std::make_shared<AST::BoolLiteral>();
        lit->value = eq->op == "==";
        lit->range = eq->range;
        replaceNode(slot, lit);
        return true;
    }
    AST::NodePtr other = leftNull ? eq->right : eq->left;
    Types::TypeRef ot = checkExpr(other);
    if (ot && ot->isError()) {
        auto lit = std::make_shared<AST::BoolLiteral>();
        lit->range = eq->range;
        replaceNode(slot, lit);
        return true;
    }
    if (!Types::TypeContext::isOptional(ot)) {
        emit("E2031", "only an optional (T?) can be compared with null; this is " +
                          types_.toString(ot),
             other.get(), "a value of a non-optional type is never null");
        auto lit = std::make_shared<AST::BoolLiteral>();
        lit->range = eq->range;
        replaceNode(slot, lit);
        return true;
    }
    AST::NodePtr has = optionalPartOf(other, 3);
    has->range = eq->range;
    if (eq->op == "==") {
        auto un = std::make_shared<AST::UnaryExpr>();
        un->op = "!";
        un->operand = has;
        un->range = eq->range;
        has = un;
    }
    replaceNode(slot, has);
    return true;
}

// Names of optional locals that `cond` proves non-null when it is `whenTrue`.
void Checker::collectNonNull(const AST::NodePtr& cond, bool whenTrue,
                             std::set<std::string>& out) {
    if (!cond) return;
    switch (cond->nodeType()) {
        case AST::NodeType::EqualityCheck: {
            const auto& eq = static_cast<const AST::EqualityCheckExpr&>(*cond);
            if (eq.op != (whenTrue ? "!=" : "==")) return;
            const AST::NodePtr* other = nullptr;
            if (isNullLiteral(eq.right)) other = &eq.left;
            else if (isNullLiteral(eq.left)) other = &eq.right;
            if (!other || !*other || (*other)->nodeType() != AST::NodeType::IdentifierExpr) return;
            const std::string& name = static_cast<const AST::IdentifierExpr&>(**other).name;
            if (Types::TypeContext::isOptional(lookupLocal(name))) out.insert(name);
            return;
        }
        case AST::NodeType::LogicalOperation: {
            const auto& lo = static_cast<const AST::LogicalOperationExpr&>(*cond);
            if (lo.op == (whenTrue ? "&&" : "||")) {
                collectNonNull(lo.left, whenTrue, out);
                collectNonNull(lo.right, whenTrue, out);
            }
            return;
        }
        case AST::NodeType::UnaryExpr: {
            const auto& un = static_cast<const AST::UnaryExpr&>(*cond);
            if (un.op == "!") collectNonNull(un.operand, !whenTrue, out);
            return;
        }
        default:
            return;
    }
}

bool Checker::isSmartCast(const std::string& name) const {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
        if (it->nonNull.count(name)) return true;
        if (it->vars.count(name)) return false;
    }
    return false;
}

void Checker::dropSmartCast(const std::string& name) {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
        it->nonNull.erase(name);
        if (it->vars.count(name)) return;
    }
}

// Whether running `body` never reaches its end: it ends in return, break or
// skip, or in an if whose branches all do.
bool Checker::blockLeaves(const AST::NodeList& body) {
    if (body.empty() || !body.back()) return false;
    switch (body.back()->nodeType()) {
        case AST::NodeType::ReturnStatement:
        case AST::NodeType::BreakStatement:
        case AST::NodeType::SkipStatement:
            return true;
        case AST::NodeType::IfStatement: {
            const auto& is = static_cast<const AST::IfStatement&>(*body.back());
            return blockLeaves(is.consequent) && blockLeaves(is.alternate);
        }
        case AST::NodeType::UnsafeBlock:
            return blockLeaves(static_cast<const AST::UnsafeBlock&>(*body.back()).body);
        default:
            return false;
    }
}

Types::TypeRef Checker::checkOptional(AST::NodePtr& slot) {
    auto* oe = static_cast<AST::OptionalExpr*>(slot.get());
    Types::TypeRef st = oe->subject ? checkExpr(oe->subject) : types_.errorType();
    // A smart-cast local is still an optional to these operators.
    if (oe->subject && oe->subject->nodeType() == AST::NodeType::MemberAccess &&
        static_cast<AST::MemberAccessExpr&>(*oe->subject).optionalPart == 1) {
        oe->subject = static_cast<AST::MemberAccessExpr&>(*oe->subject).object;
        auto known = result_.exprTypes.find(oe->subject.get());
        st = known != result_.exprTypes.end() ? known->second : types_.errorType();
    }
    const bool leaves = oe->body && (oe->body->nodeType() == AST::NodeType::ReturnStatement ||
                                     oe->body->nodeType() == AST::NodeType::BreakStatement ||
                                     oe->body->nodeType() == AST::NodeType::SkipStatement);
    if (st && !st->isError() && !Types::TypeContext::isOptional(st)) {
        emit("E2031", "'" + oe->op + "' needs an optional (T?); this is " + types_.toString(st),
             oe->subject.get(),
             oe->op == "!!" ? "it is never null: use the value directly"
             : oe->op == "?." ? "it is never null: use '.'"
                              : "it is never null: the fallback is never used");
        st = types_.errorType();
    }
    if (!st || st->isError()) {
        if (oe->body && oe->op == "?:") {
            if (leaves) checkStatement(oe->body); else checkExpr(oe->body);
        }
        return record(oe, types_.errorType());
    }
    Types::TypeRef payload = st->element;

    if (oe->op == "!!") {
        auto access = optionalPartOf(oe->subject, 2);
        access->range = oe->range;
        replaceNode(slot, access);
        return record(access.get(), payload);
    }

    if (oe->op == "?.") {
        if (oe->binder.empty()) oe->binder = "__it";
        pushScope();
        scopes_.back().vars[oe->binder] = payload;
        Types::TypeRef bt = oe->body ? checkExpr(oe->body) : types_.errorType();
        popScope();
        if (!bt || bt->isError()) return record(oe, types_.errorType());
        if (bt->isVoid()) return record(oe, types_.voidType());
        if (Types::TypeContext::isOptional(bt)) return record(oe, bt);
        rejectImplicitCopy(oe->body, bt);
        oe->wrapBody = true;
        return record(oe, optionalOf(bt, oe));
    }

    // "?:"
    oe->binder = "__it";
    if (leaves) {
        checkStatement(oe->body);
    } else if (oe->body) {
        Types::TypeRef ft = checkExpr(oe->body);
        ft = coerceToClosure(oe->body, payload, ft);
        if (ft && !ft->isError() && !isAssignable(payload, ft, oe->body)) {
            emit("E2005", "the fallback of '?:' must be a " + types_.toString(payload) +
                              ", not " + types_.toString(ft),
                 oe->body.get(), "`x ?: y` is x's value when x is not null, else y");
        }
        rejectImplicitCopy(oe->body, ft);
    }
    if (isOwningType(payload)) {
        if (isLValue(oe->subject)) {
            emit("E2024", "cannot copy the value out of an optional: " +
                              types_.toString(payload) +
                              " owns resources, and a bitwise copy would free them twice",
                 oe->subject.get(), "use `x?.clone() ?: ...`, or `x!!.clone()`");
        } else {
            oe->moveOut = true;
        }
    }
    return record(oe, payload);
}

}  // namespace Sema
