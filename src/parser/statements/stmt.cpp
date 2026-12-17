
#include <parser/parser.hpp>

#include <memory>
#include <string>

std::string ecxParseScopedModulePath(Parser& parser);

AST::NodePtr Parser::parseTopLevel() {
    if (check(TokenType::LBracket)) {
        std::vector<AST::Attribute> attrs = parseAttributes();
        skipNewlines();
        if (check(TokenType::KwFun)) {
            return parseFunctionDeclaration(std::move(attrs));
        }
        if (check(TokenType::KwExtern)) {
            return parseExternDeclaration(std::move(attrs));
        }
        if (check(TokenType::KwStruct)) {
            advance();
            return parseStructDeclaration(std::move(attrs));
        }
        if (check(TokenType::KwClass)) {
            advance();
            return parseClassDeclaration(std::move(attrs));
        }
        if (check(TokenType::KwEnum)) {
            return parseEnumDeclaration();
        }
        error("E1400", "attributes must precede a declaration",
              "place [..] before fun/struct/class");
        return nullptr;
    }

    switch (current().type) {
        case TokenType::KwImport:
            return parseImport();
        case TokenType::KwFun:
            return parseFunctionDeclaration({});
        case TokenType::KwExtern:
            return parseExternDeclaration({});
        case TokenType::KwExport:
            return parseExportDeclaration();
        case TokenType::KwStruct:
            advance();
            return parseStructDeclaration({});
        case TokenType::KwClass:
            advance();
            return parseClassDeclaration({});
        case TokenType::KwEnum:
            return parseEnumDeclaration();
        case TokenType::KwType:
            return parseTypeAliasDeclaration();
        case TokenType::KwSection:
            return parseSectionBlock();
        case TokenType::Hash:
            return parseCompileTimeIf();
        default:
            break;
    }

    return parseStatement();
}

AST::NodePtr Parser::parseStatement() {
    // `unchecked { ... }`: a contextual keyword, so `unchecked` stays usable as
    // a name everywhere else.
    if (check(TokenType::Identifier) && current().value == "unchecked" &&
        peek().type == TokenType::LBrace) {
        const Token start = current();
        advance();
        auto node = std::make_shared<AST::UnsafeBlock>();
        node->unchecked = true;
        node->body = parseBlock();
        fillRange(*node, start);
        return node;
    }
    switch (current().type) {
        case TokenType::KwIf:
            return parseIf();
        case TokenType::KwWhile:
            return parseWhile();
        case TokenType::KwFor:
            return parseFor();
        case TokenType::KwLoop:
            return parseLoop();
        case TokenType::KwWhen:
            return parseWhen();
        case TokenType::KwSwitch:
            return parseSwitch();
        case TokenType::KwReturn:
            return parseReturn();
        case TokenType::KwUnsafe:
            return parseUnsafeBlock();
        case TokenType::KwFun:
            return parseFunctionDeclaration({});
        case TokenType::KwType:
            return parseTypeAliasDeclaration();
        case TokenType::Hash:
            return parseCompileTimeIf();
        case TokenType::KwBreak: {
            const Token start = current();
            advance();
            auto node = std::make_shared<AST::BreakStatement>();
            fillRange(*node, start, start);
            return node;
        }
        case TokenType::KwSkip: {
            const Token start = current();
            advance();
            auto node = std::make_shared<AST::SkipStatement>();
            fillRange(*node, start, start);
            return node;
        }
        case TokenType::LParen: {
            // Check if this looks like `(a, b) = ...` destructuring
            size_t k = 1;
            int depth = 1;
            while (depth > 0 && peek(k).type != TokenType::EndOfFile) {
                if (peek(k).type == TokenType::LParen) ++depth;
                else if (peek(k).type == TokenType::RParen) --depth;
                ++k;
            }
            if (peek(k).type == TokenType::Assign) {
                return parseDestructureStatement();
            }
            break;
        }
        default:
            break;
    }

    return parseVariableOrExpressionStatement();
}

