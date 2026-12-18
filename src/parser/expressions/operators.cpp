
#include <parser/parser.hpp>

#include <memory>

void ecxSpanBinary(AST::ExprAST& node, const AST::NodePtr& lhs,
                   const AST::NodePtr& rhs) {
    if (lhs) {
        node.range.startOffset = lhs->range.startOffset;
        node.range.startLine = lhs->range.startLine;
        node.range.startColumn = lhs->range.startColumn;
    }
    if (rhs) {
        node.range.endOffset = rhs->range.endOffset;
        node.range.endLine = rhs->range.endLine;
        node.range.endColumn = rhs->range.endColumn;
    }
}

// `a ?: b`: between comparison and the bitwise operators, right-associative. The fallback may
// leave instead: `a ?: return x`, `?: break`, `?: skip`.
AST::NodePtr Parser::parseElvis() {
    AST::NodePtr left = parseBitOr();
    if (!check(TokenType::QuestionColon)) return left;
    advance();
    skipNewlines();
    AST::NodePtr right;
    if (check(TokenType::KwReturn) || check(TokenType::KwBreak) || check(TokenType::KwSkip)) {
        right = parseStatement();
    } else {
        right = parseElvis();
    }
    auto node = std::make_shared<AST::OptionalExpr>();
    node->op = "?:";
    node->subject = left;
    node->body = right;
    ecxSpanBinary(*node, left, right);
    return node;
}

AST::NodePtr Parser::parseComparison() {
    AST::NodePtr left = parseElvis();

    while (check(TokenType::Lt) || check(TokenType::Gt) ||
           check(TokenType::Le) || check(TokenType::Ge)) {
        std::string op = current().value;
        advance();
        skipNewlines();   // an operator at the end of a line continues the expression
        AST::NodePtr right = parseElvis();

        auto node = std::make_shared<AST::BinaryOperationExpr>();
        node->op = op;
        node->lhs = left;
        node->rhs = right;
        ecxSpanBinary(*node, left, right);
        left = node;
    }

    return left;
}
