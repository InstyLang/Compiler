#include <sema/checker.hpp>

#include <algorithm>
#include <functional>
#include <iostream>
#include <cctype>
#include <memory>
#include <set>

#include <extra/ast_clone.hpp>
#include <extra/builtins.hpp>
#include <utilities/int128.hpp>


namespace Sema {

std::string Checker::resolveModuleQualifier(const std::string& qualifier) const {
    auto it = importAliases_.find(qualifier);
    if (it == importAliases_.end()) return qualifier;
    const std::string& path = it->second;
    const auto last = path.rfind("::");
    return last == std::string::npos ? path : path.substr(last + 2);
}

static bool isScopePath(const AST::ExprAST* node) {
    if (!node) return false;
    if (node->nodeType() == AST::NodeType::IdentifierExpr) return true;
    if (node->nodeType() == AST::NodeType::MemberAccess) {
        auto* m = static_cast<const AST::MemberAccessExpr*>(node);
        return m->isScope && !m->computed && m->object &&
               isScopePath(m->object.get());
    }
    return false;
}


void Checker::pushScope() { scopes_.emplace_back(); }

void Checker::popScope() {
    if (scopes_.empty()) return;
    // Undo this scope's local `type` aliases, newest first.
    auto& undo = scopes_.back().shadowedAliases;
    for (auto it = undo.rbegin(); it != undo.rend(); ++it) {
        if (it->second) {
            typeAliases_[it->first] = *it->second;
        } else {
            typeAliases_.erase(it->first);
        }
    }
    scopes_.pop_back();
}

bool Checker::declareLocal(const std::string& name, Types::TypeRef type,
                           const AST::ExprAST* at) {
    if (scopes_.empty()) pushScope();
    if (at) checkName(name, "the name", at);
    auto& cur = scopes_.back().vars;
    if (cur.find(name) != cur.end()) {
        emit("E2003", "duplicate declaration of '" + name + "'", at,
             "a binding with this name already exists in this scope");
        return false;
    }
    cur[name] = type ? type : types_.errorType();
    // A later local of the same name is an ordinary (owned) variable.
    borrowedParams_.erase(name);
    return true;
}

void Checker::rejectArrayByValue(Types::TypeRef type, const std::string& what,
                                 const AST::ExprAST* at) {
    // Neither backend passes or returns a fixed array by value; a slice does
    // the job (an array converts to one) without copying.
    if (!type || type->kind != Types::Kind::Array) return;
    const std::string elem = type->element ? types_.toString(type->element) : "T";
    emit("E2026", what + " is a fixed array (" + types_.toString(type) +
                      "), which cannot be passed or returned by value",
         at, "use a slice `" + elem + "[]` (an array converts to it) or a pointer `" +
                 elem + "*`");
}

bool Checker::declareParam(const std::string& name, Types::TypeRef type,
                           const AST::ExprAST* at) {
    rejectArrayByValue(type, "parameter '" + name + "'", at);
    if (!declareLocal(name, type, at)) return false;
    // A by-value class parameter is a read-only view of the caller's object:
    // the backend passes the object itself, not a copy. So is a struct, tuple
    // or array that holds an owning class.
    if (type && (type->kind == Types::Kind::Class || isOwningType(type))) {
        borrowedParams_.insert(name);
    }
    return true;
}

const AST::IdentifierExpr* Checker::borrowedWriteRoot(const AST::NodePtr& target) const {
    // Walks `b.field.inner` / `b.arr[i]` back to its root. A step through a
    // pointer, slice or text writes into the pointee, not into the parameter's
    // own storage, and is allowed.
    const AST::ExprAST* cur = target.get();
    while (cur && cur->nodeType() == AST::NodeType::MemberAccess) {
        const auto* m = static_cast<const AST::MemberAccessExpr*>(cur);
        if (!m->object) return nullptr;
        auto it = result_.exprTypes.find(m->object.get());
        if (it != result_.exprTypes.end() && it->second &&
            (it->second->kind == Types::Kind::Pointer ||
             it->second->kind == Types::Kind::Slice ||
             it->second->kind == Types::Kind::Text)) {
            return nullptr;
        }
        cur = m->object.get();
    }
    if (cur && cur->nodeType() == AST::NodeType::IdentifierExpr) {
        const auto* id = static_cast<const AST::IdentifierExpr*>(cur);
        if (borrowedParams_.count(id->name)) return id;
    }
    return nullptr;
}

// Whether a value of t may move to another thread. Plain values, function
// pointers and owning classes (which own what their pointers reach) may;
// pointers, text, slices and closures (they borrow) may not, nor a class
// marked [send(off)] (Shared), nor anything holding one.
bool Checker::isSendType(Types::TypeRef t, std::string& why, int depth) const {
    if (!t || t->isError() || depth > 32) return true;
    switch (t->kind) {
        case Types::Kind::Pointer:
        case Types::Kind::Text:
        case Types::Kind::Slice:
        case Types::Kind::Closure:
            why = types_.toString(t) + " borrows memory another thread could change";
            return false;
        case Types::Kind::Tuple:
            for (const auto& p : t->params) {
                if (!isSendType(p, why, depth + 1)) return false;
            }
            return true;
        case Types::Kind::Array:
            return isSendType(t->element, why, depth + 1);
        case Types::Kind::Struct:
            for (const auto& si : result_.structs) {
                if (si.name != t->name) continue;
                for (const auto& f : si.fields) {
                    if (!isSendType(f.second, why, depth + 1)) return false;
                }
            }
            return true;
        case Types::Kind::Class:
            for (const auto& ci : result_.classes) {
                if (ci.name != t->name) continue;
                if (ci.sendSet) {
                    if (!ci.send) why = types_.toString(t) + " is not thread-safe";
                    return ci.send;
                }
                const bool owns = isOwningType(t);
                for (const auto& f : ci.fields) {
                    // An owning class's own pointers are its, not shared.
                    if (owns && f.second && (f.second->kind == Types::Kind::Pointer ||
                                             f.second->kind == Types::Kind::Text ||
                                             f.second->kind == Types::Kind::Slice)) {
                        continue;
                    }
                    if (!isSendType(f.second, why, depth + 1)) return false;
                }
            }
            return true;
        default:
            return true;
    }
}

bool Checker::isOwningType(Types::TypeRef t, int depth) const {
    if (!t || depth > 32) return false;
    // A struct, tuple or fixed array owns resources when something it holds by
    // value does.
    if (t->kind == Types::Kind::Struct) {
        for (const auto& si : result_.structs) {
            if (si.name != t->name) continue;
            for (const auto& f : si.fields) {
                if (isOwningType(f.second, depth + 1)) return true;
            }
            return false;
        }
        return false;
    }
    if (t->kind == Types::Kind::Tuple) {
        for (const auto& p : t->params) {
            if (isOwningType(p, depth + 1)) return true;
        }
        return false;
    }
    if (t->kind == Types::Kind::Array) return isOwningType(t->element, depth + 1);
    if (t->kind != Types::Kind::Class) return false;
    for (const auto& ci : result_.classes) {
        if (ci.name != t->name) continue;
        if (!ci.destructorMangled.empty()) return true;
        for (const auto& f : ci.fields) {
            if (isOwningType(f.second, depth + 1)) return true;
        }
        return false;
    }
    return false;
}

bool Checker::rejectImplicitCopy(const AST::NodePtr& value, Types::TypeRef t) {
    // Only a read out of existing storage is a copy. A constructor call, a
    // by-value return or an operator result is a fresh object that is moved
    // into place.
    if (!value || !isLValue(value) || !isOwningType(t)) return false;
    if (!instantiationContext_.empty() &&
        !copyReportedContexts_.insert(instantiationContext_).second) {
        return true;  // one report per instantiation is enough
    }
    std::string what = "the value";
    if (value->nodeType() == AST::NodeType::IdentifierExpr) {
        what = "'" + static_cast<const AST::IdentifierExpr*>(value.get())->name + "'";
    } else if (value->nodeType() == AST::NodeType::MemberAccess) {
        const auto* m = static_cast<const AST::MemberAccessExpr*>(value.get());
        if (m->computed) {
            what = "an element";
        } else if (m->property && m->property->nodeType() == AST::NodeType::IdentifierExpr) {
            what = "field '" + static_cast<const AST::IdentifierExpr*>(m->property.get())->name + "'";
        }
    } else if (value->nodeType() == AST::NodeType::DereferenceExpr) {
        what = "the pointee";
    }
    const std::string cls = types_.toString(t);
    const bool isClass = t->kind == Types::Kind::Class;
    std::string msg = "cannot copy " + what + ": " +
                      (isClass ? "class " + cls + " owns resources"
                               : cls + " holds a class that owns resources") +
                      ", and a bitwise copy would free them twice";
    if (!instantiationContext_.empty()) {
        msg += " (in " + instantiationContext_ + ")";
    }
    emit("E2024", msg, instantiationSite_ ? instantiationSite_ : value.get(),
         isClass ? "use `.clone()` for an independent copy (declare `fun clone() -> " + cls +
                       "` if the class has none), or take a pointer with `&`"
                 : "use `@clone(...)` for an independent copy (it clones each field), "
                   "or take a pointer with `&`");
    return true;
}

void Checker::checkCloneSignature(const std::string& className, const AST::Method& m,
                                  Types::TypeRef returnType, const AST::ExprAST* at) {
    if (m.name != "clone" || m.isConstructor || m.isDestructor || m.isOperator) return;
    const bool returnsSelf = returnType && returnType->kind == Types::Kind::Class &&
                             returnType->name == className;
    if (!m.parameters.empty() || !returnsSelf) {
        emit("E1501", "method 'clone' of class '" + className +
                          "' must be declared `fun clone() -> " + className + "`",
             at, "`.clone()` is how owning classes are copied, so it takes no "
                 "parameters and returns a new, independent object");
    }
}

Types::TypeRef Checker::lookupLocal(const std::string& name) {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
        auto found = it->vars.find(name);
        if (found != it->vars.end()) return found->second;
    }
    return nullptr;
}


Types::TypeRef Checker::resolveTypeSpelling(const std::string& spelling,
                                            const AST::ExprAST* at) {
    if (spelling.empty()) {
        return types_.voidType();
    }

    // `inout T` (parameters only): a reference to the caller's T.
    if (spelling.compare(0, 6, "inout ") == 0) {
        Types::TypeRef inner = resolveTypeSpelling(spelling.substr(6), at);
        if (!inner || inner->isError()) return types_.errorType();
        return types_.refType(inner);
    }

    // `T?`: an optional T.
    {
        std::string trimmed = spelling;
        while (!trimmed.empty() && trimmed.back() == ' ') trimmed.pop_back();
        if (!trimmed.empty() && trimmed.back() == '?') {
            trimmed.pop_back();
            Types::TypeRef inner = resolveTypeSpelling(trimmed, at);
            if (!inner || inner->isError()) return types_.errorType();
            return optionalOf(inner, at);
        }
    }

    // Resolve type aliases (e.g. `type num = i64`, `type EventCallback = func<() -> void>`).
    // Also handle qualifiers (e.g. `MyAlias*`, `MyAlias[]`).
    {
        std::string trimmed = spelling;
        while (!trimmed.empty() && trimmed.front() == ' ') trimmed.erase(trimmed.begin());
        while (!trimmed.empty() && trimmed.back() == ' ') trimmed.pop_back();

        bool isVolatile = false;
        const std::string volPrefix = "volatile ";
        if (trimmed.compare(0, volPrefix.size(), volPrefix) == 0) {
            isVolatile = true;
            trimmed = trimmed.substr(volPrefix.size());
            while (!trimmed.empty() && trimmed.front() == ' ') trimmed.erase(trimmed.begin());
        }

        size_t pointerStars = 0;
        while (!trimmed.empty() && trimmed.back() == '*') {
            ++pointerStars;
            trimmed.pop_back();
            while (!trimmed.empty() && trimmed.back() == ' ') trimmed.pop_back();
        }

        std::string arraySuffix;
        if (!trimmed.empty() && trimmed.back() == ']') {
            size_t open = trimmed.rfind('[');
            if (open != std::string::npos) {
                arraySuffix = trimmed.substr(open);
                trimmed = trimmed.substr(0, open);
                while (!trimmed.empty() && trimmed.back() == ' ') trimmed.pop_back();
            }
        }

        auto it = typeAliases_.find(trimmed);
        if (it != typeAliases_.end()) {
            // `type A = A`, `type A = B` + `type B = A`, `type A = A*`: an alias
            // defined in terms of itself has no meaning, and expanding it used
            // to recurse until the compiler's stack overflowed.
            if (std::find(aliasStack_.begin(), aliasStack_.end(), trimmed) != aliasStack_.end()) {
                if (reportedAliasCycles_.insert(trimmed).second) {
                    emit("E2019", "type alias '" + trimmed + "' is defined in terms of itself",
                         at, "an alias must name an existing type; use a struct to build a recursive one");
                }
                return types_.errorType();
            }
            std::string expanded = it->second;
            if (!arraySuffix.empty()) expanded += arraySuffix;
            for (size_t s = 0; s < pointerStars; ++s) expanded += "*";
            if (isVolatile) expanded = "volatile " + expanded;
            aliasStack_.push_back(trimmed);
            Types::TypeRef r = resolveTypeSpelling(expanded, at);
            aliasStack_.pop_back();
            return r;
        }
    }

    // `closure<(A) -> R>`: resolve the signature as a func<...> (aliases and all)
    // and wrap it.
    {
        std::string trimmed = spelling;
        while (!trimmed.empty() && trimmed.front() == ' ') trimmed.erase(trimmed.begin());
        while (!trimmed.empty() && trimmed.back() == ' ') trimmed.pop_back();
        if (trimmed.size() >= 10 && trimmed.compare(0, 8, "closure<") == 0 &&
            trimmed.back() == '>') {
            Types::TypeRef fnType = resolveTypeSpelling("func" + trimmed.substr(7), at);
            if (fnType && fnType->kind == Types::Kind::Function) {
                return types_.closureType(fnType);
            }
            return types_.errorType();
        }
    }

    // If spelling is a func<...> whose params or return type might contain type aliases,
    // decompose and resolve each part through resolveTypeSpelling!
    {
        std::string trimmed = spelling;
        while (!trimmed.empty() && trimmed.front() == ' ') trimmed.erase(trimmed.begin());
        while (!trimmed.empty() && trimmed.back() == ' ') trimmed.pop_back();

        if (trimmed.size() >= 7 && trimmed.compare(0, 5, "func<") == 0 && trimmed.back() == '>') {
            std::string inner = trimmed.substr(5, trimmed.size() - 6);
            while (!inner.empty() && inner.front() == ' ') inner.erase(inner.begin());
            while (!inner.empty() && inner.back() == ' ') inner.pop_back();

            size_t arrowPos = std::string::npos;
            int depth = 0;
            for (size_t i = 0; i + 1 < inner.size(); ++i) {
                if (inner[i] == '<' || inner[i] == '(' || inner[i] == '[') ++depth;
                else if (inner[i] == '>' || inner[i] == ')' || inner[i] == ']') --depth;
                else if (depth == 0 && inner[i] == '-' && inner[i + 1] == '>') {
                    arrowPos = i;
                    break;
                }
            }

            if (arrowPos != std::string::npos) {
                std::string paramsPart = inner.substr(0, arrowPos);
                std::string retPart = inner.substr(arrowPos + 2);
                while (!paramsPart.empty() && paramsPart.front() == ' ') paramsPart.erase(paramsPart.begin());
                while (!paramsPart.empty() && paramsPart.back() == ' ') paramsPart.pop_back();
                while (!retPart.empty() && retPart.front() == ' ') retPart.erase(retPart.begin());
                while (!retPart.empty() && retPart.back() == ' ') retPart.pop_back();

                if (!paramsPart.empty() && paramsPart.front() == '(' && paramsPart.back() == ')') {
                    std::string paramsContent = paramsPart.substr(1, paramsPart.size() - 2);
                    while (!paramsContent.empty() && paramsContent.front() == ' ') paramsContent.erase(paramsContent.begin());
                    while (!paramsContent.empty() && paramsContent.back() == ' ') paramsContent.pop_back();

                    std::vector<Types::TypeRef> paramTypes;
                    if (!paramsContent.empty()) {
                        std::string cur;
                        int pdepth = 0;
                        for (char ch : paramsContent) {
                            if (ch == '<' || ch == '(' || ch == '[') {
                                ++pdepth;
                                cur.push_back(ch);
                            } else if (ch == '>' || ch == ')' || ch == ']') {
                                --pdepth;
                                cur.push_back(ch);
                            } else if (ch == ',' && pdepth == 0) {
                                paramTypes.push_back(resolveTypeSpelling(cur, at));
                                cur.clear();
                            } else {
                                cur.push_back(ch);
                            }
                        }
                        if (!cur.empty()) {
                            paramTypes.push_back(resolveTypeSpelling(cur, at));
                        }
                    }

                    Types::TypeRef returnType = resolveTypeSpelling(retPart, at);
                    return types_.functionType(paramTypes, returnType);
                }
            }
        }
    }

    {
        size_t base = 0;
        while (base < spelling.size() &&
               (std::isalnum(static_cast<unsigned char>(spelling[base])) ||
                spelling[base] == '_' || spelling[base] == '.')) {
            ++base;
        }
        std::string head = spelling.substr(0, base);
        size_t dot = head.rfind('.');
        if (dot != std::string::npos) {
            std::string stripped = head.substr(dot + 1) + spelling.substr(base);
            return resolveTypeSpelling(stripped, at);
        }
    }

    {
        // A pointer, array or slice of a generic class instance
        // (`Vector<P>*`, `Box<T>[]`): resolve the instance, then the suffix on
        // its concrete name. Only a spelling ending in `>` used to be
        // recognized, so these never resolved.
        const size_t angle = spelling.find('<');
        const size_t lastGt = spelling.rfind('>');
        if (angle != std::string::npos && lastGt != std::string::npos &&
            lastGt + 1 < spelling.size()) {
            const std::string tail = spelling.substr(lastGt + 1);
            const bool suffixOnly =
                tail.find_first_not_of("*[] 0123456789") == std::string::npos;
            std::string base = spelling.substr(0, angle);
            while (!base.empty() && base.back() == ' ') base.pop_back();
            while (!base.empty() && base.front() == ' ') base.erase(base.begin());
            if (suffixOnly && genericClassTemplates_.find(base) != genericClassTemplates_.end()) {
                Types::TypeRef inst = resolveTypeSpelling(spelling.substr(0, lastGt + 1), at);
                if (!inst || inst->isError()) return types_.errorType();
                return resolveTypeSpelling(inst->name + tail, at);
            }
        }
    }

    {
        size_t angle = spelling.find('<');
        if (angle != std::string::npos && !spelling.empty() &&
            spelling.back() == '>') {
            std::string base = spelling.substr(0, angle);
            while (!base.empty() && base.back() == ' ') base.pop_back();
            while (!base.empty() && base.front() == ' ') base.erase(base.begin());
            if (genericClassTemplates_.find(base) != genericClassTemplates_.end()) {
                std::string inner =
                    spelling.substr(angle + 1, spelling.size() - angle - 2);
                std::vector<std::string> args;
                int depth = 0;
                std::string cur;
                for (char ch : inner) {
                    if (ch == '<') { ++depth; cur.push_back(ch); }
                    else if (ch == '>') { --depth; cur.push_back(ch); }
                    else if (ch == ',' && depth == 0) {
                        args.push_back(cur);
                        cur.clear();
                    } else {
                        cur.push_back(ch);
                    }
                }
                if (!cur.empty()) args.push_back(cur);
                for (auto& a : args) {
                    while (!a.empty() && a.front() == ' ') a.erase(a.begin());
                    while (!a.empty() && a.back() == ' ') a.pop_back();
                    for (const auto& [g, _] : currentSubst_) {
                        Types::TypeRef gt = currentSubst_[g];
                        if (gt) a = substituteSpelling(a, g, types_.toString(gt));
                    }
                }
                std::string mangled = instantiateGenericClass(base, args, at);
                if (!mangled.empty()) {
                    return types_.namedType(Types::Kind::Class, mangled);
                }
                return types_.errorType();
            }
        }
    }

    // Substitute active generic parameters that appear as the leading token of a
    // compound spelling (e.g. `T[]`, `T*`, `T[][]`) before interning, so a generic
    // body's local/temporary types monomorphize like its params and fields do. A
    // bare `T` is also covered here (and again below as a safety net).
    std::string resolved = spelling;
    if (!currentSubst_.empty()) {
        for (const auto& entry : currentSubst_) {
            if (entry.second) {
                resolved = substituteSpelling(resolved, entry.first,
                                              types_.toString(entry.second));
            }
        }
    }

    Types::TypeRef t = types_.fromString(resolved);
    if (t && t->kind == Types::Kind::Generic && !currentSubst_.empty()) {
        auto it = currentSubst_.find(t->name);
        if (it != currentSubst_.end() && it->second) {
            return it->second;
        }
    }
    if (t && t->isError()) {
        emit("E2001", "unknown type '" + spelling + "'", at,
             "did you forget to declare or import this type?");
        return types_.errorType();
    }
    return t ? t : types_.errorType();
}

