#pragma once


#include <map>
#include <optional>
#include <set>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <extra/ast.hpp>
#include <extra/type_system.hpp>
#include <sema/sema.hpp>
#include <utilities/errors.hpp>
#include <utilities/int128.hpp>

namespace Sema {

struct Scope {
    std::map<std::string, Types::TypeRef> vars;
    // Optional locals known not to be null here (smart casts): reading one
    // reads its payload.
    std::set<std::string> nonNull;
    // Function-local `type` aliases declared in this scope, with whatever each
    // name meant before (empty optional: nothing), restored when it closes.
    std::vector<std::pair<std::string, std::optional<std::string>>> shadowedAliases;
};

// Insty's naming rule (naming.cpp): an underscore inside a name, after any
// leading ones, is snake_case; suggestedName gives the spelling to use.
bool isSnakeCaseName(const std::string& name);
std::string suggestedName(const std::string& name, bool isType);

class Checker {
public:
    Checker(Types::TypeContext& types, ErrorReporting::ErrorReporter* reporter,
            SemaResult& result);

    void run(const std::shared_ptr<AST::ProgramRoot>& program,
             const std::vector<FunctionInfo>& importedFunctions,
             const std::vector<StructInfo>& importedStructs,
             const std::vector<ClassInfo>& importedClasses,
             const std::vector<EnumInfo>& importedEnums,
             const std::vector<AST::ClassDeclaration*>& importedClassTemplates = {},
             const std::vector<AST::FunctionDeclaration*>& importedFunctionTemplates = {},
             const std::vector<SumTypeInfo>& importedSumTypes = {},
             const std::vector<GlobalInfo>& importedGlobals = {},
             const std::vector<std::pair<std::string, std::string>>& importedTypeAliases = {});

    void declarePrepass(const std::shared_ptr<AST::ProgramRoot>& program);
    void declareStruct(AST::StructDeclaration* node);
    void declareEnum(AST::EnumDeclaration* node);
    void declareClass(AST::ClassDeclaration* node);
    void checkClassMethod(const std::string& className, Types::TypeRef classPtr,
                          AST::Method& method);
    void declareGlobal(AST::VariableDeclarationExpr* node);
    void declareFunction(AST::FunctionDeclaration* node);
    std::string computeMangledName(AST::FunctionDeclaration* node, bool& outIsExtern);

    static std::string substituteSpelling(const std::string& spelling,
                                          const std::string& paramName,
                                          const std::string& concreteSpelling);
    void checkInstantiationBody(const GenericInstantiation& inst);

    std::string instantiateGenericClass(const std::string& templateName,
                                        const std::vector<std::string>& typeArgs,
                                        const AST::ExprAST* at);
    struct PendingGenericMethod {
        std::string className;
        Types::TypeRef classPtr = nullptr;
        AST::Method* method = nullptr;
        std::map<std::string, Types::TypeRef> subst;
        std::string displayName;  // `Vector<String>`
        // Where an imported template was instantiated; its body's own
        // locations are in another file, so its diagnostics point here.
        const AST::ExprAST* site = nullptr;
    };
    void checkGenericClassMethod(const PendingGenericMethod& pm);

    void checkFunction(const FunctionInfo& info);
    void checkBlock(const AST::NodeList& body);
    void checkStatement(const AST::NodePtr& node);
    Types::TypeRef checkExpr(const AST::NodePtr& node);

    void checkVarDecl(AST::VariableDeclarationExpr* node);
    void checkDestructure(AST::DestructureStatement* node);
    void checkAssignment(AST::AssignmentExpr* node);
    void checkIf(AST::IfStatement* node);
    void checkWhile(AST::WhileLoop* node);
    void checkFor(AST::ForLoop* node);
    void checkLoop(AST::InfiniteLoop* node);
    void checkWhen(AST::WhenStatement* node);
    void checkSwitch(AST::SwitchStatement* node);
    void checkReturn(AST::ReturnStatement* node);
    const SumTypeInfo* sumTypeByName(const std::string& name) const;
    // If `node` is a sum-variant construction/reference `E.Variant`, returns the
    // sum type (and the variant via `outVariant`); otherwise nullptr.
    const SumTypeInfo* asSumVariantAccess(const AST::MemberAccessExpr* m,
                                          const SumVariant** outVariant) const;
    void checkUnsafe(AST::UnsafeBlock* node);

