
#include <parser/parser.hpp>

void ecxSetAllowStructLiteral(bool allow);
bool ecxAllowStructLiteral();

AST::NodeList Parser::parseArguments() {
    AST::NodeList args;

    expect(TokenType::LParen, "E1340", "'(' to begin arguments");
    match(TokenType::LParen);

    // Inside the parentheses a struct literal is unambiguous again, even when
    // the call sits in an `if`/`while`/`for` header: `if f(P{ x: 1 }) { ... }`.
    const bool savedStructLiteral = ecxAllowStructLiteral();
    ecxSetAllowStructLiteral(true);

    skipNewlines();
    while (!atEnd() && !check(TokenType::RParen)) {
        args.push_back(parseExpression());
        skipNewlines();
        if (!match(TokenType::Comma)) {
            break;
        }
        skipNewlines();
    }

    ecxSetAllowStructLiteral(savedStructLiteral);
    expect(TokenType::RParen, "E1341", "')' to close arguments");
    match(TokenType::RParen);
    return args;
}