std::string Checker::substituteSpelling(const std::string& spelling,
                                        const std::string& paramName,
                                        const std::string& concreteSpelling) {
    // Every whole-word occurrence, not only a leading one: `Vector<T>*`,
    // `(T, i64)`, `T[]`. (Only the leading token used to be replaced, so a
    // generic function taking `Vector<T>*` compared arguments with the literal
    // spelling `Vector<T>*`.)
    if (paramName.empty()) return spelling;
    auto ident = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
    };
    std::string out;
    out.reserve(spelling.size());
    std::size_t i = 0;
    while (i < spelling.size()) {
        if (spelling.compare(i, paramName.size(), paramName) == 0 &&
            (i == 0 || !ident(spelling[i - 1])) &&
            (i + paramName.size() >= spelling.size() || !ident(spelling[i + paramName.size()]))) {
            out += concreteSpelling;
            i += paramName.size();
        } else {
            out += spelling[i++];
        }
    }
    return out;
}


Types::TypeRef Checker::enumUnderlying(Types::TypeRef t) const {
    if (!t || t->kind != Types::Kind::Enum) return t;
    for (const auto& e : result_.enums) {
        if (e.name == t->name && e.underlying) return e.underlying;
    }
    return t;
}

const FunctionInfo* Checker::findFunctionByMangled(const std::string& mangled) const {
    for (const auto& fn : result_.functions) {
        const std::string& symbol = fn.mangledName.empty() ? fn.name : fn.mangledName;
        if (symbol == mangled) {
            return &fn;
        }
    }
    for (const auto& fn : importedStore_) {
        const std::string& symbol = fn.mangledName.empty() ? fn.name : fn.mangledName;
        if (symbol == mangled) {
            return &fn;
        }
    }
    return nullptr;
}

bool Checker::isAssignable(Types::TypeRef target, Types::TypeRef value,
                           const AST::NodePtr& valueNode) {
    if (!target || !value) return true;
    if (target->isError() || value->isError()) return true;
    if (Types::TypeContext::equals(target, value)) return true;

    Types::TypeRef t = enumUnderlying(target);
    Types::TypeRef v = enumUnderlying(value);
    if (t != target || v != value) {
        if (Types::TypeContext::equals(t, v)) return true;
        target = t;
        value = v;
    }

    const bool valueIsLiteral = isIntLiteral(valueNode);
    const bool valueIsFloatLit = isFloatLiteral(valueNode);
    if (target->isInteger() && value->isInteger()) {
        if (valueIsLiteral) {
            Utilities::UInt128 bits = 0;
            bool ok = true;
            if (!foldIntLiteral(valueNode, bits, ok) || !ok) return true;
            const int w = target->bitWidth;
            if (w <= 0 || w > 128) return true;
            const Utilities::Int128 sval(bits);
            if (target->isSigned) {
                if (w == 128) return true;
                const Utilities::Int128 min = -(Utilities::Int128(1) << (w - 1));
                const Utilities::Int128 max = (Utilities::Int128(1) << (w - 1)) - 1;
                return sval >= min && sval <= max;
            }
            if (w == 128) return sval >= 0;
            const Utilities::UInt128 umax =
                (Utilities::UInt128(1) << w) - 1;
            if (sval >= 0) return bits <= umax;
            const Utilities::Int128 umin = -(Utilities::Int128(1) << w);
            return sval >= umin;
        }
        if (target->isSigned == value->isSigned &&
            target->bitWidth >= value->bitWidth) {
            return true;
        }
        return false;
    }
    if (target->isFloat() && value->isInteger() && valueIsLiteral) return true;
    if (target->isFloat() && value->isFloat()) {
        if (valueIsFloatLit) {
            // The literal takes the destination's precision. Left as f64, its
            // 64-bit pattern was stored unconverted into f32/f16 fields, globals
            // and array elements (`p.x = 2.5` read back as 0).
            if (target->bitWidth != value->bitWidth && target->bitWidth != 128 &&
                value->bitWidth != 128) {
                retypeFloatLiteral(valueNode.get(), target);
            }
            return true;
        }
        return target->bitWidth >= value->bitWidth;
    }
    if (target->isPointerLike() && value->isInteger() && valueIsLiteral) {
        Utilities::UInt128 bits = 0;
        bool ok = true;
        if (!foldIntLiteral(valueNode, bits, ok) || !ok) return false;
        return bits == 0;
    }
    // A function type `func<(...) -> Ret>` is assignable from:
    // 1) A pointer-to-function with matching signature (`&fn` produces TypeRef(Pointer, element: Function))
    // 2) A bare function / non-capturing lambda with matching signature
    if (target->kind == Types::Kind::Function) {
        if (value->kind == Types::Kind::Pointer && value->element &&
            value->element->kind == Types::Kind::Function) {
            return Types::TypeContext::equals(target, value->element);
        }
    }
    // Symmetrically, a pointer to function accepts a function value
    if (target->kind == Types::Kind::Pointer && target->element &&
        target->element->kind == Types::Kind::Function) {
        if (value->kind == Types::Kind::Function) {
            return Types::TypeContext::equals(target->element, value);
        }
    }
    // Tuple assignability (element-wise)
    if (target->kind == Types::Kind::Tuple && value->kind == Types::Kind::Tuple) {
        if (target->params.size() != value->params.size()) return false;
        const AST::TupleLiteral* tl = (valueNode && valueNode->nodeType() == AST::NodeType::TupleLiteral)
                                          ? static_cast<const AST::TupleLiteral*>(valueNode.get())
                                          : nullptr;
        for (size_t i = 0; i < target->params.size(); ++i) {
            AST::NodePtr elemNode = (tl && i < tl->elements.size()) ? tl->elements[i] : nullptr;
            if (!isAssignable(target->params[i], value->params[i], elemNode)) return false;
        }
        // As for array literals below: `(40, 2)` is typed (i32, i32) from its
        // elements; adopt the destination's type so the backend lays it out at
        // that width. Otherwise `return (40, 2)` from a `-> (i64, i64)`
        // function packed both values into the first element.
        if (tl && !Types::TypeContext::equals(target, value)) {
            record(tl, target);
        }
        return true;
    }
    // Fixed array assignability / literal initialization: element-wise assignable
    if (target->kind == Types::Kind::Array && value->kind == Types::Kind::Array) {
        if (target->arrayLength != value->arrayLength) return false;
        const AST::ArrayLiteral* al = (valueNode && valueNode->nodeType() == AST::NodeType::ArrayLiteral)
                                          ? static_cast<const AST::ArrayLiteral*>(valueNode.get())
                                          : nullptr;
        if (al) {
            for (const auto& elem : al->elements) {
                Types::TypeRef elemT = checkExpr(elem);
                if (!isAssignable(target->element, elemT, elem)) return false;
            }
            // The literal was typed from its first element (`[1, 2]` is i32[2],
            // `[1.5, 2.5]` f64[2]); adopt the destination's element type so the
            // backend builds it at that width. Otherwise `i64[2] a = [1, 2]`
            // stored 4-byte elements that were read back 8 bytes apart.
            if (target->element && value->element &&
                !Types::TypeContext::equals(target->element, value->element)) {
                record(al, target);
            }
            return true;
        }
        return isAssignable(target->element, value->element, nullptr);
    }
    // Any value can be assigned into a dynamic `object` property:
    if (target->kind == Types::Kind::Object) {
        return true;
    }
    return false;
}

bool Checker::isSliceInitializer(Types::TypeRef target, Types::TypeRef value,
                                 const AST::NodePtr& valueNode) {
    if (!target || !value || target->kind != Types::Kind::Slice) return false;
    if (target->isError() || value->isError()) return true;
    if (value->kind == Types::Kind::Slice) {
        return Types::TypeContext::equals(target->element, value->element);
    }
    if (value->kind == Types::Kind::Array) {
        return Types::TypeContext::equals(target->element, value->element);
    }
    // new T[n] is already Slice-typed. A scalar new/raw pointer has no slice
    // length and must not enter the contextual array-to-slice conversion.
    return false;
}

Types::TypeRef Checker::arithResult(Types::TypeRef a, Types::TypeRef b,
                                    const AST::ExprAST* at) {
    if (!a || !b) return types_.errorType();
    if (a->isError() || b->isError()) return types_.errorType();
    if (a->isFloat() || b->isFloat()) {
        int w = 64;
        if (a->isFloat() && b->isFloat()) w = a->bitWidth > b->bitWidth ? a->bitWidth : b->bitWidth;
        else if (a->isFloat()) w = a->bitWidth;
        else w = b->bitWidth;
        return types_.floatType(w);
    }
    if (a->isInteger() && b->isInteger()) {
        int w = a->bitWidth > b->bitWidth ? a->bitWidth : b->bitWidth;
        if (a->isSigned != b->isSigned) {
            const Types::TypeRef wider = a->bitWidth >= b->bitWidth ? a : b;
            const Types::TypeRef narrower = a->bitWidth >= b->bitWidth ? b : a;
            const bool lossless = wider->isSigned &&
                                  wider->bitWidth > narrower->bitWidth;
            if (lossless) return types_.intType(w, true);
            emit("E2006",
                 "mixed signed/unsigned integer arithmetic requires an explicit cast",
                 at, types_.toString(a) + " vs " + types_.toString(b));
            return types_.errorType();
        }
        return types_.intType(w, a->isSigned);
    }
    return types_.errorType();
}


bool Checker::isLValue(const AST::NodePtr& node) {
    if (!node) return false;
    switch (node->nodeType()) {
        case AST::NodeType::IdentifierExpr:
        case AST::NodeType::DereferenceExpr:
        case AST::NodeType::MemberAccess:
            return true;
        default:
            return false;
    }
}


void Checker::checkFunction(const FunctionInfo& info) {
    currentFn_ = &info;
    currentReturn_ = info.returnType ? info.returnType : types_.voidType();
    inUnsafe_ = info.isUnsafe;
    rejectArrayByValue(currentReturn_, "the return type of '" + info.name + "'", info.decl);

    pushScope();
    borrowedParams_.clear();
    for (size_t i = 0; i < info.paramNames.size(); ++i) {
        Types::TypeRef pt = i < info.paramTypes.size() ? info.paramTypes[i]
                                                       : types_.errorType();
        declareParam(info.paramNames[i], pt, info.decl);
    }

    AST::FunctionDeclaration* decl = info.decl;
    if (decl) {
        checkBlock(decl->body);

        bool naked = false;
        for (const auto& a : decl->attributes) {
            if (a.name == "naked" && (a.value == "on" || a.value.empty())) naked = true;
        }
        if (decl->hasBody && !naked && currentReturn_ && !currentReturn_->isVoid() &&
            !currentReturn_->isError()) {
            if (!blockReturns(decl->body)) {
                emit("E2011", "missing return in non-void function '" + info.name + "'",
                     decl, "every path must return a value of type " +
                               types_.toString(currentReturn_));
            }
        }
    }

    popScope();
    inUnsafe_ = false;
    currentFn_ = nullptr;
    currentReturn_ = nullptr;
}

void Checker::checkInstantiationBody(const GenericInstantiation& inst) {
    if (!inst.templateDecl) return;
    // Check this instantiation's own copy of the body, so the types recorded per
    // node describe this instantiation rather than whichever one happened to be
    // checked last. Falls back to the template only if no copy was made.
    AST::FunctionDeclaration* decl =
        inst.decl ? inst.decl.get() : inst.templateDecl;

    std::map<std::string, Types::TypeRef> savedSubst = currentSubst_;
    const FunctionInfo* savedFn = currentFn_;
    Types::TypeRef savedReturn = currentReturn_;
    bool savedUnsafe = inUnsafe_;

    const std::string savedContext = instantiationContext_;
    instantiationContext_ = inst.templateName + "<";
    for (size_t i = 0; i < inst.typeArgs.size(); ++i) {
        instantiationContext_ += (i ? ", " : "") + inst.typeArgs[i];
    }
    instantiationContext_ += ">";
    currentSubst_.clear();
    for (size_t i = 0; i < decl->genericParams.size() && i < inst.typeArgs.size();
         ++i) {
        currentSubst_[decl->genericParams[i]] =
            resolveTypeSpelling(inst.typeArgs[i], decl);
    }

    currentFn_ = nullptr;
    currentReturn_ = inst.returnType ? inst.returnType : types_.voidType();
    rejectArrayByValue(currentReturn_, "the return type of '" + inst.mangledName + "'", decl);
    inUnsafe_ = false;
    for (const auto& a : decl->attributes) {
        if (a.name == "unsafe" && (a.value == "on" || a.value.empty())) {
            inUnsafe_ = true;
        }
    }

    pushScope();
    const auto savedBorrowed = borrowedParams_;
    borrowedParams_.clear();
    for (size_t i = 0; i < inst.paramNames.size(); ++i) {
        Types::TypeRef pt = i < inst.paramTypes.size() ? inst.paramTypes[i]
                                                       : types_.errorType();
        declareParam(inst.paramNames[i], pt, decl);
    }
    checkBlock(decl->body);
    popScope();
    instantiationContext_ = savedContext;
    borrowedParams_ = savedBorrowed;

    currentSubst_ = savedSubst;
    currentFn_ = savedFn;
    currentReturn_ = savedReturn;
    inUnsafe_ = savedUnsafe;
}

std::string Checker::instantiateGenericClass(const std::string& templateName,
                                             const std::vector<std::string>& typeArgs,
                                             const AST::ExprAST* at) {
    auto tIt = genericClassTemplates_.find(templateName);
    if (tIt == genericClassTemplates_.end()) {
        return "";
    }
    AST::ClassDeclaration* tmpl = tIt->second;

    if (typeArgs.size() != tmpl->genericParams.size()) {
        emit("E2008",
             "wrong number of type arguments to generic class '" + templateName +
                 "': expected " + std::to_string(tmpl->genericParams.size()) +
                 ", got " + std::to_string(typeArgs.size()),
             at, "");
        return "";
    }

    std::string mangled = Sema::mangleGenericInstance(templateName, typeArgs);
    genericClassOrigin_[mangled] = {templateName, typeArgs};
    std::string displayName = templateName + "<";
    for (size_t i = 0; i < typeArgs.size(); ++i) {
        displayName += (i ? ", " : "") + typeArgs[i];
    }
    displayName += ">";

    if (instantiatedGenericClasses_.find(mangled) !=
        instantiatedGenericClasses_.end()) {
        return mangled;
    }
    instantiatedGenericClasses_[mangled] = true;

    std::map<std::string, Types::TypeRef> subst;
    std::map<std::string, std::string> substSpelling;
    for (size_t i = 0; i < tmpl->genericParams.size(); ++i) {
        subst[tmpl->genericParams[i]] = resolveTypeSpelling(typeArgs[i], at);
        substSpelling[tmpl->genericParams[i]] = typeArgs[i];
    }

    auto substituteAll = [&](const std::string& spelling) -> std::string {
        std::string out = spelling;
        for (const auto& g : tmpl->genericParams) {
            out = substituteSpelling(out, g, substSpelling[g]);
        }
        return out;
    };

    types_.registerNamed(mangled, Types::Kind::Class);

    std::map<std::string, Types::TypeRef> savedSubst = currentSubst_;
    currentSubst_ = subst;

    StructInfo sinfo;
    sinfo.name = mangled;
    std::vector<std::pair<std::string, Types::TypeRef>> fields;
    for (const auto& f : tmpl->fields) {
        Types::TypeRef ft = resolveTypeSpelling(substituteAll(f.type), at);
        sinfo.fields.emplace_back(f.name, ft);
        fields.emplace_back(f.name, ft);
    }
    result_.structs.push_back(sinfo);
    classFields_[mangled] = fields;

    ClassInfo cinfo;
    cinfo.name = mangled;
    cinfo.fields = fields;
    for (const auto& a : tmpl->attributes) {
        if (a.name == "deref") cinfo.derefField = a.value.empty() ? "ptr" : a.value;
        if (a.name == "send") { cinfo.sendSet = true; cinfo.send = a.value != "off"; }
    }

    Types::TypeRef classType = types_.namedType(Types::Kind::Class, mangled);
    Types::TypeRef classPtr = types_.pointerType(classType);

    // One deep copy of every method per instantiation. The copies are spelled
    // exactly like the template (still in terms of `T`); only their node
    // identity differs. That is what keeps each instantiation's recorded types
    // separate -- see AST::cloneNode and GenericClassInstantiation::methods.
    std::vector<std::shared_ptr<AST::Method>> instanceMethods;
    instanceMethods.reserve(tmpl->methods.size());
    for (const auto& templateMethod : tmpl->methods) {
        instanceMethods.push_back(
            std::make_shared<AST::Method>(AST::cloneMethod(templateMethod)));
    }

    for (const auto& methodOwner : instanceMethods) {
        AST::Method& m = *methodOwner;
        if (m.isDestructor) {
            if (!m.parameters.empty()) {
                emit("E1501", "destructor for class '" + mangled + "' cannot take parameters",
                     at, "declare it exactly as `destructor() -> void`");
            }
            if (!m.hasExplicitReturnType) {
                emit("E1501", "destructor for class '" + mangled +
                               "' must explicitly return void",
                     at, "declare it exactly as `destructor() -> void`");
            } else {
                Types::TypeRef dtorRet = resolveTypeSpelling(substituteAll(m.returnType), at);
                if (!dtorRet || !dtorRet->isVoid()) {
                    emit("E1501", "destructor for class '" + mangled +
                                   "' must return void",
                         at, "declare it exactly as `destructor() -> void`");
                }
            }
        }

        std::vector<std::string> paramTypeSpellings;
        std::vector<Types::TypeRef> paramTypes;
        std::vector<std::string> paramNames;
        paramTypes.push_back(classPtr);
        paramNames.push_back("this");
        for (const auto& p : m.parameters) {
            std::string subSpelling = substituteAll(p.type);
            paramTypeSpellings.push_back(subSpelling);
            paramTypes.push_back(resolveTypeSpelling(subSpelling, at));
            paramNames.push_back(p.name);
        }

        std::string memberMangled = Sema::mangleClassMember(
            mangled, m.name, m.isConstructor, m.isOperator, m.operatorSymbol,
            paramTypeSpellings);

        FunctionInfo fi;
        fi.name = memberMangled;
        fi.mangledName = memberMangled;
        fi.paramTypes = paramTypes;
        fi.paramNames = paramNames;
        fi.returnType = (m.isConstructor || m.isDestructor)
                            ? types_.voidType()
                            : resolveTypeSpelling(substituteAll(m.returnType), at);
        fi.isExternal = false;
        fi.isGenericInstance = true;
        fi.decl = nullptr;
        result_.functions.push_back(fi);

        if (m.isConstructor) {
            cinfo.constructorMangled = memberMangled;
            cinfo.constructorParams.assign(paramTypes.begin() + 1, paramTypes.end());
        } else if (m.isDestructor) {
            cinfo.destructorMangled = memberMangled;
        } else if (m.isOperator) {
            cinfo.operatorMangled[m.operatorSymbol] = memberMangled;
        } else {
            cinfo.methodNames.push_back(m.name);
            cinfo.methodMangled[m.name] = memberMangled;
        }

        checkCloneSignature(mangled, m, fi.returnType, at);
        pendingGenericMethods_.push_back({mangled, classPtr, &m, subst, displayName,
                                          importedClassTemplates_.count(tmpl) ? at : nullptr});
    }

    currentSubst_ = savedSubst;

    result_.classes.push_back(std::move(cinfo));

    GenericClassInstantiation gci;
    gci.mangledName = mangled;
    gci.templateDecl = tmpl;
    gci.typeArgs = typeArgs;
    gci.methods = std::move(instanceMethods);
    result_.genericClassInstantiations.push_back(std::move(gci));

    return mangled;
}

void Checker::checkGenericClassMethod(const PendingGenericMethod& pm) {
    if (!pm.method) return;
    AST::Method& method = *pm.method;

    std::map<std::string, Types::TypeRef> savedSubst = currentSubst_;
    Types::TypeRef savedThis = currentThis_;
    std::string savedClass = currentClass_;
    const FunctionInfo* savedFn = currentFn_;
    Types::TypeRef savedReturn = currentReturn_;
    bool savedUnsafe = inUnsafe_;

    currentSubst_ = pm.subst;
    const std::string savedContext = instantiationContext_;
    instantiationContext_ = pm.displayName;
    const AST::ExprAST* savedSite = instantiationSite_;
    instantiationSite_ = pm.site;
    currentThis_ = pm.classPtr;
    currentClass_ = pm.className;
    currentReturn_ = (method.isConstructor || method.isDestructor)
                         ? types_.voidType()
                         : resolveTypeSpelling(method.returnType, nullptr);
    currentFn_ = nullptr;
    rejectArrayByValue(currentReturn_, "the return type of '" + method.name + "'", pm.site);
    inUnsafe_ = false;

    pushScope();
    const auto savedBorrowed = borrowedParams_;
    borrowedParams_.clear();
    declareLocal("this", pm.classPtr, nullptr);
    for (const auto& p : method.parameters) {
        declareParam(p.name, resolveTypeSpelling(p.type, nullptr), nullptr);
    }
    checkBlock(method.body);
    popScope();
    instantiationContext_ = savedContext;
    instantiationSite_ = savedSite;
    borrowedParams_ = savedBorrowed;

    currentSubst_ = savedSubst;
    currentThis_ = savedThis;
    currentClass_ = savedClass;
    currentFn_ = savedFn;
    currentReturn_ = savedReturn;
    inUnsafe_ = savedUnsafe;
}

void Checker::checkBlock(const AST::NodeList& body) {
    for (const auto& stmt : body) {
        checkStatement(stmt);
    }
}

