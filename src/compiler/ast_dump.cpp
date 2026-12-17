// `--dump-ast`: the parser's output, every node and field, one line per node.
//
// This is the oracle the self-hosted parser (selfhost/src/ast_dump.ins) is
// diffed against, so the format is fixed and simple:
//
//   <Kind> @<startOffset>..<endOffset> <startLine>:<startColumn>..<endLine>:<endColumn>[ key=value]*
//     .<label> = null          a child that is absent
//     .<label>                 a child, printed on the following lines
//     .<label> [<n>]           a list of n children
//
// Children are indented two spaces under their label, labels two under their
// node. Values: strings quoted with \\ \" \n \t \r and \xHH for other bytes
// below 0x20 or 0x7f (anything else verbatim); string lists as ["a", "b"];
// booleans 0/1; integers in decimal; a 128-bit integer literal as 0x and 32
// hex digits; a float literal's value as 0x and its 16 hex IEEE-754 digits.
// Records that are not nodes (Param, Attr, Arm, Variant, Method, Field,
// FieldValue, Branch, Binding) print like nodes without the range.
//
// The tree is printed straight after parsing, before `#if` is resolved.

#include <compiler/ast_dump.hpp>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_set>

namespace {

using namespace AST;

class Dumper {
public:
    explicit Dumper(std::string& out) : out_(out) {}

    // With a module's sema result, each node line also shows what sema
    // recorded for it (see dumpSemaModule).
    Dumper(std::string& out, const Sema::SemaResult& sema, const Types::TypeContext& types)
        : out_(out), sema_(&sema), types_(&types) {
        for (const auto* call : sema.comptimeCalls) comptime_.insert(call);
    }

