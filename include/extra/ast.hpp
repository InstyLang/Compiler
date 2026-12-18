#pragma once


#include <map>
#include <memory>
#include <string>
#include <vector>

#include <utilities/int128.hpp>

namespace AST {

enum class NodeType {
    ProgramRoot,
    ModuleDeclaration,
    ImportStatement,
    FunctionDeclaration,
    VariableDeclaration,
    AssignmentExpr,
    IfStatement,
    WhileLoop,
    InfiniteLoop,
    ForLoop,
    WhenStatement,
    SwitchStatement,
    ReturnStatement,
    BreakStatement,
    SkipStatement,
    UnsafeBlock,
    ExpressionStatement,

    IntegerLiteral,
    FloatLiteral,
    BoolLiteral,
    StringLiteral,
    IdentifierExpr,
    UnaryExpr,
    BinaryOperation,
    EqualityCheck,
    LogicalOperation,
    ShiftOperation,
    FunctionCall,
    BuiltinCall,
    CastExpr,
    AddressOfExpr,
    DereferenceExpr,
    MemberAccess,
    IndexExpr,
    SliceExpr,
    ArrayLiteral,
    ObjectLiteral,
    ObjectProperty,
    StructInstantiation,
    NewExpression,
    DeleteExpression,
    InlineAsmExpr,
    Lambda,

    TypeReference,
    StructDeclaration,
    EnumDeclaration,
    ClassDeclaration,
    ImplBlock,
    CompileTimeIf,
    TypeAliasDeclaration,
    DestructureStatement,
    TupleLiteral,
    OptionalExpr,