void Checker::checkStatement(const AST::NodePtr& node) {
    if (!node) return;
    switch (node->nodeType()) {
        case AST::NodeType::VariableDeclaration:
            checkVarDecl(static_cast<AST::VariableDeclarationExpr*>(node.get()));
            break;
        case AST::NodeType::TypeAliasDeclaration: {
            // A function-local `type N = i32`, visible until its scope closes.
            // Module-level aliases are registered by declarePrepass; this one
            // was never registered, so `N a = 4` reported N as an unknown type.
            auto* ta = static_cast<AST::TypeAliasDeclaration*>(node.get());
            if (scopes_.empty()) pushScope();
            auto prev = typeAliases_.find(ta->name);
            scopes_.back().shadowedAliases.push_back(
                {ta->name, prev == typeAliases_.end() ? std::optional<std::string>{}
                                                      : std::optional<std::string>{prev->second}});
            typeAliases_[ta->name] = ta->targetType;
            break;
        }
        case AST::NodeType::DestructureStatement:
            checkDestructure(static_cast<AST::DestructureStatement*>(node.get()));
            break;
        case AST::NodeType::AssignmentExpr:
            checkAssignment(static_cast<AST::AssignmentExpr*>(node.get()));
            break;
        case AST::NodeType::IfStatement:
            checkIf(static_cast<AST::IfStatement*>(node.get()));
            break;
        case AST::NodeType::WhileLoop:
            checkWhile(static_cast<AST::WhileLoop*>(node.get()));
            break;
        case AST::NodeType::InfiniteLoop:
            checkLoop(static_cast<AST::InfiniteLoop*>(node.get()));
            break;
        case AST::NodeType::ForLoop:
            checkFor(static_cast<AST::ForLoop*>(node.get()));
            break;
        case AST::NodeType::WhenStatement:
            checkWhen(static_cast<AST::WhenStatement*>(node.get()));
            break;
        case AST::NodeType::SwitchStatement:
            checkSwitch(static_cast<AST::SwitchStatement*>(node.get()));
            break;
        case AST::NodeType::ReturnStatement:
            checkReturn(static_cast<AST::ReturnStatement*>(node.get()));
            break;
        case AST::NodeType::UnsafeBlock:
            checkUnsafe(static_cast<AST::UnsafeBlock*>(node.get()));
            break;
        case AST::NodeType::BreakStatement:
        case AST::NodeType::SkipStatement:
            break;
        default:
            checkExpr(node);
            break;
    }
}


void Checker::checkVarDecl(AST::VariableDeclarationExpr* node) {
    if (!node) return;
    // `auto` requests type inference from the initializer (like C++). Leave
    // `declared` null so the initializer's type becomes the variable's type.
    const bool isAuto = node->typeHint == "auto";
    Types::TypeRef declared = nullptr;
    if (!node->typeHint.empty() && !isAuto) {
        declared = resolveTypeSpelling(node->typeHint, node);
        if (node->isArray && declared && !declared->isError() &&
            declared->kind != Types::Kind::Array &&
            declared->kind != Types::Kind::Slice) {
            declared = types_.arrayType(declared, node->arraySize);
        }
    }

    Types::TypeRef initType = nullptr;
    if (!node->initialValue && Types::TypeContext::isOptional(declared) &&
        node->constructorArgs.empty()) {
        auto nul = std::make_shared<AST::IdentifierExpr>();
        nul->name = "null";
        nul->range = node->range;
        node->initialValue = nul;
    }
    if (node->initialValue) {
        initType = checkExpr(node->initialValue);
        initType = coerceToClosure(node->initialValue, declared, initType);
    }
    // Compatibility only for a direct, explicitly typed pointer declaration:
    // T* p = new T[n] means T* p = (new T[n]).ptr. Keep the allocation itself
    // Slice-typed, and do not permit arbitrary slice-to-pointer conversions.
    if (declared && declared->kind == Types::Kind::Pointer && initType &&
        initType->kind == Types::Kind::Slice && node->initialValue &&
        node->initialValue->nodeType() == AST::NodeType::NewExpression &&
        Types::TypeContext::equals(declared->element, initType->element)) {
        auto member = std::make_shared<AST::MemberAccessExpr>();
        auto property = std::make_shared<AST::IdentifierExpr>();
        property->name = "ptr";
        member->object = node->initialValue;
        member->property = property;
        member->computed = false;
        node->initialValue = member;
        initType = record(member.get(), declared);
    }
    for (const auto& arg : node->constructorArgs) {
        checkExpr(arg);
    }

    if (isAuto && !node->initialValue) {
        emit("E2006", "'auto' variable '" + node->identifier +
                          "' requires an initializer to infer its type",
             node, "write `auto name = <value>`");
    }

    Types::TypeRef finalType = declared;
    if (!finalType) {
        finalType = initType ? initType : types_.errorType();
    }

    if (declared && initType && !declared->isError() && !initType->isError()) {
        if (!isAssignable(declared, initType, node->initialValue) &&
            !isSliceInitializer(declared, initType, node->initialValue)) {
            emit("E2005", "cannot initialize '" + node->identifier + "' of type " +
                              types_.toString(declared) + " with value of type " +
                              types_.toString(initType),
                 node, "types must match (only implicit numeric widening is allowed)");
        }
    }
    rejectImplicitCopy(node->initialValue, finalType);

    declareLocal(node->identifier, finalType, node);
    record(node, finalType);
}

void Checker::checkDestructure(AST::DestructureStatement* node) {
    if (!node) return;
    Types::TypeRef valType = node->value ? checkExpr(node->value) : types_.errorType();
    if (!valType || valType->isError()) return;

    if (valType->kind == Types::Kind::Struct || valType->kind == Types::Kind::Class ||
        valType->kind == Types::Kind::Tuple) {
        std::vector<Types::TypeRef> fieldTypes;
        if (valType->kind == Types::Kind::Tuple) {
            fieldTypes = valType->params;
        } else {
            for (const auto& s : result_.structs) {
                if (s.name == valType->name) {
                    for (const auto& f : s.fields) fieldTypes.push_back(f.second);
                    break;
                }
            }
        }
        for (size_t i = 0; i < node->bindings.size(); ++i) {
            auto& b = node->bindings[i];
            Types::TypeRef declT = b.typeHint.empty() ? nullptr : resolveTypeSpelling(b.typeHint, node);
            Types::TypeRef actualT = i < fieldTypes.size() ? fieldTypes[i] : types_.errorType();
            Types::TypeRef finalT = declT ? declT : actualT;
            // Destructuring copies each field out bitwise and never destroys the
            // source as a whole, so a field that owns resources would be
            // duplicated (from an lvalue) or leaked (from a temporary).
            if (isOwningType(finalT)) {
                emit("E2024", "cannot bind '" + b.name + "': " + types_.toString(finalT) +
                                  " owns resources, and destructuring copies it",
                     node, "access the field directly (`v.f`), or `@clone(v.f)` it");
            }
            if (declT && actualT && !declT->isError() && !actualT->isError()) {
                if (!isAssignable(declT, actualT, nullptr)) {
                    emit("E2005", "cannot bind '" + b.name + "' of type " + types_.toString(declT) +
                                  " with field of type " + types_.toString(actualT), node, "");
                }
            }
            declareLocal(b.name, finalT, node);
        }
    }
}

void Checker::checkAssignment(AST::AssignmentExpr* node) {
    if (!node) return;
    Types::TypeRef preChecked = nullptr;
    // Assigning to a smart-cast local: a non-null value keeps it non-null (and
    // is stored as the payload); anything else ends the smart cast.
    if (node->target && node->target->nodeType() == AST::NodeType::IdentifierExpr &&
        node->value && !isNullLiteral(node->value)) {
        const std::string& name = static_cast<AST::IdentifierExpr&>(*node->target).name;
        if (isSmartCast(name)) {
            Types::TypeRef t = lookupLocal(name);
            Types::TypeRef vt = checkExpr(node->value);
            preChecked = vt;
            if (!(Types::TypeContext::isOptional(t) && vt &&
                  isAssignable(t->element, vt, node->value))) {
                dropSmartCast(name);
            }
        }
    } else if (node->target && node->target->nodeType() == AST::NodeType::IdentifierExpr) {
        dropSmartCast(static_cast<AST::IdentifierExpr&>(*node->target).name);
    }
    Types::TypeRef targetType = node->target ? checkExpr(node->target) : nullptr;
    Types::TypeRef valueType =
        preChecked ? preChecked : node->value ? checkExpr(node->value) : nullptr;
    valueType = coerceToClosure(node->value, targetType, valueType);

    if (!isLValue(node->target)) {
        emit("E2004", "assignment target is not assignable", node,
             "the left-hand side must be a variable, dereference, index, or member");
        return;
    }
    if (const AST::IdentifierExpr* root = borrowedWriteRoot(node->target)) {
        emit("E2023", "parameter '" + root->name +
                          "' is a read-only view of the caller's object",
             node, "class parameters are borrowed, not copied; take `" + root->name +
                       "` as a pointer to modify the caller's object, or copy the "
                       "fields you need into locals");
        return;
    }
    if (rejectImplicitCopy(node->value, targetType)) return;
    if (targetType && valueType && !targetType->isError() && !valueType->isError()) {
        if (!isAssignable(targetType, valueType, node->value) &&
            !isSliceInitializer(targetType, valueType, node->value)) {
            emit("E2004", "cannot assign value of type " + types_.toString(valueType) +
                              " to target of type " + types_.toString(targetType),
                 node, "types must match (only implicit numeric widening is allowed)");
        }
    }
}

void Checker::checkIf(AST::IfStatement* node) {
    if (!node) return;
    std::set<std::string> whenTrue, whenFalse;
    collectNonNull(node->condition, true, whenTrue);
    collectNonNull(node->condition, false, whenFalse);
    if (node->condition) {
        Types::TypeRef c = checkExpr(node->condition);
        if (c && !c->isError() && !(c->isInteger() || c->kind == Types::Kind::Bool)) {
            emit("E2012", "condition must be bool or integer", node->condition.get(),
                 "got " + types_.toString(c));
        }
    }
    pushScope();
    scopes_.back().nonNull = whenTrue;
    checkBlock(node->consequent);
    popScope();
    pushScope();
    scopes_.back().nonNull = whenFalse;
    checkBlock(node->alternate);
    popScope();
    // `if x == null { return }`: x is not null after it.
    if (!scopes_.empty()) {
        const bool thenLeaves = blockLeaves(node->consequent);
        const bool elseLeaves = !node->alternate.empty() && blockLeaves(node->alternate);
        if (thenLeaves && !elseLeaves) {
            scopes_.back().nonNull.insert(whenFalse.begin(), whenFalse.end());
        } else if (elseLeaves && !thenLeaves) {
            scopes_.back().nonNull.insert(whenTrue.begin(), whenTrue.end());
        }
    }
}

void Checker::checkWhile(AST::WhileLoop* node) {
    if (!node) return;
    std::set<std::string> whenTrue;
    collectNonNull(node->condition, true, whenTrue);
    if (node->condition) {
        Types::TypeRef c = checkExpr(node->condition);
        if (c && !c->isError() && !(c->isInteger() || c->kind == Types::Kind::Bool)) {
            emit("E2012", "condition must be bool or integer", node->condition.get(),
                 "got " + types_.toString(c));
        }
    }
    pushScope();
    scopes_.back().nonNull = whenTrue;
    checkBlock(node->body);
    popScope();
}

void Checker::checkLoop(AST::InfiniteLoop* node) {
    if (!node) return;
    pushScope();
    checkBlock(node->body);
    popScope();
}

void Checker::checkFor(AST::ForLoop* node) {
    if (!node) return;
    pushScope();

    Types::TypeRef varType = types_.errorType();
    if (node->isRange) {
        Types::TypeRef ts = node->rangeStart ? checkExpr(node->rangeStart)
                                             : types_.errorType();
        Types::TypeRef te = node->rangeEnd ? checkExpr(node->rangeEnd)
                                           : types_.errorType();
        auto requireInt = [&](Types::TypeRef t, const AST::NodePtr& at) {
            if (t && !t->isError() && !t->isInteger()) {
                emit("E2016", "for-range bound must be an integer", at.get(),
                     "got " + types_.toString(t));
            }
        };
        requireInt(ts, node->rangeStart);
        requireInt(te, node->rangeEnd);
        // The loop variable spans both bounds: use their unified integer type
        // (falling back to i64) so `for i in 0..xs.len` gives `i` an i64.
        if (ts && te && ts->isInteger() && te->isInteger()) {
            varType = arithResult(ts, te, node);
        } else {
            varType = types_.intType(64, true);
        }
    } else {
        Types::TypeRef it = node->iterable ? checkExpr(node->iterable)
                                           : types_.errorType();
        if (it && !it->isError()) {
            if (it->kind == Types::Kind::Slice || it->kind == Types::Kind::Array) {
                varType = it->element ? it->element : types_.errorType();
                if (isOwningType(varType)) {
                    emit("E2024", "cannot iterate " + types_.toString(it) +
                                      " by value: class " + types_.toString(varType) +
                                      " owns resources, and each element would be copied",
                         node->iterable.get(),
                         "iterate the indices instead: `for i in 0..xs.len { ... &xs[i] ... }`");
                }
            } else if (it->kind == Types::Kind::Text) {
                varType = types_.intType(8, false);  // bytes
            } else {
                emit("E2016", "cannot iterate a value of type " + types_.toString(it),
                     node->iterable.get(),
                     "for-in iterates a slice, fixed array, or text");
            }
        }
    }

    // Record the loop-variable type on the node so the backend can reproduce it
    // exactly (width/signedness for the range counter, element type otherwise).
    record(node, varType);
    declareLocal(node->varName, varType, node);
    checkBlock(node->body);
    popScope();
}

void Checker::checkWhen(AST::WhenStatement* node) {
    if (!node) return;
    if (node->condition) checkExpr(node->condition);
    pushScope();
    checkBlock(node->consequent);
    popScope();
}

const SumTypeInfo* Checker::sumTypeByName(const std::string& name) const {
    for (const auto& st : result_.sumTypes) {
        if (st.name == name) return &st;
    }
    return nullptr;
}

const SumTypeInfo* Checker::asSumVariantAccess(const AST::MemberAccessExpr* m,
                                               const SumVariant** outVariant) const {
    if (outVariant) *outVariant = nullptr;
    if (!m || m->computed) return nullptr;
    // Resolve a possibly-scoped type name (e.g. `module::Type` or `Type`).
    std::string typeName;
    {
        const AST::ExprAST* obj = m->object.get();
        if (!obj) return nullptr;
        if (obj->nodeType() == AST::NodeType::IdentifierExpr) {
            typeName = static_cast<const AST::IdentifierExpr*>(obj)->name;
        } else if (obj->nodeType() == AST::NodeType::MemberAccess) {
            auto* inner = static_cast<const AST::MemberAccessExpr*>(obj);
            if (inner->isScope && inner->property &&
                inner->property->nodeType() == AST::NodeType::IdentifierExpr) {
                typeName = static_cast<const AST::IdentifierExpr*>(inner->property.get())->name;
            }
        }
        if (typeName.empty()) return nullptr;
    }
    const SumTypeInfo* st = sumTypeByName(typeName);
    if (!st) return nullptr;
    if (!m->property || m->property->nodeType() != AST::NodeType::IdentifierExpr)
        return st;
    const std::string& variantName =
        static_cast<const AST::IdentifierExpr&>(*m->property).name;
    if (outVariant) {
        for (const auto& v : st->variants) {
            if (v.name == variantName) { *outVariant = &v; break; }
        }
    }
    return st;
}

void Checker::checkSwitch(AST::SwitchStatement* node) {
    if (!node) return;
    Types::TypeRef subjT = node->subject ? checkExpr(node->subject) : nullptr;
    const SumTypeInfo* st =
        (subjT && !subjT->isError()) ? sumTypeByName(subjT->name) : nullptr;
    // A C-style enum: arms name its variants (no bindings) and dispatch on value.
    const EnumInfo* ce = nullptr;
    if (!st && subjT && subjT->kind == Types::Kind::Enum) {
        for (const auto& e : result_.enums) {
            if (e.name == subjT->name) { ce = &e; break; }
        }
    }
    if (subjT && !subjT->isError() && !st && !ce) {
        emit("E2018", "switch requires an enum value, got " +
                          types_.toString(subjT),
             node->subject.get(), "switch works on sum types and C-style enums");
    }

    bool hasDefault = false;
    std::set<std::string> covered;
    for (auto& arm : node->arms) {
        pushScope();
        // `A | B => ...` covers several variants and binds nothing; a payload
        // variant may appear there without bindings.
        const bool multi = !arm.alternatives.empty();
        std::vector<std::string> patterns;
        if (!arm.isDefault) {
            patterns.push_back(arm.variant);
            patterns.insert(patterns.end(), arm.alternatives.begin(), arm.alternatives.end());
        }
        if (multi && !arm.bindings.empty()) {
            emit("E2018", "a multi-pattern switch arm cannot bind payloads", node,
                 "give each variant its own arm to bind its fields");
        }
        if (arm.isDefault) {
            hasDefault = true;
        } else if (ce) {
            for (const auto& name : patterns) {
                if (!ce->variants.count(name)) {
                    emit("E2018", "'" + name + "' is not a variant of '" + ce->name + "'",
                         node, "");
                } else if (!covered.insert(name).second) {
                    emit("E2018", "duplicate arm for '" + name + "'", node, "");
                }
            }
            if (!arm.bindings.empty() && !multi) {
                emit("E2018", "variant '" + arm.variant + "' of C-style enum '" +
                                  ce->name + "' has no payload to bind",
                     node, "write `" + arm.variant + " => ...`");
            }
        } else if (st && multi) {
            for (const auto& name : patterns) {
                bool known = false;
                for (const auto& cand : st->variants) known = known || cand.name == name;
                if (!known) {
                    emit("E2018", "'" + name + "' is not a variant of '" + st->name + "'",
                         node, "");
                } else if (!covered.insert(name).second) {
                    emit("E2018", "duplicate arm for '" + name + "'", node, "");
                }
            }
        } else if (st) {
            const SumVariant* v = nullptr;
            for (const auto& cand : st->variants) {
                if (cand.name == arm.variant) { v = &cand; break; }
            }
            if (!v) {
                emit("E2018", "'" + arm.variant + "' is not a variant of '" +
                                  st->name + "'",
                     node, "");
            } else {
                if (!covered.insert(arm.variant).second) {
                    emit("E2018", "duplicate arm for '" + arm.variant + "'", node, "");
                }
                if (arm.bindings.size() != v->payload.size()) {
                    emit("E2018", "variant '" + arm.variant + "' binds " +
                                      std::to_string(v->payload.size()) +
                                      " field(s), got " +
                                      std::to_string(arm.bindings.size()),
                         node, "switch `Variant(a, b)` must bind each payload field");
                } else {
                    for (size_t i = 0; i < arm.bindings.size(); ++i) {
                        declareLocal(arm.bindings[i], v->payload[i], node);
                    }
                }
            }
        }
        checkBlock(arm.body);
        popScope();
    }

    if (!hasDefault && (st || ce)) {
        std::string missing;
        if (st) {
            for (const auto& v : st->variants) {
                if (!covered.count(v.name)) {
                    if (!missing.empty()) missing += ", ";
                    missing += v.name;
                }
            }
        } else {
            // In value order (the map is keyed by name).
            std::vector<std::pair<long long, std::string>> order;
            for (const auto& [n, val] : ce->variants) order.push_back({val, n});
            std::sort(order.begin(), order.end());
            for (const auto& [val, n] : order) {
                if (!covered.count(n)) {
                    if (!missing.empty()) missing += ", ";
                    missing += n;
                }
            }
        }
        if (!missing.empty()) {
            emit("E2014", "non-exhaustive match on '" + (st ? st->name : ce->name) +
                              "': missing " + missing,
                 node, "cover every variant, or add a `_ => ...` default arm");
        }
    }
}

void Checker::checkReturn(AST::ReturnStatement* node) {
    if (!node) return;
    // Auto-return inference (lambda bodies): unify the types of all returned
    // values. A concrete type wins over one derived from an integer literal, and
    // two integers unify to the wider width, so e.g. `return 0` followed by
    // `return some_i64_call()` infers i64.
    if (inferReturn_) {
        Types::TypeRef vt = node->returnValue ? checkExpr(node->returnValue)
                                              : types_.voidType();
        const bool lit = node->returnValue && isIntLiteral(node->returnValue);
        if (!inferredReturn_) {
            inferredReturn_ = vt;
            inferredFromLiteral_ = lit;
        } else if (!Types::TypeContext::equals(inferredReturn_, vt) && vt &&
                   !vt->isError() && !inferredReturn_->isError()) {
            const bool bothInt = inferredReturn_->kind == Types::Kind::Int &&
                                 vt->kind == Types::Kind::Int;
            if (inferredFromLiteral_ && !lit) {
                inferredReturn_ = vt;        // concrete type supersedes a literal
                inferredFromLiteral_ = false;
            } else if (bothInt && (!lit || !inferredFromLiteral_)) {
                if (vt->bitWidth > inferredReturn_->bitWidth) inferredReturn_ = vt;
            }
        }
        return;
    }
    Types::TypeRef ret = currentReturn_ ? currentReturn_ : types_.voidType();
    if (!node->returnValue) {
        if (!ret->isVoid() && !ret->isError()) {
            emit("E2010", "return without a value in non-void function", node,
                 "expected a value of type " + types_.toString(ret));
        }
        return;
    }
    Types::TypeRef vt = checkExpr(node->returnValue);
    coercingReturn_ = true;
    vt = coerceToClosure(node->returnValue, currentReturn_, vt);
    coercingReturn_ = false;
    if (ret->isVoid()) {
        emit("E2010", "returning a value from a void function", node,
             "remove the return value or change the return type");
        return;
    }
    // Returning a borrowed class parameter by value would hand back a second
    // owner of the caller's object (and of any memory it owns).
    if (node->returnValue->nodeType() == AST::NodeType::IdentifierExpr &&
        borrowedParams_.count(
            static_cast<AST::IdentifierExpr*>(node->returnValue.get())->name) &&
        (ret->kind == Types::Kind::Class || isOwningType(ret))) {
        const std::string& n = static_cast<AST::IdentifierExpr*>(node->returnValue.get())->name;
        emit("E2023", "cannot return parameter '" + n + "' by value: it is the caller's object",
             node, "return a new object built from its fields, or return a pointer");
        return;
    }
    // Returning an owned local moves it out (its destructor is skipped); any
    // other storage (a global, a field, an element, `~p`) would be copied.
    {
        bool movesLocal = false;
        if (node->returnValue->nodeType() == AST::NodeType::IdentifierExpr) {
            const std::string& n =
                static_cast<AST::IdentifierExpr*>(node->returnValue.get())->name;
            // scopes_.front() holds the module's globals.
            for (size_t i = scopes_.size(); i > 1 && !movesLocal; --i) {
                movesLocal = scopes_[i - 1].vars.count(n) != 0;
            }
        }
        if (!movesLocal && rejectImplicitCopy(node->returnValue, ret)) return;
    }
    if (vt && ret && !vt->isError() && !ret->isError() &&
        !isAssignable(ret, vt, node->returnValue) &&
        !isSliceInitializer(ret, vt, node->returnValue)) {
        emit("E2010", "return type mismatch: expected " + types_.toString(ret) +
                          ", got " + types_.toString(vt),
             node, "the value must be assignable to the declared return type");
    }
}