    void node(const NodePtr& n, int indent) {
        if (!n) {
            line(indent, "null");
            return;
        }
        switch (n->nodeType()) {
            case NodeType::ProgramRoot: {
                auto& p = static_cast<const ProgramRoot&>(*n);
                std::string s = head("ProgramRoot", *n) + str("moduleName", p.moduleName) +
                                strs("imports", p.imports);
                std::vector<std::string> aliases;
                for (const auto& [k, v] : p.importAliases) aliases.push_back(k + "=" + v);
                s += strs("importAliases", aliases);
                line(indent, s);
                list(indent, "body", p.body);
                return;
            }
            case NodeType::ImportStatement: {
                auto& p = static_cast<const ImportStatement&>(*n);
                line(indent, head("ImportStatement", *n) + str("moduleName", p.moduleName) +
                                 str("alias", p.alias) + strs("importedSymbols", p.importedSymbols) +
                                 flag("isWildcard", p.isWildcard));
                return;
            }
            case NodeType::FunctionDeclaration:
                function(static_cast<const FunctionDeclaration&>(*n), indent);
                return;
            case NodeType::VariableDeclaration: {
                auto& p = static_cast<const VariableDeclarationExpr&>(*n);
                line(indent, head("VariableDeclaration", *n) + str("identifier", p.identifier) +
                                 str("typeHint", p.typeHint) + flag("isConst", p.isConst) +
                                 flag("isArray", p.isArray) + num("arraySize", p.arraySize) +
                                 flag("isExported", p.isExported));
                child(indent, "initialValue", p.initialValue);
                list(indent, "constructorArgs", p.constructorArgs);
                return;
            }
            case NodeType::AssignmentExpr: {
                auto& p = static_cast<const AssignmentExpr&>(*n);
                line(indent, head("AssignmentExpr", *n) + flag("initializes", p.initializes));
                child(indent, "target", p.target);
                child(indent, "value", p.value);
                return;
            }
            case NodeType::IfStatement: {
                auto& p = static_cast<const IfStatement&>(*n);
                line(indent, head("IfStatement", *n));
                child(indent, "condition", p.condition);
                list(indent, "consequent", p.consequent);
                list(indent, "alternate", p.alternate);
                return;
            }
            case NodeType::WhileLoop: {
                auto& p = static_cast<const WhileLoop&>(*n);
                line(indent, head("WhileLoop", *n));
                child(indent, "condition", p.condition);
                list(indent, "body", p.body);
                return;
            }
            case NodeType::InfiniteLoop: {
                auto& p = static_cast<const InfiniteLoop&>(*n);
                line(indent, head("InfiniteLoop", *n));
                list(indent, "body", p.body);
                return;
            }
            case NodeType::ForLoop: {
                auto& p = static_cast<const ForLoop&>(*n);
                line(indent, head("ForLoop", *n) + str("varName", p.varName) +
                                 flag("isRange", p.isRange));
                child(indent, "iterable", p.iterable);
                child(indent, "rangeStart", p.rangeStart);
                child(indent, "rangeEnd", p.rangeEnd);
                list(indent, "body", p.body);
                return;
            }
            case NodeType::WhenStatement: {
                auto& p = static_cast<const WhenStatement&>(*n);
                line(indent, head("WhenStatement", *n));
                child(indent, "condition", p.condition);
                list(indent, "consequent", p.consequent);
                return;
            }
            case NodeType::SwitchStatement: {
                auto& p = static_cast<const SwitchStatement&>(*n);
                line(indent, head("SwitchStatement", *n));
                child(indent, "subject", p.subject);
                line(indent + 2, "." + std::string("arms") + " [" + std::to_string(p.arms.size()) + "]");
                for (const auto& arm : p.arms) {
                    line(indent + 4, std::string("Arm") + str("variant", arm.variant) +
                                         strs("alternatives", arm.alternatives) +
                                         strs("bindings", arm.bindings) +
                                         flag("isDefault", arm.isDefault));
                    list(indent + 4, "body", arm.body);
                }
                return;
            }
            case NodeType::ReturnStatement: {
                auto& p = static_cast<const ReturnStatement&>(*n);
                line(indent, head("ReturnStatement", *n));
                child(indent, "returnValue", p.returnValue);
                return;
            }
            case NodeType::BreakStatement:
                line(indent, head("BreakStatement", *n));
                return;
            case NodeType::SkipStatement:
                line(indent, head("SkipStatement", *n));
                return;
            case NodeType::UnsafeBlock: {
                auto& p = static_cast<const UnsafeBlock&>(*n);
                line(indent, head(p.unchecked ? "UncheckedBlock" : "UnsafeBlock", *n));
                list(indent, "body", p.body);
                return;
            }
            case NodeType::IntegerLiteral: {
                auto& p = static_cast<const IntegerLiteral&>(*n);
                const Utilities::UInt128 v(p.value);
                char buf[40];
                std::snprintf(buf, sizeof buf, "0x%016llx%016llx",
                              static_cast<unsigned long long>(v.high64()),
                              static_cast<unsigned long long>(v.low64()));
                line(indent, head("IntegerLiteral", *n) + " value=" + buf + str("raw", p.raw));
                return;
            }
            case NodeType::FloatLiteral: {
                auto& p = static_cast<const FloatLiteral&>(*n);
                std::uint64_t bits = 0;
                std::memcpy(&bits, &p.value, sizeof bits);
                char buf[24];
                std::snprintf(buf, sizeof buf, "0x%016llx", static_cast<unsigned long long>(bits));
                line(indent, head("FloatLiteral", *n) + " value=" + buf + str("raw", p.raw));
                return;
            }
            case NodeType::BoolLiteral: {
                auto& p = static_cast<const BoolLiteral&>(*n);
                line(indent, head("BoolLiteral", *n) + flag("value", p.value));
                return;
            }
            case NodeType::StringLiteral: {
                auto& p = static_cast<const StringLiteral&>(*n);
                line(indent, head("StringLiteral", *n) + str("value", p.value) +
                                 flag("hasInterpolation", p.hasInterpolation) +
                                 flag("isRaw", p.isRaw) + flag("isByte", p.isByte) +
                                 strs("literalParts", p.literalParts));
                list(indent, "exprParts", p.exprParts);
                return;
            }
            case NodeType::IdentifierExpr: {
                auto& p = static_cast<const IdentifierExpr&>(*n);
                line(indent, head("IdentifierExpr", *n) + str("name", p.name));
                return;
            }
            case NodeType::UnaryExpr: {
                auto& p = static_cast<const UnaryExpr&>(*n);
                line(indent, head("UnaryExpr", *n) + str("op", p.op));
                child(indent, "operand", p.operand);
                return;
            }
            case NodeType::BinaryOperation: {
                auto& p = static_cast<const BinaryOperationExpr&>(*n);
                line(indent, head("BinaryOperation", *n) + str("op", p.op));
                child(indent, "lhs", p.lhs);
                child(indent, "rhs", p.rhs);
                return;
            }
            case NodeType::EqualityCheck: {
                auto& p = static_cast<const EqualityCheckExpr&>(*n);
                line(indent, head("EqualityCheck", *n) + str("op", p.op));
                child(indent, "left", p.left);
                child(indent, "right", p.right);
                return;
            }
            case NodeType::LogicalOperation: {
                auto& p = static_cast<const LogicalOperationExpr&>(*n);
                line(indent, head("LogicalOperation", *n) + str("op", p.op));
                child(indent, "left", p.left);
                child(indent, "right", p.right);
                return;
            }
            case NodeType::ShiftOperation: {
                auto& p = static_cast<const ShiftOperationExpr&>(*n);
                line(indent, head("ShiftOperation", *n) + str("op", p.op));
                child(indent, "lhs", p.lhs);
                child(indent, "rhs", p.rhs);
                return;
            }
            case NodeType::FunctionCall: {
                auto& p = static_cast<const FunctionCallExpr&>(*n);
                line(indent, head("FunctionCall", *n) + strs("genericArgs", p.genericArgs));
                child(indent, "callee", p.callee);
                list(indent, "arguments", p.arguments);
                return;
            }
            case NodeType::BuiltinCall: {
                auto& p = static_cast<const BuiltinCallExpr&>(*n);
                line(indent, head("BuiltinCall", *n) + str("name", p.name) +
                                 strs("genericArgs", p.genericArgs));
                list(indent, "arguments", p.arguments);
                if (sema_ && p.lowered) child(indent, "lowered", p.lowered);
                return;
            }
            case NodeType::CastExpr: {
                auto& p = static_cast<const CastExpr&>(*n);
                line(indent, head("CastExpr", *n) + str("targetType", p.targetType));
                child(indent, "expression", p.expression);
                return;
            }
            case NodeType::AddressOfExpr: {
                auto& p = static_cast<const AddressOfExpr&>(*n);
                line(indent, head("AddressOfExpr", *n) +
                                 (p.genericArgs.empty() ? std::string()
                                                        : strs("genericArgs", p.genericArgs)));
                child(indent, "operand", p.operand);
                return;
            }
            case NodeType::DereferenceExpr: {
                auto& p = static_cast<const DereferenceExpr&>(*n);
                line(indent, head("DereferenceExpr", *n));
                child(indent, "operand", p.operand);
                return;
            }
            case NodeType::MemberAccess: {
                auto& p = static_cast<const MemberAccessExpr&>(*n);
                line(indent, head("MemberAccess", *n) + flag("computed", p.computed) +
                                 flag("isScope", p.isScope));
                child(indent, "object", p.object);
                child(indent, "property", p.property);
                return;
            }
            case NodeType::SliceExpr: {
                auto& p = static_cast<const SliceExpr&>(*n);
                line(indent, head("SliceExpr", *n));
                child(indent, "object", p.object);
                child(indent, "start", p.start);
                child(indent, "end", p.end);
                return;
            }
            case NodeType::ArrayLiteral: {
                auto& p = static_cast<const ArrayLiteral&>(*n);
                line(indent, head("ArrayLiteral", *n));
                list(indent, "elements", p.elements);
                return;
            }
            case NodeType::ObjectLiteral: {
                auto& p = static_cast<const ObjectLiteral&>(*n);
                line(indent, head("ObjectLiteral", *n));
                list(indent, "properties", p.properties);
                return;
            }
            case NodeType::ObjectProperty: {
                auto& p = static_cast<const ObjectProperty&>(*n);
                line(indent, head("ObjectProperty", *n) + str("key", p.key));
                child(indent, "value", p.value);
                return;
            }
            case NodeType::TupleLiteral: {
                auto& p = static_cast<const TupleLiteral&>(*n);
                line(indent, head("TupleLiteral", *n));
                list(indent, "elements", p.elements);
                return;
            }
            case NodeType::StructInstantiation: {
                auto& p = static_cast<const StructInstantiation&>(*n);
                line(indent, head("StructInstantiation", *n) + str("typeName", p.typeName));
                line(indent + 2, ".fieldValues [" + std::to_string(p.fieldValues.size()) + "]");
                for (const auto& fv : p.fieldValues) {
                    line(indent + 4, "FieldValue" + str("name", fv.name));
                    child(indent + 4, "value", fv.value);
                }
                return;
            }
            case NodeType::NewExpression: {
                auto& p = static_cast<const NewExpression&>(*n);
                line(indent, head("NewExpression", *n) + str("typeName", p.typeName));
                child(indent, "initializer", p.initializer);
                child(indent, "arraySize", p.arraySize);
                list(indent, "arguments", p.arguments);
                return;
            }
            case NodeType::OptionalExpr: {
                auto& p = static_cast<const OptionalExpr&>(*n);
                line(indent, head("OptionalExpr", *n) + str("op", p.op) + str("binder", p.binder));
                child(indent, "subject", p.subject);
                child(indent, "body", p.body);
                return;
            }
            case NodeType::DeleteExpression: {
                auto& p = static_cast<const DeleteExpression&>(*n);
                line(indent, head("DeleteExpression", *n));
                child(indent, "operand", p.operand);
                return;
            }
            case NodeType::InlineAsmExpr: {
                auto& p = static_cast<const InlineAsmExpr&>(*n);
                line(indent, head("InlineAsmExpr", *n) + str("templateString", p.templateString) +
                                 str("constraints", p.constraints) +
                                 str("returnType", p.returnType) + flag("isBlock", p.isBlock) +
                                 str("rawBody", p.rawBody));
                attrs(indent, p.attributes);
                list(indent, "inputs", p.inputs);
                return;
            }
            case NodeType::Lambda: {
                auto& p = static_cast<const LambdaExpr&>(*n);
                line(indent, head("Lambda", *n) + str("name", p.name));
                if (p.function) {
                    line(indent + 2, ".function");
                    function(*p.function, indent + 4);
                } else {
                    line(indent + 2, ".function = null");
                }
                return;
            }
            case NodeType::StructDeclaration: {
                auto& p = static_cast<const StructDeclaration&>(*n);
                line(indent, head("StructDeclaration", *n) + str("name", p.name) +
                                 strs("genericParams", p.genericParams) +
                                 flag("isExported", p.isExported));
                attrs(indent, p.attributes);
                fields(indent, p.fields);
                return;
            }
            case NodeType::EnumDeclaration: {
                auto& p = static_cast<const EnumDeclaration&>(*n);
                line(indent, head("EnumDeclaration", *n) + str("name", p.name) +
                                 str("underlyingType", p.underlyingType) +
                                 flag("isExported", p.isExported));
                line(indent + 2, ".variants [" + std::to_string(p.variants.size()) + "]");
                for (const auto& v : p.variants) {
                    line(indent + 4, "Variant" + str("name", v.name) + num("value", v.value) +
                                         flag("hasExplicitValue", v.hasExplicitValue) +
                                         strs("payloadTypes", v.payloadTypes));
                }
                return;
            }
            case NodeType::ClassDeclaration: {
                auto& p = static_cast<const ClassDeclaration&>(*n);
                line(indent, head("ClassDeclaration", *n) + str("name", p.name) +
                                 strs("genericParams", p.genericParams) +
                                 flag("isExported", p.isExported));
                attrs(indent, p.attributes);
                fields(indent, p.fields);
                methods(indent, p.methods);
                return;
            }
            case NodeType::ImplBlock: {
                auto& p = static_cast<const ImplBlock&>(*n);
                line(indent, head("ImplBlock", *n) + str("typeName", p.typeName));
                methods(indent, p.methods);
                return;
            }
            case NodeType::CompileTimeIf: {
                auto& p = static_cast<const CompileTimeIfExpr&>(*n);
                line(indent, head("CompileTimeIf", *n));
                line(indent + 2, ".branches [" + std::to_string(p.branches.size()) + "]");
                for (const auto& b : p.branches) {
                    line(indent + 4, "Branch");
                    child(indent + 4, "condition", b.condition);
                    list(indent + 4, "body", b.body);
                }
                return;
            }
            case NodeType::TypeAliasDeclaration: {
                auto& p = static_cast<const TypeAliasDeclaration&>(*n);
                line(indent, head("TypeAliasDeclaration", *n) + str("name", p.name) +
                                 str("targetType", p.targetType) +
                                 flag("isExported", p.isExported));
                return;
            }
            case NodeType::DestructureStatement: {
                auto& p = static_cast<const DestructureStatement&>(*n);
                line(indent, head("DestructureStatement", *n));
                line(indent + 2, ".bindings [" + std::to_string(p.bindings.size()) + "]");
                for (const auto& b : p.bindings) {
                    line(indent + 4, "Binding" + str("typeHint", b.typeHint) + str("name", b.name));
                }
                child(indent, "value", p.value);
                return;
            }
            default:
                line(indent, head("Unknown", *n));
                return;
        }
    }

