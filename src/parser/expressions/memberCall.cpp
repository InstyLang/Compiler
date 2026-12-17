
#include <parser/parser.hpp>

#include <memory>

AST::NodePtr ecxBuildCall(Parser& parser, AST::NodePtr callee);
AST::NodePtr ecxBuildMemberAccess(Parser& parser, AST::NodePtr object);
AST::NodePtr ecxBuildScopeAccess(Parser& parser, AST::NodePtr object);
AST::NodePtr ecxBuildIndex(Parser& parser, AST::NodePtr object);

namespace {
bool looksLikeGenericCall(Parser& parser) {
    if (!parser.check(TokenType::Lt)) {
        return false;
    }
    size_t ahead = 1;
    int depth = 1;
    while (true) {
        const Token t = parser.peek(ahead);
        switch (t.type) {
            case TokenType::Lt:
                ++depth;
                break;
            case TokenType::Gt:
            case TokenType::Shr: {
                // `Vector<Vector<i64>>(...)`: the lexer reads the two closing
                // angles as one `>>`; parseTypeName splits it back.
                depth -= t.type == TokenType::Shr ? 2 : 1;
                if (depth == 0) {
                    return parser.peek(ahead + 1).type == TokenType::LParen;
                }
                if (depth < 0) return false;
                break;
            }
            case TokenType::Identifier:
            case TokenType::Comma:
            case TokenType::Star:
            case TokenType::KwVolatile:
            case TokenType::LBracket:
            case TokenType::RBracket:
            case TokenType::IntegerLiteral:
            // Signature and tuple type arguments: `Vector<closure<(i64) -> i64>>()`,
            // `Vector<(i64, text)>()`.
            case TokenType::LParen:
            case TokenType::RParen:
            case TokenType::Arrow:
                break;
            default:
                return false;
        }
        ++ahead;
        if (ahead > 64) {
            return false;
        }
    }
}
}

AST::NodePtr Parser::parsePostfix(AST::NodePtr base, bool inSafeChain) {
    AST::NodePtr node = base;

    while (!atEnd()) {
        if (check(TokenType::Bang) && peek().type == TokenType::Bang) {
            // `x!!`. It ends a `?.` chain: `a?.b!!` is `(a?.b)!!`.
            if (inSafeChain) break;
            auto un = std::make_shared<AST::OptionalExpr>();
            un->op = "!!";
            un->subject = node;
            if (node) un->range = node->range;
            advance();
            const Token second = current();
            advance();
            un->range.endOffset = second.end;
            un->range.endLine = second.line;
            un->range.endColumn = second.column;
            node = un;
        } else if (check(TokenType::QuestionDot)) {
            // `x?.rest`: the rest of the chain applies to the payload, reached
            // through the placeholder `__it`.
            auto safe = std::make_shared<AST::OptionalExpr>();
            safe->op = "?.";
            safe->subject = node;
            safe->binder = "__it";
            if (node) safe->range = node->range;
            auto it = std::make_shared<AST::IdentifierExpr>();
            it->name = "__it";
            it->range = safe->range;
            tokens_[index_].type = TokenType::Dot;
            tokens_[index_].value = ".";
            safe->body = parsePostfix(it, true);
            if (safe->body) {
                safe->range.endOffset = safe->body->range.endOffset;
                safe->range.endLine = safe->body->range.endLine;
                safe->range.endColumn = safe->body->range.endColumn;
            }
            node = safe;
        } else if (check(TokenType::LParen)) {
            node = ecxBuildCall(*this, node);
        } else if (check(TokenType::Lt) && looksLikeGenericCall(*this)) {
            node = ecxBuildCall(*this, node);
        } else if (check(TokenType::Dot)) {
            node = ecxBuildMemberAccess(*this, node);
        } else if (check(TokenType::ColonColon)) {
            node = ecxBuildScopeAccess(*this, node);
        } else if (check(TokenType::LBracket)) {
            node = ecxBuildIndex(*this, node);
        } else {
            break;
        }
    }

    return node;
}