void Checker::checkUnsafe(AST::UnsafeBlock* node) {
    if (!node) return;
    if (node->unchecked) {
        const bool prevUnchecked = inUnchecked_;
        inUnchecked_ = true;
        pushScope();
        checkBlock(node->body);
        popScope();
        inUnchecked_ = prevUnchecked;
        return;
    }
    bool prev = inUnsafe_;
    inUnsafe_ = true;
    pushScope();
    checkBlock(node->body);
    popScope();
    inUnsafe_ = prev;
}


bool Checker::blockReturns(const AST::NodeList& body) {
    if (body.empty()) return false;
    const AST::NodePtr& last = body.back();
    if (!last) return false;
    switch (last->nodeType()) {
        case AST::NodeType::ReturnStatement:
            return true;
        case AST::NodeType::IfStatement: {
            auto* iff = static_cast<AST::IfStatement*>(last.get());
            if (iff->alternate.empty()) return false;
            return blockReturns(iff->consequent) && blockReturns(iff->alternate);
        }
        case AST::NodeType::InfiniteLoop: {
            auto* lp = static_cast<AST::InfiniteLoop*>(last.get());
            for (const auto& s : lp->body) {
                if (s && s->nodeType() == AST::NodeType::BreakStatement) return false;
            }
            return true;
        }
        case AST::NodeType::UnsafeBlock: {
            auto* ub = static_cast<AST::UnsafeBlock*>(last.get());
            return blockReturns(ub->body);
        }
        default:
            return false;
    }
}


Types::TypeRef Checker::checkExpr(const AST::NodePtr& node) {
    if (!node) return types_.errorType();
    AST::ExprAST* raw = node.get();
    switch (node->nodeType()) {
        case AST::NodeType::IntegerLiteral: {
            // Type the literal by its magnitude so it isn't silently narrowed:
            // i32 by default (preserving the common case), widening to i64 / u64
            // / i128 / u128 only when the value does not fit a narrower type.
            const auto* il = static_cast<const AST::IntegerLiteral*>(raw);
            const Utilities::Int128 v = il->value;
            Types::TypeRef litTy;
            const Utilities::Int128 i64Min = -(Utilities::Int128(1) << 63);
            const Utilities::Int128 i64Max = (Utilities::Int128(1) << 63) - 1;
            const Utilities::Int128 u64Max = (Utilities::Int128(1) << 64) - 1;
            if (v >= -2147483648 && v <= 2147483647) {
                litTy = types_.intType(32, true);    // fits in i32 (common case)
            } else if (v >= i64Min && v <= i64Max) {
                litTy = types_.intType(64, true);     // fits in signed i64
            } else if (v >= 0 && v <= u64Max) {
                litTy = types_.intType(64, false);    // fits in u64
            } else if (v >= 0) {
                litTy = types_.intType(128, false);   // needs u128
            } else {
                litTy = types_.intType(128, true);    // needs i128
            }
            return record(raw, litTy);
        }
        case AST::NodeType::FloatLiteral:
            return record(raw, types_.floatType(64));
        case AST::NodeType::BoolLiteral:
            return record(raw, types_.boolType());
        case AST::NodeType::StringLiteral: {
            auto* sl = static_cast<AST::StringLiteral*>(raw);
            if (sl->hasInterpolation) {
                checkInterpolation(sl);
            }
            if (sl->isByte) {
                return record(raw, types_.sliceType(types_.intType(8, false)));
            }
            return record(raw, types_.textType());
        }
        case AST::NodeType::IdentifierExpr: {
            auto* id = static_cast<AST::IdentifierExpr*>(raw);
            // A smart cast: an optional local known not to be null here reads
            // as its payload.
            if (isSmartCast(id->name)) {
                Types::TypeRef t = lookupLocal(id->name);
                if (Types::TypeContext::isOptional(t)) {
                    record(raw, t);
                    auto access = optionalPartOf(node, 1);
                    AST::NodePtr& slot = const_cast<AST::NodePtr&>(node);
                    replaceNode(slot, access);
                    return record(access.get(), t->element);
                }
            }
            Types::TypeRef lt = lookupLocal(id->name);
            if (lt && lt->kind == Types::Kind::Pointer && lt->isRef) {
                // An `inout` parameter reads and writes the caller's variable.
                record(raw, lt);
                auto deref = std::make_shared<AST::DereferenceExpr>();
                deref->operand = node;
                deref->viaInout = true;
                deref->range = raw->range;
                replaceNode(const_cast<AST::NodePtr&>(node), deref);
                return record(deref.get(), lt->element);
            }
            return checkIdentifier(id);
        }
        case AST::NodeType::OptionalExpr:
            return checkOptional(const_cast<AST::NodePtr&>(node));
        case AST::NodeType::UnaryExpr:
            return checkUnary(static_cast<AST::UnaryExpr*>(raw));
        case AST::NodeType::BinaryOperation:
            return checkBinary(static_cast<AST::BinaryOperationExpr*>(raw));
        case AST::NodeType::EqualityCheck:
            if (rewriteNullCompare(const_cast<AST::NodePtr&>(node))) return checkExpr(node);
            return checkEquality(static_cast<AST::EqualityCheckExpr*>(raw));
        case AST::NodeType::LogicalOperation:
            return checkLogical(static_cast<AST::LogicalOperationExpr*>(raw));
        case AST::NodeType::ShiftOperation:
            return checkShift(static_cast<AST::ShiftOperationExpr*>(raw));
        case AST::NodeType::FunctionCall:
            return checkCall(static_cast<AST::FunctionCallExpr*>(raw));
        case AST::NodeType::BuiltinCall:
            return checkBuiltin(static_cast<AST::BuiltinCallExpr*>(raw));
        case AST::NodeType::CastExpr:
            return checkCast(static_cast<AST::CastExpr*>(raw));
        case AST::NodeType::Lambda:
            return checkLambda(static_cast<AST::LambdaExpr*>(raw));
        case AST::NodeType::AddressOfExpr:
            return checkAddressOf(static_cast<AST::AddressOfExpr*>(raw));
        case AST::NodeType::DereferenceExpr:
            return checkDeref(static_cast<AST::DereferenceExpr*>(raw));
        case AST::NodeType::MemberAccess: {
            auto* m = static_cast<AST::MemberAccessExpr*>(raw);
            return m->computed ? checkIndex(m) : checkMember(m);
        }
        case AST::NodeType::SliceExpr:
            return checkSlice(static_cast<AST::SliceExpr*>(raw));
        case AST::NodeType::AssignmentExpr:
            checkAssignment(static_cast<AST::AssignmentExpr*>(raw));
            return record(raw, types_.voidType());
        case AST::NodeType::InlineAsmExpr: {
            if (!inUnsafe_) {
                emit("E2013", "inline asm requires an unsafe context", raw,
                     "wrap this in `unsafe { ... }` or mark the function unsafe(on)");
            }
            auto* a = static_cast<AST::InlineAsmExpr*>(raw);
            for (const auto& in : a->inputs) checkExpr(in);
            Types::TypeRef rt = a->returnType.empty() ? types_.voidType()
                                                      : resolveTypeSpelling(a->returnType, raw);
            return record(raw, rt);
        }
        case AST::NodeType::ObjectLiteral: {
            auto* ol = static_cast<AST::ObjectLiteral*>(raw);
            for (auto& prop : ol->properties) {
                if (auto* op = static_cast<AST::ObjectProperty*>(prop.get()))
                    checkExpr(op->value);
            }
            return record(raw, types_.objectType());
        }
        case AST::NodeType::TupleLiteral: {
            auto* tl = static_cast<AST::TupleLiteral*>(raw);
            std::vector<Types::TypeRef> elemTypes;
            for (auto& elem : tl->elements) {
                elemTypes.push_back(checkExpr(elem));
                rejectImplicitCopy(elem, elemTypes.back());
            }
            return record(raw, types_.tupleType(elemTypes));
        }
        case AST::NodeType::StructInstantiation: {
            auto* si = static_cast<AST::StructInstantiation*>(raw);
            Types::TypeRef sty = resolveTypeSpelling(si->typeName, raw);
            // Each `field: value` must name a real field and fit its type. These
            // used to be evaluated but never checked, so `P{ x: "oops", zz: 3 }`
            // compiled, and an f64 literal for an f32 field kept its f64 bits.
            const StructInfo* info = nullptr;
            if (sty && !sty->isError() && sty->kind == Types::Kind::Struct) {
                for (const auto& s : result_.structs) {
                    if (s.name == sty->name) { info = &s; break; }
                }
            }
            for (auto& fv : si->fieldValues) {
                Types::TypeRef vt = checkExpr(fv.value);
                rejectImplicitCopy(fv.value, vt);
                if (!info) continue;
                const std::pair<std::string, Types::TypeRef>* field = nullptr;
                for (const auto& f : info->fields) {
                    if (f.first == fv.name) { field = &f; break; }
                }
                if (field && field->second) vt = coerceToClosure(fv.value, field->second, vt);
                if (!field) {
                    emit("E2007", "struct '" + info->name + "' has no field '" + fv.name + "'",
                         fv.value ? fv.value.get() : raw, "check the field name");
                    continue;
                }
                if (vt && !vt->isError() && field->second &&
                    !isAssignable(field->second, vt, fv.value) &&
                    !isSliceInitializer(field->second, vt, fv.value)) {
                    emit("E2005", "cannot initialize field '" + fv.name + "' of type " +
                                      types_.toString(field->second) + " with value of type " +
                                      types_.toString(vt),
                         fv.value ? fv.value.get() : raw,
                         "types must match (only implicit numeric widening is allowed)");
                }
            }
            return record(raw, sty);
        }
        case AST::NodeType::NewExpression: {
            auto* ne = static_cast<AST::NewExpression*>(raw);
            if (ne->initializer) checkExpr(ne->initializer);
            if (ne->arraySize) {
                Types::TypeRef countTy = checkExpr(ne->arraySize);
                if (countTy && !countTy->isError() &&
                    (!countTy->isInteger() || countTy->bitWidth > 64)) {
                    emit("E2005", "new[] size must be an integer of at most 64 bits",
                         ne->arraySize.get(), "use a nonnegative element count representable as i64");
                }
            }
            for (const auto& a : ne->arguments) checkExpr(a);
            Types::TypeRef inner = resolveTypeSpelling(ne->typeName, raw);
            // `new T[n]` is a slice over the heap allocation (len n, per the
            // language reference); `new T` is a pointer to a single T.
            if (ne->arraySize) {
                return record(raw, types_.sliceType(inner));
            }
            return record(raw, types_.pointerType(inner));
        }
        case AST::NodeType::DeleteExpression: {
            auto* de = static_cast<AST::DeleteExpression*>(raw);
            Types::TypeRef operandTy = de->operand ? checkExpr(de->operand) : nullptr;
            if (operandTy && !operandTy->isError() &&
                operandTy->kind != Types::Kind::Pointer &&
                operandTy->kind != Types::Kind::Slice) {
                emit("E2005", "delete requires a pointer or an allocation slice", raw,
                     "delete the original new allocation, not an array or scalar value");
            }
            return record(raw, types_.voidType());
        }
        case AST::NodeType::ArrayLiteral: {
            auto* al = static_cast<AST::ArrayLiteral*>(raw);
            Types::TypeRef elem = nullptr;
            for (const auto& e : al->elements) {
                Types::TypeRef et = checkExpr(e);
                rejectImplicitCopy(e, et);
                if (!elem) elem = et;
            }
            if (!elem) elem = types_.errorType();
            return record(raw, types_.arrayType(elem, (int64_t)al->elements.size()));
        }
        default:
            return record(raw, types_.errorType());
    }
}


Types::TypeRef Checker::checkIdentifier(AST::IdentifierExpr* node) {
    if (!node) return types_.errorType();
    if (node->name == "this" && currentThis_) {
        return record(node, currentThis_);
    }
    Types::TypeRef t = lookupLocal(node->name);
    if (t) return record(node, t);
    if (auto ev = enumConstants_.find(node->name); ev != enumConstants_.end()) {
        return record(node, ev->second);
    }
    if (auto fit = functionTable_.find(node->name); fit != functionTable_.end()) {
        return record(node, types_.functionType(fit->second.paramTypes,
                                                fit->second.returnType));
    }
    if (node->name == "null") return record(node, nullType());
    if (!alreadyErrored(node)) {
        emit("E2002", "unresolved name '" + node->name + "'", node,
             "this identifier is not declared in any enclosing scope");
        markErrored(node);
    }
    return record(node, types_.errorType());
}

Types::TypeRef Checker::checkUnary(AST::UnaryExpr* node) {
    if (!node) return types_.errorType();
    Types::TypeRef t = node->operand ? checkExpr(node->operand) : types_.errorType();
    if (node->op == "!") {
        if (t && !t->isError() && !(t->isInteger() || t->kind == Types::Kind::Bool)) {
            emit("E2007", "operator '!' requires an integer or bool operand", node,
                 "got " + types_.toString(t));
        }
        return record(node, types_.boolType());
    }
    if (node->op == "-") {
        if (t && !t->isError() && !t->isNumeric()) {
            emit("E2007", "unary '-' requires a numeric operand", node,
                 "got " + types_.toString(t));
            return record(node, types_.errorType());
        }
        Types::TypeRef u = enumUnderlying(t);
        node->checkOverflow = overflowChecks_ && !inUnchecked_ && u && u->isInteger() &&
                              u->isSigned && u->bitWidth <= 64 && !isIntLiteral(node->operand);
        return record(node, t);
    }
    return record(node, t);
}

Types::TypeRef Checker::checkBinary(AST::BinaryOperationExpr* node) {
    if (!node) return types_.errorType();
    // `+% -% *%` wrap on overflow; they are the plain operator without the check.
    bool wrapping = false;
    if (node->op.size() == 2 && node->op[1] == '%' &&
        (node->op[0] == '+' || node->op[0] == '-' || node->op[0] == '*')) {
        node->op.pop_back();
        node->wraps = true;
    }
    wrapping = node->wraps;
    node->checkOverflow = false;
    Types::TypeRef r = checkBinaryTyped(node);
    if (!wrapping && overflowChecks_ && !inUnchecked_ && r && r->isInteger() &&
        r->bitWidth <= 64 &&
        (node->op == "+" || node->op == "-" || node->op == "*" || node->op == "/") &&
        !(isIntLiteral(node->lhs) && isIntLiteral(node->rhs))) {
        node->checkOverflow = true;
    }
    return r;
}

Types::TypeRef Checker::checkBinaryTyped(AST::BinaryOperationExpr* node) {
    Types::TypeRef a = node->lhs ? checkExpr(node->lhs) : types_.errorType();
    Types::TypeRef b = node->rhs ? checkExpr(node->rhs) : types_.errorType();
    const std::string& op = node->op;

    if (a && a->kind == Types::Kind::Class) {
        for (const auto& ci : result_.classes) {
            if (ci.name != a->name) continue;
            auto it = ci.operatorMangled.find(op);
            if (it != ci.operatorMangled.end()) {
                if (const FunctionInfo* fn = findFunctionByMangled(it->second)) {
                    return record(node, fn->returnType ? fn->returnType
                                                       : types_.voidType());
                }
            }
        }
    }

    bool comparison = (op == "<" || op == ">" || op == "<=" || op == ">=");
    if (a->isError() || b->isError()) {
        return record(node, comparison ? types_.boolType() : types_.errorType());
    }

    Types::TypeRef ad = enumUnderlying(a);
    Types::TypeRef bd = enumUnderlying(b);

    if ((op == "+" || op == "-") && a->isPointerLike() && b->isInteger()) {
        return record(node, a);
    }
    if (comparison) {
        bool ok = (ad->isNumeric() && bd->isNumeric()) ||
                  (a->isPointerLike() && b->isPointerLike());
        if (!ok) {
            emit("E2006", "comparison operator '" + op + "' requires numeric or pointer operands",
                 node, types_.toString(a) + " " + op + " " + types_.toString(b));
        }
        return record(node, types_.boolType());
    }
    if (ad->isNumeric() && bd->isNumeric()) {
        // An integer literal takes the type of the other operand when it fits:
        // `x + 1` computes in x's type for every integer type. (This used to
        // happen only across signedness, so `u8 + 1` stayed u8 but `i8 + 1`
        // became i32.)
        if (ad->isInteger() && bd->isInteger() && !Types::TypeContext::equals(ad, bd)) {
            const bool litR = isIntLiteral(node->rhs);
            const bool litL = isIntLiteral(node->lhs);
            if (litR && !litL && isAssignable(ad, bd, node->rhs)) {
                return record(node, ad);
            }
            if (litL && !litR && isAssignable(bd, ad, node->lhs)) {
                return record(node, bd);
            }
        }
        return record(node, arithResult(ad, bd, node));
    }
    emit("E2006", "operator '" + op + "' requires numeric operands", node,
         types_.toString(a) + " " + op + " " + types_.toString(b));
    return record(node, types_.errorType());
}

Types::TypeRef Checker::checkEquality(AST::EqualityCheckExpr* node) {
    if (!node) return types_.errorType();
    Types::TypeRef a = node->left ? checkExpr(node->left) : types_.errorType();
    Types::TypeRef b = node->right ? checkExpr(node->right) : types_.errorType();
    if (!a->isError() && !b->isError()) {
        Types::TypeRef ad = enumUnderlying(a);
        Types::TypeRef bd = enumUnderlying(b);
        bool comparable = Types::TypeContext::equals(a, b) ||
                          (ad->isNumeric() && bd->isNumeric()) ||
                          (a->isPointerLike() && b->isPointerLike());
        if (!comparable) {
            emit("E2006", "operator '" + node->op + "' compares incompatible types",
                 node, types_.toString(a) + " vs " + types_.toString(b));
        } else if (a->kind == Types::Kind::Struct || a->kind == Types::Kind::Tuple ||
                   a->kind == Types::Kind::Array) {
            // No aggregate equality: the backend cannot lower it (it used to
            // fail after --check passed). Sum types are Kind::Struct too.
            const bool sum = sumTypeByName(a->name) != nullptr;
            emit("E2006", "operator '" + node->op + "' is not defined for " +
                              std::string(sum ? "sum type " : "aggregate ") +
                              types_.toString(a),
                 node,
                 sum ? "use `switch` to test the variant"
                     : "compare the fields, or use a class with `operator ==`");
        }
    }
    return record(node, types_.boolType());
}

Types::TypeRef Checker::checkLogical(AST::LogicalOperationExpr* node) {
    if (!node) return types_.errorType();
    std::set<std::string> proven;
    collectNonNull(node->left, node->op == "&&", proven);
    Types::TypeRef a = node->left ? checkExpr(node->left) : types_.errorType();
    pushScope();
    scopes_.back().nonNull = proven;
    Types::TypeRef b = node->right ? checkExpr(node->right) : types_.errorType();
    popScope();
    auto okOperand = [](Types::TypeRef t) {
        return t->isError() || t->isInteger() || t->kind == Types::Kind::Bool;
    };
    if (!okOperand(a) || !okOperand(b)) {
        emit("E2006", "logical operator '" + node->op + "' requires bool or integer operands",
             node, types_.toString(a) + " " + node->op + " " + types_.toString(b));
    }
    return record(node, types_.boolType());
}

Types::TypeRef Checker::checkShift(AST::ShiftOperationExpr* node) {
    if (!node) return types_.errorType();
    Types::TypeRef a = node->lhs ? checkExpr(node->lhs) : types_.errorType();
    Types::TypeRef b = node->rhs ? checkExpr(node->rhs) : types_.errorType();
    if (!a->isError() && !a->isInteger()) {
        emit("E2006", "shift operator '" + node->op + "' requires an integer left operand",
             node, "got " + types_.toString(a));
        return record(node, types_.errorType());
    }
    if (!b->isError() && !b->isInteger()) {
        emit("E2006", "shift operator '" + node->op + "' requires an integer right operand",
             node, "got " + types_.toString(b));
    }
    return record(node, a->isError() ? types_.errorType() : a);
}