    void function(const FunctionDeclaration& f, int indent) {
        line(indent, head("FunctionDeclaration", f) + str("name", f.name) +
                         str("returnType", f.returnType) + strs("genericParams", f.genericParams) +
                         flag("hasBody", f.hasBody) + flag("isExtern", f.isExtern) +
                         flag("isExported", f.isExported) + flag("isComptime", f.isComptime));
        params(indent, f.parameters);
        attrs(indent, f.attributes);
        list(indent, "body", f.body);
    }

    void methods(int indent, const std::vector<Method>& ms) {
        line(indent + 2, ".methods [" + std::to_string(ms.size()) + "]");
        for (const auto& m : ms) method(indent + 4, m);
    }

    void method(int indent, const Method& m) {
        line(indent, "Method" + str("name", m.name) + str("returnType", m.returnType) +
                         flag("hasExplicitReturnType", m.hasExplicitReturnType) +
                         flag("isConstructor", m.isConstructor) +
                         flag("isDestructor", m.isDestructor) +
                         flag("isOperator", m.isOperator) +
                         str("operatorSymbol", m.operatorSymbol));
        params(indent, m.parameters);
        attrs(indent, m.attributes);
        list(indent, "body", m.body);
    }

    std::string type(Types::TypeRef t) const {
        return t ? types_->toString(t) : std::string("null");
    }

