#include <parser/parser.hpp>

#include <extra/ast_clone.hpp>

#include <memory>

namespace {

void spanAssignment(AST::ExprAST& node, const AST::NodePtr& left, const Token& last) {
    node.range.startOffset = left ? left->range.startOffset : -1;
    node.range.startLine = left ? left->range.startLine : 0;
    node.range.startColumn = left ? left->range.startColumn : 0;
    node.range.endOffset = last.end;
    node.range.endLine = last.line;
    node.range.endColumn = last.column;
}

// A compound assignment is rewritten to `target = target op value`, which
// evaluates `target` twice. That is only the same program when evaluating it
// has no side effects, so the target may be built from names, fields, indexing,
// dereferences, casts and operators -- but no calls (`a[next()] += 1`,
// `v.get_ptr(i).n += 1`) or other expressions that could act.
bool repeatableTarget(const AST::NodePtr& node) {
    if (!node) return true;
    switch (node->nodeType()) {
        case AST::NodeType::IdentifierExpr:
        case AST::NodeType::IntegerLiteral:
        case AST::NodeType::BoolLiteral:
        case AST::NodeType::FloatLiteral:
            return true;
        case AST::NodeType::MemberAccess: {
            const auto& m = static_cast<const AST::MemberAccessExpr&>(*node);
            return repeatableTarget(m.object) && repeatableTarget(m.property);
        }
        case AST::NodeType::DereferenceExpr:
            return repeatableTarget(static_cast<const AST::DereferenceExpr&>(*node).operand);
        case AST::NodeType::UnaryExpr:
            return repeatableTarget(static_cast<const AST::UnaryExpr&>(*node).operand);
        case AST::NodeType::CastExpr:
            return repeatableTarget(static_cast<const AST::CastExpr&>(*node).expression);
        case AST::NodeType::BinaryOperation: {
            const auto& b = static_cast<const AST::BinaryOperationExpr&>(*node);
            return repeatableTarget(b.lhs) && repeatableTarget(b.rhs);
        }
        case AST::NodeType::ShiftOperation: {
            const auto& b = static_cast<const AST::ShiftOperationExpr&>(*node);
            return repeatableTarget(b.lhs) && repeatableTarget(b.rhs);
        }
        default:
            return false;
    }
}

}  // namespace

AST::NodePtr Parser::parseAssignment() {
    AST::NodePtr left = parseLogical();

    if (check(TokenType::Assign)) {
        advance();
        skipNewlines();   // `x =` at the end of a line: the value is on the next
        AST::NodePtr value = parseAssignment();

        auto node = std::make_shared<AST::AssignmentExpr>();
        node->target = left;
        node->value = value;
        node->range.startOffset = left ? left->range.startOffset : -1;
        node->range.startLine = left ? left->range.startLine : 0;
        node->range.startColumn = left ? left->range.startColumn : 0;
        node->range.endOffset = value ? value->range.endOffset : node->range.startOffset;
        node->range.endLine = value ? value->range.endLine : node->range.startLine;
        node->range.endColumn = value ? value->range.endColumn : node->range.startColumn;
        return node;
    }

    // `x op= v` => `x = x op (v)`; `x++` / `x--` => `x = x + 1` / `x = x - 1`.
    if (check(TokenType::CompoundAssign) || check(TokenType::PlusPlus) ||
        check(TokenType::MinusMinus)) {
        const Token opTok = current();
        if (!repeatableTarget(left)) {
            error("E1360", "the target of '" + opTok.value + "' cannot contain a call",
                  "it would be evaluated twice; take a pointer first, e.g. "
                  "`T* p = v.get_ptr(i)` then `p.n += 1`");
        }
        advance();

        std::string op;
        AST::NodePtr rhs;
        if (opTok.type == TokenType::CompoundAssign) {
            op = opTok.value.substr(0, opTok.value.size() - 1);  // drop the '='
            skipNewlines();
            rhs = parseLogical();
        } else {
            // `a--b` lexes as `a-- b`: an operand right after `++`/`--` means
            // the author wanted `a - -b`, not an increment statement.
            switch (current().type) {
                case TokenType::Identifier:
                case TokenType::IntegerLiteral:
                case TokenType::FloatLiteral:
                case TokenType::LParen:
                case TokenType::KwThis: {
                    const std::string sym = opTok.type == TokenType::PlusPlus ? "+" : "-";
                    error("E1361", "'" + opTok.value + "' is the " +
                                       (sym == "+" ? "increment" : "decrement") +
                                       " statement `x" + opTok.value + "`, not `" + sym +
                                       " " + sym + "`",
                          "for arithmetic with a negated operand put a space: `a " + sym +
                              " " + sym + "b`");
                    break;
                }
                default:
                    break;
            }
            op = opTok.type == TokenType::PlusPlus ? "+" : "-";
            auto one = std::make_shared<AST::IntegerLiteral>();
            one->raw = "1";
            one->value = Utilities::Int128(1);
            one->range.startOffset = opTok.start;
            one->range.endOffset = opTok.end;
            one->range.startLine = one->range.endLine = opTok.line;
            one->range.startColumn = one->range.endColumn = opTok.column;
            rhs = one;
        }

        AST::NodePtr computed;
        if (op == "<<" || op == ">>") {
            auto shift = std::make_shared<AST::ShiftOperationExpr>();
            shift->op = op;
            shift->lhs = AST::cloneNode(left);
            shift->rhs = rhs;
            computed = shift;
        } else {
            auto bin = std::make_shared<AST::BinaryOperationExpr>();
            bin->op = op;
            bin->lhs = AST::cloneNode(left);
            bin->rhs = rhs;
            computed = bin;
        }
        spanAssignment(static_cast<AST::ExprAST&>(*computed), left, previous());

        auto node = std::make_shared<AST::AssignmentExpr>();
        node->target = left;
        node->value = computed;
        spanAssignment(*node, left, previous());
        return node;
    }

    return left;
}
