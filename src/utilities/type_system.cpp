#include <extra/type_system.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>

namespace Types {

namespace {

std::atomic<uint64_t> g_nextContextId{1};

bool parseInteger(const std::string& s, int64_t& out) {
    if (s.empty()) {
        return false;
    }
    try {
        size_t consumed = 0;
        out = std::stoll(s, &consumed, 10);
        return consumed == s.size();
    } catch (...) {
        return false;
    }
}

}

bool isPrimitiveSpelling(const std::string& name) {
    static const char* prims[] = {
        "void", "bool", "text",
        "i8", "i16", "i32", "i64", "i128",
        "u8", "u16", "u32", "u64", "u128",
        "f16", "f32", "f64", "f128",
        "any", "object"
    };
    for (const char* p : prims) {
        if (name == p) {
            return true;
        }
    }
    return false;
}

TypeContext::TypeContext() {
    id_ = g_nextContextId.fetch_add(1, std::memory_order_relaxed);
    void_.kind = Kind::Void;
    bool_.kind = Kind::Bool;
    bool_.bitWidth = 1;
    text_.kind = Kind::Text;
    error_.kind = Kind::Error;
    any_.kind = Kind::Any;
    object_.kind = Kind::Object;
}

TypeRef TypeContext::intern(Type prototype) {
    for (const auto& existing : pool_) {
        if (equals(existing.get(), &prototype)) {
            return existing.get();
        }
    }
    pool_.push_back(std::make_unique<Type>(std::move(prototype)));
    return pool_.back().get();
}

TypeRef TypeContext::intType(int bitWidth, bool isSigned) {
    Type t;
    t.kind = Kind::Int;
    t.bitWidth = bitWidth;
    t.isSigned = isSigned;
    return intern(t);
}

TypeRef TypeContext::floatType(int bitWidth) {
    Type t;
    t.kind = Kind::Float;
    t.bitWidth = bitWidth;
    return intern(t);
}

TypeRef TypeContext::pointerType(TypeRef element, bool isVolatile) {
    Type t;
    t.kind = Kind::Pointer;
    t.element = element;
    t.isVolatile = isVolatile;
    return intern(t);
}

TypeRef TypeContext::refType(TypeRef element) {
    Type t;
    t.kind = Kind::Pointer;
    t.element = element;
    t.isRef = true;
    return intern(t);
}

TypeRef TypeContext::arrayType(TypeRef element, int64_t length) {
    Type t;
    t.kind = Kind::Array;
    t.element = element;
    t.arrayLength = length;
    return intern(t);
}

TypeRef TypeContext::sliceType(TypeRef element) {
    Type t;
    t.kind = Kind::Slice;
    t.element = element;
    return intern(t);
}

TypeRef TypeContext::functionType(const std::vector<TypeRef>& params,
                                  TypeRef returnType) {
    Type t;
    t.kind = Kind::Function;
    t.params = params;
    t.returnType = returnType;
    return intern(t);
}

TypeRef TypeContext::tupleType(const std::vector<TypeRef>& elements) {
    Type t;
    t.kind = Kind::Tuple;
    t.params = elements;
    return intern(t);
}

TypeRef TypeContext::closureType(TypeRef functionType) {
    Type t;
    t.kind = Kind::Closure;
    t.element = functionType;
    return intern(t);
}

TypeRef TypeContext::namedType(Kind kind, const std::string& name) {
    Type t;
    t.kind = kind;
    t.name = name;
    return intern(t);
}

TypeRef TypeContext::optionalType(TypeRef element, const std::string& name) {
    for (auto& existing : pool_) {
        if (existing->kind == Kind::Struct && existing->name == name) {
            existing->element = element;
            return existing.get();
        }
    }
    Type t;
    t.kind = Kind::Struct;
    t.name = name;
    t.element = element;
    pool_.push_back(std::make_unique<Type>(std::move(t)));
    return pool_.back().get();
}

void TypeContext::registerNamed(const std::string& name, Kind kind) {
    for (auto& entry : named_) {
        if (entry.first == name) {
            entry.second = kind;
            return;
        }
    }
    named_.emplace_back(name, kind);
}

void TypeContext::registerEnumUnderlying(const std::string& name, int bitWidth,
                                         bool isSigned) {
    // Enum types compare by name (see equals), so the pool holds at most one
    // instance per enum name and every reference to that enum -- past or future,
    // in any module -- is that one pointer. Updating it in place therefore reaches
    // references interned before the declaration was seen, which makes this
    // independent of declaration/use order.
    for (auto& existing : pool_) {
        if (existing->kind == Kind::Enum && existing->name == name) {
            existing->bitWidth = bitWidth;
            existing->isSigned = isSigned;
            return;
        }
    }
    Type t;
    t.kind = Kind::Enum;
    t.name = name;
    t.bitWidth = bitWidth;
    t.isSigned = isSigned;
    pool_.push_back(std::make_unique<Type>(std::move(t)));
}

TypeRef TypeContext::fromString(const std::string& spelling) {
    std::string s;
    s.reserve(spelling.size());
    for (char ch : spelling) {
        if (!std::isspace(static_cast<unsigned char>(ch)) || s.empty() ||
            (!s.empty() && s.back() != ' ')) {
            s.push_back(std::isspace(static_cast<unsigned char>(ch)) ? ' ' : ch);
        }
    }
    while (!s.empty() && s.front() == ' ') s.erase(s.begin());
    while (!s.empty() && s.back() == ' ') s.pop_back();

    bool isVolatile = false;
    const std::string volatilePrefix = "volatile ";
    if (s.compare(0, volatilePrefix.size(), volatilePrefix) == 0) {
        isVolatile = true;
        s = s.substr(volatilePrefix.size());
        while (!s.empty() && s.front() == ' ') s.erase(s.begin());
    }

    if (!s.empty() && s.back() == '*') {
        s.pop_back();
        while (!s.empty() && s.back() == ' ') s.pop_back();
        TypeRef inner = fromString(s);
        return pointerType(inner, isVolatile);
    }

    if (!s.empty() && s.back() == ']') {
        size_t open = s.rfind('[');
        if (open != std::string::npos) {
            std::string base = s.substr(0, open);
            std::string sizeText = s.substr(open + 1, s.size() - open - 2);
            while (!base.empty() && base.back() == ' ') base.pop_back();
            while (!sizeText.empty() && sizeText.front() == ' ') sizeText.erase(sizeText.begin());
            while (!sizeText.empty() && sizeText.back() == ' ') sizeText.pop_back();
            TypeRef inner = fromString(base);
            if (sizeText.empty()) {
                return sliceType(inner);
            }
            int64_t length = 0;
            if (parseInteger(sizeText, length)) {
                return arrayType(inner, length);
            }
            return errorType();
        }
    }

    // `closure<(A) -> R>`: the same signature as `func<...>`, as a closure value.
    if (s.size() >= 10 && s.compare(0, 8, "closure<") == 0 && s.back() == '>') {
        TypeRef fnType = fromString("func" + s.substr(7));
        return fnType && fnType->kind == Kind::Function ? closureType(fnType) : errorType();
    }

    if (s.size() >= 7 && s.compare(0, 5, "func<") == 0 && s.back() == '>') {
        std::string inner = s.substr(5, s.size() - 6);
        while (!inner.empty() && inner.front() == ' ') inner.erase(inner.begin());
        while (!inner.empty() && inner.back() == ' ') inner.pop_back();

        size_t arrowPos = std::string::npos;
        int depth = 0;
        for (size_t i = 0; i + 1 < inner.size(); ++i) {
            if (inner[i] == '<' || inner[i] == '(' || inner[i] == '[') ++depth;
            else if (inner[i] == '>' || inner[i] == ')' || inner[i] == ']') --depth;
            else if (depth == 0 && inner[i] == '-' && inner[i + 1] == '>') {
                arrowPos = i;
                break;
            }
        }

        if (arrowPos != std::string::npos) {
            std::string paramsPart = inner.substr(0, arrowPos);
            std::string retPart = inner.substr(arrowPos + 2);
            while (!paramsPart.empty() && paramsPart.front() == ' ') paramsPart.erase(paramsPart.begin());
            while (!paramsPart.empty() && paramsPart.back() == ' ') paramsPart.pop_back();
            while (!retPart.empty() && retPart.front() == ' ') retPart.erase(retPart.begin());
            while (!retPart.empty() && retPart.back() == ' ') retPart.pop_back();

            if (!paramsPart.empty() && paramsPart.front() == '(' && paramsPart.back() == ')') {
                std::string paramsContent = paramsPart.substr(1, paramsPart.size() - 2);
                while (!paramsContent.empty() && paramsContent.front() == ' ') paramsContent.erase(paramsContent.begin());
                while (!paramsContent.empty() && paramsContent.back() == ' ') paramsContent.pop_back();

                std::vector<TypeRef> paramTypes;
                if (!paramsContent.empty()) {
                    std::string cur;
                    int pdepth = 0;
                    for (char ch : paramsContent) {
                        if (ch == '<' || ch == '(' || ch == '[') {
                            ++pdepth;
                            cur.push_back(ch);
                        } else if (ch == '>' || ch == ')' || ch == ']') {
                            --pdepth;
                            cur.push_back(ch);
                        } else if (ch == ',' && pdepth == 0) {
                            paramTypes.push_back(fromString(cur));
                            cur.clear();
                        } else {
                            cur.push_back(ch);
                        }
                    }
                    if (!cur.empty()) {
                        paramTypes.push_back(fromString(cur));
                    }
                }

                TypeRef returnType = fromString(retPart);
                return functionType(paramTypes, returnType);
            }
        }
    }

    // Tuple types: `(T1, T2, ...)`
    if (!s.empty() && s.front() == '(' && s.back() == ')') {
        std::string inner = s.substr(1, s.size() - 2);
        while (!inner.empty() && inner.front() == ' ') inner.erase(inner.begin());
        while (!inner.empty() && inner.back() == ' ') inner.pop_back();

        std::vector<TypeRef> elements;
        if (!inner.empty()) {
            std::string cur;
            int depth = 0;
            for (char ch : inner) {
                if (ch == '<' || ch == '(' || ch == '[') {
                    ++depth;
                    cur.push_back(ch);
                } else if (ch == '>' || ch == ')' || ch == ']') {
                    --depth;
                    cur.push_back(ch);
                } else if (ch == ',' && depth == 0) {
                    elements.push_back(fromString(cur));
                    cur.clear();
                } else {
                    cur.push_back(ch);
                }
            }
            if (!cur.empty()) {
                elements.push_back(fromString(cur));
            }
        }
        return tupleType(elements);
    }

    size_t angle = s.find('<');
    if (angle != std::string::npos) {
        std::string base = s.substr(0, angle);
        for (const auto& entry : named_) {
            if (entry.first == base) {
                return namedType(entry.second, s);
            }
        }
        return namedType(Kind::Struct, s);
    }

    if (s == "void") return voidType();
    if (s == "bool") return boolType();
    if (s == "text") return textType();
    if (s == "i8") return intType(8, true);
    if (s == "i16") return intType(16, true);
    if (s == "i32") return intType(32, true);
    if (s == "i64") return intType(64, true);
    if (s == "i128") return intType(128, true);
    if (s == "u8") return intType(8, false);
    if (s == "u16") return intType(16, false);
    if (s == "u32") return intType(32, false);
    if (s == "u64") return intType(64, false);
    if (s == "u128") return intType(128, false);
    if (s == "f16") return floatType(16);
    if (s == "f32") return floatType(32);
    if (s == "f64") return floatType(64);
    if (s == "f128") return floatType(128);
    if (s == "any") return anyType();
    if (s == "object") return objectType();

    for (const auto& entry : named_) {
        if (entry.first == s) {
            return namedType(entry.second, s);
        }
    }

    if (s.size() <= 2 && !s.empty() && std::isupper(static_cast<unsigned char>(s[0]))) {
        return namedType(Kind::Generic, s);
    }

    return errorType();
}

std::string TypeContext::toString(TypeRef type) const {
    if (!type) {
        return "<null>";
    }
    switch (type->kind) {
        case Kind::Void: return "void";
        case Kind::Bool: return "bool";
        case Kind::Text: return "text";
        case Kind::Int: return (type->isSigned ? "i" : "u") + std::to_string(type->bitWidth);
        case Kind::Float: return "f" + std::to_string(type->bitWidth);
        case Kind::Pointer:
            if (type->isRef) return "inout " + toString(type->element);
            return toString(type->element) + "*";
        case Kind::Array: return toString(type->element) + "[" + std::to_string(type->arrayLength) + "]";
        case Kind::Slice: return toString(type->element) + "[]";
        case Kind::Struct:
            if (type->element) return toString(type->element) + "?";
            if (type->name == "__null") return "null";
            return type->name;
        case Kind::Enum:
        case Kind::Class:
        case Kind::Generic: return type->name;
        case Kind::Function: {
            std::string s = "func<(";
            for (size_t i = 0; i < type->params.size(); ++i) {
                if (i) s += ", ";
                s += toString(type->params[i]);
            }
            s += ") -> " + toString(type->returnType) + ">";
            return s;
        }
        case Kind::Error: return "<error>";
        case Kind::Any: return "any";
        case Kind::Object: return "object";
        case Kind::Closure: {
            // Spelled like the type syntax, `closure<(A) -> R>`, so it round-trips.
            const std::string fn = toString(type->element);
            return fn.compare(0, 4, "func") == 0 ? "closure" + fn.substr(4)
                                                 : "closure<" + fn + ">";
        }
        case Kind::Tuple: {
            std::string s = "(";
            for (size_t i = 0; i < type->params.size(); ++i) {
                if (i) s += ", ";
                s += toString(type->params[i]);
            }
            s += ")";
            return s;
        }
    }
    return "<?>";
}

bool TypeContext::equals(TypeRef a, TypeRef b) {
    if (a == b) {
        return true;
    }
    if (!a || !b) {
        return false;
    }
    if (a->kind != b->kind) {
        return false;
    }
    switch (a->kind) {
        case Kind::Int:
            return a->bitWidth == b->bitWidth && a->isSigned == b->isSigned;
        case Kind::Float:
            return a->bitWidth == b->bitWidth;
        case Kind::Pointer:
            return a->isVolatile == b->isVolatile && a->isRef == b->isRef &&
                   equals(a->element, b->element);
        case Kind::Slice:
            return equals(a->element, b->element);
        case Kind::Array:
            return a->arrayLength == b->arrayLength && equals(a->element, b->element);
        case Kind::Struct:
        case Kind::Enum:
        case Kind::Class:
        case Kind::Generic:
            return a->name == b->name;
        case Kind::Function: {
            if (!equals(a->returnType, b->returnType)) return false;
            if (a->params.size() != b->params.size()) return false;
            for (size_t i = 0; i < a->params.size(); ++i) {
                if (!equals(a->params[i], b->params[i])) return false;
            }
            return true;
        }
        case Kind::Closure:
            return equals(a->element, b->element);
        case Kind::Tuple: {
            if (a->params.size() != b->params.size()) return false;
            for (size_t i = 0; i < a->params.size(); ++i) {
                if (!equals(a->params[i], b->params[i])) return false;
            }
            return true;
        }
        default:
            return true;
    }
}

}