AST::NodeList Parser::parseBlock() {
    AST::NodeList body;

    if (!check(TokenType::LBrace)) {
        return parseSingle();
    }
    
    expect(TokenType::LBrace, "E1401", "'{' to begin block");
    match(TokenType::LBrace);

    skipNewlines();
    while (!atEnd() && !check(TokenType::RBrace)) {
        size_t before = index_;
        AST::NodePtr stmt = parseStatement();
        if (stmt) {
            body.push_back(stmt);
        }
        if (index_ == before && !atEnd()) {
            synchronize();
        }
        consumeStatementEnd();
    }

    expect(TokenType::RBrace, "E1402", "'}' to close block");
    match(TokenType::RBrace);
    return body;
}

// Body of a compile-time conditional.
//
// Unlike an ordinary block this dispatches through parseTopLevel, so a `#if` can
// select between imports, functions, structs, classes and enums -- not only
// statements. parseTopLevel falls through to parseStatement for anything it does
// not recognise, so this stays a superset and works equally well for a `#if`
// inside a function body.
AST::NodeList Parser::parseCompileTimeBlock() {
    AST::NodeList body;

    if (!check(TokenType::LBrace)) {
        return parseSingle();
    }

    expect(TokenType::LBrace, "E1401", "'{' to begin block");
    match(TokenType::LBrace);

    skipNewlines();
    while (!atEnd() && !check(TokenType::RBrace)) {
        size_t before = index_;
        AST::NodePtr stmt = parseTopLevel();
        if (stmt) {
            body.push_back(stmt);
        }
        if (index_ == before && !atEnd()) {
            synchronize();
        }
        consumeStatementEnd();
    }

    expect(TokenType::RBrace, "E1402", "'}' to close block");
    match(TokenType::RBrace);
    return body;
}

AST::NodeList Parser::parseSingle() {
    AST::NodeList body;

    skipNewlines();

    if (!atEnd()) {
        size_t before = index_;
        AST::NodePtr stmt = parseStatement();
        if (stmt) {
            body.push_back(stmt);
        }
        if (index_ == before && !atEnd()) {
            synchronize();
        }
        consumeStatementEnd();
    }

    if(body.empty()){
        error("EIDK", "Body of a single expression keyword is empty", "");
    }

    return body;
}

AST::NodePtr Parser::parseImport() {
    const Token start = current();
    advance();

    auto node = std::make_shared<AST::ImportStatement>();
    node->moduleName = ecxParseScopedModulePath(*this);

    if (check(TokenType::Star)) {
        advance();
        node->isWildcard = true;
    }

    if (check(TokenType::Dot) && peek().type == TokenType::LBrace) {
        advance();
        advance();
        skipNewlines();
        while (!atEnd() && !check(TokenType::RBrace)) {
            if (check(TokenType::Identifier)) {
                node->importedSymbols.push_back(current().value);
                advance();
            } else {
                break;
            }
            if (!match(TokenType::Comma)) {
                break;
            }
            skipNewlines();
        }
        skipNewlines();
        expect(TokenType::RBrace, "E1403", "'}' to close selective import");
        match(TokenType::RBrace);
    }

    if (check(TokenType::KwAs)) {
        advance();
        if (check(TokenType::Identifier)) {
            node->alias = current().value;
            advance();
        } else {
            error("E1404", "expected alias name after 'as'", "e.g. import io as i");
        }
    }

    fillRange(*node, start);
    return node;
}

AST::NodePtr Parser::parseSectionBlock() {
    advance();

    if (check(TokenType::Identifier) || check(TokenType::StringLiteral)) {
        advance();
    }

    auto node = std::make_shared<AST::UnsafeBlock>();
    const Token bodyStart = current();
    if (check(TokenType::LBrace)) {
        node->body = parseBlock();
    }
    fillRange(*node, bodyStart);
    return node;
}