    std::string types(const std::vector<Types::TypeRef>& ts) const {
        std::vector<std::string> v;
        for (auto t : ts) v.push_back(type(t));
        return "[" + joinQuoted(v) + "]";
    }

    std::string fieldList(const std::vector<std::pair<std::string, Types::TypeRef>>& fs) const {
        std::vector<std::string> v;
        for (const auto& [n, t] : fs) v.push_back(n + ":" + type(t));
        return "[" + joinQuoted(v) + "]";
    }

    static std::string joinQuoted(const std::vector<std::string>& v) {
        std::string s;
        for (size_t i = 0; i < v.size(); ++i) {
            if (i) s += ", ";
            s += quote(v[i]);
        }
        return s;
    }

    // Everything sema produced for one module, section by section, so a port
    // can match one section before the next exists.
    void semaModule(const AST::ProgramRoot& root,
                    const std::vector<ErrorReporting::Diagnostic>& diags) {
        const Sema::SemaResult& r = *sema_;
        line(0, "### tree");
        AST::NodePtr rootPtr(const_cast<AST::ProgramRoot*>(&root), [](AST::ProgramRoot*) {});
        node(rootPtr, 0);

        line(0, "### functions [" + std::to_string(r.functions.size()) + "]");
        for (const auto& f : r.functions) {
            std::vector<std::string> ps;
            for (size_t i = 0; i < f.paramTypes.size(); ++i) {
                ps.push_back((i < f.paramNames.size() ? f.paramNames[i] : "") + ":" +
                             type(f.paramTypes[i]));
            }
            line(0, "Function" + str("name", f.name) + str("mangled", f.mangledName) +
                        " params=[" + joinQuoted(ps) + "]" + str("returns", type(f.returnType)) +
                        flag("external", f.isExternal) + flag("unsafe", f.isUnsafe) +
                        flag("exported", f.isExported) + flag("comptime", f.isComptime) +
                        flag("genericInstance", f.isGenericInstance) +
                        flag("hasDecl", f.decl != nullptr));
        }
        line(0, "### structs [" + std::to_string(r.structs.size()) + "]");
        for (const auto& s : r.structs) {
            line(0, "Struct" + str("name", s.name) + " fields=" + fieldList(s.fields) +
                        flag("packed", s.packed) + num("align", s.align) +
                        flag("exported", s.isExported));
        }
        line(0, "### classes [" + std::to_string(r.classes.size()) + "]");
        for (const auto& c : r.classes) {
            std::vector<std::string> ms, os;
            for (const auto& [k, v] : c.methodMangled) ms.push_back(k + "=" + v);
            for (const auto& [k, v] : c.operatorMangled) os.push_back(k + "=" + v);
            line(0, "Class" + str("name", c.name) + " fields=" + fieldList(c.fields) +
                        strs("methodNames", c.methodNames) + " methods=[" + joinQuoted(ms) + "]" +
                        " operators=[" + joinQuoted(os) + "]" +
                        str("constructor", c.constructorMangled) +
                        " constructorParams=" + types(c.constructorParams) +
                        str("destructor", c.destructorMangled) + flag("exported", c.isExported));
        }
        line(0, "### enums [" + std::to_string(r.enums.size()) + "]");
        for (const auto& e : r.enums) {
            std::vector<std::string> vs;
            for (const auto& [k, v] : e.variants) vs.push_back(k + "=" + std::to_string(v));
            line(0, "Enum" + str("name", e.name) + str("underlying", type(e.underlying)) +
                        " variants=[" + joinQuoted(vs) + "]" + flag("exported", e.isExported));
        }
        line(0, "### sumtypes [" + std::to_string(r.sumTypes.size()) + "]");
        for (const auto& st : r.sumTypes) {
            line(0, "SumType" + str("name", st.name) + flag("exported", st.isExported));
            for (const auto& v : st.variants) {
                line(2, "Variant" + str("name", v.name) + num("tag", v.tag) +
                            " payload=" + types(v.payload));
            }
        }
        line(0, "### globals [" + std::to_string(r.globals.size()) + "]");
        for (const auto& g : r.globals) {
            line(0, "Global" + str("name", g.name) + str("type", type(g.type)) +
                        flag("const", g.isConst) + flag("exported", g.isExported) +
                        flag("imported", g.isImported));
        }
        line(0, "### instantiations [" + std::to_string(r.genericInstantiations.size()) + "]");
        for (const auto& gi : r.genericInstantiations) {
            line(0, "Generic" + str("template", gi.templateName) + str("mangled", gi.mangledName) +
                        strs("typeArgs", gi.typeArgs) + " params=" + types(gi.paramTypes) +
                        str("returns", type(gi.returnType)));
            if (gi.decl) function(*gi.decl, 2);
        }
        line(0, "### classinstantiations [" +
                    std::to_string(r.genericClassInstantiations.size()) + "]");
        for (const auto& gc : r.genericClassInstantiations) {
            line(0, "GenericClass" + str("mangled", gc.mangledName) +
                        str("template", gc.templateDecl ? gc.templateDecl->name : "") +
                        strs("typeArgs", gc.typeArgs));
            for (const auto& m : gc.methods) {
                if (m) method(2, *m);
            }
        }
        line(0, "### diagnostics [" + std::to_string(diags.size()) + "]");
        for (const auto& d : diags) {
            const char* level = d.level == ErrorReporting::ErrorLevel::Error     ? "error"
                                : d.level == ErrorReporting::ErrorLevel::Warning ? "warning"
                                : d.level == ErrorReporting::ErrorLevel::Info    ? "info"
                                                                                 : "hint";
            line(0, std::string("Diag ") + level + str("code", d.code) +
                        num("line", d.location.line) + num("column", d.location.column) +
                        num("length", d.location.length) + num("offset", d.location.offset) +
                        str("message", d.message) + str("hint", d.hint));
        }
    }

private:
    std::string& out_;
    const Sema::SemaResult* sema_ = nullptr;
    const Types::TypeContext* types_ = nullptr;
    std::unordered_set<const ExprAST*> comptime_;

