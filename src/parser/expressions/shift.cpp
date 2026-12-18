
#include <parser/parser.hpp>

#include <memory>

void ecxSpanBinary(AST::ExprAST& node, const AST::NodePtr& lhs,
                   const AST::NodePtr& rhs);

AST::NodePtr Parser::parseShift() {
    AST::NodePtr left = parseAdditive();

    while (check(TokenType::Shl) || check(TokenType::Shr)) {
        std::string op = current().value;
        advance();
        skipNewlines();   // an operator at the end of a line continues the expression
        AST::NodePtr right = parseAdditive();

        auto node = std::make_shared<AST::ShiftOperationExpr>();
        node->op = op;
        node->lhs = left;
        node->rhs = right;
        ecxSpanBinary(*node, left, right);
        left = node;
    }

    return left;
}

// The bitwise operators, below shift and above comparison, as in Rust:
// `&` binds tighter than `^`, which binds tighter than `|`. So
// `r << 16 | g << 8 | b` and `x & mask == 0` mean what they look like.
#define INSTY_BITWISE_LEVEL(NAME, TOKEN, NEXT)                                 \
    AST::NodePtr Parser::NAME() {                                              \
        AST::NodePtr left = NEXT();                                            \
        while (check(TokenType::TOKEN)) {                                      \
            std::string op = current().value;                                  \
            advance();                                                         \
            skipNewlines();                                                    \
            AST::NodePtr right = NEXT();                                       \
            auto node = std::make_shared<AST::BinaryOperationExpr>();          \
            node->op = op;                                                     \
            node->lhs = left;                                                  \
            node->rhs = right;                                                 \
            ecxSpanBinary(*node, left, right);                                 \
            left = node;                                                       \
        }                                                                      \
        return left;                                                           \
    }

INSTY_BITWISE_LEVEL(parseBitAnd, Amp, parseShift)
INSTY_BITWISE_LEVEL(parseBitXor, Caret, parseBitAnd)
INSTY_BITWISE_LEVEL(parseBitOr, Pipe, parseBitXor)
