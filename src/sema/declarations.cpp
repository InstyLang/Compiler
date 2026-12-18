#include <sema/checker.hpp>

#include <cstdint>
#include <functional>
#include <map>
#include <set>


namespace Sema {

namespace {

const AST::Attribute* findAttr(const std::vector<AST::Attribute>& attrs,
                               const std::string& name) {
    for (const auto& a : attrs) {
        if (a.name == name) {
            return &a;
        }
    }
    return nullptr;
}

}

void Checker::declarePrepass(const std::shared_ptr<AST::ProgramRoot>& program) {
    // One function per name: a second definition used to be accepted and the
    // first one silently won every call (`g(text)` next to `g(i64)` looked like
    // an overload but was not). A bodiless declaration (extern) may coexist with
    // a definition.
    {
        std::map<std::string, const AST::FunctionDeclaration*> defined;
        for (const auto& node : program->body) {
            if (!node || node->nodeType() != AST::NodeType::FunctionDeclaration) continue;
            const auto* fn = static_cast<const AST::FunctionDeclaration*>(node.get());
            if (!fn->hasBody || fn->isExtern || fn->name.empty()) continue;
            auto [it, inserted] = defined.emplace(fn->name, fn);
            if (!inserted) {
                emit("E2003", "duplicate definition of function '" + fn->name + "'", node.get(),
                     "a function name can be defined once per module (there is no overloading)");
            }
        }
    }

    for (const auto& node : program->body) {
        if (!node) continue;
        if (node->nodeType() == AST::NodeType::TypeAliasDeclaration) {
            auto* ta = static_cast<AST::TypeAliasDeclaration*>(node.get());
            checkName(ta->name, "the type", ta, true);
            typeAliases_[ta->name] = ta->targetType;
            if (ta->isExported) {
                result_.exportedTypeAliases.push_back({ta->name, ta->targetType});
            }
        }
    }

    for (const auto& node : program->body) {
        if (!node) continue;
        switch (node->nodeType()) {
            case AST::NodeType::StructDeclaration:
                if (auto* s = static_cast<AST::StructDeclaration*>(node.get()))
                    types_.registerNamed(s->name, Types::Kind::Struct);
                break;
            case AST::NodeType::EnumDeclaration:
                if (auto* e = static_cast<AST::EnumDeclaration*>(node.get()))
                    types_.registerNamed(e->name, Types::Kind::Enum);
                break;
            case AST::NodeType::ClassDeclaration:
                if (auto* c = static_cast<AST::ClassDeclaration*>(node.get()))
                    types_.registerNamed(c->name, Types::Kind::Class);
                break;
            default:
                break;
        }
    }

    // A tagged-union enum is represented as an aggregate, so pre-register its
    // name as a Struct (overriding the Enum registration above) before field/
    // payload types are resolved -- this lets a variant payload reference the
    // enum itself (e.g. `Add(Expr*, Expr*)`).
    for (const auto& node : program->body) {
        if (!node || node->nodeType() != AST::NodeType::EnumDeclaration) continue;
        auto* e = static_cast<AST::EnumDeclaration*>(node.get());
        bool isSum = false;
        for (const auto& v : e->variants) {
            if (!v.payloadTypes.empty()) { isSum = true; break; }
        }
        if (isSum) types_.registerNamed(e->name, Types::Kind::Struct);
    }

    for (const auto& node : program->body) {
        if (!node) continue;
        switch (node->nodeType()) {
            case AST::NodeType::StructDeclaration:
                declareStruct(static_cast<AST::StructDeclaration*>(node.get()));
                break;
            case AST::NodeType::EnumDeclaration:
                declareEnum(static_cast<AST::EnumDeclaration*>(node.get()));
                break;
            case AST::NodeType::ClassDeclaration:
                declareClass(static_cast<AST::ClassDeclaration*>(node.get()));
                break;
            case AST::NodeType::VariableDeclaration:
                declareGlobal(static_cast<AST::VariableDeclarationExpr*>(node.get()));
                break;
            case AST::NodeType::FunctionDeclaration:
                declareFunction(static_cast<AST::FunctionDeclaration*>(node.get()));
                break;
            default:
                break;
        }
    }

    // A struct or class that contains itself by value -- directly, through
    // another aggregate, a fixed array or a tuple -- has no finite size. It used
    // to be accepted, and computing its layout then never terminated. A pointer
    // or a slice breaks the cycle.
    {
        std::map<std::string, StructInfo*> byName;
        for (auto& s : result_.structs) byName[s.name] = &s;
        std::map<std::string, int> state;  // 0 unvisited, 1 on the stack, 2 done
        std::set<std::string> reported;
        std::function<bool(Types::TypeRef, const std::string&)> reaches;
        std::function<void(const std::string&)> visit = [&](const std::string& name) {
            state[name] = 1;
            auto it = byName.find(name);
            if (it != byName.end()) {
                for (auto& f : it->second->fields) {
                    if (reaches(f.second, name)) {
                        // Break the cycle so nothing later tries to lay the
                        // type out (that recursed without end).
                        f.second = types_.errorType();
                        break;
                    }
                }
            }
            state[name] = 2;
        };
        reaches = [&](Types::TypeRef t, const std::string& owner) -> bool {
            if (!t) return false;
            if (t->kind == Types::Kind::Array) return reaches(t->element, owner);
            if (t->kind == Types::Kind::Tuple) {
                for (const auto& p : t->params) {
                    if (reaches(p, owner)) return true;
                }
                return false;
            }
            if (t->kind != Types::Kind::Struct && t->kind != Types::Kind::Class) return false;
            if (!byName.count(t->name)) return false;
            if (state[t->name] == 1) {
                if (reported.insert(owner).second) {
                    const AST::ExprAST* at = nullptr;
                    for (const auto& n : program->body) {
                        if (!n) continue;
                        if (n->nodeType() == AST::NodeType::StructDeclaration &&
                            static_cast<AST::StructDeclaration*>(n.get())->name == owner) at = n.get();
                        if (n->nodeType() == AST::NodeType::ClassDeclaration &&
                            static_cast<AST::ClassDeclaration*>(n.get())->name == owner) at = n.get();
                    }
                    emit("E2019", "'" + owner + "' contains itself by value through '" +
                                      t->name + "', so it has no finite size",
                         at, "hold it through a pointer (" + t->name + "*) instead");
                }
                return true;
            }
            if (state[t->name] == 0) visit(t->name);
            return false;
        };
        for (const auto& s : result_.structs) {
            if (state[s.name] == 0) visit(s.name);
        }
    }
}

void Checker::declareStruct(AST::StructDeclaration* node) {
    if (!node) return;
    checkName(node->name, "the struct", node, true);
    for (const auto& f : node->fields) checkName(f.name, "the field", node);
    StructInfo info;
    info.name = node->name;
    info.isExported = node->isExported;
    if (const auto* a = findAttr(node->attributes, "packed")) {
        info.packed = true;
        (void)a;
    }
    if (const auto* a = findAttr(node->attributes, "align")) {
        try { info.align = std::stoi(a->value); } catch (...) { info.align = 0; }
    }
    for (const auto& f : node->fields) {
        Types::TypeRef ft = resolveTypeSpelling(f.type, node);
        info.fields.emplace_back(f.name, ft);
    }
    result_.structs.push_back(std::move(info));
}

void Checker::declareEnum(AST::EnumDeclaration* node) {
    if (!node) return;
    checkName(node->name, "the enum", node, true);
    for (const auto& v : node->variants) checkName(v.name, "the variant", node);

    bool isSum = false;
    for (const auto& v : node->variants) {
        if (!v.payloadTypes.empty()) { isSum = true; break; }
    }
    if (isSum) {
        // Tagged union: represent it as an aggregate struct (empty field list; the
        // backend computes the tag+payload layout from the SumTypeInfo below).
        StructInfo sinfo;
        sinfo.name = node->name;
        sinfo.isExported = node->isExported;
        result_.structs.push_back(sinfo);
        classFields_[node->name] = {};

        SumTypeInfo st;
        st.name = node->name;
        st.isExported = node->isExported;
        long long tag = 0;
        for (const auto& v : node->variants) {
            SumVariant sv;
            sv.name = v.name;
            sv.tag = tag++;
            for (const auto& spelling : v.payloadTypes) {
                Types::TypeRef ft = resolveTypeSpelling(spelling, node);
                // Payloads are scalars (<= 64 bits), pointers, text, enums, or a
                // struct (or another sum type) that owns no resources, stored
                // by value. An owning struct would need per-variant destruction;
                // the enum itself by value would have no finite size (use `E*`).
                if (ft && !ft->isError()) {
                    const bool aggregate = ft->kind == Types::Kind::Struct;
                    bool ok = ft->kind == Types::Kind::Pointer ||
                              ft->kind == Types::Kind::Text ||
                              ft->kind == Types::Kind::Bool ||
                              ft->kind == Types::Kind::Enum ||
                              (ft->kind == Types::Kind::Int && ft->bitWidth <= 64) ||
                              (ft->kind == Types::Kind::Float && ft->bitWidth <= 64) ||
                              (aggregate && ft->name != node->name && !isOwningType(ft));
                    if (aggregate && !ok) {
                        emit("E2017",
                             "payload '" + types_.toString(ft) + "' of variant '" + v.name +
                                 "' in '" + node->name + "' " +
                                 (ft->name == node->name ? "is the enum itself"
                                                         : "owns resources"),
                             node,
                             ft->name == node->name
                                 ? "a variant refers to its own enum through a pointer: " +
                                       node->name + "*"
                                 : "store a pointer to it instead");
                        ok = true;   // reported
                    }
                    if (!ok) {
                        emit("E2017",
                             "unsupported payload type '" + types_.toString(ft) +
                                 "' in variant '" + v.name + "' of '" + node->name + "'",
                             node,
                             "sum-type payloads are scalars, pointers, text, enums or "
                             "structs that own nothing (use a pointer otherwise)");
                    }
                }
                sv.payload.push_back(ft);
            }
            st.variants.push_back(std::move(sv));
        }
        result_.sumTypes.push_back(std::move(st));
        return;
    }

    EnumInfo info;
    info.name = node->name;
    info.isExported = node->isExported;
    std::string underlying = node->underlyingType.empty() ? "i32" : node->underlyingType;
    info.underlying = resolveTypeSpelling(underlying, node);
    if (info.underlying && !info.underlying->isError()) {
        types_.registerEnumUnderlying(node->name, info.underlying->bitWidth,
                                      info.underlying->isSigned);
    }
    Types::TypeRef enumType = types_.namedType(Types::Kind::Enum, node->name);
    long long next = 0;
    // The values an enum of this underlying type can hold.
    long long lo = 0, hi = 0;
    bool checkRange = false;
    if (info.underlying && !info.underlying->isError() && info.underlying->isInteger() &&
        info.underlying->bitWidth > 0 && info.underlying->bitWidth <= 64) {
        const unsigned w = info.underlying->bitWidth;
        checkRange = true;
        if (info.underlying->isSigned) {
            lo = w == 64 ? INT64_MIN : -(1LL << (w - 1));
            hi = w == 64 ? INT64_MAX : (1LL << (w - 1)) - 1;
        } else {
            lo = 0;
            hi = w >= 63 ? INT64_MAX : (1LL << w) - 1;
        }
    }
    for (const auto& v : node->variants) {
        long long value = v.hasExplicitValue ? v.value : next;
        if (checkRange && (value < lo || value > hi)) {
            emit("E2005", "enum variant '" + v.name + "' = " + std::to_string(value) +
                              " does not fit the underlying type " + underlying,
                 node, "values of " + underlying + " range from " + std::to_string(lo) +
                           " to " + std::to_string(hi));
        }
        info.variants[v.name] = value;
        next = value + 1;
        enumConstants_[v.name] = enumType;
    }
    result_.enums.push_back(std::move(info));
}

void Checker::declareClass(AST::ClassDeclaration* node) {
    if (!node) return;
    checkName(node->name, "the class", node, true);
    for (const auto& f : node->fields) checkName(f.name, "the field", node);
    for (const auto& m : node->methods) {
        if (!m.isConstructor && !m.isDestructor && !m.isOperator) {
            checkName(m.name, "the method", node);
        }
    }

    if (!node->genericParams.empty()) {
        genericClassTemplates_[node->name] = node;
        result_.genericClassTemplates.push_back(node);
        return;
    }

    StructInfo sinfo;
    sinfo.name = node->name;
    sinfo.isExported = node->isExported;
    std::vector<std::pair<std::string, Types::TypeRef>> fields;
    for (const auto& f : node->fields) {
        Types::TypeRef ft = resolveTypeSpelling(f.type, node);
        sinfo.fields.emplace_back(f.name, ft);
        fields.emplace_back(f.name, ft);
    }
    result_.structs.push_back(sinfo);
    classFields_[node->name] = fields;

    ClassInfo cinfo;
    cinfo.name = node->name;
    cinfo.isExported = node->isExported;
    cinfo.fields = fields;
    for (const auto& a : node->attributes) {
        if (a.name == "deref") cinfo.derefField = a.value.empty() ? "ptr" : a.value;
        if (a.name == "send") { cinfo.sendSet = true; cinfo.send = a.value != "off"; }
    }

    Types::TypeRef classType = types_.namedType(Types::Kind::Class, node->name);
    Types::TypeRef classPtr = types_.pointerType(classType);

    for (auto& m : node->methods) {
        if (m.isDestructor) {
            if (!m.parameters.empty()) {
                emit("E1501", "destructor for class '" + node->name + "' cannot take parameters",
                     node, "declare it exactly as `destructor() -> void`");
            }
            if (!m.hasExplicitReturnType) {
                emit("E1501", "destructor for class '" + node->name +
                               "' must explicitly return void",
                     node, "declare it exactly as `destructor() -> void`");
            } else {
                Types::TypeRef dtorRet = resolveTypeSpelling(m.returnType, node);
                if (!dtorRet || !dtorRet->isVoid()) {
                    emit("E1501", "destructor for class '" + node->name +
                                   "' must return void",
                         node, "declare it exactly as `destructor() -> void`");
                }
            }
        }

        std::vector<std::string> paramTypeSpellings;
        std::vector<Types::TypeRef> paramTypes;
        std::vector<std::string> paramNames;
        paramTypes.push_back(classPtr);
        paramNames.push_back("this");
        for (const auto& p : m.parameters) {
            paramTypeSpellings.push_back(p.type);
            paramTypes.push_back(resolveTypeSpelling(p.type, node));
            paramNames.push_back(p.name);
        }

        std::string mangled = Sema::mangleClassMember(
            node->name, m.name, m.isConstructor, m.isOperator, m.operatorSymbol,
            paramTypeSpellings);

        FunctionInfo fi;
        fi.name = mangled;
        fi.mangledName = mangled;
        fi.paramTypes = paramTypes;
        fi.paramNames = paramNames;
        fi.returnType = (m.isConstructor || m.isDestructor)
                            ? types_.voidType()
                            : resolveTypeSpelling(m.returnType, node);
        fi.isExternal = false;
        fi.isExported = node->isExported;
        fi.decl = nullptr;
        checkCloneSignature(node->name, m, fi.returnType, node);
        result_.functions.push_back(fi);

        if (m.isConstructor) {
            cinfo.constructorMangled = mangled;
            cinfo.constructorParams.assign(paramTypes.begin() + 1, paramTypes.end());
        } else if (m.isDestructor) {
            cinfo.destructorMangled = mangled;
        } else if (m.isOperator) {
            cinfo.operatorMangled[m.operatorSymbol] = mangled;
        } else {
            cinfo.methodNames.push_back(m.name);
            cinfo.methodMangled[m.name] = mangled;
        }

        pendingMethods_.push_back({node->name, classPtr, &m});
    }

    result_.classes.push_back(std::move(cinfo));
}

void Checker::checkClassMethod(const std::string& className, Types::TypeRef classPtr,
                               AST::Method& method) {
    Types::TypeRef savedThis = currentThis_;
    std::string savedClass = currentClass_;
    const FunctionInfo* savedFn = currentFn_;
    Types::TypeRef savedReturn = currentReturn_;
    bool savedUnsafe = inUnsafe_;

    currentThis_ = classPtr;
    currentClass_ = className;
    currentReturn_ = (method.isConstructor || method.isDestructor)
                         ? types_.voidType()
                         : resolveTypeSpelling(method.returnType, nullptr);
    inUnsafe_ = false;
    rejectArrayByValue(currentReturn_, "the return type of '" + method.name + "'", nullptr);
    if (const auto* a = findAttr(method.attributes, "unsafe")) {
        inUnsafe_ = (a->value == "on" || a->value.empty());
    }

    const auto savedBorrowed = borrowedParams_;
    borrowedParams_.clear();
    pushScope();
    declareLocal("this", classPtr, nullptr);
    for (const auto& p : method.parameters) {
        declareParam(p.name, resolveTypeSpelling(p.type, nullptr), nullptr);
    }
    checkBlock(method.body);
    popScope();
    borrowedParams_ = savedBorrowed;

    currentThis_ = savedThis;
    currentClass_ = savedClass;
    currentFn_ = savedFn;
    currentReturn_ = savedReturn;
    inUnsafe_ = savedUnsafe;
}

void Checker::declareGlobal(AST::VariableDeclarationExpr* node) {
    if (!node) return;
    checkName(node->identifier, "the global", node);
    GlobalInfo info;
    info.name = node->identifier;
    info.isConst = node->isConst;
    info.isExported = node->isExported;
    if (node->typeHint == "auto") {
        emit("E2006", "'auto' is not allowed for module-level globals; give '" +
                          node->identifier + "' an explicit type",
             node, "type inference is only available for local variables");
        info.type = types_.errorType();
    } else if (!node->typeHint.empty()) {
        info.type = resolveTypeSpelling(node->typeHint, node);
        if (node->isArray && info.type && !info.type->isError() &&
            info.type->kind != Types::Kind::Array &&
            info.type->kind != Types::Kind::Slice) {
            info.type = types_.arrayType(info.type, node->arraySize);
        }
    } else {
        info.type = types_.errorType();
    }
    result_.globals.push_back(std::move(info));
}

std::string Checker::computeMangledName(AST::FunctionDeclaration* node, bool& outIsExtern) {
    outIsExtern = false;
    const std::string& fnName = node->name;

    if (fnName == "main") {
        return "main";
    }

    if (const auto* a = findAttr(node->attributes, "name")) {
        if (!a->value.empty()) {
            return a->value;
        }
    }

    // The `extern` keyword declares an external C/ABI symbol: never mangle it,
    // so calls resolve to the raw symbol (e.g. libc `malloc`) at link time.
    if (node->isExtern) {
        outIsExtern = true;
        return fnName;
    }

    if (const auto* a = findAttr(node->attributes, "mangle")) {
        if (a->value == "off") {
            return fnName;
        }
    }

    if (const auto* a = findAttr(node->attributes, "extern")) {
        outIsExtern = true;
        if (a->value == "C" || a->value.empty()) {
            return fnName;
        }
        return fnName;
    }

    return Sema::mangleFunction(result_.moduleName, fnName);
}

void Checker::declareFunction(AST::FunctionDeclaration* node) {
    if (!node) return;
    // An extern, or a definition whose name is its C symbol, keeps that name.
    {
        const auto* mangle = findAttr(node->attributes, "mangle");
        const bool cName = node->isExtern || findAttr(node->attributes, "extern") ||
                           (mangle && mangle->value == "off");
        if (!cName) checkName(node->name, "the function", node);
    }

    if (!node->genericParams.empty()) {
        genericTemplates_[node->name] = node;
        result_.genericFunctionTemplates.push_back(node);
        return;
    }

    FunctionInfo info;
    info.name = node->name;
    info.decl = node;
    info.isExported = node->isExported;
    info.isComptime = node->isComptime;

    bool isExtern = false;
    info.mangledName = computeMangledName(node, isExtern);
    info.isExternal = isExtern || !node->hasBody;

    if (info.isComptime && info.isExternal) {
        emit("E2014", "comptime function '" + node->name + "' cannot be extern",
             node, "comptime functions must have a body to execute during compilation");
    }

    if (const auto* a = findAttr(node->attributes, "unsafe")) {
        info.isUnsafe = (a->value == "on" || a->value.empty());
    }

    for (const auto& p : node->parameters) {
        info.paramNames.push_back(p.name);
        Types::TypeRef pt = resolveTypeSpelling(p.type, node);
        if (p.isVolatile && pt && pt->kind == Types::Kind::Pointer) {
            pt = types_.pointerType(pt->element, true);
        }
        info.paramTypes.push_back(pt);
    }

    if (node->returnType.empty()) {
        info.returnType = types_.voidType();
    } else {
        info.returnType = resolveTypeSpelling(node->returnType, node);
    }

    result_.functions.push_back(std::move(info));
}

}