    void line(int indent, const std::string& text) {
        out_.append(static_cast<size_t>(indent), ' ');
        out_ += text;
        out_ += '\n';
    }

    std::string head(const char* kind, const ExprAST& n) const {
        const SourceRange& r = n.range;
        std::string h = std::string(kind) + " @" + std::to_string(r.startOffset) + ".." +
                        std::to_string(r.endOffset) + " " + std::to_string(r.startLine) + ":" +
                        std::to_string(r.startColumn) + ".." + std::to_string(r.endLine) + ":" +
                        std::to_string(r.endColumn);
        if (!sema_) return h;
        // What sema recorded for this node: its type, the symbol a call binds
        // to, the type `.insize`/`.inalign` measures, a folded comptime call.
        if (auto it = sema_->exprTypes.find(&n); it != sema_->exprTypes.end()) {
            h += " :" + quote(type(it->second));
        }
        if (auto it = sema_->callTargets.find(&n); it != sema_->callTargets.end()) {
            h += " ->" + quote(it->second);
        }
        if (auto it = sema_->insizeTypes.find(&n); it != sema_->insizeTypes.end()) {
            h += " insize=" + quote(type(it->second));
        }
        if (auto it = sema_->inalignTypes.find(&n); it != sema_->inalignTypes.end()) {
            h += " inalign=" + quote(type(it->second));
        }
        if (comptime_.count(&n)) h += " comptime";
        return h;
    }