    Types::TypeRef checkIdentifier(AST::IdentifierExpr* node);
    Types::TypeRef checkUnary(AST::UnaryExpr* node);
    Types::TypeRef checkBinary(AST::BinaryOperationExpr* node);
    Types::TypeRef checkBinaryTyped(AST::BinaryOperationExpr* node);
    Types::TypeRef checkEquality(AST::EqualityCheckExpr* node);
    Types::TypeRef checkLogical(AST::LogicalOperationExpr* node);
    Types::TypeRef checkShift(AST::ShiftOperationExpr* node);
    Types::TypeRef checkCall(AST::FunctionCallExpr* node);
    // E2008/E2009: the call's arguments against `params`, skipping the first
    // `skip` entries (a method's `this`). `what` names the callee in messages,
    // e.g. "'push'" or "constructor 'Buf'".
    void checkCallArguments(AST::FunctionCallExpr* node, const std::string& what,
                            const std::vector<Types::TypeRef>& params, size_t skip);
    // Fills node->genericArgs for a call to generic `tmpl` written without
    // them, from the argument types (E2025 when a parameter cannot be inferred).
    bool inferGenericArgs(AST::FunctionCallExpr* node, AST::FunctionDeclaration* tmpl);
    // Where a closure<...> is expected, turns a non-capturing lambda or a named
    // function of the same signature into a closure value (rewriting `slot`).
    // Returns slot's type afterwards (unchanged when nothing applies).
    Types::TypeRef coerceToClosure(AST::NodePtr& slot, Types::TypeRef expected,
                                   Types::TypeRef actual);
    std::string funcValueHint(Types::TypeRef target, Types::TypeRef value);
    bool checkIntrinsicCall(AST::FunctionCallExpr* node, const std::string& name,
                            Types::TypeRef& out);
    Types::TypeRef checkBuiltin(AST::BuiltinCallExpr* node);
    Types::TypeRef checkCast(AST::CastExpr* node);
    Types::TypeRef checkLambda(AST::LambdaExpr* node);
    Types::TypeRef checkAddressOf(AST::AddressOfExpr* node);
    Types::TypeRef checkDeref(AST::DereferenceExpr* node);
    Types::TypeRef checkMember(AST::MemberAccessExpr* node);
    bool derefSmartPointer(AST::MemberAccessExpr* m, const std::string& member);
    // Null safety (`T?`).
    Types::TypeRef optionalOf(Types::TypeRef t, const AST::ExprAST* at);
    Types::TypeRef nullType();
    static bool isNullType(Types::TypeRef t);
    bool isNullLiteral(const AST::NodePtr& n);
    Types::TypeRef checkOptional(AST::NodePtr& slot);
    bool rewriteNullCompare(AST::NodePtr& slot);
    std::shared_ptr<AST::MemberAccessExpr> optionalPartOf(const AST::NodePtr& subject, int part);
    void collectNonNull(const AST::NodePtr& cond, bool whenTrue, std::set<std::string>& out);
    bool isSmartCast(const std::string& name) const;
    void dropSmartCast(const std::string& name);
    static bool blockLeaves(const AST::NodeList& body);
    Types::TypeRef checkIndex(AST::MemberAccessExpr* node);
    Types::TypeRef checkSlice(AST::SliceExpr* node);
    void checkInterpolation(AST::StringLiteral* node);
    bool isFormattable(Types::TypeRef t);

    Types::TypeRef resolveTypeSpelling(const std::string& spelling, const AST::ExprAST* at);
    bool isAssignable(Types::TypeRef target, Types::TypeRef value,
                      const AST::NodePtr& valueNode);
    bool isSliceInitializer(Types::TypeRef target, Types::TypeRef value,
                            const AST::NodePtr& valueNode);
    Types::TypeRef enumUnderlying(Types::TypeRef t) const;
    const FunctionInfo* findFunctionByMangled(const std::string& mangled) const;
    Types::TypeRef arithResult(Types::TypeRef a, Types::TypeRef b,
                               const AST::ExprAST* at);
    bool isLValue(const AST::NodePtr& node);
    bool blockReturns(const AST::NodeList& body);

    void pushScope();
    void popScope();
    bool declareLocal(const std::string& name, Types::TypeRef type, const AST::ExprAST* at);
    // E2036: a declared name in snake_case (naming.cpp).
    void checkName(const std::string& name, const std::string& what, const AST::ExprAST* at,
                   bool isType = false);
    std::set<std::pair<const AST::ExprAST*, std::string>> reportedNames_;
    Types::TypeRef lookupLocal(const std::string& name);
    // Declares a parameter; a class-typed one is borrowed (see borrowedParams_).
    bool declareParam(const std::string& name, Types::TypeRef type, const AST::ExprAST* at);
    // E2026: `what` (a parameter or return type) is a fixed array by value.
    void rejectArrayByValue(Types::TypeRef type, const std::string& what,
                            const AST::ExprAST* at);
    // The borrowed parameter an assignment target writes into, or null.
    const AST::IdentifierExpr* borrowedWriteRoot(const AST::NodePtr& target) const;
    // A class that owns resources: it has a destructor, or a class field that
    // does. Its values may not be copied bitwise (see rejectImplicitCopy).
    bool isSendType(Types::TypeRef t, std::string& why, int depth = 0) const;
    bool isOwningType(Types::TypeRef t, int depth = 0) const;
    // Reports E2024 when `value` (of type `t`) would copy an owning class out of
    // existing storage. Returns true when it reported.
    bool rejectImplicitCopy(const AST::NodePtr& value, Types::TypeRef t);
    // E1501 unless a `clone` method is `fun clone() -> <its class>`.
    void checkCloneSignature(const std::string& className, const AST::Method& m,
                             Types::TypeRef returnType, const AST::ExprAST* at);