void Checker::checkCallArguments(AST::FunctionCallExpr* node, const std::string& what,
                                 const std::vector<Types::TypeRef>& params, size_t skip) {
    const size_t expected = params.size() > skip ? params.size() - skip : 0;
    if (node->arguments.size() != expected) {
        emit("E2008", "wrong number of arguments to " + what + ": expected " +
                          std::to_string(expected) + ", got " +
                          std::to_string(node->arguments.size()),
             node, "");
        return;
    }
    for (size_t i = 0; i < node->arguments.size(); ++i) {
        Types::TypeRef at = node->arguments[i] ? checkExpr(node->arguments[i])
                                               : types_.errorType();
        Types::TypeRef pt = params[i + skip];
        at = coerceToClosure(node->arguments[i], pt, at);
        if (at && pt && !at->isError() && !pt->isError() &&
            !isAssignable(pt, at, node->arguments[i]) &&
            !isSliceInitializer(pt, at, node->arguments[i])) {
            emit("E2009", "argument " + std::to_string(i + 1) + " to " + what +
                              " has type " + types_.toString(at) + ", expected " +
                              types_.toString(pt),
                 node->arguments[i].get(), funcValueHint(pt, at));
        }
    }
}

// The hint for passing `value` where `target` is expected, when the mismatch
// is a closure meeting a plain function pointer.
std::string Checker::funcValueHint(Types::TypeRef target, Types::TypeRef value) {
    if (target && value && target->kind == Types::Kind::Function &&
        value->kind == Types::Kind::Closure) {
        return "a capturing lambda is a closure, not a plain function pointer; declare "
               "the parameter as " + types_.toString(types_.closureType(target)) +
               " to accept it";
    }
    return "";
}

Types::TypeRef Checker::coerceToClosure(AST::NodePtr& slot, Types::TypeRef expected,
                                        Types::TypeRef actual) {
    // An `inout T` parameter takes a variable of the caller's, by reference.
    if (slot && expected && actual && expected->kind == Types::Kind::Pointer &&
        expected->isRef && !actual->isError() &&
        !Types::TypeContext::equals(expected, actual)) {
        if (!isAssignable(expected->element, actual, slot) ||
            !Types::TypeContext::equals(expected->element, actual)) {
            return actual;
        }
        if (!isLValue(slot)) {
            emit("E2033", "an inout parameter needs a variable, not a value", slot.get(),
                 "store the value in a local first; the function may change it");
            return expected;
        }
        if (const AST::IdentifierExpr* b = borrowedWriteRoot(slot)) {
            emit("E2023", "'" + b->name + "' is borrowed read-only and cannot be passed as inout",
                 slot.get(), "declare that parameter `inout` too");
        }
        auto addr = std::make_shared<AST::AddressOfExpr>();
        addr->operand = slot;
        addr->forInout = true;
        addr->range = slot->range;
        replaceNode(slot, addr);
        return record(addr.get(), expected);
    }
    // `T? x = value` / `= null`: build the optional.
    if (slot && expected && actual && !actual->isError() &&
        Types::TypeContext::isOptional(expected) &&
        !Types::TypeContext::equals(expected, actual)) {
        Types::TypeRef payload = expected->element;
        AST::NodePtr value;
        if (!isNullType(actual)) {
            Types::TypeRef inner = coerceToClosure(slot, payload, actual);
            if (!inner || !isAssignable(payload, inner, slot)) return actual;
            // A copy of an owning value, except `return local`, which moves it.
            if (!(coercingReturn_ && slot->nodeType() == AST::NodeType::IdentifierExpr &&
                  !borrowedParams_.count(static_cast<AST::IdentifierExpr&>(*slot).name))) {
                rejectImplicitCopy(slot, inner);
            }
            value = slot;
        }
        auto lit = std::make_shared<AST::StructInstantiation>();
        lit->typeName = types_.toString(expected);
        lit->range = slot->range;
        if (value) lit->fieldValues.push_back(AST::FieldValue{"__val", value});
        auto has = std::make_shared<AST::BoolLiteral>();
        has->value = value != nullptr;
        has->range = slot->range;
        record(has.get(), types_.boolType());
        lit->fieldValues.push_back(AST::FieldValue{"__has", has});
        replaceNode(slot, lit);
        return record(lit.get(), expected);
    }
    // `Box<T> b = new T(...)`: a smart pointer (a `[deref]` class whose
    // constructor takes the T*) built from a fresh `new`, which it then owns.
    if (slot && expected && actual && expected->kind == Types::Kind::Class &&
        actual->kind == Types::Kind::Pointer &&
        slot->nodeType() == AST::NodeType::NewExpression) {
        for (const auto& ci : result_.classes) {
            if (ci.name != expected->name) continue;
            if (ci.derefField.empty() || ci.constructorParams.size() != 1 ||
                !Types::TypeContext::equals(ci.constructorParams[0], actual)) {
                break;
            }
            auto call = std::make_shared<AST::FunctionCallExpr>();
            auto callee = std::make_shared<AST::IdentifierExpr>();
            auto origin = genericClassOrigin_.find(ci.name);
            if (origin != genericClassOrigin_.end()) {
                callee->name = origin->second.first;
                call->genericArgs = origin->second.second;
            } else {
                callee->name = ci.name;
            }
            callee->range = slot->range;
            call->callee = callee;
            call->range = slot->range;
            call->arguments.push_back(slot);
            slot = call;
            return checkExpr(slot);
        }
    }
    if (!slot || !expected || !actual || expected->kind != Types::Kind::Closure ||
        actual->kind != Types::Kind::Function || !expected->element ||
        !Types::TypeContext::equals(expected->element, actual)) {
        return actual;
    }
    static int closureCounter = 0;
    const std::string suffix = "_closure_" + std::to_string(closureCounter++);

    // A lambda that captured nothing was lifted as a plain function. Lift a copy
    // of it again, as a closure (its function gains an unused `__env`).
    if (slot->nodeType() == AST::NodeType::Lambda) {
        const auto& lam = static_cast<const AST::LambdaExpr&>(*slot);
        auto again = std::make_shared<AST::LambdaExpr>();
        again->function = AST::cloneFunctionDeclaration(*lam.function);
        again->function->name = lam.function->name + suffix;
        again->function->returnType = "auto";
        again->name = again->function->name;
        again->forceClosure = true;
        again->range = lam.range;
        AST::NodePtr replacement = again;
        replaceNode(slot, replacement);
        return checkExpr(slot);
    }

    // A function named directly: wrap it in a closure that forwards the
    // arguments, `|A a0, B a1| => f(a0, a1)`.
    if (slot->nodeType() == AST::NodeType::IdentifierExpr) {
        const std::string fname = static_cast<const AST::IdentifierExpr&>(*slot).name;
        if (lookupLocal(fname) != nullptr || functionTable_.find(fname) == functionTable_.end()) {
            return actual;   // a func<...> value: its target is not known statically
        }
        auto fn = std::make_shared<AST::FunctionDeclaration>();
        fn->name = "__closure_of_" + fname + suffix;
        fn->hasBody = true;
        fn->returnType = "auto";
        auto call = std::make_shared<AST::FunctionCallExpr>();
        auto callee = std::make_shared<AST::IdentifierExpr>();
        callee->name = fname;
        callee->range = slot->range;
        call->callee = callee;
        call->range = slot->range;
        for (size_t i = 0; i < actual->params.size(); ++i) {
            AST::Parameter p;
            p.name = "__a" + std::to_string(i);
            p.type = types_.toString(actual->params[i]);
            fn->parameters.push_back(p);
            auto arg = std::make_shared<AST::IdentifierExpr>();
            arg->name = p.name;
            arg->range = slot->range;
            call->arguments.push_back(arg);
        }
        if (actual->returnType && !actual->returnType->isVoid()) {
            auto ret = std::make_shared<AST::ReturnStatement>();
            ret->returnValue = call;
            ret->range = slot->range;
            fn->body.push_back(ret);
        } else {
            fn->body.push_back(call);
        }
        auto lam = std::make_shared<AST::LambdaExpr>();
        lam->function = fn;
        lam->name = fn->name;
        lam->forceClosure = true;
        lam->range = slot->range;
        AST::NodePtr replacement = lam;
        replaceNode(slot, replacement);
        return checkExpr(slot);
    }
    return actual;
}