    static std::string quote(const std::string& s) {
        std::string q = "\"";
        for (unsigned char c : s) {
            switch (c) {
                case '\\': q += "\\\\"; break;
                case '"': q += "\\\""; break;
                case '\n': q += "\\n"; break;
                case '\t': q += "\\t"; break;
                case '\r': q += "\\r"; break;
                default:
                    if (c < 0x20 || c == 0x7f) {
                        char buf[5];
                        std::snprintf(buf, sizeof buf, "\\x%02x", c);
                        q += buf;
                    } else {
                        q.push_back(static_cast<char>(c));
                    }
            }
        }
        return q + "\"";
    }

    static std::string str(const char* key, const std::string& v) {
        return std::string(" ") + key + "=" + quote(v);
    }

    static std::string strs(const char* key, const std::vector<std::string>& v) {
        std::string s = std::string(" ") + key + "=[";
        for (size_t i = 0; i < v.size(); ++i) {
            if (i) s += ", ";
            s += quote(v[i]);
        }
        return s + "]";
    }

    static std::string flag(const char* key, bool v) {
        return std::string(" ") + key + "=" + (v ? "1" : "0");
    }

    static std::string num(const char* key, long long v) {
        return std::string(" ") + key + "=" + std::to_string(v);
    }

    void child(int indent, const char* label, const NodePtr& n) {
        if (!n) {
            line(indent + 2, std::string(".") + label + " = null");
            return;
        }
        line(indent + 2, std::string(".") + label);
        node(n, indent + 4);
    }

