
#include <parser/parser.hpp>

#include <memory>

namespace {
// Skips one misplaced struct member: through its `{ ... }` body if it has one,
// otherwise to the end of the line, stopping at the struct's closing brace.
void skipToStructMemberEnd(Parser& parser) {
    int depth = 0;
    while (!parser.atEnd()) {
        if (parser.check(TokenType::LBrace)) {
            ++depth;
        } else if (parser.check(TokenType::RBrace)) {
            if (depth == 0) return;
            if (--depth == 0) {
                parser.advance();
                break;
            }
        } else if (depth == 0 && parser.check(TokenType::Newline)) {
            break;
        }
        parser.advance();
    }
    parser.skipNewlines();
}
}  // namespace

AST::NodePtr Parser::parseStructDeclaration(std::vector<AST::Attribute> attributes) {
    const Token& start = previous();

    auto node = std::make_shared<AST::StructDeclaration>();
    node->attributes = std::move(attributes);

    if (check(TokenType::LBracket)) {
        auto more = parseAttributes();
        for (auto& a : more) node->attributes.push_back(std::move(a));
    }

    if (check(TokenType::Identifier)) {
        node->name = current().value;
        advance();
    } else {
        error("E1430", "expected struct name", "structs are `struct Name { ... }`");
    }

    node->genericParams = parseGenericParams();

    expect(TokenType::LBrace, "E1431", "'{' to begin struct body");
    match(TokenType::LBrace);

    skipNewlines();
    while (!atEnd() && !check(TokenType::RBrace)) {
        // A struct holds fields only. Anything else (a method, say) consumes no
        // token below, so without this the loop never ended, appending a field
        // and an error per pass until the machine ran out of memory.
        if (check(TokenType::KwFun) || check(TokenType::KwConstructor) ||
            check(TokenType::KwDestructor) || check(TokenType::KwOperator)) {
            error("E1434", "structs cannot have methods",
                  "declare a class instead, or write a free function and call it "
                  "with method syntax (UFCS): fun get(P p) -> i32, then p.get()");
            skipToStructMemberEnd(*this);
            continue;
        }
        const size_t before = index_;
        AST::StructField field;
        field.type = parseTypeName();
        if (check(TokenType::Identifier)) {
            field.name = current().value;
            advance();
        } else {
            error("E1432", "expected field name", "fields are `Type name`");
        }
        node->fields.push_back(std::move(field));

        match(TokenType::Comma);
        skipNewlines();
        if (index_ == before) {
            // Nothing was consumed: skip the offending token so parsing moves on.
            advance();
        }
    }

    expect(TokenType::RBrace, "E1433", "'}' to close struct body");
    match(TokenType::RBrace);

    Symbol sym(node->name, "struct", true, false, start.line, start.column,
               static_cast<int>(node->name.size()), "", "");
    scopes_.declare(sym);

    fillRange(*node, start);
    return node;
}