    void setOverflowChecks(bool on) { overflowChecks_ = on; }
    Types::TypeRef record(const AST::ExprAST* node, Types::TypeRef type);
    // Replaces `slot` (a child sema rewrote) with `replacement`, keeping the old
    // node alive in SemaResult::retainedNodes: its recorded types stay keyed by
    // an address nothing else can reuse.
    void replaceNode(AST::NodePtr& slot, AST::NodePtr replacement);
    bool isIntLiteral(const AST::NodePtr& node) const;
    bool isFloatLiteral(const AST::NodePtr& node) const;
    // Records a float literal expression (see isFloatLiteral) as `target`.
    void retypeFloatLiteral(const AST::ExprAST* node, Types::TypeRef target);
    bool foldIntLiteral(const AST::NodePtr& node, Utilities::UInt128& bits,
                        bool& ok) const;

    static ErrorReporting::SourceLocation locOf(const AST::ExprAST* node);
    void emitWarning(const std::string& code, const std::string& message,
                     const AST::ExprAST* at, const std::string& hint = "");
    void emit(const std::string& code, const std::string& message,
              const AST::ExprAST* at, const std::string& hint = "");
    bool alreadyErrored(const AST::ExprAST* node);
    void markErrored(const AST::ExprAST* node);

private:
    Types::TypeContext& types_;
    ErrorReporting::ErrorReporter* reporter_;
    SemaResult& result_;

    std::vector<Scope> scopes_;

    std::multimap<std::string, FunctionInfo> functionTable_;
    std::vector<FunctionInfo> importedStore_;
    std::vector<std::string> moduleImports_;
    std::map<std::string, std::string> importAliases_;  // alias -> module path

    // The module a qualifier names: an import alias resolves to its path's last
    // segment (the module's own name, which is what functions mangle with);
    // anything else is returned unchanged.
    std::string resolveModuleQualifier(const std::string& qualifier) const;

    std::map<std::string, AST::FunctionDeclaration*> genericTemplates_;
    std::map<std::string, AST::ClassDeclaration*> genericClassTemplates_;
    std::map<std::string, bool> instantiatedGenericClasses_;
    // Instance name (`Box_Node`) -> its template and type arguments.
    std::map<std::string, std::pair<std::string, std::vector<std::string>>> genericClassOrigin_;
    std::vector<PendingGenericMethod> pendingGenericMethods_;
    // Spelling of the generic instantiation whose body is being checked (e.g.
    // `Vector<String>`), named in its diagnostics; empty outside one.
    std::string instantiationContext_;
    std::set<std::string> copyReportedContexts_;
    const AST::ExprAST* instantiationSite_ = nullptr;
    std::set<const AST::ClassDeclaration*> importedClassTemplates_;
    std::map<std::string, Types::TypeRef> currentSubst_;

    std::map<std::string, Types::TypeRef> enumConstants_;
    std::map<std::string, std::string> typeAliases_;
    std::vector<std::string> aliasStack_;           // aliases being expanded
    std::set<std::string> reportedAliasCycles_;

    struct PendingMethod {
        std::string className;
        Types::TypeRef classPtr = nullptr;
        AST::Method* method = nullptr;
    };
    std::vector<PendingMethod> pendingMethods_;
    std::map<std::string, std::vector<std::pair<std::string, Types::TypeRef>>> classFields_;
    Types::TypeRef currentThis_ = nullptr;
    std::string currentClass_;

    const FunctionInfo* currentFn_ = nullptr;
    // Class-typed parameters of the function being checked. They are the
    // caller's objects (passed by address, never copied): read-only, and not
    // returnable by value.
    std::set<std::string> borrowedParams_;
    Types::TypeRef currentReturn_ = nullptr;
    bool inUnsafe_ = false;
    // Inside `unchecked { }`: no bounds or overflow checks are asked for.
    bool inUnchecked_ = false;
    bool coercingReturn_ = false;
    bool overflowChecks_ = false;

    // Return-type inference for `auto`-return functions (used by lambdas): when
    // set, the returned values' types are unified into the return type. A
    // concrete (non-literal) type wins over an integer-literal-derived one, and
    // integers widen to the larger width.
    bool inferReturn_ = false;
    Types::TypeRef inferredReturn_ = nullptr;
    bool inferredFromLiteral_ = false;

    std::unordered_map<const AST::ExprAST*, bool> errored_;
};

}