    void list(int indent, const char* label, const NodeList& nodes) {
        line(indent + 2, std::string(".") + label + " [" + std::to_string(nodes.size()) + "]");
        for (const auto& n : nodes) node(n, indent + 4);
    }

    void attrs(int indent, const std::vector<Attribute>& attributes) {
        line(indent + 2, ".attributes [" + std::to_string(attributes.size()) + "]");
        for (const auto& a : attributes) {
            line(indent + 4, "Attr" + str("name", a.name) + str("value", a.value));
        }
    }

    void params(int indent, const std::vector<Parameter>& parameters) {
        line(indent + 2, ".parameters [" + std::to_string(parameters.size()) + "]");
        for (const auto& p : parameters) {
            line(indent + 4, "Param" + str("name", p.name) + str("type", p.type) +
                                 flag("isVolatile", p.isVolatile));
        }
    }

    void fields(int indent, const std::vector<StructField>& fs) {
        line(indent + 2, ".fields [" + std::to_string(fs.size()) + "]");
        for (const auto& f : fs) {
            line(indent + 4, "Field" + str("name", f.name) + str("type", f.type));
        }
    }


};

}  // namespace

std::string dumpAst(const AST::NodePtr& root) {
    std::string out;
    Dumper d(out);
    d.node(root, 0);
    return out;
}

std::string dumpSemaModule(const AST::ProgramRoot& root, const Sema::SemaResult& sema,
                           const Types::TypeContext& types,
                           const std::vector<ErrorReporting::Diagnostic>& diags) {
    std::string out;
    Dumper d(out, sema, types);
    d.semaModule(root, diags);
    return out;
}
