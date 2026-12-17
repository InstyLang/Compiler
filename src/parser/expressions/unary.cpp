
#include <parser/parser.hpp>

#include <memory>

AST::NodePtr Parser::parseUnary() {
    const Token start = current();

    if (check(TokenType::Bang) || check(TokenType::Minus)) {
        std::string op = current().value;
        advance();
        AST::NodePtr operand = parseUnary();
        auto node = std::make_shared<AST::UnaryExpr>();
        node->op = op;
        node->operand = operand;
        fillRange(*node, start);
        return node;
    }

    if (check(TokenType::Amp)) {
        advance();
        // `&name<T, ...>` (no call after it): a generic function's instance.
        if (check(TokenType::Identifier) && peek().type == TokenType::Lt) {
            size_t k = 2;
            int depth = 1;
            bool typeTokens = true;
            while (depth > 0 && typeTokens) {
                const TokenType t = peek(k).type;
                if (t == TokenType::Lt) ++depth;
                else if (t == TokenType::Gt) --depth;
                else if (t == TokenType::Shr) depth -= 2;
                else if (t != TokenType::Identifier && t != TokenType::Comma &&
                         t != TokenType::Star && t != TokenType::LBracket &&
                         t != TokenType::RBracket && t != TokenType::IntegerLiteral &&
                         t != TokenType::ColonColon && t != TokenType::Question &&
                         t != TokenType::LParen && t != TokenType::RParen &&
                         t != TokenType::Arrow) {
                    typeTokens = false;
                }
                ++k;
            }
            if (typeTokens && depth == 0 && peek(k).type != TokenType::LParen) {
                auto id = std::make_shared<AST::IdentifierExpr>();
                const Token nameTok = current();
                id->name = nameTok.value;
                advance();
                fillRange(*id, nameTok, nameTok);
                advance();  // <
                auto node = std::make_shared<AST::AddressOfExpr>();
                while (!atEnd() && !check(TokenType::Gt)) {
                    node->genericArgs.push_back(parseTypeName());
                    if (!match(TokenType::Comma)) break;
                }
                expect(TokenType::Gt, "E1310", "'>' to close the type arguments");
                match(TokenType::Gt);
                node->operand = id;
                fillRange(*node, start);
                return node;
            }
        }
        AST::NodePtr operand = parseUnary();
        auto node = std::make_shared<AST::AddressOfExpr>();
        node->operand = operand;
        fillRange(*node, start);
        return node;
    }

    if (check(TokenType::Tilde)) {
        advance();
        AST::NodePtr operand = parseUnary();
        auto node = std::make_shared<AST::DereferenceExpr>();
        node->operand = operand;
        fillRange(*node, start);
        return node;
    }

    if (check(TokenType::KwCast)) {
        advance();
        std::string targetType;
        if (match(TokenType::Lt)) {
            targetType = parseTypeName();
            expect(TokenType::Gt, "E1200", "'>' after cast target type");
            match(TokenType::Gt);
        } else {
            error("E1201", "expected '<' after 'cast'", "cast syntax: cast<T>(expr)");
        }
        expect(TokenType::LParen, "E1202", "'(' after cast type");
        match(TokenType::LParen);
        AST::NodePtr inner = parseExpression();
        expect(TokenType::RParen, "E1203", "')' to close cast");
        match(TokenType::RParen);

        auto node = std::make_shared<AST::CastExpr>();
        node->targetType = targetType;
        node->expression = inner;
        fillRange(*node, start);
        return node;
    }

    return parsePostfix(parsePrimary());
}