    Unknown
};

struct SourceRange {
    int startOffset = -1;
    int endOffset = -1;
    int startLine = 0;
    int startColumn = 0;
    int endLine = 0;
    int endColumn = 0;
};

struct Attribute {
    std::string name;
    std::string value;
};

struct ExprAST {
    SourceRange range;
    virtual ~ExprAST() = default;
    virtual NodeType nodeType() const = 0;
};

using NodePtr = std::shared_ptr<ExprAST>;
using NodeList = std::vector<std::shared_ptr<ExprAST>>;


struct ProgramRoot : ExprAST {
    std::string moduleName;
    std::vector<std::string> imports;
    // `import a::b as x` records x -> "a::b". Qualifiers resolve through this
    // before they are compared with the module path.
    std::map<std::string, std::string> importAliases;
    NodeList body;
    NodeType nodeType() const override { return NodeType::ProgramRoot; }
};

struct ImportStatement : ExprAST {
    std::string moduleName;
    std::string alias;
    std::vector<std::string> importedSymbols;
    bool isWildcard = false;
    NodeType nodeType() const override { return NodeType::ImportStatement; }
};

struct Parameter {
    std::string name;
    std::string type;
    bool isVolatile = false;
};

struct FunctionDeclaration : ExprAST {
    std::string name;
    std::vector<Parameter> parameters;
    std::string returnType;
    std::vector<std::string> genericParams;
    std::vector<Attribute> attributes;
    NodeList body;
    bool hasBody = true;
    bool isExtern = false;   // declared with the `extern` keyword (external C symbol)
    bool isExported = false; // declared with the `export` keyword (visible to importers)
    bool isComptime = false; // marked with [comptime(on)] or [comptime]
    NodeType nodeType() const override { return NodeType::FunctionDeclaration; }
};


struct VariableDeclarationExpr : ExprAST {
    std::string identifier;
    std::string typeHint;
    NodePtr initialValue;
    NodeList constructorArgs;
    bool isConst = false;
    bool isArray = false;
    int arraySize = 0;
    bool isExported = false; // declared with the `export` keyword (visible to importers)
    NodeType nodeType() const override { return NodeType::VariableDeclaration; }
};

struct AssignmentExpr : ExprAST {
    NodePtr target;
    NodePtr value;
    // Writes into uninitialized storage (`@place`): there is no old value to
    // destroy first.
    bool initializes = false;
    NodeType nodeType() const override { return NodeType::AssignmentExpr; }
};

struct IfStatement : ExprAST {
    NodePtr condition;
    NodeList consequent;
    NodeList alternate;
    NodeType nodeType() const override { return NodeType::IfStatement; }
};

struct WhileLoop : ExprAST {
    NodePtr condition;
    NodeList body;
    NodeType nodeType() const override { return NodeType::WhileLoop; }
};

struct InfiniteLoop : ExprAST {
    NodeList body;
    NodeType nodeType() const override { return NodeType::InfiniteLoop; }
};

// `for <var> in <iterable> { ... }` or `for <var> in <start>..<end> { ... }`.
// Range form (`isRange`): iterate the half-open integer range [start, end).
// Iterable form: iterate the elements of a slice, fixed array, or `text`, with
// `var` bound to a copy of each element.
struct ForLoop : ExprAST {
    std::string varName;
    bool isRange = false;
    NodePtr iterable;     // iterable form: the source (slice/array/text)
    NodePtr rangeStart;   // range form: lower bound (inclusive)
    NodePtr rangeEnd;     // range form: upper bound (exclusive)
    NodeList body;
    NodeType nodeType() const override { return NodeType::ForLoop; }
};

struct WhenStatement : ExprAST {
    NodePtr condition;
    NodeList consequent;
    NodeType nodeType() const override { return NodeType::WhenStatement; }
};

// `switch subject { Variant(bindings) => body, ..., _ => body }`. Destructures a
// tagged-union value: each non-default arm names a variant and binds its payload
// fields to fresh locals scoped to the arm body.
struct SwitchArm {
    std::string variant;               // variant name (empty for the `_` arm)
    // Further variants of a multi-pattern arm, `A | B | C => ...` (variant is
    // A). Such an arm binds no payload.
    std::vector<std::string> alternatives;
    std::vector<std::string> bindings; // payload binding names (may be empty)
    NodeList body;
    bool isDefault = false;
};

struct SwitchStatement : ExprAST {
    NodePtr subject;
    std::vector<SwitchArm> arms;
    NodeType nodeType() const override { return NodeType::SwitchStatement; }
};

struct ReturnStatement : ExprAST {
    NodePtr returnValue;
    NodeType nodeType() const override { return NodeType::ReturnStatement; }
};

struct BreakStatement : ExprAST {
    NodeType nodeType() const override { return NodeType::BreakStatement; }
};

struct SkipStatement : ExprAST {
    NodeType nodeType() const override { return NodeType::SkipStatement; }
};

struct UnsafeBlock : ExprAST {
    NodeList body;
    // `unchecked { ... }`: no bounds or overflow checks inside, and no unsafe
    // permissions (sema checks the body as ordinary code).
    bool unchecked = false;
    NodeType nodeType() const override { return NodeType::UnsafeBlock; }
};


struct IntegerLiteral : ExprAST {
    // 128-bit so that i128/u128 literals are represented exactly. Narrower
    // literals (the common case) still fit and read back as 64-bit words via
    // low64() at the use sites that only need 64 bits. Utilities::Int128 is
    // the portable two-word type (MSVC has no native 128-bit integer).
    Utilities::Int128 value{};
    std::string raw;
    NodeType nodeType() const override { return NodeType::IntegerLiteral; }
};

struct FloatLiteral : ExprAST {
    double value = 0.0;
    std::string raw;
    NodeType nodeType() const override { return NodeType::FloatLiteral; }
};

struct BoolLiteral : ExprAST {
    bool value = false;
    NodeType nodeType() const override { return NodeType::BoolLiteral; }
};

struct StringLiteral : ExprAST {
    std::string value;
    bool hasInterpolation = false;
    bool isRaw = false;   // `...` raw string (no escapes, multiline)
    bool isByte = false;  // b"..." byte slice literal (type u8[])
    std::vector<std::string> literalParts;
    NodeList exprParts;
    NodeType nodeType() const override { return NodeType::StringLiteral; }
};

struct IdentifierExpr : ExprAST {
    std::string name;
    NodeType nodeType() const override { return NodeType::IdentifierExpr; }
};

struct UnaryExpr : ExprAST {
    std::string op;
    NodePtr operand;
    // Set by sema: a signed negation that traps on overflow (`-MIN`).
    bool checkOverflow = false;
    NodeType nodeType() const override { return NodeType::UnaryExpr; }
};

struct BinaryOperationExpr : ExprAST {
    std::string op;
    NodePtr lhs;
    NodePtr rhs;
    // Set by sema: integer `+ - *` that traps (ud2) when the result does not
    // fit its type. Off for the wrapping operators (`+% -% *%`), inside
    // `unchecked { }` and when overflow checks are disabled.
    bool checkOverflow = false;
    // Set by sema when the operator was `+% -% *%` (op then holds the plain one),
    // so checking the node again keeps it wrapping.
    bool wraps = false;
    NodeType nodeType() const override { return NodeType::BinaryOperation; }
};

struct EqualityCheckExpr : ExprAST {
    std::string op;
    NodePtr left;
    NodePtr right;
    NodeType nodeType() const override { return NodeType::EqualityCheck; }
};

struct LogicalOperationExpr : ExprAST {
    std::string op;
    NodePtr left;
    NodePtr right;
    NodeType nodeType() const override { return NodeType::LogicalOperation; }
};

struct ShiftOperationExpr : ExprAST {
    std::string op;
    NodePtr lhs;
    NodePtr rhs;
    NodeType nodeType() const override { return NodeType::ShiftOperation; }
};

struct FunctionCallExpr : ExprAST {
    NodePtr callee;
    NodeList arguments;
    std::vector<std::string> genericArgs;
    NodeType nodeType() const override { return NodeType::FunctionCall; }
};

struct BuiltinCallExpr : ExprAST {
    std::string name;
    NodeList arguments;
    std::vector<std::string> genericArgs;
    // What sema lowered `@clone` / `@take` / `@place` to for this node's types (a
    // `.clone()` call, a dereference, an initializing assignment), or null. Not
    // cloned: each generic instantiation lowers its own copy.
    NodePtr lowered;
    // @embedFile/@embedBytes: the file the path names, resolved beside the
    // source file by the parser; the argument keeps the path as written.
    std::string embedPath;
    // The file to read for @embedFile/@embedBytes with literal `written`.
    const std::string& embedFileFor(const std::string& written) const {
        return embedPath.empty() ? written : embedPath;
    }
    NodeType nodeType() const override { return NodeType::BuiltinCall; }
};

struct CastExpr : ExprAST {
    std::string targetType;
    NodePtr expression;
    NodeType nodeType() const override { return NodeType::CastExpr; }
};

struct AddressOfExpr : ExprAST {
    NodePtr operand;
    // Made by sema: a variable passed to an `inout` parameter.
    bool forInout = false;
    // `&f<T, ...>`: a generic function's instance; sema sets its symbol.
    std::vector<std::string> genericArgs;
    std::string instanceSymbol;
    NodeType nodeType() const override { return NodeType::AddressOfExpr; }
};

struct DereferenceExpr : ExprAST {
    NodePtr operand;
    // Made by sema: a read or write of an `inout` parameter (safe).
    bool viaInout = false;
    NodeType nodeType() const override { return NodeType::DereferenceExpr; }
};

struct MemberAccessExpr : ExprAST {
    NodePtr object;
    NodePtr property;
    bool computed = false;
    bool isScope = false;
    // Indexing inside `unchecked { }`: no bounds check.
    bool uncheckedBounds = false;
    // Made by sema: a Box/Shared's pointer field, read to reach its target
    // (safe: the smart pointer keeps the target alive).
    bool viaSmartPointer = false;
    // Made by sema for `T?` (property `__val` or `__has`): 1 the payload, 2 the
    // payload after a null check that traps (`x!!`), 3 the has-a-value flag.
    int optionalPart = 0;
    NodeType nodeType() const override { return NodeType::MemberAccess; }
};

struct ArrayLiteral : ExprAST {
    NodeList elements;
    NodeType nodeType() const override { return NodeType::ArrayLiteral; }
};

// A sub-slice expression `object[start..end]`. `start`/`end` are optional
// (`object[..end]`, `object[start..]`, `object[..]`): a null bound defaults to
// 0 / the source length. The result is a slice `T[]` over the source's storage.
struct SliceExpr : ExprAST {
    NodePtr object;
    NodePtr start;  // may be null (defaults to 0)
    NodePtr end;    // may be null (defaults to source length)
    bool uncheckedBounds = false;  // inside `unchecked { }`
    NodeType nodeType() const override { return NodeType::SliceExpr; }
};

struct ObjectProperty : ExprAST {
    std::string key;
    NodePtr value;
    NodeType nodeType() const override { return NodeType::ObjectProperty; }
};

struct ObjectLiteral : ExprAST {
    NodeList properties;
    NodeType nodeType() const override { return NodeType::ObjectLiteral; }
};

struct TupleLiteral : ExprAST {
    NodeList elements;
    NodeType nodeType() const override { return NodeType::TupleLiteral; }
};

struct FieldValue {
    std::string name;
    NodePtr value;
};

struct StructInstantiation : ExprAST {
    std::string typeName;
    std::vector<FieldValue> fieldValues;
    NodeType nodeType() const override { return NodeType::StructInstantiation; }
};

struct NewExpression : ExprAST {
    std::string typeName;
    NodePtr initializer;
    NodePtr arraySize;
    NodeList arguments;
    NodeType nodeType() const override { return NodeType::NewExpression; }
};

// Null safety. `x!!` (op "!!"): the payload of optional x, trapping when it is
// null. `x?.rest` (op "?."): `rest` applied to the payload, which `body` reaches
// through the name `binder`; null when x is. `x ?: y` (op "?:"): x's payload, or
// y (`body`; also `return`/`break`/`skip`) when x is null.
struct OptionalExpr : ExprAST {
    std::string op;
    NodePtr subject;
    NodePtr body;
    std::string binder;
    // Set by sema. "?." whose body is not already optional: wrap its value.
    bool wrapBody = false;
    // The payload is moved out of a temporary subject (cleared after).
    bool moveOut = false;
    NodeType nodeType() const override { return NodeType::OptionalExpr; }
};

struct DeleteExpression : ExprAST {
    NodePtr operand;
    NodeType nodeType() const override { return NodeType::DeleteExpression; }
};

// Inline assembly. Two forms share this node:
//
//   legacy:  asm<i64>("syscall", "={rax},{rax},{rdi}", num, arg)
//     A single bare instruction plus LLVM-style register constraints. Kept
//     because the runtime and the syscall wrappers are written against it.
//
//   block:   asm [keep(rax), keep(rdx)]( ... NASM text ... )
//     `rawBody` holds the assembly verbatim (comments included) and is parsed by
//     the backend's own assembler. `attributes` holds the bracketed directives:
//     `keep(reg)` reserves a register for the block, meaning the allocator keeps
//     nothing live in it across the block. Registers the block touches that are
//     *not* declared are treated as clobbered, so an under-declared block costs
//     performance rather than correctness.
struct InlineAsmExpr : ExprAST {
    std::string templateString;
    std::string constraints;
    std::string returnType;
    NodeList inputs;
    bool isBlock = false;
    std::string rawBody;
    std::vector<Attribute> attributes;
    NodeType nodeType() const override { return NodeType::InlineAsmExpr; }
};

// An anonymous function: `|params| => expr` or `|params| => { ... }`. The
// parser lifts the body into a synthesized top-level function (`function`,
// named `name`). Non-capturing lambdas yield a plain function pointer (the
// lifted function's address). Capturing lambdas yield a closure pointer to a
// heap-allocated { fn_ptr, cap1, cap2, ... } struct.
struct LambdaExpr : ExprAST {
    std::string name;                               // synthesized symbol name
    std::shared_ptr<FunctionDeclaration> function;  // lifted function (owns body)
    std::vector<std::string> captures;              // enclosing variables captured
    std::string envStructName;                      // name of the env struct (if capturing)
    // Lift as a closure (an env pointer whose first word is the code) even with
    // no captures: set by sema for a lambda that initializes a `closure<...>`.
    bool forceClosure = false;
    // Set by sema: the lambda's value is a closure (captures or forceClosure).
    bool isClosure = false;
    NodeType nodeType() const override { return NodeType::Lambda; }
};


struct StructField {
    std::string name;
    std::string type;
};

struct StructDeclaration : ExprAST {
    std::string name;
    std::vector<std::string> genericParams;
    std::vector<Attribute> attributes;
    std::vector<StructField> fields;
    bool isExported = false; // declared with the `export` keyword (visible to importers)
    NodeType nodeType() const override { return NodeType::StructDeclaration; }
};

struct EnumVariant {
    std::string name;
    long long value = 0;
    bool hasExplicitValue = false;
    // Payload field type spellings for a tagged-union (sum-type) variant, e.g.
    // `Add(Expr*, Expr*)`. Empty for a plain C-style variant. An enum with any
    // payload-carrying variant is a sum type.
    std::vector<std::string> payloadTypes;
};

struct EnumDeclaration : ExprAST {
    std::string name;
    std::string underlyingType;
    std::vector<EnumVariant> variants;
    bool isExported = false; // declared with the `export` keyword (visible to importers)
    NodeType nodeType() const override { return NodeType::EnumDeclaration; }
};

struct Method {
    std::string name;
    std::vector<Parameter> parameters;
    std::string returnType;
    bool hasExplicitReturnType = false;
    std::vector<Attribute> attributes;
    bool isConstructor = false;
    bool isDestructor = false;
    bool isOperator = false;
    std::string operatorSymbol;
    NodeList body;
};

struct ClassDeclaration : ExprAST {
    std::string name;
    std::vector<std::string> genericParams;
    std::vector<Attribute> attributes;
    std::vector<StructField> fields;
    std::vector<Method> methods;
    bool isExported = false; // declared with the `export` keyword (visible to importers)
    NodeType nodeType() const override { return NodeType::ClassDeclaration; }
};

struct ImplBlock : ExprAST {
    std::string typeName;
    std::vector<Method> methods;
    NodeType nodeType() const override { return NodeType::ImplBlock; }
};

struct CompileTimeBranch {
    NodePtr condition;
    NodeList body;
};

struct CompileTimeIfExpr : ExprAST {
    std::vector<CompileTimeBranch> branches;
    NodeType nodeType() const override { return NodeType::CompileTimeIf; }
};

struct TypeAliasDeclaration : ExprAST {
    std::string name;
    std::string targetType;
    bool isExported = false;
    NodeType nodeType() const override { return NodeType::TypeAliasDeclaration; }
};

struct DestructureBinding {
    std::string typeHint; // e.g. "i32" or "" for inferred
    std::string name;
};

struct DestructureStatement : ExprAST {
    std::vector<DestructureBinding> bindings;
    NodePtr value;
    NodeType nodeType() const override { return NodeType::DestructureStatement; }
};


template <typename T>
NodeType nodeTypeOf();

#define INSTY_NODE_TYPE_OF(TYPE, ENUM) \
    template <> inline NodeType nodeTypeOf<TYPE>() { return NodeType::ENUM; }

INSTY_NODE_TYPE_OF(ProgramRoot, ProgramRoot)
INSTY_NODE_TYPE_OF(ImportStatement, ImportStatement)
INSTY_NODE_TYPE_OF(FunctionDeclaration, FunctionDeclaration)
INSTY_NODE_TYPE_OF(VariableDeclarationExpr, VariableDeclaration)
INSTY_NODE_TYPE_OF(AssignmentExpr, AssignmentExpr)
INSTY_NODE_TYPE_OF(IfStatement, IfStatement)
INSTY_NODE_TYPE_OF(WhileLoop, WhileLoop)
INSTY_NODE_TYPE_OF(InfiniteLoop, InfiniteLoop)
INSTY_NODE_TYPE_OF(ForLoop, ForLoop)
INSTY_NODE_TYPE_OF(WhenStatement, WhenStatement)
INSTY_NODE_TYPE_OF(SwitchStatement, SwitchStatement)
INSTY_NODE_TYPE_OF(ReturnStatement, ReturnStatement)
INSTY_NODE_TYPE_OF(BreakStatement, BreakStatement)
INSTY_NODE_TYPE_OF(SkipStatement, SkipStatement)
INSTY_NODE_TYPE_OF(UnsafeBlock, UnsafeBlock)
INSTY_NODE_TYPE_OF(IntegerLiteral, IntegerLiteral)
INSTY_NODE_TYPE_OF(FloatLiteral, FloatLiteral)
INSTY_NODE_TYPE_OF(BoolLiteral, BoolLiteral)
INSTY_NODE_TYPE_OF(StringLiteral, StringLiteral)
INSTY_NODE_TYPE_OF(IdentifierExpr, IdentifierExpr)
INSTY_NODE_TYPE_OF(UnaryExpr, UnaryExpr)
INSTY_NODE_TYPE_OF(BinaryOperationExpr, BinaryOperation)
INSTY_NODE_TYPE_OF(EqualityCheckExpr, EqualityCheck)
INSTY_NODE_TYPE_OF(LogicalOperationExpr, LogicalOperation)
INSTY_NODE_TYPE_OF(ShiftOperationExpr, ShiftOperation)
INSTY_NODE_TYPE_OF(FunctionCallExpr, FunctionCall)
INSTY_NODE_TYPE_OF(BuiltinCallExpr, BuiltinCall)
INSTY_NODE_TYPE_OF(CastExpr, CastExpr)
INSTY_NODE_TYPE_OF(AddressOfExpr, AddressOfExpr)
INSTY_NODE_TYPE_OF(DereferenceExpr, DereferenceExpr)
INSTY_NODE_TYPE_OF(MemberAccessExpr, MemberAccess)
INSTY_NODE_TYPE_OF(ArrayLiteral, ArrayLiteral)
INSTY_NODE_TYPE_OF(SliceExpr, SliceExpr)
INSTY_NODE_TYPE_OF(ObjectProperty, ObjectProperty)
INSTY_NODE_TYPE_OF(ObjectLiteral, ObjectLiteral)
INSTY_NODE_TYPE_OF(StructInstantiation, StructInstantiation)
INSTY_NODE_TYPE_OF(NewExpression, NewExpression)
INSTY_NODE_TYPE_OF(DeleteExpression, DeleteExpression)
INSTY_NODE_TYPE_OF(InlineAsmExpr, InlineAsmExpr)
INSTY_NODE_TYPE_OF(LambdaExpr, Lambda)
INSTY_NODE_TYPE_OF(StructDeclaration, StructDeclaration)
INSTY_NODE_TYPE_OF(EnumDeclaration, EnumDeclaration)
INSTY_NODE_TYPE_OF(ClassDeclaration, ClassDeclaration)
INSTY_NODE_TYPE_OF(ImplBlock, ImplBlock)
INSTY_NODE_TYPE_OF(CompileTimeIfExpr, CompileTimeIf)
INSTY_NODE_TYPE_OF(TypeAliasDeclaration, TypeAliasDeclaration)
INSTY_NODE_TYPE_OF(DestructureStatement, DestructureStatement)
INSTY_NODE_TYPE_OF(TupleLiteral, TupleLiteral)

#undef INSTY_NODE_TYPE_OF

template <typename T>
std::shared_ptr<T> ast_cast(const std::shared_ptr<ExprAST>& node) {
    if (node && node->nodeType() == nodeTypeOf<T>()) {
        return std::static_pointer_cast<T>(node);
    }
    return nullptr;
}

}

