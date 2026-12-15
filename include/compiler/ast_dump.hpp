#pragma once

#include <string>
#include <vector>

#include <extra/ast.hpp>
#include <extra/type_system.hpp>
#include <sema/sema.hpp>
#include <utilities/errors.hpp>

// The whole tree under `root`, one line per node (format: src/compiler/ast_dump.cpp).
std::string dumpAst(const AST::NodePtr& root);

// `--dump-sema` for one module: its tree annotated with what sema recorded per
// node, then its declaration tables, generic instances and diagnostics.
std::string dumpSemaModule(const AST::ProgramRoot& root, const Sema::SemaResult& sema,
                           const Types::TypeContext& types,
                           const std::vector<ErrorReporting::Diagnostic>& diags);