bool Checker::inferGenericArgs(AST::FunctionCallExpr* node, AST::FunctionDeclaration* tmpl) {
    const std::string& name = tmpl->name;
    if (node->arguments.size() != tmpl->parameters.size()) {
        emit("E2008", "wrong number of arguments to '" + name + "': expected " +
                          std::to_string(tmpl->parameters.size()) + ", got " +
                          std::to_string(node->arguments.size()),
             node, "");
        return false;
    }
    const auto& params = tmpl->genericParams;
    auto isParam = [&](const std::string& s) {
        return std::find(params.begin(), params.end(), s) != params.end();
    };
    std::map<std::string, Types::TypeRef> bound;
    std::set<std::string> fromLiteral;   // bound only by a literal: a real type wins
    std::string conflict;

    // Matches a parameter's type spelling against an argument's type, binding
    // the generic parameters it mentions as `T`, `T*`, `T[]` or `T[N]`. Other
    // shapes (`Vector<T>`, tuples, func types) bind nothing.
    std::function<void(std::string, Types::TypeRef, bool)> unify =
        [&](std::string sp, Types::TypeRef t, bool literal) {
            if (!t || t->isError()) return;
            if (sp.rfind("volatile", 0) == 0) sp = sp.substr(8);
            if (isParam(sp)) {
                auto it = bound.find(sp);
                if (it == bound.end() || (fromLiteral.count(sp) && !literal)) {
                    bound[sp] = t;
                    if (literal) fromLiteral.insert(sp);
                    else fromLiteral.erase(sp);
                } else if (!Types::TypeContext::equals(it->second, t) && !literal) {
                    // Two integers of one signedness unify to the wider one, as
                    // the call will widen the narrower argument.
                    Types::TypeRef old = it->second;
                    if (old->kind == Types::Kind::Int && t->kind == Types::Kind::Int &&
                        old->isSigned == t->isSigned) {
                        if (t->bitWidth > old->bitWidth) it->second = t;
                    } else if (conflict.empty()) {
                        conflict = "'" + sp + "' is both " + types_.toString(old) +
                                   " and " + types_.toString(t);
                    }
                }
                return;
            }
            if (sp.size() > 1 && sp.back() == '*' && t->kind == Types::Kind::Pointer) {
                unify(sp.substr(0, sp.size() - 1), t->element, false);
            } else if (sp.size() > 2 && sp.compare(sp.size() - 2, 2, "[]") == 0 &&
                       (t->kind == Types::Kind::Slice || t->kind == Types::Kind::Array)) {
                unify(sp.substr(0, sp.size() - 2), t->element, false);
            } else if (sp.size() > 2 && sp.back() == ']' && t->kind == Types::Kind::Array) {
                const size_t open = sp.rfind('[');
                if (open != std::string::npos) unify(sp.substr(0, open), t->element, false);
            }
        };

    for (size_t i = 0; i < node->arguments.size(); ++i) {
        std::string spelling;
        for (char c : tmpl->parameters[i].type) {
            if (c != ' ') spelling.push_back(c);
        }
        const AST::NodePtr& arg = node->arguments[i];
        const bool literal = isIntLiteral(arg) ||
                             (arg && arg->nodeType() == AST::NodeType::FloatLiteral);
        unify(spelling, arg ? checkExpr(arg) : nullptr, literal);
    }

    if (!conflict.empty()) {
        emit("E2025", "cannot infer the type arguments of '" + name + "': " + conflict,
             node, "write them explicitly, e.g. " + name + "<...>(...)");
        return false;
    }
    std::vector<std::string> args;
    for (const auto& g : params) {
        auto it = bound.find(g);
        if (it == bound.end()) {
            emit("E2025", "cannot infer type argument '" + g + "' of generic function '" +
                              name + "' from its arguments",
                 node, "write it explicitly: " + name + "<...>(...)");
            return false;
        }
        args.push_back(types_.toString(it->second));
    }
    node->genericArgs = std::move(args);
    return true;
}

    Types::TypeRef Checker::checkCall(AST::FunctionCallExpr* node) {
    if (!node) return types_.errorType();

    std::string name;
    AST::ExprAST* calleeNode = node->callee ? node->callee.get() : nullptr;
    if (node->callee) {
        if (node->callee->nodeType() == AST::NodeType::IdentifierExpr) {
            name = static_cast<AST::IdentifierExpr*>(calleeNode)->name;
        } else if (node->callee->nodeType() == AST::NodeType::MemberAccess) {
            auto* m = static_cast<AST::MemberAccessExpr*>(calleeNode);
            if (m->property && m->property->nodeType() == AST::NodeType::IdentifierExpr) {
                name = static_cast<AST::IdentifierExpr*>(m->property.get())->name;
            }
        }
    }

    // Check for UFCS before checking normal free function call
    if (calleeNode && calleeNode->nodeType() == AST::NodeType::MemberAccess) {
        auto* m = static_cast<AST::MemberAccessExpr*>(calleeNode);
        if (!m->computed && m->object && !m->isScope) {
            // If the object is an identifier naming an imported module, this is module::func or module.func, NOT UFCS!
            bool isModuleObject = false;
            if (m->object->nodeType() == AST::NodeType::IdentifierExpr) {
                const std::string& objIdent = static_cast<AST::IdentifierExpr*>(m->object.get())->name;
                // A local of that name is a value, not a module: `io.flush()` on a
                // variable `io` stays a UFCS call even if some module is `io`.
                if (!lookupLocal(objIdent)) {
                    // `import std::str as s`: `s` names the module outright.
                    if (importAliases_.count(objIdent)) isModuleObject = true;
                    for (const auto& imp : moduleImports_) {
                        if (isModuleObject) break;
                        // `import wasi::io` may be qualified by either end of its
                        // path: `io.println` or `wasi.println`.
                        const auto last = imp.rfind("::");
                        const auto first = imp.find("::");
                        if (imp == objIdent ||
                            (last != std::string::npos && imp.substr(last + 2) == objIdent) ||
                            (first != std::string::npos && imp.substr(0, first) == objIdent)) {
                            isModuleObject = true;
                            break;
                        }
                    }
                }
            }

            if (!isModuleObject) {
                auto ufcsRange = functionTable_.equal_range(name);
                if (ufcsRange.first != ufcsRange.second) {
                    Types::TypeRef objType = checkExpr(m->object);
                    if (derefSmartPointer(m, name)) objType = checkExpr(m->object);
                    // A method of the object's class (or of the class it points
                    // to) wins over a free function of the same name: `p.len()`
                    // on a String* must not become str::len(p).
                    bool hasMethod = false;
                    if (objType && !objType->isError()) {
                        Types::TypeRef cls = objType;
                        if (cls->kind == Types::Kind::Pointer && cls->element) cls = cls->element;
                        if (cls->kind == Types::Kind::Class) {
                            for (const auto& ci : result_.classes) {
                                if (ci.name == cls->name) hasMethod = ci.methodMangled.count(name) != 0;
                            }
                        }
                    }
                    if (objType && !objType->isError() && !hasMethod) {
                        for (auto cand = ufcsRange.first; cand != ufcsRange.second; ++cand) {
                            const auto& fn = cand->second;
                            if (fn.paramTypes.size() == node->arguments.size() + 1) {
                                if (isAssignable(fn.paramTypes[0], objType, m->object) ||
                                    isSliceInitializer(fn.paramTypes[0], objType, m->object)) {
                                    auto idCallee = std::make_shared<AST::IdentifierExpr>();
                                    idCallee->name = name;
                                    idCallee->range = m->range;
                                    node->arguments.insert(node->arguments.begin(), m->object);
                                    replaceNode(node->callee, idCallee);
                                    return checkCall(node);
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    for (const auto& arg : node->arguments) checkExpr(arg);

    // Sum-type variant construction: `E.Variant(args)`. The callee is a member
    // access whose object names a sum type; the result is a value of that type.
    if (calleeNode && calleeNode->nodeType() == AST::NodeType::MemberAccess) {
        const SumVariant* variant = nullptr;
        const SumTypeInfo* st = asSumVariantAccess(
            static_cast<AST::MemberAccessExpr*>(calleeNode), &variant);
        if (st) {
            if (!variant) {
                emit("E2018", "'" + name + "' is not a variant of '" + st->name + "'",
                     node, "");
                return record(node, types_.errorType());
            }
            if (node->arguments.size() != variant->payload.size()) {
                emit("E2008", "variant '" + st->name + "." + variant->name +
                                  "' expects " + std::to_string(variant->payload.size()) +
                                  " field(s), got " +
                                  std::to_string(node->arguments.size()),
                     node, "");
            } else {
                for (size_t i = 0; i < node->arguments.size(); ++i) {
                    Types::TypeRef at = checkExpr(node->arguments[i]);
                    Types::TypeRef pt = variant->payload[i];
                    if (at && pt && !at->isError() && !pt->isError() &&
                        !isAssignable(pt, at, node->arguments[i])) {
                        emit("E2009", "payload " + std::to_string(i + 1) + " of '" +
                                          st->name + "." + variant->name +
                                          "' has type " + types_.toString(at) +
                                          ", expected " + types_.toString(pt),
                             node->arguments[i].get(), funcValueHint(pt, at));
                    }
                }
            }
            return record(node, types_.namedType(Types::Kind::Struct, st->name));
        }
    }

    if (name.empty()) {
        if (node->callee) checkExpr(node->callee);
        return record(node, types_.errorType());
    }

    {
        Types::TypeRef intrinsic = nullptr;
        if (checkIntrinsicCall(node, name, intrinsic)) {
            return record(node, intrinsic ? intrinsic : types_.voidType());
        }
    }

    // Inside a generic body, type arguments may name its own parameters
    // (`Vector<T>()`, `pick<T>(...)`). This node belongs to the instantiation's
    // own copy of the body, so spell them concretely in place.
    if (!currentSubst_.empty()) {
        for (auto& a : node->genericArgs) {
            for (const auto& [g, gt] : currentSubst_) {
                if (gt) a = substituteSpelling(a, g, types_.toString(gt));
            }
        }
    }

    // A generic function called without type arguments: infer them from the
    // arguments, then continue exactly as if they had been written.
    if (calleeNode && calleeNode->nodeType() == AST::NodeType::IdentifierExpr &&
        node->genericArgs.empty() && lookupLocal(name) == nullptr) {
        auto tIt = genericTemplates_.find(name);
        if (tIt != genericTemplates_.end() &&
            functionTable_.find(name) == functionTable_.end()) {
            if (!inferGenericArgs(node, tIt->second)) {
                return record(node, types_.errorType());
            }
        }
    }

    if (calleeNode && calleeNode->nodeType() == AST::NodeType::IdentifierExpr &&
        !node->genericArgs.empty()) {
        auto tIt = genericTemplates_.find(name);
        if (tIt != genericTemplates_.end()) {
            AST::FunctionDeclaration* tmpl = tIt->second;

            if (node->genericArgs.size() != tmpl->genericParams.size()) {
                emit("E2008",
                     "wrong number of type arguments to generic function '" + name +
                         "': expected " + std::to_string(tmpl->genericParams.size()) +
                         ", got " + std::to_string(node->genericArgs.size()),
                     node, "");
                return record(node, types_.errorType());
            }

            std::vector<std::string> concreteSpellings(node->genericArgs);
            std::map<std::string, std::string> subSpelling;
            for (size_t i = 0; i < tmpl->genericParams.size(); ++i) {
                subSpelling[tmpl->genericParams[i]] = node->genericArgs[i];
            }

            auto substituteAll = [&](const std::string& spelling) -> std::string {
                std::string out = spelling;
                for (const auto& g : tmpl->genericParams) {
                    out = substituteSpelling(out, g, subSpelling[g]);
                }
                return out;
            };

            std::vector<Types::TypeRef> paramTypes;
            std::vector<std::string> paramNames;
            for (const auto& p : tmpl->parameters) {
                paramNames.push_back(p.name);
                paramTypes.push_back(
                    resolveTypeSpelling(substituteAll(p.type), node));
            }
            Types::TypeRef returnType =
                tmpl->returnType.empty()
                    ? types_.voidType()
                    : resolveTypeSpelling(substituteAll(tmpl->returnType), node);

            if (node->arguments.size() != paramTypes.size()) {
                emit("E2008", "wrong number of arguments to '" + name +
                                  "': expected " + std::to_string(paramTypes.size()) +
                                  ", got " + std::to_string(node->arguments.size()),
                     node, "");
            } else {
                for (size_t i = 0; i < node->arguments.size(); ++i) {
                    Types::TypeRef at = node->arguments[i]
                                            ? checkExpr(node->arguments[i])
                                            : types_.errorType();
                    Types::TypeRef pt = paramTypes[i];
                    at = coerceToClosure(node->arguments[i], pt, at);
                    if (at && pt && !at->isError() && !pt->isError() &&
                        !isAssignable(pt, at, node->arguments[i]) &&
                        !isSliceInitializer(pt, at, node->arguments[i])) {
                        emit("E2009", "argument " + std::to_string(i + 1) + " to '" +
                                          name + "' has type " + types_.toString(at) +
                                          ", expected " + types_.toString(pt),
                             node->arguments[i].get(), funcValueHint(pt, at));
                    }
                }
            }

            // `[send(T, ...)]`: those type arguments move to another thread.
            for (const auto& a : tmpl->attributes) {
                if (a.name != "send") continue;
                std::string list = a.value;
                size_t pos = 0;
                while (pos <= list.size()) {
                    size_t comma = list.find(',', pos);
                    std::string g = list.substr(pos, comma == std::string::npos
                                                         ? std::string::npos
                                                         : comma - pos);
                    pos = comma == std::string::npos ? list.size() + 1 : comma + 1;
                    for (size_t i = 0; i < tmpl->genericParams.size(); ++i) {
                        if (tmpl->genericParams[i] != g) continue;
                        Types::TypeRef t = resolveTypeSpelling(node->genericArgs[i], node);
                        std::string why;
                        if (!isSendType(t, why)) {
                            emit("E2034", "'" + name + "' moves its " + g +
                                              " to another thread, and " +
                                              types_.toString(t) + " cannot go: " + why,
                                 node, "pass values the thread owns: numbers, structs, "
                                       "String, Vector, Box; not pointers, slices or Shared");
                        }
                    }
                }
            }

            std::string mangled =
                Sema::mangleGenericInstance(name, node->genericArgs);

            bool exists = false;
            for (const auto& gi : result_.genericInstantiations) {
                if (gi.mangledName == mangled) {
                    exists = true;
                    break;
                }
            }
            if (!exists) {
                GenericInstantiation inst;
                inst.templateName = name;
                inst.templateDecl = tmpl;
                inst.typeArgs = node->genericArgs;
                inst.mangledName = mangled;
                inst.paramTypes = paramTypes;
                inst.paramNames = paramNames;
                inst.returnType = returnType;
                inst.decl = AST::cloneFunctionDeclaration(*tmpl);
                result_.genericInstantiations.push_back(std::move(inst));
            }

            result_.callTargets[node] = mangled;
            return record(node, returnType);
        }
    }

    if (calleeNode && calleeNode->nodeType() == AST::NodeType::IdentifierExpr &&
        !node->genericArgs.empty() &&
        genericClassTemplates_.find(name) != genericClassTemplates_.end()) {
        std::string mangled = instantiateGenericClass(name, node->genericArgs, node);
        if (mangled.empty()) {
            return record(node, types_.errorType());
        }
        for (const auto& ci : result_.classes) {
            if (ci.name != mangled) continue;
            if (!ci.constructorMangled.empty()) {
                if (node->arguments.size() != ci.constructorParams.size()) {
                    emit("E2008", "wrong number of arguments to constructor '" +
                                      name + "': expected " +
                                      std::to_string(ci.constructorParams.size()) +
                                      ", got " +
                                      std::to_string(node->arguments.size()),
                         node, "");
                } else {
                    for (size_t i = 0; i < node->arguments.size(); ++i) {
                        Types::TypeRef at = node->arguments[i]
                                                ? checkExpr(node->arguments[i])
                                                : types_.errorType();
                        Types::TypeRef pt = ci.constructorParams[i];
                        at = coerceToClosure(node->arguments[i], pt, at);
                        if (at && pt && !at->isError() && !pt->isError() &&
                            !isAssignable(pt, at, node->arguments[i]) &&
                            !isSliceInitializer(pt, at, node->arguments[i])) {
                            emit("E2009", "argument " + std::to_string(i + 1) +
                                              " to constructor '" + name +
                                              "' has type " + types_.toString(at) +
                                              ", expected " + types_.toString(pt),
                                 node->arguments[i].get(), funcValueHint(pt, at));
                        }
                    }
                }
                result_.callTargets[node] = ci.constructorMangled;
            }
            return record(node, types_.namedType(Types::Kind::Class, mangled));
        }
        return record(node, types_.namedType(Types::Kind::Class, mangled));
    }

    if (calleeNode && calleeNode->nodeType() == AST::NodeType::IdentifierExpr) {
        for (const auto& ci : result_.classes) {
            if (ci.name == name) {
                if (!ci.constructorMangled.empty()) {
                    checkCallArguments(node, "constructor '" + name + "'",
                                       ci.constructorParams, 0);
                }
                return record(node, types_.namedType(Types::Kind::Class, name));
            }
        }
    }

    if (calleeNode && calleeNode->nodeType() == AST::NodeType::MemberAccess) {
        auto* m = static_cast<AST::MemberAccessExpr*>(calleeNode);
        if (!m->computed && m->object) {
            Types::TypeRef objType = nullptr;
            if (m->object->nodeType() == AST::NodeType::IdentifierExpr) {
                auto* idn = static_cast<AST::IdentifierExpr*>(m->object.get());
                if (idn->name == "this" && currentThis_) {
                    objType = currentThis_;
                } else {
                    objType = lookupLocal(idn->name);
                }
            } else if (isScopePath(m->object.get())) {
                objType = nullptr;
            } else {
                objType = checkExpr(m->object);
            }
            if (objType && objType->kind == Types::Kind::Class &&
                derefSmartPointer(m, name)) {
                objType = checkExpr(m->object);
            }
            if (Types::TypeContext::isOptional(objType)) {
                emit("E2030", "this may be null: it is a " + types_.toString(objType),
                     m->object.get(),
                     "use `?." + name + "(...)` to call it only when it is not null, `!!` to "
                     "assert that it is not, or check `!= null` first");
                return record(node, types_.errorType());
            }
            Types::TypeRef classType = objType;
            if (classType && classType->kind == Types::Kind::Pointer && classType->element) {
                classType = classType->element;
            }
            if (classType && classType->kind == Types::Kind::Class) {
                checkExpr(m->object);
                for (const auto& ci : result_.classes) {
                    if (ci.name == classType->name) {
                        auto it = ci.methodMangled.find(name);
                        if (it != ci.methodMangled.end()) {
                            if (const FunctionInfo* fn = findFunctionByMangled(it->second)) {
                                // paramTypes[0] is `this`.
                                checkCallArguments(node, "method '" + name + "'",
                                                   fn->paramTypes, 1);
                                return record(node, fn->returnType ? fn->returnType
                                                                   : types_.voidType());
                            }
                            return record(node, types_.voidType());
                        }
                        // Fall through to UFCS if class has no method by this name
                        break;
                    }
                }
            }

            // Uniform Function Call Syntax (UFCS):
            // Rewrite `obj.func(args...)` to `func(obj, args...)` when `obj` is NOT a scope/module path
            // and `func` is a declared free function whose first parameter accepts `obj`.
            if (!m->isScope && !isScopePath(m->object.get())) {
                auto ufcsRange = functionTable_.equal_range(name);
                if (ufcsRange.first != ufcsRange.second) {
                    objType = checkExpr(m->object);
                    if (objType && !objType->isError()) {
                        for (auto cand = ufcsRange.first; cand != ufcsRange.second; ++cand) {
                            const auto& fn = cand->second;
                            if (fn.paramTypes.size() == node->arguments.size() + 1) {
                                if (isAssignable(fn.paramTypes[0], objType, m->object) ||
                                    isSliceInitializer(fn.paramTypes[0], objType, m->object)) {
                                    auto idCallee = std::make_shared<AST::IdentifierExpr>();
                                    idCallee->name = name;
                                    idCallee->range = m->range;
                                    node->arguments.insert(node->arguments.begin(), m->object);
                                    replaceNode(node->callee, idCallee);
                                    return checkCall(node);
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // Calling a function-typed local variable (e.g. a lambda stored in `auto f`):
    // `f(args)` is an indirect call whose result type is the function's return
    // type. Arguments were already checked at the top of checkCall.
    if (calleeNode && calleeNode->nodeType() == AST::NodeType::IdentifierExpr) {
        Types::TypeRef vt = lookupLocal(name);
        if (vt && vt->kind == Types::Kind::Closure) vt = vt->element;
        // Pointer-to-function: unwrap the pointer to get the callable signature.
        if (vt && vt->kind == Types::Kind::Pointer && vt->element &&
            vt->element->kind == Types::Kind::Function) {
            vt = vt->element;
        }
        if (vt && vt->kind == Types::Kind::Function) {
            if (node->arguments.size() != vt->params.size()) {
                emit("E2008", "wrong number of arguments to '" + name +
                                  "': expected " + std::to_string(vt->params.size()) +
                                  ", got " + std::to_string(node->arguments.size()),
                     node, "");
            }
            return record(node, vt->returnType ? vt->returnType : types_.voidType());
        }
    }

    auto range = functionTable_.equal_range(name);
    if (range.first == range.second) {
        if (!alreadyErrored(node)) {
            emit("E2002", "call to unknown function '" + name + "'", node,
                 "the function is not declared or imported");
            markErrored(node);
        }
        return record(node, types_.errorType());
    }

    const FunctionInfo* fn = &range.first->second;

    // Disambiguate overloaded names by owning module. Free functions mangle as
    // `<module>_<func>`, so we can prefer the candidate that belongs to the most
    // specific module:
    //   - For `qualifier.func(...)` (member-access callee, e.g. windows.print),
    //     prefer the function from module `qualifier`.
    //   - For a bare `func(...)` call, prefer the function from the module being
    //     analyzed (so a module's internal calls bind to its own functions even
    //     when an imported module exports the same name, e.g. std::io.print vs
    //     windows::io.print).
    {
        std::string preferModule;
        if (calleeNode && calleeNode->nodeType() == AST::NodeType::MemberAccess) {
            auto* m = static_cast<AST::MemberAccessExpr*>(calleeNode);
            if (m->object && m->object->nodeType() == AST::NodeType::IdentifierExpr) {
                preferModule = resolveModuleQualifier(
                    static_cast<AST::IdentifierExpr*>(m->object.get())->name);
            }
        } else if (calleeNode &&
                   calleeNode->nodeType() == AST::NodeType::IdentifierExpr) {
            preferModule = result_.moduleName;
        }
        bool preferred = false;
        if (!preferModule.empty()) {
            const std::string wanted = Sema::mangleFunction(preferModule, name);
            for (auto cand = range.first; cand != range.second; ++cand) {
                if (cand->second.mangledName == wanted) {
                    fn = &cand->second;
                    preferred = true;
                    break;
                }
            }
        }
        // A bare call that no definition of this module claims, but that two
        // imported modules both export: the first import wins, so the result
        // depends on the order of the imports. Say so.
        if (!preferred && calleeNode &&
            calleeNode->nodeType() == AST::NodeType::IdentifierExpr) {
            std::set<std::string> owners;
            for (auto cand = range.first; cand != range.second; ++cand) {
                const std::string& m = cand->second.mangledName.empty()
                                           ? cand->second.name : cand->second.mangledName;
                owners.insert(m);
            }
            if (owners.size() > 1 && !alreadyErrored(node)) {
                std::string list;
                for (const auto& o : owners) list += (list.empty() ? "" : ", ") + o;
                emitWarning("W2002", "call to '" + name + "' is ambiguous: " + list +
                                         " all match; using " +
                                         (fn->mangledName.empty() ? fn->name : fn->mangledName),
                            node, "qualify the call with its module, e.g. module." + name + "(...)");
            }
        }
    }

    if (node->arguments.size() != fn->paramTypes.size()) {
        emit("E2008", "wrong number of arguments to '" + name + "': expected " +
                          std::to_string(fn->paramTypes.size()) + ", got " +
                          std::to_string(node->arguments.size()),
             node, "");
    } else {
        for (size_t i = 0; i < node->arguments.size(); ++i) {
            Types::TypeRef at = node->arguments[i] ? checkExpr(node->arguments[i])
                                                   : types_.errorType();
            Types::TypeRef pt = fn->paramTypes[i];
            at = coerceToClosure(node->arguments[i], pt, at);
            if (at && pt && !at->isError() && !pt->isError() &&
                !isAssignable(pt, at, node->arguments[i]) &&
                !isSliceInitializer(pt, at, node->arguments[i])) {
                emit("E2009", "argument " + std::to_string(i + 1) + " to '" + name +
                                  "' has type " + types_.toString(at) + ", expected " +
                                  types_.toString(pt),
                     node->arguments[i].get(), funcValueHint(pt, at));
            }
        }
    }

    if (fn->isUnsafe && !inUnsafe_) {
        emit("E2013", "calling unsafe function '" + name + "' outside an unsafe context",
             node, "wrap the call in `unsafe { ... }` or mark the caller unsafe(on)");
    }

    // Record the resolved symbol so the backend can lower the call to the exact
    // function sema picked. This is essential for module-qualified calls (e.g.
    // `io.print(...)`) whose MemberAccess callee the selector cannot resolve on
    // its own, and for disambiguating same-named functions from different
    // modules (the selector's fallback would otherwise pick the first match by
    // source name).
    result_.callTargets[node] =
        fn->mangledName.empty() ? fn->name : fn->mangledName;

    if (fn->isComptime) {
        result_.comptimeCalls.push_back(node);
    }

    return record(node, fn->returnType ? fn->returnType : types_.voidType());
}

bool Checker::checkIntrinsicCall(AST::FunctionCallExpr* node, const std::string& name,
                                 Types::TypeRef& out) {
    auto requireUnsafe = [&](const char* what) {
        if (!inUnsafe_) {
            emit("E2013",
                 std::string(what) + " requires an unsafe context", node,
                 "wrap the call in `unsafe { ... }` or mark the function unsafe(on)");
        }
    };
    auto genericType = [&]() -> Types::TypeRef {
        if (!node->genericArgs.empty()) {
            return resolveTypeSpelling(node->genericArgs.front(), node);
        }
        return types_.voidType();
    };

    if (name == "asm") {
        requireUnsafe("inline assembly");
        out = node->genericArgs.empty() ? types_.voidType() : genericType();
        return true;
    }
    if (name == "volatileLoad") {
        requireUnsafe("volatile load");
        out = genericType();
        return true;
    }
    if (name == "volatileStore") {
        requireUnsafe("volatile store");
        out = types_.voidType();
        return true;
    }
    if (name == "atomicLoad" || name == "atomicFetchAdd") {
        requireUnsafe("atomic operation");
        out = genericType();
        return true;
    }
    if (name == "atomicStore" || name == "atomicFence") {
        requireUnsafe("atomic operation");
        out = types_.voidType();
        return true;
    }
    if (name == "atomicCompareExchange") {
        requireUnsafe("atomic operation");
        out = types_.boolType();
        return true;
    }
    if (name == "fnCall") {
        requireUnsafe("indirect call");
        out = node->genericArgs.empty() ? types_.voidType() : genericType();
        return true;
    }
    return false;
}

Types::TypeRef Checker::checkBuiltin(AST::BuiltinCallExpr* node) {
    if (!node) return types_.errorType();
    std::vector<Types::TypeRef> argTypes;
    argTypes.reserve(node->arguments.size());
    for (const auto& arg : node->arguments) argTypes.push_back(checkExpr(arg));

    Builtins::Builtin id = Builtins::lookup(node->name);
    if (id == Builtins::Builtin::Unknown) {
        emit("E2002", "unknown builtin '@" + node->name + "'", node, "");
        return record(node, types_.errorType());
    }
    const Builtins::BuiltinSpec& spec = Builtins::spec(id);
    int argc = static_cast<int>(node->arguments.size());
    if (argc < spec.minArgs || (spec.maxArgs >= 0 && argc > spec.maxArgs)) {
        emit("E2008", "@" + node->name + " expects " + std::to_string(spec.minArgs) +
                          (spec.maxArgs < 0 ? "+" : ".." + std::to_string(spec.maxArgs)) +
                          " arguments, got " + std::to_string(argc),
             node, "");
    }
    if (spec.requiresUnsafe && !inUnsafe_) {
        emit("E2013", "@" + node->name + " requires an unsafe context", node,
             "wrap this in `unsafe { ... }` or mark the function unsafe(on)");
    }
    switch (id) {
        case Builtins::Builtin::Hash: {
            // @hash(s): 64-bit hash of a NUL-terminated `text` (or byte pointer).
            // A string-literal argument is folded at compile time in the backend.
            if (!argTypes.empty()) {
                Types::TypeRef at = argTypes.front();
                if (at && !at->isError() && !at->isPointerLike()) {
                    emit("E2016", "@hash requires a text or pointer argument", node,
                         "pass a `text` value or a byte pointer");
                }
            }
            return record(node, types_.intType(64, false));
        }
        case Builtins::Builtin::Malloc:
        case Builtins::Builtin::Realloc:
            return record(node, types_.pointerType(types_.intType(8, false)));
        case Builtins::Builtin::Utf16:
            if (node->arguments.empty() ||
                node->arguments.front()->nodeType() != AST::NodeType::StringLiteral) {
                emit("E2016", "@utf16 requires a string literal argument", node,
                     "e.g. @utf16(\"EFI\\\\BOOT\\\\KERNEL.EFI\")");
            } else {
                auto* lit = static_cast<AST::StringLiteral*>(node->arguments.front().get());
                if (lit->hasInterpolation) {
                    emit("E2016", "@utf16 does not accept an interpolated string", node,
                         "the wide string must be a compile-time constant");
                }
            }
            return record(node, types_.pointerType(types_.intType(16, false)));
        case Builtins::Builtin::EmbedFile: {
            if (node->arguments.empty() ||
                node->arguments.front()->nodeType() != AST::NodeType::StringLiteral) {
                emit("E2016", "@embedFile requires a string literal file path", node,
                     "e.g. @embedFile(\"path/to/file.txt\")");
            }
            return record(node, types_.textType());
        }
        case Builtins::Builtin::EmbedBytes: {
            if (node->arguments.empty() ||
                node->arguments.front()->nodeType() != AST::NodeType::StringLiteral) {
                emit("E2016", "@embedBytes requires a string literal file path", node,
                     "e.g. @embedBytes(\"path/to/file.bin\")");
            }
            return record(node, types_.sliceType(types_.intType(8, false)));
        }
        // Generic value operations, so that one container body is right for
        // every element type: they behave as plain copies/stores for a type that
        // owns nothing, and run clone/destructors for one that does.
        case Builtins::Builtin::Clone: {
            // @clone(x): an independent copy of x. For an owning class this is
            // `x.clone()`; otherwise a plain copy.
            Types::TypeRef t = argTypes.empty() ? nullptr : argTypes.front();
            if (!t || t->isError()) return record(node, types_.errorType());
            // A struct, tuple or array holding an owning class is cloned field by
            // field: `S{ a: @clone(x.a), ... }`, `(@clone(x.0), ...)`,
            // `[@clone(x[0]), ...]`.
            // An optional: `src?.(@clone(__it))`, its payload cloned when there.
            if (isOwningType(t) && Types::TypeContext::isOptional(t)) {
                auto it = std::make_shared<AST::IdentifierExpr>();
                it->name = "__it";
                it->range = node->range;
                auto c = std::make_shared<AST::BuiltinCallExpr>();
                c->name = "clone";
                c->arguments.push_back(it);
                c->range = node->range;
                auto oe = std::make_shared<AST::OptionalExpr>();
                oe->op = "?.";
                oe->subject = node->arguments.front();
                oe->binder = "__it";
                oe->body = c;
                oe->range = node->range;
                replaceNode(node->lowered, oe);
                Types::TypeRef lt = checkExpr(node->lowered);
                return record(node, lt && !lt->isError() ? t : types_.errorType());
            }
            if (isOwningType(t) && t->kind != Types::Kind::Class) {
                const AST::NodePtr& src = node->arguments.front();
                auto cloneOf = [&](AST::NodePtr part) {
                    auto c = std::make_shared<AST::BuiltinCallExpr>();
                    c->name = "clone";
                    c->arguments.push_back(std::move(part));
                    c->range = node->range;
                    return c;
                };
                auto member = [&](const std::string& name) {
                    auto prop = std::make_shared<AST::IdentifierExpr>();
                    prop->name = name;
                    prop->range = node->range;
                    auto m = std::make_shared<AST::MemberAccessExpr>();
                    m->object = src;
                    m->property = prop;
                    m->range = node->range;
                    return m;
                };
                if (t->kind == Types::Kind::Struct) {
                    auto lit = std::make_shared<AST::StructInstantiation>();
                    lit->typeName = t->name;
                    lit->range = node->range;
                    for (const auto& si : result_.structs) {
                        if (si.name != t->name) continue;
                        for (const auto& f : si.fields) {
                            lit->fieldValues.push_back({f.first, cloneOf(member(f.first))});
                        }
                    }
                    replaceNode(node->lowered, lit);
                } else if (t->kind == Types::Kind::Tuple) {
                    auto lit = std::make_shared<AST::TupleLiteral>();
                    lit->range = node->range;
                    for (size_t i = 0; i < t->params.size(); ++i) {
                        lit->elements.push_back(cloneOf(member(std::to_string(i))));
                    }
                    replaceNode(node->lowered, lit);
                } else {
                    auto lit = std::make_shared<AST::ArrayLiteral>();
                    lit->range = node->range;
                    for (std::int64_t i = 0; i < t->arrayLength; ++i) {
                        auto idx = std::make_shared<AST::IntegerLiteral>();
                        idx->raw = std::to_string(i);
                        idx->value = Utilities::Int128(i);
                        idx->range = node->range;
                        auto m = std::make_shared<AST::MemberAccessExpr>();
                        m->object = src;
                        m->property = idx;
                        m->computed = true;
                        m->range = node->range;
                        lit->elements.push_back(cloneOf(m));
                    }
                    replaceNode(node->lowered, lit);
                }
                Types::TypeRef lt = checkExpr(node->lowered);
                // An array literal is typed from its first element; it is t.
                if (t->kind == Types::Kind::Array) record(node->lowered.get(), t);
                return record(node, lt && !lt->isError() ? t : types_.errorType());
            }
            if (isOwningType(t)) {
                bool hasClone = false;
                for (const auto& ci : result_.classes) {
                    if (ci.name == t->name) hasClone = ci.methodMangled.count("clone") != 0;
                }
                if (!hasClone) {
                    if (!instantiationContext_.empty() &&
                        !copyReportedContexts_.insert(instantiationContext_).second) {
                        return record(node, types_.errorType());
                    }
                    const std::string cls = types_.toString(t);
                    emit("E2024", "cannot copy " + cls + ": class " + cls +
                                      " owns resources and has no clone method" +
                                      (instantiationContext_.empty()
                                           ? std::string()
                                           : " (needed by " + instantiationContext_ + ")"),
                         instantiationSite_ ? instantiationSite_ : node,
                         "declare `fun clone() -> " + cls + "` in class " + cls +
                             ", or store pointers to it");
                    return record(node, types_.errorType());
                }
                auto prop = std::make_shared<AST::IdentifierExpr>();
                prop->name = "clone";
                prop->range = node->range;
                auto member = std::make_shared<AST::MemberAccessExpr>();
                member->object = node->arguments.front();
                member->property = prop;
                member->range = node->range;
                auto call = std::make_shared<AST::FunctionCallExpr>();
                call->callee = member;
                call->range = node->range;
                replaceNode(node->lowered, call);
                checkExpr(node->lowered);
            }
            return record(node, t);
        }
        case Builtins::Builtin::Take: {
            // @take(p): moves the T out of *p. The storage is left logically
            // uninitialized: nothing destroys it until something is placed there.
            Types::TypeRef t = argTypes.empty() ? nullptr : argTypes.front();
            if (!t || t->isError()) return record(node, types_.errorType());
            if (t->kind != Types::Kind::Pointer || !t->element) {
                emit("E2016", "@take requires a pointer argument", node,
                     "pass the address of the element to move out, e.g. `@take(p + i)`");
                return record(node, types_.errorType());
            }
            auto deref = std::make_shared<AST::DereferenceExpr>();
            deref->operand = node->arguments.front();
            deref->range = node->range;
            replaceNode(node->lowered, deref);
            checkExpr(node->lowered);
            return record(node, t->element);
        }
        case Builtins::Builtin::Place: {
            // @place(p, v): constructs *p from v without destroying what was there
            // (raw storage). v must be a fresh value, as for any initialization.
            Types::TypeRef t = argTypes.empty() ? nullptr : argTypes.front();
            if (!t || t->isError()) return record(node, types_.voidType());
            if (t->kind != Types::Kind::Pointer || !t->element) {
                emit("E2016", "@place requires a pointer as its first argument", node,
                     "pass the address of the slot to initialize, e.g. `@place(p + i, v)`");
                return record(node, types_.voidType());
            }
            if (node->arguments.size() < 2) return record(node, types_.voidType());
            auto deref = std::make_shared<AST::DereferenceExpr>();
            deref->operand = node->arguments[0];
            deref->range = node->range;
            auto assign = std::make_shared<AST::AssignmentExpr>();
            assign->target = deref;
            assign->value = node->arguments[1];
            assign->initializes = true;
            assign->range = node->range;
            replaceNode(node->lowered, assign);
            checkAssignment(assign.get());
            return record(node, types_.voidType());
        }
        case Builtins::Builtin::Destroy: {
            // @destroy(p[, n]): destroys the T at p (or the n Ts from p). Nothing
            // happens for a type that owns nothing.
            Types::TypeRef t = argTypes.empty() ? nullptr : argTypes.front();
            if (t && !t->isError() && (t->kind != Types::Kind::Pointer || !t->element)) {
                emit("E2016", "@destroy requires a pointer as its first argument", node,
                     "pass the address of the value to destroy");
            }
            if (argTypes.size() >= 2 && argTypes[1] && !argTypes[1]->isError() &&
                !argTypes[1]->isInteger()) {
                emit("E2016", "@destroy's count must be an integer", node, "");
            }
            return record(node, types_.voidType());
        }
        default:
            return record(node, types_.voidType());
    }
}

Types::TypeRef Checker::checkCast(AST::CastExpr* node) {
    if (!node) return types_.errorType();
    Types::TypeRef from = node->expression ? checkExpr(node->expression)
                                           : types_.errorType();
    Types::TypeRef to = resolveTypeSpelling(node->targetType, node);

    auto isPtrish = [](Types::TypeRef t) {
        return t && (t->kind == Types::Kind::Pointer || t->kind == Types::Kind::Text ||
                     t->kind == Types::Kind::Function);
    };
    // Closures and objects are pointers underneath: a cast that makes one from
    // anything else (an integer, a pointer, a closure of another signature)
    // forges it, and calling a forged closure jumps wherever its bits say.
    auto isHandle = [](Types::TypeRef t) {
        return t && (t->kind == Types::Kind::Closure || t->kind == Types::Kind::Object);
    };
    bool forgesHandle = from && from->kind != Types::Kind::Error &&
                        (isHandle(from) || isHandle(to)) && !Types::TypeContext::equals(from, to) &&
                        !(from && to && from->kind == Types::Kind::Object &&
                          to->kind == Types::Kind::Object);
    bool reinterpreting = isPtrish(from) || isPtrish(to) || forgesHandle;
    if (reinterpreting && !inUnsafe_) {
        emit("E2013", "cast<" + node->targetType + "> requires an unsafe context", node,
             "pointer casts must be inside `unsafe { ... }` or an unsafe(on) function");
    }
    return record(node, to);
}

namespace {

void collectCapturesInNode(AST::NodePtr& node,
                            const std::set<std::string>& paramNames,
                            std::set<std::string>& captures);

void collectCapturesInList(AST::NodeList& body,
                            const std::set<std::string>& paramNames,
                            std::set<std::string>& captures) {
    for (auto& stmt : body) collectCapturesInNode(stmt, paramNames, captures);
}

void collectCapturesInNode(AST::NodePtr& node,
                            const std::set<std::string>& paramNames,
                            std::set<std::string>& captures) {
    if (!node) return;
    switch (node->nodeType()) {
        case AST::NodeType::IdentifierExpr: {
            auto& id = static_cast<AST::IdentifierExpr&>(*node);
            if (paramNames.count(id.name)) return;
            captures.insert(id.name);
            return;
        }
        case AST::NodeType::FunctionCall: {
            auto& c = static_cast<AST::FunctionCallExpr&>(*node);
            collectCapturesInNode(c.callee, paramNames, captures);
            collectCapturesInList(c.arguments, paramNames, captures);
            return;
        }
        case AST::NodeType::BuiltinCall: {
            auto& b = static_cast<AST::BuiltinCallExpr&>(*node);
            collectCapturesInList(b.arguments, paramNames, captures);
            return;
        }
        case AST::NodeType::BinaryOperation: {
            auto& b = static_cast<AST::BinaryOperationExpr&>(*node);
            collectCapturesInNode(b.lhs, paramNames, captures);
            collectCapturesInNode(b.rhs, paramNames, captures);
            return;
        }
        case AST::NodeType::EqualityCheck: {
            auto& e = static_cast<AST::EqualityCheckExpr&>(*node);
            collectCapturesInNode(e.left, paramNames, captures);
            collectCapturesInNode(e.right, paramNames, captures);
            return;
        }
        case AST::NodeType::LogicalOperation: {
            auto& l = static_cast<AST::LogicalOperationExpr&>(*node);
            collectCapturesInNode(l.left, paramNames, captures);
            collectCapturesInNode(l.right, paramNames, captures);
            return;
        }
        case AST::NodeType::UnaryExpr: {
            auto& u = static_cast<AST::UnaryExpr&>(*node);
            collectCapturesInNode(u.operand, paramNames, captures);
            return;
        }
        case AST::NodeType::CastExpr: {
            auto& c = static_cast<AST::CastExpr&>(*node);
            collectCapturesInNode(c.expression, paramNames, captures);
            return;
        }
        case AST::NodeType::MemberAccess: {
            auto& m = static_cast<AST::MemberAccessExpr&>(*node);
            collectCapturesInNode(m.object, paramNames, captures);
            if (m.computed) collectCapturesInNode(m.property, paramNames, captures);
            return;
        }
        case AST::NodeType::DereferenceExpr: {
            auto& d = static_cast<AST::DereferenceExpr&>(*node);
            collectCapturesInNode(d.operand, paramNames, captures);
            return;
        }
        case AST::NodeType::AddressOfExpr: {
            auto& a = static_cast<AST::AddressOfExpr&>(*node);
            collectCapturesInNode(a.operand, paramNames, captures);
            return;
        }
        case AST::NodeType::ReturnStatement: {
            auto& r = static_cast<AST::ReturnStatement&>(*node);
            if (r.returnValue) collectCapturesInNode(r.returnValue, paramNames, captures);
            return;
        }
        case AST::NodeType::AssignmentExpr: {
            auto& a = static_cast<AST::AssignmentExpr&>(*node);
            collectCapturesInNode(a.target, paramNames, captures);
            collectCapturesInNode(a.value, paramNames, captures);
            return;
        }
        case AST::NodeType::IfStatement: {
            auto& i = static_cast<AST::IfStatement&>(*node);
            collectCapturesInNode(i.condition, paramNames, captures);
            collectCapturesInList(i.consequent, paramNames, captures);
            if (!i.alternate.empty())
                collectCapturesInList(i.alternate, paramNames, captures);
            return;
        }
        case AST::NodeType::WhileLoop: {
            auto& w = static_cast<AST::WhileLoop&>(*node);
            collectCapturesInNode(w.condition, paramNames, captures);
            collectCapturesInList(w.body, paramNames, captures);
            return;
        }
        case AST::NodeType::ForLoop: {
            auto& f = static_cast<AST::ForLoop&>(*node);
            if (f.isRange) {
                collectCapturesInNode(f.rangeStart, paramNames, captures);
                collectCapturesInNode(f.rangeEnd, paramNames, captures);
            } else {
                collectCapturesInNode(f.iterable, paramNames, captures);
            }
            collectCapturesInList(f.body, paramNames, captures);
            return;
        }
        case AST::NodeType::SwitchStatement: {
            auto& s = static_cast<AST::SwitchStatement&>(*node);
            collectCapturesInNode(s.subject, paramNames, captures);
            for (auto& arm : s.arms)
                collectCapturesInList(arm.body, paramNames, captures);
            return;
        }
        case AST::NodeType::VariableDeclaration: {
            auto& d = static_cast<AST::VariableDeclarationExpr&>(*node);
            if (d.initialValue)
                collectCapturesInNode(d.initialValue, paramNames, captures);
            return;
        }
        case AST::NodeType::UnsafeBlock: {
            auto& u = static_cast<AST::UnsafeBlock&>(*node);
            collectCapturesInList(u.body, paramNames, captures);
            return;
        }
        default:
            return;
    }
}

void transformCaptureList(AST::NodeList& body,
                           const std::set<std::string>& captureSet,
                           const std::string& envName);

AST::NodePtr transformCaptureRef(AST::NodePtr node,
                                  const std::set<std::string>& captureSet,
                                  const std::string& envName) {
    if (!node) return nullptr;
    switch (node->nodeType()) {
        case AST::NodeType::IdentifierExpr: {
            auto& id = static_cast<AST::IdentifierExpr&>(*node);
            if (captureSet.count(id.name)) {
                auto obj = std::make_shared<AST::IdentifierExpr>();
                obj->name = envName;
                auto prop = std::make_shared<AST::IdentifierExpr>();
                prop->name = id.name;
                auto acc = std::make_shared<AST::MemberAccessExpr>();
                acc->object = obj;
                acc->property = prop;
                acc->computed = false;
                return acc;
            }
            return node;
        }
        case AST::NodeType::FunctionCall: {
            auto& c = static_cast<AST::FunctionCallExpr&>(*node);
            c.callee = transformCaptureRef(c.callee, captureSet, envName);
            for (auto& a : c.arguments) a = transformCaptureRef(a, captureSet, envName);
            return node;
        }
        case AST::NodeType::BuiltinCall: {
            auto& b = static_cast<AST::BuiltinCallExpr&>(*node);
            for (auto& a : b.arguments) a = transformCaptureRef(a, captureSet, envName);
            return node;
        }
        case AST::NodeType::BinaryOperation: {
            auto& b = static_cast<AST::BinaryOperationExpr&>(*node);
            b.lhs = transformCaptureRef(b.lhs, captureSet, envName);
            b.rhs = transformCaptureRef(b.rhs, captureSet, envName);
            return node;
        }
        case AST::NodeType::EqualityCheck: {
            auto& e = static_cast<AST::EqualityCheckExpr&>(*node);
            e.left = transformCaptureRef(e.left, captureSet, envName);
            e.right = transformCaptureRef(e.right, captureSet, envName);
            return node;
        }
        case AST::NodeType::LogicalOperation: {
            auto& l = static_cast<AST::LogicalOperationExpr&>(*node);
            l.left = transformCaptureRef(l.left, captureSet, envName);
            l.right = transformCaptureRef(l.right, captureSet, envName);
            return node;
        }
        case AST::NodeType::UnaryExpr: {
            auto& u = static_cast<AST::UnaryExpr&>(*node);
            u.operand = transformCaptureRef(u.operand, captureSet, envName);
            return node;
        }
        case AST::NodeType::CastExpr: {
            auto& c = static_cast<AST::CastExpr&>(*node);
            c.expression = transformCaptureRef(c.expression, captureSet, envName);
            return node;
        }
        case AST::NodeType::MemberAccess: {
            auto& m = static_cast<AST::MemberAccessExpr&>(*node);
            m.object = transformCaptureRef(m.object, captureSet, envName);
            if (m.computed) m.property = transformCaptureRef(m.property, captureSet, envName);
            return node;
        }
        case AST::NodeType::DereferenceExpr: {
            auto& d = static_cast<AST::DereferenceExpr&>(*node);
            d.operand = transformCaptureRef(d.operand, captureSet, envName);
            return node;
        }
        case AST::NodeType::AddressOfExpr: {
            auto& a = static_cast<AST::AddressOfExpr&>(*node);
            a.operand = transformCaptureRef(a.operand, captureSet, envName);
            return node;
        }
        case AST::NodeType::ReturnStatement: {
            auto& r = static_cast<AST::ReturnStatement&>(*node);
            if (r.returnValue) r.returnValue = transformCaptureRef(r.returnValue, captureSet, envName);
            return node;
        }
        case AST::NodeType::AssignmentExpr: {
            auto& a = static_cast<AST::AssignmentExpr&>(*node);
            a.target = transformCaptureRef(a.target, captureSet, envName);
            a.value = transformCaptureRef(a.value, captureSet, envName);
            return node;
        }
        case AST::NodeType::IfStatement: {
            auto& i = static_cast<AST::IfStatement&>(*node);
            i.condition = transformCaptureRef(i.condition, captureSet, envName);
            transformCaptureList(i.consequent, captureSet, envName);
            if (!i.alternate.empty())
                transformCaptureList(i.alternate, captureSet, envName);
            return node;
        }
        case AST::NodeType::WhileLoop: {
            auto& w = static_cast<AST::WhileLoop&>(*node);
            w.condition = transformCaptureRef(w.condition, captureSet, envName);
            transformCaptureList(w.body, captureSet, envName);
            return node;
        }
        case AST::NodeType::ForLoop: {
            auto& f = static_cast<AST::ForLoop&>(*node);
            if (f.isRange) {
                f.rangeStart = transformCaptureRef(f.rangeStart, captureSet, envName);
                f.rangeEnd = transformCaptureRef(f.rangeEnd, captureSet, envName);
            } else {
                f.iterable = transformCaptureRef(f.iterable, captureSet, envName);
            }
            transformCaptureList(f.body, captureSet, envName);
            return node;
        }
        case AST::NodeType::SwitchStatement: {
            auto& s = static_cast<AST::SwitchStatement&>(*node);
            s.subject = transformCaptureRef(s.subject, captureSet, envName);
            for (auto& arm : s.arms)
                transformCaptureList(arm.body, captureSet, envName);
            return node;
        }
        case AST::NodeType::VariableDeclaration: {
            auto& d = static_cast<AST::VariableDeclarationExpr&>(*node);
            if (d.initialValue)
                d.initialValue = transformCaptureRef(d.initialValue, captureSet, envName);
            return node;
        }
        case AST::NodeType::UnsafeBlock: {
            auto& u = static_cast<AST::UnsafeBlock&>(*node);
            transformCaptureList(u.body, captureSet, envName);
            return node;
        }
        default:
            return node;
    }
}

void transformCaptureList(AST::NodeList& body,
                           const std::set<std::string>& captureSet,
                           const std::string& envName) {
    for (auto& stmt : body) stmt = transformCaptureRef(stmt, captureSet, envName);
}

} // anonymous namespace

Types::TypeRef Checker::checkLambda(AST::LambdaExpr* node) {
    if (!node || !node->function) return record(node, types_.errorType());
    // Lifting rewrites the function (a capturing lambda gains an `__env`
    // parameter and its body reads captures through it), so a lambda is lifted
    // once; checking it again (call arguments are checked twice) reuses that.
    {
        auto seen = result_.exprTypes.find(node);
        if (seen != result_.exprTypes.end() && seen->second) return seen->second;
    }
    AST::FunctionDeclaration* fn = node->function.get();

    std::vector<Types::TypeRef> paramTypes;
    paramTypes.reserve(fn->parameters.size());
    for (const auto& p : fn->parameters) {
        paramTypes.push_back(resolveTypeSpelling(p.type, node));
    }

    // --- Capture detection ---
    // Walk the body BEFORE isolating scopes; any identifier that exists in
    // enclosing scopes (but is not a lambda parameter) is a capture.
    std::set<std::string> paramNames;
    for (const auto& p : fn->parameters) paramNames.insert(p.name);
    std::set<std::string> captureSet;
    collectCapturesInList(fn->body, paramNames, captureSet);
    // Only locals of the enclosing function are captured. Globals (in
    // scopes_.front()), functions and module names are reached directly.
    for (auto it = captureSet.begin(); it != captureSet.end();) {
        bool local = false;
        for (size_t i = scopes_.size(); i > 1 && !local; --i) {
            local = scopes_[i - 1].vars.count(*it) != 0;
        }
        it = local ? std::next(it) : captureSet.erase(it);
    }

    // Determine capture types from the enclosing scope
    std::map<std::string, Types::TypeRef> captureTypes;
    for (const auto& cap : captureSet) {
        Types::TypeRef ct = lookupLocal(cap);
        if (ct) captureTypes[cap] = ct;
        // A capture is a bitwise copy into the closure's environment, which is
        // never destroyed: for an owning class it would alias memory the
        // original frees.
        if (ct && isOwningType(ct)) {
            const std::string cls = types_.toString(ct);
            emit("E2024", "lambda cannot capture '" + cap + "' by value: class " + cls +
                              " owns resources, and the closure would keep a copy of "
                              "memory that '" + cap + "' frees",
                 node, "capture a pointer instead: declare `" + cls + "* p = &" + cap +
                           "` before the lambda and use `p` inside it");
        }
    }

    // Build the ordered capture list
    node->captures.clear();
    for (const auto& cap : captureSet) node->captures.push_back(cap);

    Types::TypeRef envStructType = nullptr;
    Types::TypeRef envPtrType = nullptr;

    node->isClosure = !node->captures.empty() || node->forceClosure;
    if (node->isClosure) {
        // Create an environment struct for the captured variables (only the
        // code pointer when a forced closure captures nothing)
        static int envCounter = 0;
        std::string envName = "__closure_env_" + std::to_string(envCounter++);
        node->envStructName = envName;

        StructInfo sinfo;
        sinfo.name = envName;
        sinfo.fields.emplace_back("__fn", types_.pointerType(types_.voidType()));
        for (const auto& cap : node->captures) {
            auto it = captureTypes.find(cap);
            sinfo.fields.emplace_back(cap,
                it != captureTypes.end() ? it->second : types_.voidType());
        }
        result_.structs.push_back(sinfo);
        types_.registerNamed(envName, Types::Kind::Struct);

        envStructType = types_.namedType(Types::Kind::Struct, envName);
        envPtrType = types_.pointerType(envStructType);

        // Prepend __env parameter to the lifted function
        AST::Parameter envParam;
        envParam.name = "__env";
        envParam.type = envName + "*";
        fn->parameters.insert(fn->parameters.begin(), std::move(envParam));

        // Resolve __env's type for the paramTypes list
        paramTypes.insert(paramTypes.begin(), envPtrType);

        // Transform the body: replace captured-var references with __env.field
        transformCaptureList(fn->body, captureSet, "__env");
    }

    // Isolate the scope and infer the return type (original logic, unchanged)
    std::vector<Scope> savedScopes = std::move(scopes_);
    scopes_.clear();
    // The lifted function still sees module globals, like any function.
    if (!savedScopes.empty()) scopes_.push_back(savedScopes.front());
    const FunctionInfo* savedFn = currentFn_;
    Types::TypeRef savedReturn = currentReturn_;
    bool savedInfer = inferReturn_;
    Types::TypeRef savedInferred = inferredReturn_;
    bool savedInferredLit = inferredFromLiteral_;
    bool savedUnsafe = inUnsafe_;

    currentFn_ = nullptr;
    currentReturn_ = nullptr;
    inferReturn_ = true;
    inferredReturn_ = nullptr;
    inferredFromLiteral_ = false;
    inUnsafe_ = false;

    pushScope();
    for (size_t i = 0; i < fn->parameters.size(); ++i) {
        declareLocal(fn->parameters[i].name, paramTypes[i], node);
    }
    checkBlock(fn->body);
    popScope();

    Types::TypeRef ret = inferredReturn_ ? inferredReturn_ : types_.voidType();

    scopes_ = std::move(savedScopes);
    currentFn_ = savedFn;
    currentReturn_ = savedReturn;
    inferReturn_ = savedInfer;
    inferredReturn_ = savedInferred;
    inferredFromLiteral_ = savedInferredLit;
    inUnsafe_ = savedUnsafe;

    // Concrete return spelling + register the lifted function so it is emitted
    // (exactly once) alongside the module's own functions.
    fn->returnType = types_.toString(ret);
    bool isExtern = false;
    std::string mangled = computeMangledName(fn, isExtern);
    bool present = false;
    for (const auto& f : result_.functions) {
        if (f.mangledName == mangled) { present = true; break; }
    }
    if (!present) {
        FunctionInfo info;
        info.name = fn->name;
        info.mangledName = mangled;
        info.decl = fn;
        info.returnType = ret;
        for (size_t i = 0; i < fn->parameters.size(); ++i) {
            info.paramNames.push_back(fn->parameters[i].name);
            info.paramTypes.push_back(paramTypes[i]);
        }
        result_.functions.push_back(std::move(info));
    }

    return record(node, !node->isClosure
                             ? types_.functionType(paramTypes, ret)
                             : types_.closureType(types_.functionType(
                                   std::vector<Types::TypeRef>(paramTypes.begin() + 1, paramTypes.end()),
                                   ret)));
}

Types::TypeRef Checker::checkAddressOf(AST::AddressOfExpr* node) {
    if (!node) return types_.errorType();
    if (node->forInout) {
        auto known = node->operand ? result_.exprTypes.find(node->operand.get())
                                   : result_.exprTypes.end();
        Types::TypeRef t = known != result_.exprTypes.end() ? known->second : nullptr;
        return record(node, t ? types_.refType(t) : types_.errorType());
    }
    if (!node->genericArgs.empty()) {
        // `&f<T>`: the instance of generic function f for T, as a func value.
        const std::string name = node->operand && node->operand->nodeType() ==
                                                      AST::NodeType::IdentifierExpr
                                     ? static_cast<AST::IdentifierExpr&>(*node->operand).name
                                     : std::string();
        auto tIt = genericTemplates_.find(name);
        if (tIt == genericTemplates_.end()) {
            emit("E2002", "'" + name + "' is not a generic function", node,
                 "`&f<T>` takes the address of generic function f's instance for T");
            return record(node, types_.errorType());
        }
        AST::FunctionDeclaration* tmpl = tIt->second;
        if (!currentSubst_.empty()) {
            for (auto& a : node->genericArgs) {
                for (const auto& [g, gt] : currentSubst_) {
                    if (gt) a = substituteSpelling(a, g, types_.toString(gt));
                }
            }
        }
        if (node->genericArgs.size() != tmpl->genericParams.size()) {
            emit("E2008", "wrong number of type arguments to generic function '" + name +
                              "': expected " + std::to_string(tmpl->genericParams.size()) +
                              ", got " + std::to_string(node->genericArgs.size()),
                 node, "");
            return record(node, types_.errorType());
        }
        auto substituteAll = [&](const std::string& spelling) {
            std::string out = spelling;
            for (size_t i = 0; i < tmpl->genericParams.size(); ++i) {
                out = substituteSpelling(out, tmpl->genericParams[i], node->genericArgs[i]);
            }
            return out;
        };
        std::vector<Types::TypeRef> paramTypes;
        std::vector<std::string> paramNames;
        for (const auto& p : tmpl->parameters) {
            paramNames.push_back(p.name);
            paramTypes.push_back(resolveTypeSpelling(substituteAll(p.type), node));
        }
        Types::TypeRef returnType =
            tmpl->returnType.empty() ? types_.voidType()
                                     : resolveTypeSpelling(substituteAll(tmpl->returnType), node);
        const std::string mangled = Sema::mangleGenericInstance(name, node->genericArgs);
        bool exists = false;
        for (const auto& gi : result_.genericInstantiations) {
            if (gi.mangledName == mangled) exists = true;
        }
        if (!exists) {
            GenericInstantiation inst;
            inst.templateName = name;
            inst.templateDecl = tmpl;
            inst.typeArgs = node->genericArgs;
            inst.mangledName = mangled;
            inst.paramTypes = paramTypes;
            inst.paramNames = paramNames;
            inst.returnType = returnType;
            inst.decl = AST::cloneFunctionDeclaration(*tmpl);
            result_.genericInstantiations.push_back(std::move(inst));
        }
        node->instanceSymbol = mangled;
        return record(node, types_.functionType(paramTypes, returnType));
    }
    Types::TypeRef t = node->operand ? checkExpr(node->operand) : types_.errorType();
    if (!isLValue(node->operand)) {
        emit("E2007", "operator '&' requires an addressable operand (lvalue)", node, "");
        return record(node, types_.errorType());
    }
    return record(node, types_.pointerType(t));
}

Types::TypeRef Checker::checkDeref(AST::DereferenceExpr* node) {
    if (!node) return types_.errorType();
    if (node->viaInout) {
        auto known = node->operand ? result_.exprTypes.find(node->operand.get())
                                   : result_.exprTypes.end();
        if (known == result_.exprTypes.end() || !known->second || !known->second->element) {
            return record(node, types_.errorType());
        }
        return record(node, known->second->element);
    }
    Types::TypeRef t = node->operand ? checkExpr(node->operand) : types_.errorType();
    if (!inUnsafe_) {
        emit("E2013", "pointer dereference requires an unsafe context", node,
             "wrap this in `unsafe { ... }` or mark the function unsafe(on)");
    }
    if (t && !t->isError()) {
        if (t->kind == Types::Kind::Pointer || t->kind == Types::Kind::Text) {
            Types::TypeRef elem = t->element ? t->element : types_.intType(8, false);
            return record(node, elem);
        }
        emit("E2007", "cannot dereference non-pointer type " + types_.toString(t), node, "");
    }
    return record(node, types_.errorType());
}

// Box / Shared (`[deref(field)]` classes): `b.x`, where the class itself has
// no member x, means `b.field.x`, x looked up on what the pointer field points
// at. Rewrites m's object and returns true when it applies.
bool Checker::derefSmartPointer(AST::MemberAccessExpr* m, const std::string& member) {
    if (!m || !m->object || m->computed || member.empty()) return false;
    // The callers checked the object already: checking it again would repeat
    // its diagnostics.
    auto known = result_.exprTypes.find(m->object.get());
    Types::TypeRef objType = known != result_.exprTypes.end() ? known->second
                                                              : checkExpr(m->object);
    if (!objType || objType->kind != Types::Kind::Class) return false;
    const ClassInfo* info = nullptr;
    for (const auto& ci : result_.classes) {
        if (ci.name == objType->name) { info = &ci; break; }
    }
    if (!info || info->derefField.empty()) return false;
    if (info->methodMangled.count(member) || info->operatorMangled.count(member)) return false;
    Types::TypeRef fieldTy = nullptr;
    for (const auto& f : info->fields) {
        if (f.first == member) return false;
        if (f.first == info->derefField) fieldTy = f.second;
    }
    if (!fieldTy || fieldTy->kind != Types::Kind::Pointer) return false;
    auto prop = std::make_shared<AST::IdentifierExpr>();
    prop->name = info->derefField;
    prop->range = m->object->range;
    auto inner = std::make_shared<AST::MemberAccessExpr>();
    inner->object = m->object;
    inner->property = prop;
    inner->range = m->object->range;
    inner->viaSmartPointer = true;
    record(inner.get(), fieldTy);
    m->object = inner;
    return true;
}

Types::TypeRef Checker::checkMember(AST::MemberAccessExpr* node) {
    if (!node) return types_.errorType();

    if (node->optionalPart) {
        Types::TypeRef ot = nullptr;
        if (node->object) {
            auto known = result_.exprTypes.find(node->object.get());
            ot = known != result_.exprTypes.end() ? known->second : checkExpr(node->object);
        }
        if (!Types::TypeContext::isOptional(ot)) return record(node, types_.errorType());
        return record(node, node->optionalPart == 3 ? types_.boolType() : ot->element);
    }

    std::string member;
    if (node->property && node->property->nodeType() == AST::NodeType::IdentifierExpr) {
        member = static_cast<AST::IdentifierExpr*>(node->property.get())->name;
    }

    // `SomeType.insize` / `SomeType.inalign`: the byte size or the alignment of a
    // type named directly, e.g. `i64.insize`, `Point.inalign`, or `T.insize` inside
    // a generic. Answered first, before the object is treated as a value or as a
    // sum-type name: a type name is not a value and would fail name resolution, and
    // for a sum type `Sum.insize` would otherwise be read as a variant that does
    // not exist.
    //
    // A variable of the same name takes precedence, so the value form below still
    // applies and no existing identifier changes meaning.
    const bool wantSize = (member == "insize");
    const bool wantAlign = (member == "inalign");
    if ((wantSize || wantAlign) && node->object && !node->computed &&
        node->object->nodeType() == AST::NodeType::IdentifierExpr) {
        const std::string& spelling =
            static_cast<AST::IdentifierExpr&>(*node->object).name;
        if (!lookupLocal(spelling)) {
            // Resolve quietly: an unknown name here is not necessarily an error,
            // it may be the value form handled further down.
            Types::TypeRef measured;
            auto subst = currentSubst_.find(spelling);
            if (subst != currentSubst_.end()) {
                measured = subst->second;  // generic parameter, monomorphized
            } else {
                measured = types_.fromString(spelling);
            }
            if (measured && !measured->isError()) {
                if (measured->kind == Types::Kind::Generic) {
                    // An unsubstituted type parameter has no size yet. Only
                    // reachable outside any instantiation, so say so plainly
                    // rather than reporting a bogus number.
                    emit("E2015",
                         "'" + spelling +
                             "' is an unsubstituted generic parameter; its size is "
                             "only known once instantiated",
                         node, "");
                    return record(node, types_.errorType());
                }
                if (wantSize) {
                    result_.insizeTypes[node] = measured;
                } else {
                    result_.inalignTypes[node] = measured;
                }
                return record(node, types_.intType(64, false));
            }
        }
    }

    // `E.Variant` where E is a sum type and the variant carries no payload: a
    // nullary variant value. (Payload variants are built via `E.Variant(...)`,
    // handled in checkCall.)
    {
        const SumVariant* variant = nullptr;
        const SumTypeInfo* st = asSumVariantAccess(node, &variant);
        if (st) {
            if (variant && variant->payload.empty()) {
                return record(node, types_.namedType(Types::Kind::Struct, st->name));
            }
            if (variant) {
                emit("E2018", "variant '" + st->name + "." + variant->name +
                                  "' carries a payload; construct it with arguments",
                     node, "e.g. " + st->name + "." + variant->name + "(...)");
                return record(node, types_.namedType(Types::Kind::Struct, st->name));
            }
            emit("E2018", "'" + st->name + "' has no such variant", node, "");
            return record(node, types_.errorType());
        }
    }

    // `module.GLOBAL`: a module-qualified reference to an exported global
    // (`export const`). The object is a bare identifier that names no value but
    // matches an imported module, and the member names a known global. Answered
    // before the object is checked as a value, since a module name is not one.
    if (node->object && !node->computed && !member.empty() &&
        node->object->nodeType() == AST::NodeType::IdentifierExpr) {
        const std::string& qualifier =
            static_cast<AST::IdentifierExpr&>(*node->object).name;
        if (!lookupLocal(qualifier)) {
            for (const auto& g : result_.globals) {
                if (g.name == member) {
                    return record(node, g.type ? g.type : types_.errorType());
                }
            }
        }
    }

    Types::TypeRef objType = node->object ? checkExpr(node->object) : types_.errorType();
    if (!wantSize && !wantAlign && node->object && derefSmartPointer(node, member)) {
        objType = checkExpr(node->object);
    }
    if (Types::TypeContext::isOptional(objType) && !wantSize && !wantAlign) {
        emit("E2030", "this may be null: it is a " + types_.toString(objType), node->object.get(),
             "use `?.` to reach '" + member + "' only when it is not null, `!!` to assert "
             "that it is not, or check `!= null` first");
        return record(node, types_.errorType());
    }

    // `value.insize`: the size of the value's own type. Deliberately answered
    // before the pointer auto-deref below, so a pointer reports the size of the
    // pointer (8) rather than of what it points at -- auto-deref exists so field
    // access can reach through a pointer, and these are not fields. A struct that
    // really declares such a field keeps it.
    if ((wantSize || wantAlign) && objType && !objType->isError() &&
        !node->computed) {
        bool shadowedByField = false;
        if (objType->kind == Types::Kind::Struct ||
            objType->kind == Types::Kind::Class) {
            for (const auto& s : result_.structs) {
                if (s.name != objType->name) continue;
                for (const auto& f : s.fields) {
                    if (f.first == member) shadowedByField = true;
                }
            }
        }
        if (!shadowedByField) {
            if (wantSize) {
                result_.insizeTypes[node] = objType;
            } else {
                result_.inalignTypes[node] = objType;
            }
            return record(node, types_.intType(64, false));
        }
    }

    if (objType && objType->kind == Types::Kind::Pointer && objType->element) {
        objType = objType->element;
    }
    if (objType && objType->kind == Types::Kind::Slice) {
        if (member == "ptr") {
            return record(node, types_.pointerType(objType->element));
        }
        if (member == "len") {
            return record(node, types_.intType(64, true));
        }
        emit("E2007", "slice has no member '" + member + "'", node,
             "available members are `.ptr` and `.len`");
        return record(node, types_.errorType());
    }
    if (objType && objType->kind == Types::Kind::Array) {
        // A fixed array exposes its storage as `.ptr` (address of the first
        // element) and its element count as `.len`, like a slice.
        if (member == "ptr") {
            return record(node, types_.pointerType(objType->element));
        }
        if (member == "len") {
            return record(node, types_.intType(64, true));
        }
        emit("E2007", "array has no member '" + member + "'", node,
             "available members are `.ptr` and `.len`");
        return record(node, types_.errorType());
    }
    if (objType && (objType->kind == Types::Kind::Struct ||
                    objType->kind == Types::Kind::Class)) {
        bool knownLayout = false;
        for (const auto& s : result_.structs) {
            if (s.name == objType->name) {
                knownLayout = true;
                for (const auto& f : s.fields) {
                    if (f.first == member) {
                        return record(node, f.second ? f.second : types_.errorType());
                    }
                }
            }
        }
        // Not a field. A method or a free function reached through UFCS
        // (`obj.f` as a callee) is resolved by the call; anything else is a
        // misspelt field, which used to compile and fail only in the backend
        // ("selector: unknown field").
        if (knownLayout && !node->computed && !member.empty()) {
            bool callable = functionTable_.count(member) != 0;
            for (const auto& ci : result_.classes) {
                if (ci.name == objType->name &&
                    (ci.methodMangled.count(member) || ci.operatorMangled.count(member))) {
                    callable = true;
                }
            }
            if (!callable) {
                emit("E2007", std::string(objType->kind == Types::Kind::Class ? "class" : "struct") +
                                  " '" + objType->name + "' has no field '" + member + "'",
                     node, "");
                return record(node, types_.errorType());
            }
        }
    }
    if (objType && objType->kind == Types::Kind::Tuple) {
        // Tuple indexing `t.0`, `t.1`, etc.
        try {
            size_t idx = std::stoul(member);
            if (idx < objType->params.size()) {
                return record(node, objType->params[idx]);
            } else {
                emit("E2007", "tuple index " + member + " out of range (tuple has " +
                              std::to_string(objType->params.size()) + " elements)", node, "");
                return record(node, types_.errorType());
            }
        } catch (...) {
            emit("E2007", "tuples only support numeric indexing (e.g. `t.0`), got '" + member + "'", node, "");
            return record(node, types_.errorType());
        }
    }
    if (objType && objType->kind == Types::Kind::Object && !node->computed) {
        return record(node, types_.objectType());
    }
    // A scalar has no members (`text` has no `.len`: that is str.len). This
    // used to type as an error without saying so, and the backend then failed
    // with "unknown field". A free function of that name is a UFCS callee.
    if (objType && !objType->isError() && !node->computed && !member.empty() &&
        (objType->kind == Types::Kind::Int || objType->kind == Types::Kind::Float ||
         objType->kind == Types::Kind::Bool || objType->kind == Types::Kind::Text ||
         objType->kind == Types::Kind::Enum) &&
        functionTable_.count(member) == 0) {
        emit("E2007", "a value of type " + types_.toString(objType) + " has no member '" +
                          member + "'",
             node, objType->kind == Types::Kind::Text && member == "len"
                       ? "text is a pointer; use str.len (std::str) for its length"
                       : "");
    }
    return record(node, types_.errorType());
}

Types::TypeRef Checker::checkIndex(AST::MemberAccessExpr* node) {
    if (node) node->uncheckedBounds = inUnchecked_;
    if (!node) return types_.errorType();
    Types::TypeRef base = node->object ? checkExpr(node->object) : types_.errorType();
    if (node->property) checkExpr(node->property);

    if (base && !base->isError()) {
        if ((base->kind == Types::Kind::Pointer ||
             base->kind == Types::Kind::Text) &&
            !inUnsafe_) {
            emit("E2013", "indexing through a pointer requires an unsafe context", node,
                 "wrap this in `unsafe { ... }` or mark the function unsafe(on)");
        }
        if (base->kind == Types::Kind::Text) {
            return record(node, types_.intType(8, false));
        }
        if (base->kind == Types::Kind::Object) {
            return record(node, types_.objectType());
        }
        if (base->kind == Types::Kind::Slice && base->element) {
            return record(node, base->element);
        }
        if (base->element) {
            return record(node, base->element);
        }
        // `obj[i]` on a class with `operator []`: a call to that operator.
        if (base->kind == Types::Kind::Class) {
            for (const auto& ci : result_.classes) {
                if (ci.name != base->name) continue;
                auto it = ci.operatorMangled.find("[]");
                if (it == ci.operatorMangled.end()) break;
                if (const FunctionInfo* fn = findFunctionByMangled(it->second)) {
                    return record(node, fn->returnType ? fn->returnType : types_.voidType());
                }
            }
        }
        // Anything else cannot be indexed. This used to record an error type
        // without reporting it, so the program compiled and read garbage.
        emit("E2007", "cannot index a value of type " + types_.toString(base), node,
             "indexing works on arrays, slices, pointers, text, and classes with operator []");
    }
    return record(node, types_.errorType());
}

Types::TypeRef Checker::checkSlice(AST::SliceExpr* node) {
    if (node) node->uncheckedBounds = inUnchecked_;
    if (!node) return types_.errorType();
    Types::TypeRef base = node->object ? checkExpr(node->object) : types_.errorType();

    auto checkBound = [&](const AST::NodePtr& b) {
        if (!b) return;
        Types::TypeRef t = checkExpr(b);
        if (t && !t->isError() && !t->isInteger()) {
            emit("E2015", "slice bound must be an integer", b.get(),
                 "got " + types_.toString(t));
        }
    };
    checkBound(node->start);
    checkBound(node->end);

    if (!base || base->isError()) return record(node, types_.errorType());

    // The result is a slice over the source's element type. A slice or fixed
    // array slices to a slice of the same element; `text` slices to bytes (u8).
    if (base->kind == Types::Kind::Slice || base->kind == Types::Kind::Array) {
        return record(node, types_.sliceType(base->element));
    }
    if (base->kind == Types::Kind::Text) {
        return record(node, types_.sliceType(types_.intType(8, false)));
    }
    // A raw pointer has no length, so an open upper bound is unknowable; require
    // an explicit end and an unsafe context (the caller vouches for the range).
    if (base->kind == Types::Kind::Pointer) {
        if (!node->end) {
            emit("E2015", "cannot slice a raw pointer without an explicit end bound",
                 node, "write ptr[start..end]; a pointer carries no length");
        }
        if (!inUnsafe_) {
            emit("E2013", "slicing a raw pointer requires an unsafe context", node,
                 "wrap this in `unsafe { ... }` (a pointer range is unchecked)");
        }
        return record(node, types_.sliceType(base->element));
    }

    emit("E2015", "cannot slice a value of type " + types_.toString(base), node,
         "only slices, arrays, text, and (unsafe) pointers can be sliced");
    return record(node, types_.errorType());
}

bool Checker::isFormattable(Types::TypeRef t) {
    if (!t || t->isError()) {
        return false;
    }
    switch (t->kind) {
        case Types::Kind::Int:
        case Types::Kind::Float:
        case Types::Kind::Bool:
        case Types::Kind::Text:
            return true;
        case Types::Kind::Struct:
        case Types::Kind::Class:
            return true;
        default:
            return false;
    }
}

void Checker::checkInterpolation(AST::StringLiteral* node) {
    if (!node) return;
    for (const auto& part : node->exprParts) {
        if (!part) continue;
        Types::TypeRef t = checkExpr(part);
        if (!t || t->isError()) {
            continue;
        }
        if (!isFormattable(t)) {
            if (!alreadyErrored(part.get())) {
                emit("E2014",
                     "cannot interpolate a value of type " + types_.toString(t) +
                         " into a string",
                     part.get(),
                     "interpolation supports numbers, bool, char/u8, text, and "
                     "structs/classes (with a toString method or formattable "
                     "fields)");
                markErrored(part.get());
            }
        }
    }
}

}




