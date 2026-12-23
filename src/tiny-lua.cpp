#include "tiny-lua.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <limits>
#include <optional>
#include <random>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace swiftpal::lua {

bool truthy(const Value &value) {
    if (std::holds_alternative<std::monostate>(value)) return false;
    if (const auto flag = std::get_if<bool>(&value)) return *flag;
    return true;
}

namespace {

struct LuaError {
    Value value;
    bool traced = false;
};

struct Halted {};

constexpr std::size_t kCollectAfter = 20000;

[[noreturn]] void fail(std::string message) { throw LuaError{Value(std::move(message))}; }

bool isNil(const Value &value) { return std::holds_alternative<std::monostate>(value); }

std::string numberText(double value) {
    if (std::isnan(value)) return std::signbit(value) ? "-nan" : "nan";
    if (std::isinf(value)) return value < 0 ? "-inf" : "inf";
    char buffer[64];
    std::snprintf(buffer, sizeof buffer, "%.14g", value);
    return buffer;
}

std::optional<double> parseNumber(std::string_view text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    if (begin == end) return std::nullopt;
    std::string body(text.substr(begin, end - begin));
    bool negative = false;
    std::size_t position = 0;
    if (body[position] == '-' || body[position] == '+') {
        negative = body[position] == '-';
        ++position;
    }
    if (position + 1 < body.size() && body[position] == '0' && (body[position + 1] == 'x' || body[position + 1] == 'X')) {
        position += 2;
        double mantissa = 0;
        int exponent = 0;
        bool any = false;
        while (position < body.size() && std::isxdigit(static_cast<unsigned char>(body[position]))) {
            mantissa = mantissa * 16 + std::stoi(std::string(1, body[position]), nullptr, 16);
            ++position;
            any = true;
        }
        if (position < body.size() && body[position] == '.') {
            ++position;
            while (position < body.size() && std::isxdigit(static_cast<unsigned char>(body[position]))) {
                mantissa = mantissa * 16 + std::stoi(std::string(1, body[position]), nullptr, 16);
                exponent -= 4;
                ++position;
                any = true;
            }
        }
        if (!any) return std::nullopt;
        if (position < body.size() && (body[position] == 'p' || body[position] == 'P')) {
            ++position;
            bool expNegative = false;
            if (position < body.size() && (body[position] == '-' || body[position] == '+')) {
                expNegative = body[position] == '-';
                ++position;
            }
            if (position >= body.size() || !std::isdigit(static_cast<unsigned char>(body[position]))) return std::nullopt;
            int value = 0;
            while (position < body.size() && std::isdigit(static_cast<unsigned char>(body[position]))) {
                value = std::min(value * 10 + (body[position] - '0'), 100000);
                ++position;
            }
            exponent += expNegative ? -value : value;
        }
        if (position != body.size()) return std::nullopt;
        const double result = std::ldexp(mantissa, exponent);
        return negative ? -result : result;
    }
    for (char ch : body) {
        if (!(std::isdigit(static_cast<unsigned char>(ch)) || ch == '.' || ch == 'e' || ch == 'E' || ch == '+' || ch == '-')) {
            return std::nullopt;
        }
    }
    char *stop = nullptr;
    const double result = std::strtod(body.c_str(), &stop);
    if (stop != body.c_str() + body.size()) return std::nullopt;
    return result;
}

struct ValueHash {
    std::size_t operator()(const Value &value) const {
        switch (value.index()) {
        case 1: return std::hash<bool>{}(std::get<bool>(value)) ^ 0x51;
        case 2: {
            const double number = std::get<double>(value);
            return std::hash<double>{}(number == 0 ? 0.0 : number);
        }
        case 3: return std::hash<std::string>{}(std::get<std::string>(value));
        case 4: return std::hash<std::size_t>{}(std::get<TableReference>(value).index) * 31 + 4;
        case 5: return std::hash<std::size_t>{}(std::get<FunctionReference>(value).index) * 31 + 5;
        default: return 0;
        }
    }
};

struct Table {
    std::vector<Value> array;
    std::vector<std::pair<Value, Value>> nodes;
    std::unordered_map<Value, std::size_t, ValueHash> index;
    std::size_t removed = 0;
    std::optional<std::size_t> metatable;

    static std::optional<std::size_t> arraySlot(const Value &key) {
        const auto number = std::get_if<double>(&key);
        if (number == nullptr || *number < 1 || *number > 1e15 || std::floor(*number) != *number) return std::nullopt;
        return static_cast<std::size_t>(*number) - 1;
    }

    Value get(const Value &key) const {
        if (const auto slot = arraySlot(key); slot && *slot < array.size()) return array[*slot];
        if (nodes.empty()) return {};
        const auto found = index.find(key);
        return found == index.end() ? Value{} : nodes[found->second].second;
    }

    void compact() {
        std::vector<std::pair<Value, Value>> kept;
        kept.reserve(nodes.size() - removed);
        for (auto &node : nodes) {
            if (!isNil(node.second)) kept.push_back(std::move(node));
        }
        nodes = std::move(kept);
        index.clear();
        for (std::size_t i = 0; i < nodes.size(); ++i) index.emplace(nodes[i].first, i);
        removed = 0;
    }

    void eraseNode(const Value &key) {
        const auto found = index.find(key);
        if (found == index.end() || isNil(nodes[found->second].second)) return;
        nodes[found->second].second = Value{};
        ++removed;
    }

    bool set(const Value &key, Value value) {
        if (const auto number = std::get_if<double>(&key); number && std::isnan(*number)) fail("table index is NaN");
        if (isNil(key)) fail("table index is nil");
        if (const auto slot = arraySlot(key)) {
            if (*slot < array.size()) {
                array[*slot] = std::move(value);
                while (!array.empty() && isNil(array.back())) array.pop_back();
                return false;
            }
            if (*slot == array.size() && !isNil(value)) {
                eraseNode(key);
                array.push_back(std::move(value));
                while (!nodes.empty()) {
                    const Value next(static_cast<double>(array.size() + 1));
                    const auto found = index.find(next);
                    if (found == index.end() || isNil(nodes[found->second].second)) break;
                    array.push_back(nodes[found->second].second);
                    eraseNode(next);
                }
                return true;
            }
        }
        const auto found = index.find(key);
        if (found != index.end()) {
            auto &slot = nodes[found->second].second;
            if (isNil(slot) && !isNil(value)) --removed;
            else if (!isNil(slot) && isNil(value)) ++removed;
            slot = std::move(value);
            return false;
        }
        if (isNil(value)) return false;
        if (removed > 16 && removed * 2 > nodes.size()) compact();
        index.emplace(key, nodes.size());
        nodes.emplace_back(key, std::move(value));
        return true;
    }

    std::size_t length() const { return array.size(); }

    bool next(const Value &key, Value &outKey, Value &outValue) const {
        std::size_t arrayStart = 0;
        std::size_t nodeStart = 0;
        bool inNodes = false;
        if (!isNil(key)) {
            if (const auto slot = arraySlot(key); slot && *slot < array.size()) {
                arrayStart = *slot + 1;
            } else {
                const auto found = index.find(key);
                if (found == index.end()) fail("invalid key to 'next'");
                nodeStart = found->second + 1;
                inNodes = true;
            }
        }
        if (!inNodes) {
            for (std::size_t i = arrayStart; i < array.size(); ++i) {
                if (!isNil(array[i])) {
                    outKey = static_cast<double>(i + 1);
                    outValue = array[i];
                    return true;
                }
            }
        }
        for (std::size_t i = nodeStart; i < nodes.size(); ++i) {
            if (!isNil(nodes[i].second)) {
                outKey = nodes[i].first;
                outValue = nodes[i].second;
                return true;
            }
        }
        return false;
    }
};

enum class Token {
    End, Name, Number, String,
    And, Break, Do, Else, Elseif, EndKw, False, For, Function, Goto, If, In, Local, Nil, Not, Or, Repeat,
    Return, Then, True, Until, While,
    Plus, Minus, Star, Slash, Percent, Caret, Hash, Equal, NotEqual, LessEqual, GreaterEqual, Less, Greater,
    Assign, LeftParen, RightParen, LeftBrace, RightBrace, LeftBracket, RightBracket, DoubleColon, Semicolon,
    Colon, Comma, Dot, Concat, Dots,
};

struct Lexeme {
    Token token = Token::End;
    std::string text;
    double number = 0;
    int line = 1;
};

class Lexer {
public:
    Lexer(std::string_view source, std::string chunk) : source_(source), chunk_(std::move(chunk)) {
        if (source_.size() >= 3 && static_cast<unsigned char>(source_[0]) == 0xef &&
            static_cast<unsigned char>(source_[1]) == 0xbb && static_cast<unsigned char>(source_[2]) == 0xbf) {
            position_ = 3;
        }
        if (position_ < source_.size() && source_[position_] == '#') {
            while (position_ < source_.size() && source_[position_] != '\n') ++position_;
        }
    }

    Lexeme next() {
        skip();
        Lexeme result;
        result.line = line_;
        if (position_ >= source_.size()) return result;
        const char ch = source_[position_];
        if (std::isalpha(static_cast<unsigned char>(ch)) || ch == '_') {
            const auto begin = position_;
            while (position_ < source_.size() &&
                   (std::isalnum(static_cast<unsigned char>(source_[position_])) || source_[position_] == '_')) {
                ++position_;
            }
            result.text = std::string(source_.substr(begin, position_ - begin));
            static const std::unordered_map<std::string, Token> keywords{
                {"and", Token::And}, {"break", Token::Break}, {"do", Token::Do}, {"else", Token::Else},
                {"elseif", Token::Elseif}, {"end", Token::EndKw}, {"false", Token::False}, {"for", Token::For},
                {"function", Token::Function}, {"goto", Token::Goto}, {"if", Token::If}, {"in", Token::In},
                {"local", Token::Local}, {"nil", Token::Nil}, {"not", Token::Not}, {"or", Token::Or},
                {"repeat", Token::Repeat}, {"return", Token::Return}, {"then", Token::Then}, {"true", Token::True},
                {"until", Token::Until}, {"while", Token::While}};
            const auto keyword = keywords.find(result.text);
            result.token = keyword == keywords.end() ? Token::Name : keyword->second;
            return result;
        }
        if (std::isdigit(static_cast<unsigned char>(ch)) ||
            (ch == '.' && position_ + 1 < source_.size() && std::isdigit(static_cast<unsigned char>(source_[position_ + 1])))) {
            const auto begin = position_;
            bool hex = ch == '0' && position_ + 1 < source_.size() && (source_[position_ + 1] == 'x' || source_[position_ + 1] == 'X');
            if (hex) position_ += 2;
            while (position_ < source_.size()) {
                const char c = source_[position_];
                const bool exponent = hex ? (c == 'p' || c == 'P') : (c == 'e' || c == 'E');
                if (exponent && position_ + 1 < source_.size() && (source_[position_ + 1] == '+' || source_[position_ + 1] == '-')) {
                    position_ += 2;
                    continue;
                }
                if (c == '.' && position_ + 1 < source_.size() && source_[position_ + 1] == '.') break;
                if (std::isalnum(static_cast<unsigned char>(c)) || c == '.') {
                    ++position_;
                    continue;
                }
                break;
            }
            const auto parsed = parseNumber(source_.substr(begin, position_ - begin));
            if (!parsed) error("malformed number near '" + std::string(source_.substr(begin, position_ - begin)) + "'");
            result.token = Token::Number;
            result.number = *parsed;
            return result;
        }
        if (ch == '"' || ch == '\'') {
            result.token = Token::String;
            result.text = shortString(ch);
            return result;
        }
        if (ch == '[') {
            const auto level = longBracket();
            if (level >= 0) {
                result.token = Token::String;
                result.text = longString(level);
                return result;
            }
        }
        auto take = [&](Token token, std::size_t length) {
            position_ += length;
            result.token = token;
            return result;
        };
        const char after = position_ + 1 < source_.size() ? source_[position_ + 1] : '\0';
        switch (ch) {
        case '+': return take(Token::Plus, 1);
        case '-': return take(Token::Minus, 1);
        case '*': return take(Token::Star, 1);
        case '/': return take(Token::Slash, 1);
        case '%': return take(Token::Percent, 1);
        case '^': return take(Token::Caret, 1);
        case '#': return take(Token::Hash, 1);
        case '=': return after == '=' ? take(Token::Equal, 2) : take(Token::Assign, 1);
        case '~':
            if (after == '=') return take(Token::NotEqual, 2);
            break;
        case '<': return after == '=' ? take(Token::LessEqual, 2) : take(Token::Less, 1);
        case '>': return after == '=' ? take(Token::GreaterEqual, 2) : take(Token::Greater, 1);
        case '(': return take(Token::LeftParen, 1);
        case ')': return take(Token::RightParen, 1);
        case '{': return take(Token::LeftBrace, 1);
        case '}': return take(Token::RightBrace, 1);
        case '[': return take(Token::LeftBracket, 1);
        case ']': return take(Token::RightBracket, 1);
        case ';': return take(Token::Semicolon, 1);
        case ':': return after == ':' ? take(Token::DoubleColon, 2) : take(Token::Colon, 1);
        case ',': return take(Token::Comma, 1);
        case '.':
            if (after == '.') {
                if (position_ + 2 < source_.size() && source_[position_ + 2] == '.') return take(Token::Dots, 3);
                return take(Token::Concat, 2);
            }
            return take(Token::Dot, 1);
        default: break;
        }
        error(std::string("unexpected symbol near '") + ch + "'");
    }

    [[noreturn]] void error(const std::string &message) const {
        fail(chunk_ + ":" + std::to_string(line_) + ": " + message);
    }

    const std::string &chunk() const { return chunk_; }

private:
    void skip() {
        while (position_ < source_.size()) {
            const char ch = source_[position_];
            if (ch == '\n') {
                ++line_;
                ++position_;
            } else if (std::isspace(static_cast<unsigned char>(ch))) {
                ++position_;
            } else if (ch == '-' && position_ + 1 < source_.size() && source_[position_ + 1] == '-') {
                position_ += 2;
                if (position_ < source_.size() && source_[position_] == '[') {
                    const auto level = longBracket();
                    if (level >= 0) {
                        longString(level);
                        continue;
                    }
                }
                while (position_ < source_.size() && source_[position_] != '\n') ++position_;
            } else {
                break;
            }
        }
    }

    int longBracket() const {
        std::size_t cursor = position_ + 1;
        int level = 0;
        while (cursor < source_.size() && source_[cursor] == '=') {
            ++level;
            ++cursor;
        }
        return cursor < source_.size() && source_[cursor] == '[' ? level : -1;
    }

    std::string longString(int level) {
        position_ += static_cast<std::size_t>(level) + 2;
        if (position_ < source_.size() && source_[position_] == '\r') {
            ++position_;
            if (position_ < source_.size() && source_[position_] == '\n') ++position_;
            ++line_;
        } else if (position_ < source_.size() && source_[position_] == '\n') {
            ++position_;
            if (position_ < source_.size() && source_[position_] == '\r') ++position_;
            ++line_;
        }
        std::string result;
        while (position_ < source_.size()) {
            const char ch = source_[position_];
            if (ch == ']') {
                std::size_t cursor = position_ + 1;
                int count = 0;
                while (cursor < source_.size() && source_[cursor] == '=') {
                    ++count;
                    ++cursor;
                }
                if (count == level && cursor < source_.size() && source_[cursor] == ']') {
                    position_ = cursor + 1;
                    return result;
                }
                result += ch;
                ++position_;
            } else if (ch == '\r' || ch == '\n') {
                ++position_;
                if (position_ < source_.size() && (source_[position_] == '\r' || source_[position_] == '\n') && source_[position_] != ch) {
                    ++position_;
                }
                result += '\n';
                ++line_;
            } else {
                result += ch;
                ++position_;
            }
        }
        error("unfinished long string");
    }

    std::string shortString(char quote) {
        ++position_;
        std::string result;
        while (true) {
            if (position_ >= source_.size()) error("unfinished string");
            char ch = source_[position_++];
            if (ch == quote) break;
            if (ch == '\n') error("unfinished string");
            if (ch != '\\') {
                result += ch;
                continue;
            }
            if (position_ >= source_.size()) error("unfinished string");
            ch = source_[position_++];
            switch (ch) {
            case 'a': result += '\a'; break;
            case 'b': result += '\b'; break;
            case 'f': result += '\f'; break;
            case 'n': result += '\n'; break;
            case 'r': result += '\r'; break;
            case 't': result += '\t'; break;
            case 'v': result += '\v'; break;
            case '\\': result += '\\'; break;
            case '"': result += '"'; break;
            case '\'': result += '\''; break;
            case '\n':
                ++line_;
                if (position_ < source_.size() && source_[position_] == '\r') ++position_;
                result += '\n';
                break;
            case '\r':
                ++line_;
                if (position_ < source_.size() && source_[position_] == '\n') ++position_;
                result += '\n';
                break;
            case 'x': {
                int value = 0;
                for (int i = 0; i < 2; ++i) {
                    if (position_ >= source_.size() || !std::isxdigit(static_cast<unsigned char>(source_[position_]))) {
                        error("hexadecimal digit expected");
                    }
                    const char digit = source_[position_++];
                    value = value * 16 + (std::isdigit(static_cast<unsigned char>(digit)) ? digit - '0' : (std::tolower(digit) - 'a' + 10));
                }
                result += static_cast<char>(value);
                break;
            }
            case 'z':
                while (position_ < source_.size() && std::isspace(static_cast<unsigned char>(source_[position_]))) {
                    if (source_[position_] == '\n') ++line_;
                    ++position_;
                }
                break;
            default:
                if (std::isdigit(static_cast<unsigned char>(ch))) {
                    int value = ch - '0';
                    for (int i = 0; i < 2 && position_ < source_.size() && std::isdigit(static_cast<unsigned char>(source_[position_])); ++i) {
                        value = value * 10 + (source_[position_++] - '0');
                    }
                    if (value > 255) error("decimal escape too large");
                    result += static_cast<char>(value);
                } else {
                    error("invalid escape sequence");
                }
            }
        }
        return result;
    }

    std::string_view source_;
    std::string chunk_;
    std::size_t position_ = 0;
    int line_ = 1;
};

struct Proto;
struct Expr;
struct Stat;
using ExprPtr = std::unique_ptr<Expr>;
using StatPtr = std::unique_ptr<Stat>;

struct Block {
    std::vector<StatPtr> statements;
};

enum class ExprKind {
    Nil, True, False, Number, String, Vararg, Function, Local, Upvalue, Global, Index, Call, Method,
    Binary, Unary, And, Or, Table, Paren,
};

enum class BinaryOp { Add, Sub, Mul, Div, Mod, Pow, Concat, Eq, Ne, Lt, Le, Gt, Ge };
enum class UnaryOp { Minus, Not, Length };

struct TableField {
    ExprPtr key;
    ExprPtr value;
    bool positional = false;
};

struct Expr {
    ExprKind kind;
    int line = 0;
    double number = 0;
    std::string text;
    int slot = 0;
    int op = 0;
    ExprPtr a;
    ExprPtr b;
    std::vector<ExprPtr> list;
    std::vector<TableField> fields;
    std::shared_ptr<Proto> proto;
};

enum class StatKind { Local, Assign, Call, Do, While, Repeat, If, NumericFor, GenericFor, LocalFunction, Return, Break, Goto, Label };

struct Stat {
    StatKind kind;
    int line = 0;
    std::vector<int> slots;
    std::vector<ExprPtr> targets;
    std::vector<ExprPtr> values;
    ExprPtr expression;
    std::vector<ExprPtr> conditions;
    std::vector<Block> blocks;
    std::string label;
    std::shared_ptr<Proto> proto;
};

struct UpvalueDescription {
    bool fromParentLocal;
    int index;
    std::string name;
};

struct Proto {
    std::string name;
    std::string chunk;
    int line = 0;
    int parameters = 0;
    bool vararg = false;
    int slots = 0;
    std::vector<UpvalueDescription> upvalues;
    Block body;
};

class Parser {
public:
    Parser(std::string_view source, std::string chunk) : lexer_(source, std::move(chunk)) {
        current_ = lexer_.next();
        lookahead_ = lexer_.next();
    }

    std::shared_ptr<Proto> chunk() {
        auto proto = std::make_shared<Proto>();
        proto->name = "main chunk";
        proto->chunk = lexer_.chunk();
        proto->vararg = true;
        FunctionState state{proto.get(), nullptr};
        functions_ = &state;
        openScope();
        proto->body = block();
        closeScope();
        if (current_.token != Token::End) error("'<eof>' expected");
        functions_ = nullptr;
        return proto;
    }

private:
    struct LocalVariable {
        std::string name;
        int slot;
    };
    struct FunctionState {
        Proto *proto;
        FunctionState *parent;
        std::vector<LocalVariable> locals;
        std::vector<std::size_t> scopes;
        int activeSlots = 0;
    };

    void advance() {
        current_ = std::move(lookahead_);
        lookahead_ = lexer_.next();
    }

    bool check(Token token) const { return current_.token == token; }

    bool accept(Token token) {
        if (!check(token)) return false;
        advance();
        return true;
    }

    [[noreturn]] void error(const std::string &message) const {
        fail(lexer_.chunk() + ":" + std::to_string(current_.line) + ": " + message);
    }

    void expect(Token token, const char *what) {
        if (!accept(token)) error(std::string("'") + what + "' expected");
    }

    std::string name() {
        if (!check(Token::Name)) error("<name> expected");
        auto result = current_.text;
        advance();
        return result;
    }

    void openScope() { functions_->scopes.push_back(functions_->locals.size()); }

    void closeScope() {
        functions_->locals.resize(functions_->scopes.back());
        functions_->scopes.pop_back();
        functions_->activeSlots = functions_->locals.empty() ? 0 : functions_->locals.back().slot + 1;
    }

    int declare(const std::string &variable) {
        const int slot = functions_->activeSlots++;
        functions_->proto->slots = std::max(functions_->proto->slots, functions_->activeSlots);
        functions_->locals.push_back({variable, slot});
        return slot;
    }

    static int findLocal(FunctionState *state, const std::string &variable) {
        for (auto it = state->locals.rbegin(); it != state->locals.rend(); ++it) {
            if (it->name == variable) return it->slot;
        }
        return -1;
    }

    static int findUpvalue(FunctionState *state, const std::string &variable) {
        auto &upvalues = state->proto->upvalues;
        for (std::size_t i = 0; i < upvalues.size(); ++i) {
            if (upvalues[i].name == variable) return static_cast<int>(i);
        }
        if (state->parent == nullptr) return -1;
        const int local = findLocal(state->parent, variable);
        if (local >= 0) {
            upvalues.push_back({true, local, variable});
            return static_cast<int>(upvalues.size() - 1);
        }
        const int outer = findUpvalue(state->parent, variable);
        if (outer < 0) return -1;
        upvalues.push_back({false, outer, variable});
        return static_cast<int>(upvalues.size() - 1);
    }

    ExprPtr makeExpr(ExprKind kind, int line) {
        auto result = std::make_unique<Expr>();
        result->kind = kind;
        result->line = line;
        return result;
    }

    ExprPtr variable(const std::string &variableName, int line) {
        const int local = findLocal(functions_, variableName);
        if (local >= 0) {
            auto result = makeExpr(ExprKind::Local, line);
            result->slot = local;
            result->text = variableName;
            return result;
        }
        const int upvalue = findUpvalue(functions_, variableName);
        if (upvalue >= 0) {
            auto result = makeExpr(ExprKind::Upvalue, line);
            result->slot = upvalue;
            result->text = variableName;
            return result;
        }
        auto result = makeExpr(ExprKind::Global, line);
        result->text = variableName;
        return result;
    }

    static bool blockFollows(Token token, bool withUntil) {
        switch (token) {
        case Token::Else: case Token::Elseif: case Token::EndKw: case Token::End: return true;
        case Token::Until: return withUntil;
        default: return false;
        }
    }

    Block block() {
        Block result;
        while (!blockFollows(current_.token, true)) {
            if (check(Token::Return)) {
                result.statements.push_back(returnStatement());
                break;
            }
            auto statement = this->statement();
            if (statement) result.statements.push_back(std::move(statement));
        }
        return result;
    }

    Block scopedBlock() {
        openScope();
        auto result = block();
        closeScope();
        return result;
    }

    StatPtr makeStat(StatKind kind, int line) {
        auto result = std::make_unique<Stat>();
        result->kind = kind;
        result->line = line;
        return result;
    }

    StatPtr returnStatement() {
        auto result = makeStat(StatKind::Return, current_.line);
        advance();
        if (!blockFollows(current_.token, true) && !check(Token::Semicolon)) result->values = expressionList();
        accept(Token::Semicolon);
        return result;
    }

    StatPtr statement() {
        const int line = current_.line;
        switch (current_.token) {
        case Token::Semicolon:
            advance();
            return nullptr;
        case Token::If: {
            advance();
            auto result = makeStat(StatKind::If, line);
            result->conditions.push_back(expression());
            expect(Token::Then, "then");
            result->blocks.push_back(scopedBlock());
            while (check(Token::Elseif)) {
                advance();
                result->conditions.push_back(expression());
                expect(Token::Then, "then");
                result->blocks.push_back(scopedBlock());
            }
            if (accept(Token::Else)) result->blocks.push_back(scopedBlock());
            expect(Token::EndKw, "end");
            return result;
        }
        case Token::While: {
            advance();
            auto result = makeStat(StatKind::While, line);
            result->expression = expression();
            expect(Token::Do, "do");
            result->blocks.push_back(scopedBlock());
            expect(Token::EndKw, "end");
            return result;
        }
        case Token::Do: {
            advance();
            auto result = makeStat(StatKind::Do, line);
            result->blocks.push_back(scopedBlock());
            expect(Token::EndKw, "end");
            return result;
        }
        case Token::For: {
            advance();
            const auto first = name();
            if (check(Token::Assign)) {
                advance();
                auto result = makeStat(StatKind::NumericFor, line);
                result->values.push_back(expression());
                expect(Token::Comma, ",");
                result->values.push_back(expression());
                if (accept(Token::Comma)) result->values.push_back(expression());
                expect(Token::Do, "do");
                openScope();
                result->slots.push_back(declare(first));
                result->blocks.push_back(block());
                closeScope();
                expect(Token::EndKw, "end");
                return result;
            }
            std::vector<std::string> names{first};
            while (accept(Token::Comma)) names.push_back(name());
            expect(Token::In, "in");
            auto result = makeStat(StatKind::GenericFor, line);
            result->values = expressionList();
            expect(Token::Do, "do");
            openScope();
            for (const auto &variableName : names) result->slots.push_back(declare(variableName));
            result->blocks.push_back(block());
            closeScope();
            expect(Token::EndKw, "end");
            return result;
        }
        case Token::Repeat: {
            advance();
            auto result = makeStat(StatKind::Repeat, line);
            openScope();
            result->blocks.push_back(block());
            expect(Token::Until, "until");
            result->expression = expression();
            closeScope();
            return result;
        }
        case Token::Function: {
            advance();
            auto target = variable(name(), line);
            std::string fullName = target->text;
            bool method = false;
            while (check(Token::Dot) || check(Token::Colon)) {
                method = check(Token::Colon);
                advance();
                auto key = makeExpr(ExprKind::String, current_.line);
                key->text = name();
                fullName += (method ? ":" : ".") + key->text;
                auto index = makeExpr(ExprKind::Index, line);
                index->a = std::move(target);
                index->b = std::move(key);
                target = std::move(index);
                if (method) break;
            }
            auto result = makeStat(StatKind::Assign, line);
            auto function = makeExpr(ExprKind::Function, line);
            function->proto = body(method, fullName, line);
            result->targets.push_back(std::move(target));
            result->values.push_back(std::move(function));
            return result;
        }
        case Token::Local: {
            advance();
            if (accept(Token::Function)) {
                auto result = makeStat(StatKind::LocalFunction, line);
                const auto functionName = name();
                result->slots.push_back(declare(functionName));
                result->proto = body(false, functionName, line);
                return result;
            }
            auto result = makeStat(StatKind::Local, line);
            std::vector<std::string> names{name()};
            while (accept(Token::Comma)) names.push_back(name());
            if (accept(Token::Assign)) result->values = expressionList();
            for (const auto &variableName : names) result->slots.push_back(declare(variableName));
            return result;
        }
        case Token::Return:
            return returnStatement();
        case Token::Break:
            advance();
            return makeStat(StatKind::Break, line);
        case Token::Goto: {
            advance();
            auto result = makeStat(StatKind::Goto, line);
            result->label = name();
            return result;
        }
        case Token::DoubleColon: {
            advance();
            auto result = makeStat(StatKind::Label, line);
            result->label = name();
            expect(Token::DoubleColon, "::");
            return result;
        }
        default:
            break;
        }
        auto first = suffixedExpression();
        if (check(Token::Assign) || check(Token::Comma)) {
            auto result = makeStat(StatKind::Assign, line);
            result->targets.push_back(std::move(first));
            while (accept(Token::Comma)) result->targets.push_back(suffixedExpression());
            expect(Token::Assign, "=");
            result->values = expressionList();
            for (const auto &target : result->targets) {
                if (target->kind != ExprKind::Local && target->kind != ExprKind::Upvalue &&
                    target->kind != ExprKind::Global && target->kind != ExprKind::Index) {
                    error("syntax error near '='");
                }
            }
            return result;
        }
        if (first->kind != ExprKind::Call && first->kind != ExprKind::Method) error("syntax error");
        auto result = makeStat(StatKind::Call, line);
        result->expression = std::move(first);
        return result;
    }

    std::shared_ptr<Proto> body(bool method, const std::string &functionName, int line) {
        auto proto = std::make_shared<Proto>();
        proto->name = functionName;
        proto->chunk = lexer_.chunk();
        proto->line = line;
        FunctionState state{proto.get(), functions_};
        functions_ = &state;
        openScope();
        if (method) {
            declare("self");
            ++proto->parameters;
        }
        expect(Token::LeftParen, "(");
        if (!check(Token::RightParen)) {
            do {
                if (accept(Token::Dots)) {
                    proto->vararg = true;
                    break;
                }
                declare(name());
                ++proto->parameters;
            } while (accept(Token::Comma));
        }
        expect(Token::RightParen, ")");
        proto->body = block();
        expect(Token::EndKw, "end");
        closeScope();
        functions_ = state.parent;
        return proto;
    }

    std::vector<ExprPtr> expressionList() {
        std::vector<ExprPtr> result;
        result.push_back(expression());
        while (accept(Token::Comma)) result.push_back(expression());
        return result;
    }

    ExprPtr primaryExpression() {
        const int line = current_.line;
        if (check(Token::Name)) return variable(name(), line);
        if (accept(Token::LeftParen)) {
            auto inner = expression();
            expect(Token::RightParen, ")");
            auto result = makeExpr(ExprKind::Paren, line);
            result->a = std::move(inner);
            return result;
        }
        error("unexpected symbol");
    }

    std::vector<ExprPtr> callArguments() {
        std::vector<ExprPtr> result;
        if (check(Token::String)) {
            auto text = makeExpr(ExprKind::String, current_.line);
            text->text = current_.text;
            advance();
            result.push_back(std::move(text));
        } else if (check(Token::LeftBrace)) {
            result.push_back(tableConstructor());
        } else {
            expect(Token::LeftParen, "(");
            if (!check(Token::RightParen)) result = expressionList();
            expect(Token::RightParen, ")");
        }
        return result;
    }

    ExprPtr suffixedExpression() {
        auto result = primaryExpression();
        while (true) {
            const int line = current_.line;
            if (accept(Token::Dot)) {
                auto key = makeExpr(ExprKind::String, line);
                key->text = name();
                auto index = makeExpr(ExprKind::Index, line);
                index->a = std::move(result);
                index->b = std::move(key);
                result = std::move(index);
            } else if (accept(Token::LeftBracket)) {
                auto index = makeExpr(ExprKind::Index, line);
                index->a = std::move(result);
                index->b = expression();
                expect(Token::RightBracket, "]");
                result = std::move(index);
            } else if (accept(Token::Colon)) {
                auto call = makeExpr(ExprKind::Method, line);
                call->text = name();
                call->a = std::move(result);
                call->list = callArguments();
                result = std::move(call);
            } else if (check(Token::LeftParen) || check(Token::String) || check(Token::LeftBrace)) {
                auto call = makeExpr(ExprKind::Call, line);
                call->a = std::move(result);
                call->list = callArguments();
                result = std::move(call);
            } else {
                return result;
            }
        }
    }

    ExprPtr tableConstructor() {
        auto result = makeExpr(ExprKind::Table, current_.line);
        expect(Token::LeftBrace, "{");
        while (!check(Token::RightBrace)) {
            TableField field;
            if (check(Token::LeftBracket)) {
                advance();
                field.key = expression();
                expect(Token::RightBracket, "]");
                expect(Token::Assign, "=");
                field.value = expression();
            } else if (check(Token::Name) && lookahead_.token == Token::Assign) {
                field.key = makeExpr(ExprKind::String, current_.line);
                field.key->text = name();
                advance();
                field.value = expression();
            } else {
                field.positional = true;
                field.value = expression();
            }
            result->fields.push_back(std::move(field));
            if (!accept(Token::Comma) && !accept(Token::Semicolon)) break;
        }
        expect(Token::RightBrace, "}");
        return result;
    }

    ExprPtr simpleExpression() {
        const int line = current_.line;
        switch (current_.token) {
        case Token::Number: {
            auto result = makeExpr(ExprKind::Number, line);
            result->number = current_.number;
            advance();
            return result;
        }
        case Token::String: {
            auto result = makeExpr(ExprKind::String, line);
            result->text = current_.text;
            advance();
            return result;
        }
        case Token::Nil: advance(); return makeExpr(ExprKind::Nil, line);
        case Token::True: advance(); return makeExpr(ExprKind::True, line);
        case Token::False: advance(); return makeExpr(ExprKind::False, line);
        case Token::Dots: {
            if (!functions_->proto->vararg) error("cannot use '...' outside a vararg function");
            advance();
            return makeExpr(ExprKind::Vararg, line);
        }
        case Token::LeftBrace: return tableConstructor();
        case Token::Function: {
            advance();
            auto result = makeExpr(ExprKind::Function, line);
            result->proto = body(false, "anonymous", line);
            return result;
        }
        default: return suffixedExpression();
        }
    }

    struct Priority {
        int left;
        int right;
    };

    static std::optional<std::pair<int, Priority>> binary(Token token) {
        switch (token) {
        case Token::Plus: return std::pair{static_cast<int>(BinaryOp::Add), Priority{6, 6}};
        case Token::Minus: return std::pair{static_cast<int>(BinaryOp::Sub), Priority{6, 6}};
        case Token::Star: return std::pair{static_cast<int>(BinaryOp::Mul), Priority{7, 7}};
        case Token::Slash: return std::pair{static_cast<int>(BinaryOp::Div), Priority{7, 7}};
        case Token::Percent: return std::pair{static_cast<int>(BinaryOp::Mod), Priority{7, 7}};
        case Token::Caret: return std::pair{static_cast<int>(BinaryOp::Pow), Priority{10, 9}};
        case Token::Concat: return std::pair{static_cast<int>(BinaryOp::Concat), Priority{5, 4}};
        case Token::Equal: return std::pair{static_cast<int>(BinaryOp::Eq), Priority{3, 3}};
        case Token::NotEqual: return std::pair{static_cast<int>(BinaryOp::Ne), Priority{3, 3}};
        case Token::Less: return std::pair{static_cast<int>(BinaryOp::Lt), Priority{3, 3}};
        case Token::LessEqual: return std::pair{static_cast<int>(BinaryOp::Le), Priority{3, 3}};
        case Token::Greater: return std::pair{static_cast<int>(BinaryOp::Gt), Priority{3, 3}};
        case Token::GreaterEqual: return std::pair{static_cast<int>(BinaryOp::Ge), Priority{3, 3}};
        case Token::And: return std::pair{-1, Priority{2, 2}};
        case Token::Or: return std::pair{-2, Priority{1, 1}};
        default: return std::nullopt;
        }
    }

    ExprPtr expression(int limit = 0) {
        ExprPtr left;
        const int line = current_.line;
        if (check(Token::Not) || check(Token::Minus) || check(Token::Hash)) {
            const auto op = check(Token::Not) ? UnaryOp::Not : check(Token::Minus) ? UnaryOp::Minus : UnaryOp::Length;
            advance();
            auto operand = expression(8);
            if (op == UnaryOp::Minus && operand->kind == ExprKind::Number) {
                operand->number = -operand->number;
                left = std::move(operand);
            } else {
                left = makeExpr(ExprKind::Unary, line);
                left->op = static_cast<int>(op);
                left->a = std::move(operand);
            }
        } else {
            left = simpleExpression();
        }
        while (true) {
            const auto op = binary(current_.token);
            if (!op || op->second.left <= limit) break;
            const int opLine = current_.line;
            advance();
            auto right = expression(op->second.right);
            ExprPtr combined;
            if (op->first == -1) combined = makeExpr(ExprKind::And, opLine);
            else if (op->first == -2) combined = makeExpr(ExprKind::Or, opLine);
            else {
                combined = makeExpr(ExprKind::Binary, opLine);
                combined->op = op->first;
            }
            combined->a = std::move(left);
            combined->b = std::move(right);
            left = std::move(combined);
        }
        return left;
    }

    Lexer lexer_;
    Lexeme current_;
    Lexeme lookahead_;
    FunctionState *functions_ = nullptr;
};

using Box = std::shared_ptr<Value>;

struct Function {
    std::shared_ptr<const Proto> proto;
    std::vector<Box> upvalues;
    Runtime::Native native;
    std::string name;
};

enum class Flow { Normal, Break, Return, Goto };

struct Frame {
    const Function *closure;
    std::vector<Box> slots;
    std::vector<Value> varargs;
    std::vector<Value> returns;
    std::string gotoLabel;
    int line = 0;
};

class Roots {
public:
    virtual void reach(const std::function<void(const Value &)> &reach) const = 0;
    virtual void forget() = 0;

protected:
    ~Roots() = default;
};

}

struct Runtime::State {
    std::deque<Table> tables;
    std::deque<Function> functions;
    std::size_t globals = 0;
    std::size_t stringMeta = 0;
    std::function<void(std::string_view)> print;
    int depth = 0;
    bool pausable = false;
    bool paused = false;
    std::size_t *steps = nullptr;
    std::vector<Frame *> frames;
    std::vector<Roots *> roots;
    std::mt19937 random{0x5eed};
    Runtime *owner = nullptr;
    std::atomic<bool> halted{false};
    std::vector<Runtime::Place> trace;
    Runtime::Loader loader;
    std::optional<std::size_t> modules;
    std::vector<const std::vector<Value> *> heldLists;
    std::vector<const Value *> heldValues;
    std::vector<Value> kept;
    std::vector<std::size_t> freeTables;
    std::vector<std::size_t> freeFunctions;
    std::size_t lastingTables = 0;
    std::size_t lastingFunctions = 0;
    std::size_t made = 0;
    std::size_t cells = 0;
    std::size_t collectAt = 0;

    State() = default;
    State(const State &) = delete;
    State &operator=(const State &) = delete;
    ~State() {
        for (const auto root : roots) root->forget();
    }

    struct HeldList {
        State &state;
        HeldList(State &owner, const std::vector<Value> &values) : state(owner) { state.heldLists.push_back(&values); }
        ~HeldList() { state.heldLists.pop_back(); }
        HeldList(const HeldList &) = delete;
        HeldList &operator=(const HeldList &) = delete;
    };

    struct Held {
        State &state;
        Held(State &owner, const Value &value) : state(owner) { state.heldValues.push_back(&value); }
        ~Held() { state.heldValues.pop_back(); }
        Held(const Held &) = delete;
        Held &operator=(const Held &) = delete;
    };

    TableReference makeTable() {
        ++made;
        if (!freeTables.empty()) {
            const auto index = freeTables.back();
            freeTables.pop_back();
            return {index};
        }
        tables.emplace_back();
        return {tables.size() - 1};
    }

    FunctionReference makeFunction(Function function) {
        ++made;
        if (!freeFunctions.empty()) {
            const auto index = freeFunctions.back();
            freeFunctions.pop_back();
            functions[index] = std::move(function);
            return {index};
        }
        functions.push_back(std::move(function));
        return {functions.size() - 1};
    }

    void safePoint() {
        if (halted) throw Halted{};
        if (collectAt != 0 && made + cells >= collectAt) collect();
    }

    void collect() {
        std::vector<bool> tableSeen(tables.size());
        std::vector<bool> functionSeen(functions.size());
        std::vector<Value> open;
        const auto reach = [&](const Value &value) {
            if (const auto table = std::get_if<TableReference>(&value); table && !tableSeen[table->index]) {
                tableSeen[table->index] = true;
                open.push_back(value);
            } else if (const auto function = std::get_if<FunctionReference>(&value); function && !functionSeen[function->index]) {
                functionSeen[function->index] = true;
                open.push_back(value);
            }
        };
        for (std::size_t i = 0; i < lastingTables; ++i) reach(TableReference{i});
        for (std::size_t i = 0; i < lastingFunctions; ++i) reach(FunctionReference{i});
        if (modules) reach(TableReference{*modules});
        std::ranges::for_each(kept, reach);
        for (const auto value : heldValues) reach(*value);
        for (const auto values : heldLists) std::ranges::for_each(*values, reach);
        for (const auto root : roots) root->reach(reach);
        for (const auto frame : frames) {
            for (const auto &box : frame->slots) {
                if (box) reach(*box);
            }
            std::ranges::for_each(frame->varargs, reach);
            std::ranges::for_each(frame->returns, reach);
        }
        std::size_t liveCells = 0;
        while (!open.empty()) {
            const auto value = std::move(open.back());
            open.pop_back();
            if (const auto reference = std::get_if<TableReference>(&value)) {
                const auto &table = tables[reference->index];
                liveCells += table.array.size() + table.nodes.size();
                std::ranges::for_each(table.array, reach);
                for (const auto &[key, entry] : table.nodes) {
                    if (isNil(entry)) continue;
                    reach(key);
                    reach(entry);
                }
                if (table.metatable) reach(TableReference{*table.metatable});
            } else {
                for (const auto &box : functions[std::get<FunctionReference>(value).index].upvalues) {
                    if (box) reach(*box);
                }
            }
        }
        freeTables.clear();
        freeFunctions.clear();
        for (std::size_t i = tables.size(); i-- > 0;) {
            if (tableSeen[i]) continue;
            tables[i] = {};
            freeTables.push_back(i);
        }
        for (std::size_t i = functions.size(); i-- > 0;) {
            if (functionSeen[i]) continue;
            functions[i] = {};
            freeFunctions.push_back(i);
        }
        made = 0;
        cells = 0;
        collectAt = std::max(kCollectAfter, tables.size() - freeTables.size() + functions.size() - freeFunctions.size() + liveCells);
    }

    Value require(const std::string &name) {
        const Value loaded = tables[*modules].get(Value(name));
        if (!isNil(loaded)) return loaded;
        const auto source = loader(name);
        if (!source) error("module '" + name + "' not found");
        Parser parser(*source, name + ".lua");
        Function function;
        function.proto = parser.chunk();
        function.name = name;
        Value result = first(call(makeFunction(std::move(function)), {Value(name)}));
        if (isNil(result)) result = true;
        tables[*modules].set(Value(name), result);
        return result;
    }

    Table &table(const Value &value) {
        const auto reference = std::get_if<TableReference>(&value);
        if (reference == nullptr || reference->index >= tables.size()) fail("attempt to index a non-table value");
        return tables[reference->index];
    }

    static std::string typeName(const Value &value) {
        switch (value.index()) {
        case 0: return "nil";
        case 1: return "boolean";
        case 2: return "number";
        case 3: return "string";
        case 4: return "table";
        default: return "function";
        }
    }

    std::optional<std::size_t> metatableOf(const Value &value) const {
        if (const auto reference = std::get_if<TableReference>(&value)) return tables[reference->index].metatable;
        if (std::holds_alternative<std::string>(value)) return stringMeta;
        return std::nullopt;
    }

    Value metamethod(const Value &value, const char *event) const {
        const auto meta = metatableOf(value);
        if (!meta) return {};
        return tables[*meta].get(Value(std::string(event)));
    }

    std::string where(std::size_t level = 1) const {
        if (level == 0 || level > frames.size()) return "";
        const auto &frame = *frames[frames.size() - level];
        if (frame.closure == nullptr || !frame.closure->proto) return "";
        return frame.closure->proto->chunk + ":" + std::to_string(frame.line) + ": ";
    }

    std::vector<Runtime::Place> places() const {
        std::vector<Runtime::Place> result;
        for (auto frame = frames.rbegin(); frame != frames.rend(); ++frame) {
            if ((*frame)->closure && (*frame)->closure->proto) result.push_back({(*frame)->closure->proto->chunk, (*frame)->line});
        }
        return result;
    }

    [[noreturn]] void error(const std::string &message) const { fail(where() + message); }

    Value index(const Value &object, const Value &key, int loop = 0) {
        if (loop > 100) error("'__index' chain too long; possible loop");
        if (const auto reference = std::get_if<TableReference>(&object)) {
            auto &entry = tables[reference->index];
            auto value = entry.get(key);
            if (!isNil(value) || !entry.metatable) return value;
            const auto handler = tables[*entry.metatable].get(Value(std::string("__index")));
            if (isNil(handler)) return value;
            if (std::holds_alternative<FunctionReference>(handler)) return first(call(handler, {object, key}));
            return index(handler, key, loop + 1);
        }
        const auto handler = metamethod(object, "__index");
        if (isNil(handler)) {
            error("attempt to index a " + typeName(object) + " value");
        }
        if (std::holds_alternative<FunctionReference>(handler)) return first(call(handler, {object, key}));
        return index(handler, key, loop + 1);
    }

    void assignIndex(const Value &object, const Value &key, Value value, int loop = 0) {
        if (loop > 100) error("'__newindex' chain too long; possible loop");
        if (const auto reference = std::get_if<TableReference>(&object)) {
            auto &entry = tables[reference->index];
            if (entry.metatable) {
                const auto handler = tables[*entry.metatable].get(Value(std::string("__newindex")));
                if (!isNil(handler) && isNil(entry.get(key))) {
                    if (std::holds_alternative<FunctionReference>(handler)) {
                        call(handler, {object, key, std::move(value)});
                        return;
                    }
                    assignIndex(handler, key, std::move(value), loop + 1);
                    return;
                }
            }
            if (const auto number = std::get_if<double>(&key); number && std::isnan(*number)) error("table index is NaN");
            if (isNil(key)) error("table index is nil");
            cells += entry.set(key, std::move(value));
            return;
        }
        const auto handler = metamethod(object, "__newindex");
        if (isNil(handler)) error("attempt to index a " + typeName(object) + " value");
        if (std::holds_alternative<FunctionReference>(handler)) {
            call(handler, {object, key, std::move(value)});
            return;
        }
        assignIndex(handler, key, std::move(value), loop + 1);
    }

    static Value first(const std::vector<Value> &values) { return values.empty() ? Value{} : values.front(); }

    std::optional<double> toNumber(const Value &value) const {
        if (const auto number = std::get_if<double>(&value)) return *number;
        if (const auto text = std::get_if<std::string>(&value)) return parseNumber(*text);
        return std::nullopt;
    }

    std::string toStringValue(const Value &value) {
        const auto handler = metamethod(value, "__tostring");
        if (!isNil(handler)) {
            const auto result = first(call(handler, {value}));
            if (const auto text = std::get_if<std::string>(&result)) return *text;
            error("'__tostring' must return a string");
        }
        switch (value.index()) {
        case 0: return "nil";
        case 1: return std::get<bool>(value) ? "true" : "false";
        case 2: return numberText(std::get<double>(value));
        case 3: return std::get<std::string>(value);
        case 4: {
            char buffer[48];
            std::snprintf(buffer, sizeof buffer, "table: 0x%08zx", std::get<TableReference>(value).index + 0x1000);
            return buffer;
        }
        default: {
            char buffer[48];
            std::snprintf(buffer, sizeof buffer, "function: 0x%08zx", std::get<FunctionReference>(value).index + 0x1000);
            return buffer;
        }
        }
    }

    bool rawEquals(const Value &a, const Value &b) const {
        if (a.index() != b.index()) return false;
        return a == b;
    }

    bool equals(const Value &a, const Value &b) {
        if (a.index() != b.index()) return false;
        if (a == b) return true;
        if (std::holds_alternative<TableReference>(a)) {
            auto handler = metamethod(a, "__eq");
            if (isNil(handler)) handler = metamethod(b, "__eq");
            if (!isNil(handler)) return truthy(first(call(handler, {a, b})));
        }
        return false;
    }

    bool less(const Value &a, const Value &b) {
        if (const auto x = std::get_if<double>(&a)) {
            if (const auto y = std::get_if<double>(&b)) return *x < *y;
        }
        if (const auto x = std::get_if<std::string>(&a)) {
            if (const auto y = std::get_if<std::string>(&b)) return *x < *y;
        }
        auto handler = metamethod(a, "__lt");
        if (isNil(handler)) handler = metamethod(b, "__lt");
        if (isNil(handler)) error("attempt to compare " + typeName(a) + " with " + typeName(b));
        return truthy(first(call(handler, {a, b})));
    }

    bool lessEqual(const Value &a, const Value &b) {
        if (const auto x = std::get_if<double>(&a)) {
            if (const auto y = std::get_if<double>(&b)) return *x <= *y;
        }
        if (const auto x = std::get_if<std::string>(&a)) {
            if (const auto y = std::get_if<std::string>(&b)) return *x <= *y;
        }
        auto handler = metamethod(a, "__le");
        if (isNil(handler)) handler = metamethod(b, "__le");
        if (!isNil(handler)) return truthy(first(call(handler, {a, b})));
        handler = metamethod(a, "__lt");
        if (isNil(handler)) handler = metamethod(b, "__lt");
        if (isNil(handler)) error("attempt to compare " + typeName(a) + " with " + typeName(b));
        return !truthy(first(call(handler, {b, a})));
    }

    Value arithmetic(BinaryOp op, const Value &a, const Value &b) {
        const auto x = toNumber(a);
        const auto y = toNumber(b);
        if (x && y) {
            switch (op) {
            case BinaryOp::Add: return *x + *y;
            case BinaryOp::Sub: return *x - *y;
            case BinaryOp::Mul: return *x * *y;
            case BinaryOp::Div: return *x / *y;
            case BinaryOp::Mod: return *x - std::floor(*x / *y) * *y;
            case BinaryOp::Pow: return std::pow(*x, *y);
            default: break;
            }
        }
        static constexpr std::array events{"__add", "__sub", "__mul", "__div", "__mod", "__pow"};
        const char *event = events[static_cast<std::size_t>(op)];
        auto handler = metamethod(a, event);
        if (isNil(handler)) handler = metamethod(b, event);
        if (isNil(handler)) {
            const auto &bad = x ? b : a;
            error("attempt to perform arithmetic on a " + typeName(bad) + " value");
        }
        return first(call(handler, {a, b}));
    }

    Value concat(const Value &a, const Value &b) {
        const bool aText = std::holds_alternative<std::string>(a) || std::holds_alternative<double>(a);
        const bool bText = std::holds_alternative<std::string>(b) || std::holds_alternative<double>(b);
        if (aText && bText) {
            auto text = [](const Value &v) {
                if (const auto s = std::get_if<std::string>(&v)) return *s;
                return numberText(std::get<double>(v));
            };
            return text(a) + text(b);
        }
        auto handler = metamethod(a, "__concat");
        if (isNil(handler)) handler = metamethod(b, "__concat");
        if (isNil(handler)) error("attempt to concatenate a " + typeName(aText ? b : a) + " value");
        return first(call(handler, {a, b}));
    }

    Value length(const Value &value) {
        if (const auto text = std::get_if<std::string>(&value)) return static_cast<double>(text->size());
        const auto handler = metamethod(value, "__len");
        if (!isNil(handler)) return first(call(handler, {value}));
        if (const auto reference = std::get_if<TableReference>(&value)) {
            return static_cast<double>(tables[reference->index].length());
        }
        error("attempt to get length of a " + typeName(value) + " value");
    }

    static Frame enter(const Function &function, std::vector<Value> arguments) {
        const Proto &proto = *function.proto;
        Frame frame{&function, std::vector<Box>(static_cast<std::size_t>(proto.slots)), {}, {}, {}, proto.line};
        for (int i = 0; i < proto.parameters; ++i) {
            frame.slots[static_cast<std::size_t>(i)] =
                std::make_shared<Value>(static_cast<std::size_t>(i) < arguments.size() ? std::move(arguments[static_cast<std::size_t>(i)]) : Value{});
        }
        if (proto.vararg && arguments.size() > static_cast<std::size_t>(proto.parameters)) {
            frame.varargs.assign(std::make_move_iterator(arguments.begin() + proto.parameters), std::make_move_iterator(arguments.end()));
        }
        return frame;
    }

    std::vector<Value> call(const Value &callee, std::vector<Value> arguments) {
        const auto reference = std::get_if<FunctionReference>(&callee);
        if (reference == nullptr) {
            const auto handler = metamethod(callee, "__call");
            if (isNil(handler)) error("attempt to call a " + typeName(callee) + " value");
            arguments.insert(arguments.begin(), callee);
            return call(handler, std::move(arguments));
        }
        if (depth > 190) error("stack overflow");
        const Function &function = functions[reference->index];
        struct DepthGuard {
            int &depth;
            explicit DepthGuard(int &d) : depth(d) { ++depth; }
            ~DepthGuard() { --depth; }
        } guard(depth);
        const Held heldCallee(*this, callee);
        if (function.native) {
            const HeldList heldArguments(*this, arguments);
            return function.native(*owner, std::span<const Value>(arguments));
        }
        const Proto &proto = *function.proto;
        Frame frame = enter(function, std::move(arguments));
        frames.push_back(&frame);
        struct FrameGuard {
            std::vector<Frame *> &frames;
            bool &pausable;
            bool before;
            ~FrameGuard() {
                frames.pop_back();
                pausable = before;
            }
        } frameGuard{frames, pausable, std::exchange(pausable, false)};
        try {
            const auto flow = executeBlock(proto.body, frame);
            if (flow == Flow::Goto) error("no visible label '" + frame.gotoLabel + "' for goto");
            if (flow == Flow::Break) error("break outside a loop");
        } catch (LuaError &error) {
            if (!error.traced) trace = places();
            error.traced = true;
            throw;
        }
        return std::move(frame.returns);
    }

    Value evaluate(const Expr &expression, Frame &frame) {
        switch (expression.kind) {
        case ExprKind::Nil: return {};
        case ExprKind::True: return true;
        case ExprKind::False: return false;
        case ExprKind::Number: return expression.number;
        case ExprKind::String: return expression.text;
        case ExprKind::Vararg: return frame.varargs.empty() ? Value{} : frame.varargs.front();
        case ExprKind::Function: return closure(*expression.proto, frame);
        case ExprKind::Local: {
            const auto &box = frame.slots[static_cast<std::size_t>(expression.slot)];
            return box ? *box : Value{};
        }
        case ExprKind::Upvalue: return *frame.closure->upvalues[static_cast<std::size_t>(expression.slot)];
        case ExprKind::Global: return tables[globals].get(Value(expression.text));
        case ExprKind::Index: {
            auto object = evaluate(*expression.a, frame);
            const Held heldObject(*this, object);
            auto key = evaluate(*expression.b, frame);
            frame.line = expression.line;
            if (isNil(object)) {
                error("attempt to index a nil value" + describe(*expression.a));
            }
            return index(object, key);
        }
        case ExprKind::Call:
        case ExprKind::Method: return first(callExpression(expression, frame));
        case ExprKind::Paren: return evaluate(*expression.a, frame);
        case ExprKind::And: {
            auto left = evaluate(*expression.a, frame);
            return truthy(left) ? evaluate(*expression.b, frame) : left;
        }
        case ExprKind::Or: {
            auto left = evaluate(*expression.a, frame);
            return truthy(left) ? left : evaluate(*expression.b, frame);
        }
        case ExprKind::Unary: {
            auto operand = evaluate(*expression.a, frame);
            frame.line = expression.line;
            switch (static_cast<UnaryOp>(expression.op)) {
            case UnaryOp::Not: return !truthy(operand);
            case UnaryOp::Length: return length(operand);
            case UnaryOp::Minus: {
                if (const auto number = toNumber(operand)) return -*number;
                const auto handler = metamethod(operand, "__unm");
                if (isNil(handler)) error("attempt to perform arithmetic on a " + typeName(operand) + " value" + describe(*expression.a));
                return first(call(handler, {operand, operand}));
            }
            }
            return {};
        }
        case ExprKind::Binary: {
            auto left = evaluate(*expression.a, frame);
            const Held heldLeft(*this, left);
            auto right = evaluate(*expression.b, frame);
            const Held heldRight(*this, right);
            frame.line = expression.line;
            const auto op = static_cast<BinaryOp>(expression.op);
            switch (op) {
            case BinaryOp::Concat: return concat(left, right);
            case BinaryOp::Eq: return equals(left, right);
            case BinaryOp::Ne: return !equals(left, right);
            case BinaryOp::Lt: return less(left, right);
            case BinaryOp::Le: return lessEqual(left, right);
            case BinaryOp::Gt: return less(right, left);
            case BinaryOp::Ge: return lessEqual(right, left);
            default: return arithmetic(op, left, right);
            }
        }
        case ExprKind::Table: {
            const auto reference = makeTable();
            const Value result(reference);
            const Held heldResult(*this, result);
            double position = 1;
            for (std::size_t i = 0; i < expression.fields.size(); ++i) {
                const auto &field = expression.fields[i];
                if (field.positional) {
                    const bool last = i + 1 == expression.fields.size();
                    if (last && (field.value->kind == ExprKind::Call || field.value->kind == ExprKind::Method ||
                                 field.value->kind == ExprKind::Vararg)) {
                        for (auto &value : evaluateMulti(*field.value, frame)) {
                            cells += tables[reference.index].set(Value(position), std::move(value));
                            position += 1;
                        }
                    } else {
                        auto value = evaluate(*field.value, frame);
                        cells += tables[reference.index].set(Value(position), std::move(value));
                        position += 1;
                    }
                } else {
                    auto key = evaluate(*field.key, frame);
                    const Held heldKey(*this, key);
                    auto value = evaluate(*field.value, frame);
                    frame.line = field.value->line;
                    if (isNil(key)) error("table index is nil");
                    cells += tables[reference.index].set(key, std::move(value));
                }
            }
            return result;
        }
        }
        return {};
    }

    static std::string describe(const Expr &expression) {
        switch (expression.kind) {
        case ExprKind::Global: return " (global '" + expression.text + "')";
        case ExprKind::Local: return " (local '" + expression.text + "')";
        case ExprKind::Upvalue: return " (upvalue '" + expression.text + "')";
        case ExprKind::Index:
            if (expression.b->kind == ExprKind::String) return " (field '" + expression.b->text + "')";
            return "";
        case ExprKind::Method: return " (method '" + expression.text + "')";
        default: return "";
        }
    }

    Value closure(const Proto &proto, Frame &frame) {
        Function function;
        function.proto = std::shared_ptr<const Proto>(frame.closure->proto, &proto);
        function.name = proto.name;
        for (const auto &upvalue : proto.upvalues) {
            if (upvalue.fromParentLocal) {
                auto &box = frame.slots[static_cast<std::size_t>(upvalue.index)];
                if (!box) box = std::make_shared<Value>();
                function.upvalues.push_back(box);
            } else {
                function.upvalues.push_back(frame.closure->upvalues[static_cast<std::size_t>(upvalue.index)]);
            }
        }
        return makeFunction(std::move(function));
    }

    std::vector<Value> evaluateMulti(const Expr &expression, Frame &frame) {
        if (expression.kind == ExprKind::Call || expression.kind == ExprKind::Method) return callExpression(expression, frame);
        if (expression.kind == ExprKind::Vararg) return frame.varargs;
        return {evaluate(expression, frame)};
    }

    std::vector<Value> evaluateList(const std::vector<ExprPtr> &expressions, Frame &frame) {
        std::vector<Value> result;
        result.reserve(expressions.size());
        const HeldList heldResult(*this, result);
        for (std::size_t i = 0; i < expressions.size(); ++i) {
            if (i + 1 == expressions.size()) {
                auto tail = evaluateMulti(*expressions[i], frame);
                result.insert(result.end(), std::make_move_iterator(tail.begin()), std::make_move_iterator(tail.end()));
            } else {
                result.push_back(evaluate(*expressions[i], frame));
            }
        }
        return result;
    }

    struct Called {
        Value function;
        std::vector<Value> arguments;
    };

    std::vector<Value> callExpression(const Expr &expression, Frame &frame) {
        auto called = prepare(expression, frame);
        return call(called.function, std::move(called.arguments));
    }

    Called prepare(const Expr &expression, Frame &frame) {
        if (expression.kind == ExprKind::Method) {
            auto object = evaluate(*expression.a, frame);
            const Held heldObject(*this, object);
            frame.line = expression.line;
            if (isNil(object)) error("attempt to index a nil value" + describe(*expression.a));
            auto method = index(object, Value(expression.text));
            const Held heldMethod(*this, method);
            auto arguments = evaluateList(expression.list, frame);
            arguments.insert(arguments.begin(), object);
            frame.line = expression.line;
            if (isNil(method)) error("attempt to call a nil value" + describe(expression));
            return {std::move(method), std::move(arguments)};
        }
        auto callee = evaluate(*expression.a, frame);
        const Held heldCallee(*this, callee);
        auto arguments = evaluateList(expression.list, frame);
        frame.line = expression.line;
        if (!std::holds_alternative<FunctionReference>(callee) && isNil(metamethod(callee, "__call"))) {
            error("attempt to call a " + typeName(callee) + " value" + describe(*expression.a));
        }
        return {std::move(callee), std::move(arguments)};
    }

    void assign(const Expr &target, Value value, Frame &frame) {
        switch (target.kind) {
        case ExprKind::Local: {
            auto &box = frame.slots[static_cast<std::size_t>(target.slot)];
            if (!box) box = std::make_shared<Value>();
            *box = std::move(value);
            return;
        }
        case ExprKind::Upvalue: *frame.closure->upvalues[static_cast<std::size_t>(target.slot)] = std::move(value); return;
        case ExprKind::Global: cells += tables[globals].set(Value(target.text), std::move(value)); return;
        default: break;
        }
        fail("cannot assign");
    }

    void spend() {
        if (steps == nullptr) return;
        if (*steps == 0) error("the script does not come to a pause");
        --*steps;
    }

    Flow executeBlock(const Block &block, Frame &frame) {
        const auto &statements = block.statements;
        spend();
        for (std::size_t i = 0; i < statements.size(); ++i) {
            spend();
            const auto flow = execute(*statements[i], frame);
            if (flow == Flow::Normal) continue;
            if (flow == Flow::Goto) {
                bool found = false;
                for (std::size_t j = 0; j < statements.size(); ++j) {
                    if (statements[j]->kind == StatKind::Label && statements[j]->label == frame.gotoLabel) {
                        i = j;
                        found = true;
                        break;
                    }
                }
                if (found) continue;
            }
            return flow;
        }
        return Flow::Normal;
    }

    Flow execute(const Stat &statement, Frame &frame) {
        frame.line = statement.line;
        safePoint();
        switch (statement.kind) {
        case StatKind::Local: {
            auto values = evaluateList(statement.values, frame);
            for (std::size_t i = 0; i < statement.slots.size(); ++i) {
                frame.slots[static_cast<std::size_t>(statement.slots[i])] =
                    std::make_shared<Value>(i < values.size() ? std::move(values[i]) : Value{});
            }
            return Flow::Normal;
        }
        case StatKind::LocalFunction: {
            auto box = std::make_shared<Value>();
            frame.slots[static_cast<std::size_t>(statement.slots[0])] = box;
            *box = closure(*statement.proto, frame);
            return Flow::Normal;
        }
        case StatKind::Assign: {
            if (statement.targets.size() == 1 && statement.values.size() == 1) {
                const auto &target = *statement.targets[0];
                if (target.kind == ExprKind::Index) {
                    auto object = evaluate(*target.a, frame);
                    const Held heldObject(*this, object);
                    auto key = evaluate(*target.b, frame);
                    const Held heldKey(*this, key);
                    auto value = evaluate(*statement.values[0], frame);
                    frame.line = statement.line;
                    if (isNil(object)) error("attempt to index a nil value" + describe(*target.a));
                    assignIndex(object, key, std::move(value));
                } else {
                    assign(target, evaluate(*statement.values[0], frame), frame);
                }
                return Flow::Normal;
            }
            std::vector<Value> places(2 * statement.targets.size());
            const HeldList heldPlaces(*this, places);
            for (std::size_t i = 0; i < statement.targets.size(); ++i) {
                const auto &target = *statement.targets[i];
                if (target.kind == ExprKind::Index) {
                    places[2 * i] = evaluate(*target.a, frame);
                    places[2 * i + 1] = evaluate(*target.b, frame);
                }
            }
            auto values = evaluateList(statement.values, frame);
            const HeldList heldSources(*this, values);
            frame.line = statement.line;
            for (std::size_t i = 0; i < statement.targets.size(); ++i) {
                const auto &target = *statement.targets[i];
                Value value = i < values.size() ? values[i] : Value{};
                if (target.kind == ExprKind::Index) {
                    if (isNil(places[2 * i])) error("attempt to index a nil value" + describe(*target.a));
                    assignIndex(places[2 * i], places[2 * i + 1], std::move(value));
                } else {
                    assign(target, std::move(value), frame);
                }
            }
            return Flow::Normal;
        }
        case StatKind::Call:
            callExpression(*statement.expression, frame);
            return Flow::Normal;
        case StatKind::Do: return executeBlock(statement.blocks[0], frame);
        case StatKind::While:
            while (truthy(evaluate(*statement.expression, frame))) {
                safePoint();
                const auto flow = executeBlock(statement.blocks[0], frame);
                if (flow == Flow::Break) break;
                if (flow != Flow::Normal) return flow;
            }
            return Flow::Normal;
        case StatKind::Repeat:
            while (true) {
                safePoint();
                const auto flow = executeBlock(statement.blocks[0], frame);
                if (flow == Flow::Break) break;
                if (flow != Flow::Normal) return flow;
                if (truthy(evaluate(*statement.expression, frame))) break;
            }
            return Flow::Normal;
        case StatKind::If:
            for (std::size_t i = 0; i < statement.conditions.size(); ++i) {
                if (truthy(evaluate(*statement.conditions[i], frame))) return executeBlock(statement.blocks[i], frame);
            }
            if (statement.blocks.size() > statement.conditions.size()) return executeBlock(statement.blocks.back(), frame);
            return Flow::Normal;
        case StatKind::NumericFor: {
            auto number = [&](const Expr &expression, const char *what) {
                const auto value = toNumber(evaluate(expression, frame));
                frame.line = statement.line;
                if (!value) error(std::string("'for' ") + what + " must be a number");
                return *value;
            };
            const double start = number(*statement.values[0], "initial value");
            const double limit = number(*statement.values[1], "limit");
            const double step = statement.values.size() > 2 ? number(*statement.values[2], "step") : 1.0;
            if (step == 0) error("'for' step is zero");
            for (double value = start; step > 0 ? value <= limit : value >= limit; value += step) {
                safePoint();
                frame.slots[static_cast<std::size_t>(statement.slots[0])] = std::make_shared<Value>(value);
                const auto flow = executeBlock(statement.blocks[0], frame);
                if (flow == Flow::Break) break;
                if (flow != Flow::Normal) return flow;
            }
            return Flow::Normal;
        }
        case StatKind::GenericFor: {
            auto values = evaluateList(statement.values, frame);
            values.resize(std::max<std::size_t>(values.size(), 3));
            const Value iterator = values[0];
            const Value state = values[1];
            Value control = values[2];
            const Held heldIterator(*this, iterator);
            const Held heldState(*this, state);
            const Held heldControl(*this, control);
            while (true) {
                safePoint();
                auto results = call(iterator, {state, control});
                frame.line = statement.line;
                const Value head = results.empty() ? Value{} : results[0];
                if (isNil(head)) break;
                control = head;
                for (std::size_t i = 0; i < statement.slots.size(); ++i) {
                    frame.slots[static_cast<std::size_t>(statement.slots[i])] =
                        std::make_shared<Value>(i < results.size() ? results[i] : Value{});
                }
                const auto flow = executeBlock(statement.blocks[0], frame);
                if (flow == Flow::Break) break;
                if (flow != Flow::Normal) return flow;
            }
            return Flow::Normal;
        }
        case StatKind::Return:
            if (statement.values.size() == 1 &&
                (statement.values[0]->kind == ExprKind::Call || statement.values[0]->kind == ExprKind::Method)) {
                frame.returns = callExpression(*statement.values[0], frame);
            } else {
                frame.returns = evaluateList(statement.values, frame);
            }
            return Flow::Return;
        case StatKind::Break: return Flow::Break;
        case StatKind::Goto:
            frame.gotoLabel = statement.label;
            return Flow::Goto;
        case StatKind::Label: return Flow::Normal;
        }
        return Flow::Normal;
    }

    Value native(std::string name, Runtime::Native function) {
        Function entry;
        entry.native = std::move(function);
        entry.name = std::move(name);
        return makeFunction(std::move(entry));
    }

    void installLibraries();
};

namespace {

using Args = std::span<const Value>;
using Results = std::vector<Value>;

const Value &argument(Args args, std::size_t index) {
    static const Value nil;
    return index < args.size() ? args[index] : nil;
}

double checkNumber(Runtime::State &state, Args args, std::size_t index, const char *function) {
    const auto value = state.toNumber(argument(args, index));
    if (!value) {
        fail(std::string("bad argument #") + std::to_string(index + 1) + " to '" + function + "' (number expected, got " +
             Runtime::State::typeName(argument(args, index)) + ")");
    }
    return *value;
}

double optNumber(Runtime::State &state, Args args, std::size_t index, const char *function, double fallback) {
    return isNil(argument(args, index)) ? fallback : checkNumber(state, args, index, function);
}

std::string checkString(Args args, std::size_t index, const char *function) {
    const auto &value = argument(args, index);
    if (const auto text = std::get_if<std::string>(&value)) return *text;
    if (const auto number = std::get_if<double>(&value)) return numberText(*number);
    fail(std::string("bad argument #") + std::to_string(index + 1) + " to '" + function + "' (string expected, got " +
         Runtime::State::typeName(value) + ")");
}

std::int64_t checkInteger(Runtime::State &state, Args args, std::size_t index, const char *function) {
    const double value = checkNumber(state, args, index, function);
    return static_cast<std::int64_t>(std::floor(value));
}

std::uint32_t toBits(double value) {
    const double wrapped = std::fmod(std::floor(value), 4294967296.0);
    return static_cast<std::uint32_t>(static_cast<std::int64_t>(wrapped < 0 ? wrapped + 4294967296.0 : wrapped));
}

class Matcher {
public:
    Matcher(std::string_view source, std::string_view pattern) : source_(source), pattern_(pattern) {}

    struct Capture {
        std::ptrdiff_t start;
        std::ptrdiff_t length;
    };
    static constexpr std::ptrdiff_t kPosition = -2;
    static constexpr std::ptrdiff_t kOpen = -1;

    std::optional<std::size_t> match(std::size_t start, std::size_t patternStart) {
        captures_.clear();
        depth_ = 0;
        const auto end = doMatch(start, patternStart);
        if (end == std::string_view::npos) return std::nullopt;
        return end;
    }

    std::size_t captureCount() const { return captures_.size(); }

    Value capture(std::size_t index, std::size_t start, std::size_t end) const {
        if (index >= captures_.size()) {
            if (index == 0) return std::string(source_.substr(start, end - start));
            fail("invalid capture index");
        }
        const auto &entry = captures_[index];
        if (entry.length == kPosition) return static_cast<double>(entry.start + 1);
        if (entry.length == kOpen) fail("unfinished capture");
        return std::string(source_.substr(static_cast<std::size_t>(entry.start), static_cast<std::size_t>(entry.length)));
    }

private:
    static bool classMatches(unsigned char ch, unsigned char cls) {
        bool result;
        switch (std::tolower(cls)) {
        case 'a': result = std::isalpha(ch); break;
        case 'c': result = std::iscntrl(ch); break;
        case 'd': result = std::isdigit(ch); break;
        case 'g': result = std::isgraph(ch); break;
        case 'l': result = std::islower(ch); break;
        case 'p': result = std::ispunct(ch); break;
        case 's': result = std::isspace(ch); break;
        case 'u': result = std::isupper(ch); break;
        case 'w': result = std::isalnum(ch); break;
        case 'x': result = std::isxdigit(ch); break;
        default: return cls == ch;
        }
        if (std::isupper(cls)) result = !result;
        return result;
    }

    std::size_t classEnd(std::size_t p) const {
        if (p >= pattern_.size()) fail("malformed pattern (ends with '%')");
        const char ch = pattern_[p++];
        if (ch == '%') {
            if (p >= pattern_.size()) fail("malformed pattern (ends with '%')");
            return p + 1;
        }
        if (ch == '[') {
            if (p < pattern_.size() && pattern_[p] == '^') ++p;
            do {
                if (p >= pattern_.size()) fail("malformed pattern (missing ']')");
                const char c = pattern_[p++];
                if (c == '%') ++p;
            } while (p >= pattern_.size() || pattern_[p] != ']');
            return p + 1;
        }
        return p;
    }

    bool setMatches(unsigned char ch, std::size_t p, std::size_t end) const {
        bool negate = false;
        ++p;
        if (pattern_[p] == '^') {
            negate = true;
            ++p;
        }
        while (p < end - 1) {
            if (pattern_[p] == '%') {
                ++p;
                if (classMatches(ch, static_cast<unsigned char>(pattern_[p]))) return !negate;
                ++p;
            } else if (p + 2 < end - 1 && pattern_[p + 1] == '-') {
                if (static_cast<unsigned char>(pattern_[p]) <= ch && ch <= static_cast<unsigned char>(pattern_[p + 2])) return !negate;
                p += 3;
            } else {
                if (static_cast<unsigned char>(pattern_[p]) == ch) return !negate;
                ++p;
            }
        }
        return negate;
    }

    bool singleMatches(std::size_t s, std::size_t p, std::size_t ep) const {
        if (s >= source_.size()) return false;
        const auto ch = static_cast<unsigned char>(source_[s]);
        switch (pattern_[p]) {
        case '.': return true;
        case '%': return classMatches(ch, static_cast<unsigned char>(pattern_[p + 1]));
        case '[': return setMatches(ch, p, ep);
        default: return static_cast<unsigned char>(pattern_[p]) == ch;
        }
    }

    std::size_t doMatch(std::size_t s, std::size_t p) {
        if (++depth_ > 400) fail("pattern too complex");
        struct Guard {
            int &d;
            ~Guard() { --d; }
        } guard{depth_};
        while (true) {
            if (p >= pattern_.size()) return s;
            switch (pattern_[p]) {
            case '(':
                if (p + 1 < pattern_.size() && pattern_[p + 1] == ')') {
                    captures_.push_back({static_cast<std::ptrdiff_t>(s), kPosition});
                    const auto result = doMatch(s, p + 2);
                    if (result == std::string_view::npos) captures_.pop_back();
                    return result;
                } else {
                    captures_.push_back({static_cast<std::ptrdiff_t>(s), kOpen});
                    const auto result = doMatch(s, p + 1);
                    if (result == std::string_view::npos) captures_.pop_back();
                    return result;
                }
            case ')': {
                int open = -1;
                for (int i = static_cast<int>(captures_.size()) - 1; i >= 0; --i) {
                    if (captures_[static_cast<std::size_t>(i)].length == kOpen) {
                        open = i;
                        break;
                    }
                }
                if (open < 0) fail("invalid pattern capture");
                captures_[static_cast<std::size_t>(open)].length = static_cast<std::ptrdiff_t>(s) - captures_[static_cast<std::size_t>(open)].start;
                const auto result = doMatch(s, p + 1);
                if (result == std::string_view::npos) captures_[static_cast<std::size_t>(open)].length = kOpen;
                return result;
            }
            case '$':
                if (p + 1 == pattern_.size()) return s == source_.size() ? s : std::string_view::npos;
                break;
            case '%':
                if (p + 1 < pattern_.size() && pattern_[p + 1] == 'b') {
                    if (p + 3 >= pattern_.size()) fail("missing arguments to '%b'");
                    if (s >= source_.size() || source_[s] != pattern_[p + 2]) return std::string_view::npos;
                    const char open = pattern_[p + 2];
                    const char close = pattern_[p + 3];
                    int level = 1;
                    std::size_t cursor = s + 1;
                    while (cursor < source_.size()) {
                        if (source_[cursor] == close) {
                            if (--level == 0) break;
                        } else if (source_[cursor] == open) {
                            ++level;
                        }
                        ++cursor;
                    }
                    if (cursor >= source_.size()) return std::string_view::npos;
                    s = cursor + 1;
                    p += 4;
                    continue;
                }
                if (p + 1 < pattern_.size() && pattern_[p + 1] == 'f') {
                    p += 2;
                    if (p >= pattern_.size() || pattern_[p] != '[') fail("missing '[' after '%f' in pattern");
                    const auto ep = classEnd(p);
                    const auto previous = s == 0 ? '\0' : source_[s - 1];
                    const auto current = s < source_.size() ? source_[s] : '\0';
                    if (!setMatches(static_cast<unsigned char>(previous), p, ep) && setMatches(static_cast<unsigned char>(current), p, ep)) {
                        p = ep;
                        continue;
                    }
                    return std::string_view::npos;
                }
                if (p + 1 < pattern_.size() && std::isdigit(static_cast<unsigned char>(pattern_[p + 1]))) {
                    const auto index = static_cast<std::size_t>(pattern_[p + 1] - '1');
                    if (index >= captures_.size() || captures_[index].length < 0) fail("invalid capture index");
                    const auto length = static_cast<std::size_t>(captures_[index].length);
                    if (source_.size() - s >= length &&
                        source_.substr(static_cast<std::size_t>(captures_[index].start), length) == source_.substr(s, length)) {
                        s += length;
                        p += 2;
                        continue;
                    }
                    return std::string_view::npos;
                }
                break;
            default:
                break;
            }
            const auto ep = classEnd(p);
            const char quantifier = ep < pattern_.size() ? pattern_[ep] : '\0';
            if (quantifier == '?') {
                if (singleMatches(s, p, ep)) {
                    const auto result = doMatch(s + 1, ep + 1);
                    if (result != std::string_view::npos) return result;
                }
                p = ep + 1;
                continue;
            }
            if (quantifier == '+' || quantifier == '*') {
                std::size_t count = 0;
                while (singleMatches(s + count, p, ep)) ++count;
                const std::size_t minimum = quantifier == '+' ? 1 : 0;
                while (true) {
                    if (count < minimum) return std::string_view::npos;
                    const auto result = doMatch(s + count, ep + 1);
                    if (result != std::string_view::npos) return result;
                    if (count == 0) return std::string_view::npos;
                    --count;
                }
            }
            if (quantifier == '-') {
                while (true) {
                    const auto result = doMatch(s, ep + 1);
                    if (result != std::string_view::npos) return result;
                    if (singleMatches(s, p, ep)) ++s;
                    else return std::string_view::npos;
                }
            }
            if (!singleMatches(s, p, ep)) return std::string_view::npos;
            ++s;
            p = ep;
        }
    }

    std::string_view source_;
    std::string_view pattern_;
    std::vector<Capture> captures_;
    int depth_ = 0;
};

bool hasSpecials(std::string_view pattern) {
    return pattern.find_first_of("^$*+?.([%-") != std::string_view::npos;
}

std::size_t startIndex(double value, std::size_t length) {
    if (value > 0) return static_cast<std::size_t>(value) - 1;
    if (value == 0) return 0;
    const double adjusted = static_cast<double>(length) + value;
    return adjusted < 0 ? 0 : static_cast<std::size_t>(adjusted);
}

std::string formatString(Runtime::State &state, Args args) {
    const auto format = checkString(args, 0, "format");
    std::string result;
    std::size_t next = 1;
    for (std::size_t i = 0; i < format.size(); ++i) {
        if (format[i] != '%') {
            result += format[i];
            continue;
        }
        if (++i >= format.size()) fail("invalid conversion '%' to 'format'");
        if (format[i] == '%') {
            result += '%';
            continue;
        }
        std::string spec = "%";
        while (i < format.size() && std::strchr("-+ #0", format[i])) spec += format[i++];
        while (i < format.size() && std::isdigit(static_cast<unsigned char>(format[i]))) spec += format[i++];
        if (i < format.size() && format[i] == '.') {
            spec += format[i++];
            while (i < format.size() && std::isdigit(static_cast<unsigned char>(format[i]))) spec += format[i++];
        }
        if (i >= format.size()) fail("invalid conversion to 'format'");
        const char conversion = format[i];
        char buffer[512];
        switch (conversion) {
        case 'd': case 'i': {
            const auto value = checkNumber(state, args, next++, "format");
            spec += "lld";
            std::snprintf(buffer, sizeof buffer, spec.c_str(), static_cast<long long>(value));
            result += buffer;
            break;
        }
        case 'u': case 'o': case 'x': case 'X': {
            const auto value = checkNumber(state, args, next++, "format");
            spec += "ll";
            spec += conversion;
            std::snprintf(buffer, sizeof buffer, spec.c_str(), static_cast<unsigned long long>(static_cast<long long>(value)));
            result += buffer;
            break;
        }
        case 'c': {
            const auto value = checkNumber(state, args, next++, "format");
            result += static_cast<char>(static_cast<int>(value));
            break;
        }
        case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': case 'a': case 'A': {
            const auto value = checkNumber(state, args, next++, "format");
            spec += conversion;
            std::snprintf(buffer, sizeof buffer, spec.c_str(), value);
            result += buffer;
            break;
        }
        case 's': {
            const auto text = state.toStringValue(argument(args, next++));
            spec += 's';
            if (spec == "%s") {
                result += text;
            } else {
                std::vector<char> large(text.size() + 512);
                std::snprintf(large.data(), large.size(), spec.c_str(), text.c_str());
                result += large.data();
            }
            break;
        }
        case 'q': {
            const auto text = checkString(args, next++, "format");
            result += '"';
            for (std::size_t k = 0; k < text.size(); ++k) {
                const char ch = text[k];
                if (ch == '"' || ch == '\\' || ch == '\n') {
                    result += '\\';
                    result += ch;
                } else if (ch == '\r') {
                    result += "\\r";
                } else if (ch == '\0') {
                    result += (k + 1 < text.size() && std::isdigit(static_cast<unsigned char>(text[k + 1]))) ? "\\000" : "\\0";
                } else {
                    result += ch;
                }
            }
            result += '"';
            break;
        }
        default:
            fail(std::string("invalid option '%") + conversion + "' to 'format'");
        }
    }
    return result;
}

void mergeSort(std::vector<Value> &values, const std::function<bool(const Value &, const Value &)> &less) {
    if (values.size() < 2) return;
    std::vector<Value> scratch(values.size());
    for (std::size_t width = 1; width < values.size(); width *= 2) {
        for (std::size_t low = 0; low < values.size(); low += 2 * width) {
            const auto middle = std::min(low + width, values.size());
            const auto high = std::min(low + 2 * width, values.size());
            std::size_t a = low;
            std::size_t b = middle;
            std::size_t out = low;
            while (a < middle && b < high) {
                if (less(values[b], values[a])) scratch[out++] = values[b++];
                else scratch[out++] = values[a++];
            }
            while (a < middle) scratch[out++] = values[a++];
            while (b < high) scratch[out++] = values[b++];
        }
        values.swap(scratch);
    }
}

}

void Runtime::State::installLibraries() {
    auto &state = *this;
    globals = makeTable().index;
    const Value G = TableReference{globals};
    auto set = [&](const Value &table, const char *name, Runtime::Native function) {
        tables[std::get<TableReference>(table).index].set(Value(std::string(name)), native(name, std::move(function)));
    };
    auto library = [&](const char *name) {
        const Value table = makeTable();
        tables[globals].set(Value(std::string(name)), table);
        return table;
    };
    tables[globals].set(Value(std::string("_G")), G);
    tables[globals].set(Value(std::string("_VERSION")), Value(std::string("Lua 5.2")));

    set(G, "print", [&state](Runtime &, Args args) -> Results {
        std::string line;
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (i) line += '\t';
            line += state.toStringValue(args[i]);
        }
        if (state.print) state.print(line);
        return {};
    });
    set(G, "type", [](Runtime &, Args args) -> Results {
        if (args.empty()) fail("bad argument #1 to 'type' (value expected)");
        return {Value(typeName(args[0]))};
    });
    set(G, "tostring", [&state](Runtime &, Args args) -> Results { return {Value(state.toStringValue(argument(args, 0)))}; });
    set(G, "tonumber", [&state](Runtime &, Args args) -> Results {
        const auto &value = argument(args, 0);
        if (isNil(argument(args, 1))) {
            const auto number = state.toNumber(value);
            return {number ? Value(*number) : Value{}};
        }
        const auto base = static_cast<int>(checkNumber(state, args, 1, "tonumber"));
        if (base < 2 || base > 36) fail("bad argument #2 to 'tonumber' (base out of range)");
        auto text = checkString(args, 0, "tonumber");
        std::size_t position = 0;
        while (position < text.size() && std::isspace(static_cast<unsigned char>(text[position]))) ++position;
        bool negative = false;
        if (position < text.size() && text[position] == '-') {
            negative = true;
            ++position;
        }
        double result = 0;
        bool any = false;
        while (position < text.size() && std::isalnum(static_cast<unsigned char>(text[position]))) {
            const char ch = static_cast<char>(std::tolower(text[position]));
            const int digit = std::isdigit(static_cast<unsigned char>(ch)) ? ch - '0' : ch - 'a' + 10;
            if (digit >= base) return {Value{}};
            result = result * base + digit;
            any = true;
            ++position;
        }
        while (position < text.size() && std::isspace(static_cast<unsigned char>(text[position]))) ++position;
        if (!any || position != text.size()) return {Value{}};
        return {Value(negative ? -result : result)};
    });
    set(G, "rawget", [&state](Runtime &, Args args) -> Results { return {state.table(argument(args, 0)).get(argument(args, 1))}; });
    set(G, "rawset", [&state](Runtime &, Args args) -> Results {
        state.cells += state.table(argument(args, 0)).set(argument(args, 1), argument(args, 2));
        return {argument(args, 0)};
    });
    set(G, "rawequal", [&state](Runtime &, Args args) -> Results { return {Value(state.rawEquals(argument(args, 0), argument(args, 1)))}; });
    set(G, "rawlen", [&state](Runtime &, Args args) -> Results {
        const auto &value = argument(args, 0);
        if (const auto text = std::get_if<std::string>(&value)) return {Value(static_cast<double>(text->size()))};
        return {Value(static_cast<double>(state.table(value).length()))};
    });
    set(G, "setmetatable", [&state](Runtime &, Args args) -> Results {
        auto &table = state.table(argument(args, 0));
        const auto &meta = argument(args, 1);
        if (table.metatable && !isNil(state.tables[*table.metatable].get(Value(std::string("__metatable"))))) {
            fail("cannot change a protected metatable");
        }
        if (isNil(meta)) table.metatable.reset();
        else if (const auto reference = std::get_if<TableReference>(&meta)) table.metatable = reference->index;
        else fail("bad argument #2 to 'setmetatable' (nil or table expected)");
        return {argument(args, 0)};
    });
    set(G, "getmetatable", [&state](Runtime &, Args args) -> Results {
        const auto meta = state.metatableOf(argument(args, 0));
        if (!meta) return {Value{}};
        const auto protection = state.tables[*meta].get(Value(std::string("__metatable")));
        if (!isNil(protection)) return {protection};
        return {Value(TableReference{*meta})};
    });
    set(G, "assert", [](Runtime &, Args args) -> Results {
        if (!truthy(argument(args, 0))) {
            if (args.size() > 1) throw LuaError{args[1]};
            fail("assertion failed!");
        }
        return Results(args.begin(), args.end());
    });
    set(G, "error", [&state](Runtime &, Args args) -> Results {
        Value value = argument(args, 0);
        const double level = isNil(argument(args, 1)) ? 1 : checkNumber(state, args, 1, "error");
        if (const auto text = std::get_if<std::string>(&value); text && level > 0) value = state.where(static_cast<std::size_t>(level)) + *text;
        throw LuaError{value};
    });
    set(G, "pcall", [&state](Runtime &, Args args) -> Results {
        if (args.empty()) fail("bad argument #1 to 'pcall' (value expected)");
        const auto frames = state.frames.size();
        const auto depth = state.depth;
        try {
            auto results = state.call(args[0], Results(args.begin() + 1, args.end()));
            results.insert(results.begin(), Value(true));
            return results;
        } catch (const LuaError &error) {
            state.frames.resize(frames);
            state.depth = depth;
            return {Value(false), error.value};
        }
    });
    set(G, "xpcall", [&state](Runtime &, Args args) -> Results {
        const auto frames = state.frames.size();
        const auto depth = state.depth;
        try {
            auto results = state.call(argument(args, 0), Results(args.size() > 2 ? args.begin() + 2 : args.end(), args.end()));
            results.insert(results.begin(), Value(true));
            return results;
        } catch (const LuaError &error) {
            state.frames.resize(frames);
            state.depth = depth;
            auto handled = state.call(argument(args, 1), {error.value});
            handled.insert(handled.begin(), Value(false));
            return handled;
        }
    });
    set(G, "next", [&state](Runtime &, Args args) -> Results {
        Value key;
        Value value;
        if (!state.table(argument(args, 0)).next(argument(args, 1), key, value)) return {Value{}};
        return {key, value};
    });
    const Value next = tables[globals].get(Value(std::string("next")));
    set(G, "pairs", [&state, next](Runtime &, Args args) -> Results {
        const auto handler = state.metamethod(argument(args, 0), "__pairs");
        if (!isNil(handler)) {
            auto results = state.call(handler, {argument(args, 0)});
            results.resize(3);
            return results;
        }
        state.table(argument(args, 0));
        return {next, argument(args, 0), Value{}};
    });
    const Value inext = native("ipairs_iterator", [&state](Runtime &, Args args) -> Results {
        const double index = checkNumber(state, args, 1, "ipairs") + 1;
        auto value = state.index(argument(args, 0), Value(index));
        if (isNil(value)) return {Value{}};
        return {Value(index), value};
    });
    set(G, "ipairs", [&state, inext](Runtime &, Args args) -> Results {
        const auto handler = state.metamethod(argument(args, 0), "__ipairs");
        if (!isNil(handler)) {
            auto results = state.call(handler, {argument(args, 0)});
            results.resize(3);
            return results;
        }
        if (isNil(argument(args, 0))) fail("bad argument #1 to 'ipairs' (table expected, got nil)");
        return {inext, argument(args, 0), Value(0.0)};
    });
    set(G, "select", [&state](Runtime &, Args args) -> Results {
        if (const auto text = std::get_if<std::string>(&argument(args, 0)); text && *text == "#") {
            return {Value(static_cast<double>(args.size() - 1))};
        }
        auto index = static_cast<std::int64_t>(checkNumber(state, args, 0, "select"));
        const auto count = static_cast<std::int64_t>(args.size()) - 1;
        if (index < 0) index = count + index + 1;
        if (index < 1) fail("bad argument #1 to 'select' (index out of range)");
        if (index > count) return {};
        return Results(args.begin() + index, args.end());
    });
    auto unpack = [&state](Runtime &, Args args) -> Results {
        const auto &table = argument(args, 0);
        const double first = optNumber(state, args, 1, "unpack", 1);
        const double last = isNil(argument(args, 2)) ? static_cast<double>(state.table(table).length()) : checkNumber(state, args, 2, "unpack");
        Results results;
        if (last - first > 1e6) fail("too many results to unpack");
        for (double i = first; i <= last; i += 1) results.push_back(state.index(table, Value(i)));
        return results;
    };
    set(G, "unpack", unpack);
    set(G, "load", [&state](Runtime &runtime, Args args) -> Results {
        std::string source;
        if (const auto text = std::get_if<std::string>(&argument(args, 0))) {
            source = *text;
        } else {
            while (true) {
                const auto piece = Runtime::State::first(state.call(argument(args, 0), {}));
                const auto text = std::get_if<std::string>(&piece);
                if (text == nullptr || text->empty()) break;
                source += *text;
            }
        }
        const auto name = isNil(argument(args, 1)) ? std::string("=(load)") : checkString(args, 1, "load");
        try {
            Parser parser(source, name.starts_with("=") || name.starts_with("@") ? name.substr(1) : name);
            auto proto = parser.chunk();
            Function function;
            function.proto = std::move(proto);
            function.name = "chunk";
            return {Value(state.makeFunction(std::move(function)))};
        } catch (const LuaError &error) {
            return {Value{}, error.value};
        }
        (void)runtime;
    });

    const Value string = library("string");
    set(string, "len", [](Runtime &, Args args) -> Results { return {Value(static_cast<double>(checkString(args, 0, "len").size()))}; });
    set(string, "sub", [&state](Runtime &, Args args) -> Results {
        const auto text = checkString(args, 0, "sub");
        const auto length = static_cast<double>(text.size());
        double start = optNumber(state, args, 1, "sub", 1);
        double end = optNumber(state, args, 2, "sub", -1);
        if (start < 0) start = std::max(length + start + 1, 1.0);
        else if (start == 0) start = 1;
        if (end < 0) end = length + end + 1;
        else if (end > length) end = length;
        if (start > end) return {Value(std::string())};
        return {Value(text.substr(static_cast<std::size_t>(start) - 1, static_cast<std::size_t>(end - start + 1)))};
    });
    set(string, "upper", [](Runtime &, Args args) -> Results {
        auto text = checkString(args, 0, "upper");
        for (auto &ch : text) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        return {Value(text)};
    });
    set(string, "lower", [](Runtime &, Args args) -> Results {
        auto text = checkString(args, 0, "lower");
        for (auto &ch : text) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return {Value(text)};
    });
    set(string, "rep", [&state](Runtime &, Args args) -> Results {
        const auto text = checkString(args, 0, "rep");
        const auto count = checkNumber(state, args, 1, "rep");
        const auto separator = isNil(argument(args, 2)) ? std::string() : checkString(args, 2, "rep");
        std::string result;
        for (double i = 0; i < count; i += 1) {
            if (i > 0) result += separator;
            result += text;
            if (result.size() > (1u << 28)) fail("resulting string too large");
        }
        return {Value(result)};
    });
    set(string, "reverse", [](Runtime &, Args args) -> Results {
        auto text = checkString(args, 0, "reverse");
        std::reverse(text.begin(), text.end());
        return {Value(text)};
    });
    set(string, "byte", [&state](Runtime &, Args args) -> Results {
        const auto text = checkString(args, 0, "byte");
        const auto length = static_cast<double>(text.size());
        double start = optNumber(state, args, 1, "byte", 1);
        double end = optNumber(state, args, 2, "byte", start);
        if (start < 0) start = length + start + 1;
        if (end < 0) end = length + end + 1;
        start = std::max(start, 1.0);
        end = std::min(end, length);
        Results results;
        for (double i = start; i <= end; i += 1) {
            results.push_back(Value(static_cast<double>(static_cast<unsigned char>(text[static_cast<std::size_t>(i) - 1]))));
        }
        return results;
    });
    set(string, "char", [&state](Runtime &, Args args) -> Results {
        std::string result;
        for (std::size_t i = 0; i < args.size(); ++i) {
            const auto value = checkNumber(state, args, i, "char");
            if (value < 0 || value > 255) fail("bad argument to 'char' (value out of range)");
            result += static_cast<char>(static_cast<int>(value));
        }
        return {Value(result)};
    });
    set(string, "format", [&state](Runtime &, Args args) -> Results { return {Value(formatString(state, args))}; });
    auto find = [&state](Args args, bool find) -> Results {
        const auto text = checkString(args, 0, find ? "find" : "match");
        const auto pattern = checkString(args, 1, find ? "find" : "match");
        const double init = optNumber(state, args, 2, find ? "find" : "match", 1);
        std::size_t start = startIndex(init, text.size());
        if (start > text.size()) return {Value{}};
        if (find && (truthy(argument(args, 3)) || !hasSpecials(pattern))) {
            const auto found = text.find(pattern, start);
            if (found == std::string::npos) return {Value{}};
            return {Value(static_cast<double>(found + 1)), Value(static_cast<double>(found + pattern.size()))};
        }
        Matcher matcher(text, pattern);
        const bool anchor = !pattern.empty() && pattern[0] == '^';
        do {
            const auto end = matcher.match(start, anchor ? 1 : 0);
            if (end) {
                Results results;
                if (find) {
                    results.push_back(Value(static_cast<double>(start + 1)));
                    results.push_back(Value(static_cast<double>(*end)));
                    for (std::size_t i = 0; i < matcher.captureCount(); ++i) results.push_back(matcher.capture(i, start, *end));
                } else {
                    const auto count = std::max<std::size_t>(matcher.captureCount(), 1);
                    for (std::size_t i = 0; i < count; ++i) results.push_back(matcher.capture(i, start, *end));
                }
                return results;
            }
            ++start;
        } while (start <= text.size() && !anchor);
        return {Value{}};
    };
    set(string, "find", [find](Runtime &, Args args) -> Results { return find(args, true); });
    set(string, "match", [find](Runtime &, Args args) -> Results { return find(args, false); });
    set(string, "gmatch", [&state](Runtime &, Args args) -> Results {
        auto text = std::make_shared<std::string>(checkString(args, 0, "gmatch"));
        auto pattern = std::make_shared<std::string>(checkString(args, 1, "gmatch"));
        auto position = std::make_shared<std::size_t>(0);
        return {state.native("gmatch_iterator", [text, pattern, position](Runtime &, Args) -> Results {
            Matcher matcher(*text, *pattern);
            for (std::size_t start = *position; start <= text->size(); ++start) {
                const auto end = matcher.match(start, 0);
                if (!end) continue;
                *position = *end == start ? *end + 1 : *end;
                Results results;
                const auto count = std::max<std::size_t>(matcher.captureCount(), 1);
                for (std::size_t i = 0; i < count; ++i) results.push_back(matcher.capture(i, start, *end));
                return results;
            }
            *position = text->size() + 1;
            return {Value{}};
        })};
    });
    set(string, "gsub", [&state](Runtime &, Args args) -> Results {
        const auto text = checkString(args, 0, "gsub");
        const auto pattern = checkString(args, 1, "gsub");
        const auto &replacement = argument(args, 2);
        const double limit = optNumber(state, args, 3, "gsub", static_cast<double>(text.size() + 1));
        const bool anchor = !pattern.empty() && pattern[0] == '^';
        Matcher matcher(text, pattern);
        std::string result;
        std::size_t position = 0;
        double count = 0;
        while (count < limit) {
            const auto end = matcher.match(position, anchor ? 1 : 0);
            if (end) {
                ++count;
                const auto whole = text.substr(position, *end - position);
                Value value;
                if (const auto reference = std::get_if<std::string>(&replacement); reference || std::holds_alternative<double>(replacement)) {
                    const auto source = reference ? *reference : numberText(std::get<double>(replacement));
                    std::string expanded;
                    for (std::size_t i = 0; i < source.size(); ++i) {
                        if (source[i] != '%') {
                            expanded += source[i];
                            continue;
                        }
                        if (++i >= source.size()) fail("invalid use of '%' in replacement string");
                        if (source[i] == '%') expanded += '%';
                        else if (source[i] == '0') expanded += whole;
                        else if (std::isdigit(static_cast<unsigned char>(source[i]))) {
                            expanded += state.toStringValue(matcher.capture(static_cast<std::size_t>(source[i] - '1'), position, *end));
                        } else {
                            fail("invalid use of '%' in replacement string");
                        }
                    }
                    value = expanded;
                } else if (std::holds_alternative<TableReference>(replacement)) {
                    value = state.index(replacement, matcher.capture(0, position, *end));
                } else if (std::holds_alternative<FunctionReference>(replacement)) {
                    Results captures;
                    const auto captureCount = std::max<std::size_t>(matcher.captureCount(), 1);
                    for (std::size_t i = 0; i < captureCount; ++i) captures.push_back(matcher.capture(i, position, *end));
                    value = Runtime::State::first(state.call(replacement, std::move(captures)));
                } else {
                    fail("bad argument #3 to 'gsub' (string/function/table expected)");
                }
                if (!truthy(value)) result += whole;
                else if (const auto replaced = std::get_if<std::string>(&value)) result += *replaced;
                else if (const auto number = std::get_if<double>(&value)) result += numberText(*number);
                else fail("invalid replacement value (a " + typeName(value) + ")");
            }
            if (end && *end > position) {
                position = *end;
            } else {
                if (position < text.size()) result += text[position];
                ++position;
            }
            if (position > text.size() || anchor) break;
        }
        if (position < text.size()) result += text.substr(position);
        return {Value(result), Value(count)};
    });
    stringMeta = makeTable().index;
    tables[stringMeta].set(Value(std::string("__index")), string);

    const Value table = library("table");
    set(table, "insert", [&state](Runtime &, Args args) -> Results {
        auto &entry = state.table(argument(args, 0));
        const auto length = static_cast<double>(entry.length());
        if (args.size() == 2) {
            state.cells += entry.set(Value(length + 1), args[1]);
        } else if (args.size() == 3) {
            const double position = checkNumber(state, args, 1, "insert");
            if (position < 1 || position > length + 1) fail("bad argument #2 to 'insert' (position out of bounds)");
            for (double i = length; i >= position; i -= 1) state.cells += entry.set(Value(i + 1), entry.get(Value(i)));
            entry.set(Value(position), args[2]);
        } else {
            fail("wrong number of arguments to 'insert'");
        }
        return {};
    });
    set(table, "remove", [&state](Runtime &, Args args) -> Results {
        auto &entry = state.table(argument(args, 0));
        const auto length = static_cast<double>(entry.length());
        double position = optNumber(state, args, 1, "remove", length);
        if (args.size() > 1 && length + 1 != position && (position < 1 || position > length + 1)) {
            fail("bad argument #2 to 'remove' (position out of bounds)");
        }
        auto removed = entry.get(Value(position));
        for (; position < length; position += 1) entry.set(Value(position), entry.get(Value(position + 1)));
        if (position <= length || args.size() <= 1) entry.set(Value(position), Value{});
        return {removed};
    });
    set(table, "concat", [&state](Runtime &, Args args) -> Results {
        auto &entry = state.table(argument(args, 0));
        const auto separator = isNil(argument(args, 1)) ? std::string() : checkString(args, 1, "concat");
        const double first = optNumber(state, args, 2, "concat", 1);
        const double last = isNil(argument(args, 3)) ? static_cast<double>(entry.length()) : checkNumber(state, args, 3, "concat");
        std::string result;
        for (double i = first; i <= last; i += 1) {
            const auto value = entry.get(Value(i));
            if (const auto text = std::get_if<std::string>(&value)) result += *text;
            else if (const auto number = std::get_if<double>(&value)) result += numberText(*number);
            else fail("invalid value (at index " + numberText(i) + ") in table for 'concat'");
            if (i < last) result += separator;
        }
        return {Value(result)};
    });
    set(table, "sort", [&state](Runtime &, Args args) -> Results {
        auto &entry = state.table(argument(args, 0));
        const auto length = entry.length();
        std::vector<Value> values(length);
        for (std::size_t i = 0; i < length; ++i) values[i] = entry.get(Value(static_cast<double>(i + 1)));
        const auto comparator = argument(args, 1);
        if (isNil(comparator)) {
            mergeSort(values, [&state](const Value &a, const Value &b) { return state.less(a, b); });
        } else {
            mergeSort(values, [&state, comparator](const Value &a, const Value &b) {
                return truthy(Runtime::State::first(state.call(comparator, {a, b})));
            });
        }
        auto &target = state.table(argument(args, 0));
        for (std::size_t i = 0; i < length; ++i) target.set(Value(static_cast<double>(i + 1)), values[i]);
        return {};
    });
    set(table, "pack", [&state](Runtime &, Args args) -> Results {
        const auto reference = state.makeTable();
        for (std::size_t i = 0; i < args.size(); ++i) state.cells += state.tables[reference.index].set(Value(static_cast<double>(i + 1)), args[i]);
        state.tables[reference.index].set(Value(std::string("n")), Value(static_cast<double>(args.size())));
        return {Value(reference)};
    });
    set(table, "unpack", unpack);

    const Value math = library("math");
    auto unary = [&](const char *name, double (*function)(double)) {
        set(math, name, [&state, name, function](Runtime &, Args args) -> Results { return {Value(function(checkNumber(state, args, 0, name)))}; });
    };
    unary("floor", [](double x) { return std::floor(x); });
    unary("ceil", [](double x) { return std::ceil(x); });
    unary("abs", [](double x) { return std::fabs(x); });
    unary("sqrt", [](double x) { return std::sqrt(x); });
    unary("sin", [](double x) { return std::sin(x); });
    unary("cos", [](double x) { return std::cos(x); });
    unary("tan", [](double x) { return std::tan(x); });
    unary("asin", [](double x) { return std::asin(x); });
    unary("acos", [](double x) { return std::acos(x); });
    unary("exp", [](double x) { return std::exp(x); });
    unary("sinh", [](double x) { return std::sinh(x); });
    unary("cosh", [](double x) { return std::cosh(x); });
    unary("tanh", [](double x) { return std::tanh(x); });
    unary("deg", [](double x) { return x * 180.0 / 3.14159265358979323846; });
    unary("rad", [](double x) { return x * 3.14159265358979323846 / 180.0; });
    set(math, "atan", [&state](Runtime &, Args args) -> Results {
        return {Value(std::atan2(checkNumber(state, args, 0, "atan"), optNumber(state, args, 1, "atan", 1)))};
    });
    set(math, "atan2", [&state](Runtime &, Args args) -> Results {
        return {Value(std::atan2(checkNumber(state, args, 0, "atan2"), optNumber(state, args, 1, "atan2", 1)))};
    });
    set(math, "log", [&state](Runtime &, Args args) -> Results {
        const double x = checkNumber(state, args, 0, "log");
        if (isNil(argument(args, 1))) return {Value(std::log(x))};
        const double base = checkNumber(state, args, 1, "log");
        if (base == 10) return {Value(std::log10(x))};
        return {Value(std::log(x) / std::log(base))};
    });
    set(math, "log10", [&state](Runtime &, Args args) -> Results { return {Value(std::log10(checkNumber(state, args, 0, "log10")))}; });
    set(math, "pow", [&state](Runtime &, Args args) -> Results {
        return {Value(std::pow(checkNumber(state, args, 0, "pow"), checkNumber(state, args, 1, "pow")))};
    });
    set(math, "fmod", [&state](Runtime &, Args args) -> Results {
        return {Value(std::fmod(checkNumber(state, args, 0, "fmod"), checkNumber(state, args, 1, "fmod")))};
    });
    set(math, "modf", [&state](Runtime &, Args args) -> Results {
        double integral = 0;
        const double fraction = std::modf(checkNumber(state, args, 0, "modf"), &integral);
        return {Value(integral), Value(fraction)};
    });
    set(math, "frexp", [&state](Runtime &, Args args) -> Results {
        int exponent = 0;
        const double mantissa = std::frexp(checkNumber(state, args, 0, "frexp"), &exponent);
        return {Value(mantissa), Value(static_cast<double>(exponent))};
    });
    set(math, "ldexp", [&state](Runtime &, Args args) -> Results {
        return {Value(std::ldexp(checkNumber(state, args, 0, "ldexp"), static_cast<int>(checkNumber(state, args, 1, "ldexp"))))};
    });
    set(math, "max", [&state](Runtime &, Args args) -> Results {
        double result = checkNumber(state, args, 0, "max");
        for (std::size_t i = 1; i < args.size(); ++i) result = std::max(result, checkNumber(state, args, i, "max"));
        return {Value(result)};
    });
    set(math, "min", [&state](Runtime &, Args args) -> Results {
        double result = checkNumber(state, args, 0, "min");
        for (std::size_t i = 1; i < args.size(); ++i) result = std::min(result, checkNumber(state, args, i, "min"));
        return {Value(result)};
    });
    set(math, "random", [&state](Runtime &, Args args) -> Results {
        const double unit = std::uniform_real_distribution<double>(0.0, 1.0)(state.random);
        if (args.empty()) return {Value(unit)};
        double low = 1;
        double high = checkNumber(state, args, 0, "random");
        if (args.size() > 1) {
            low = high;
            high = checkNumber(state, args, 1, "random");
        }
        if (low > high) fail("bad argument to 'random' (interval is empty)");
        return {Value(std::floor(unit * (high - low + 1)) + low)};
    });
    set(math, "randomseed", [&state](Runtime &, Args args) -> Results {
        state.random.seed(static_cast<std::uint32_t>(checkNumber(state, args, 0, "randomseed")));
        return {};
    });
    tables[std::get<TableReference>(math).index].set(Value(std::string("pi")), Value(3.14159265358979323846));
    tables[std::get<TableReference>(math).index].set(Value(std::string("huge")), Value(std::numeric_limits<double>::infinity()));

    const Value bit = library("bit32");
    auto bitwise = [&](const char *name, std::uint32_t initial, std::uint32_t (*combine)(std::uint32_t, std::uint32_t)) {
        set(bit, name, [&state, name, initial, combine](Runtime &, Args args) -> Results {
            std::uint32_t result = initial;
            for (std::size_t i = 0; i < args.size(); ++i) result = combine(result, toBits(checkNumber(state, args, i, name)));
            return {Value(static_cast<double>(result))};
        });
    };
    bitwise("band", 0xffffffffu, [](std::uint32_t a, std::uint32_t b) { return a & b; });
    bitwise("bor", 0, [](std::uint32_t a, std::uint32_t b) { return a | b; });
    bitwise("bxor", 0, [](std::uint32_t a, std::uint32_t b) { return a ^ b; });
    set(bit, "btest", [&state](Runtime &, Args args) -> Results {
        std::uint32_t result = 0xffffffffu;
        for (std::size_t i = 0; i < args.size(); ++i) result &= toBits(checkNumber(state, args, i, "btest"));
        return {Value(result != 0)};
    });
    set(bit, "bnot", [&state](Runtime &, Args args) -> Results {
        return {Value(static_cast<double>(~toBits(checkNumber(state, args, 0, "bnot"))))};
    });
    auto shift = [](std::uint32_t value, std::int64_t amount) -> std::uint32_t {
        if (amount <= -32 || amount >= 32) return 0;
        return amount >= 0 ? value << amount : value >> -amount;
    };
    set(bit, "lshift", [&state, shift](Runtime &, Args args) -> Results {
        return {Value(static_cast<double>(shift(toBits(checkNumber(state, args, 0, "lshift")), checkInteger(state, args, 1, "lshift"))))};
    });
    set(bit, "rshift", [&state, shift](Runtime &, Args args) -> Results {
        return {Value(static_cast<double>(shift(toBits(checkNumber(state, args, 0, "rshift")), -checkInteger(state, args, 1, "rshift"))))};
    });
    set(bit, "arshift", [&state, shift](Runtime &, Args args) -> Results {
        const auto value = toBits(checkNumber(state, args, 0, "arshift"));
        const auto amount = checkInteger(state, args, 1, "arshift");
        if (amount < 0 || !(value & 0x80000000u)) return {Value(static_cast<double>(shift(value, -amount)))};
        if (amount >= 32) return {Value(4294967295.0)};
        return {Value(static_cast<double>((value >> amount) | ~(0xffffffffu >> amount)))};
    });
    set(bit, "lrotate", [&state](Runtime &, Args args) -> Results {
        const auto value = toBits(checkNumber(state, args, 0, "lrotate"));
        const auto amount = static_cast<unsigned>(checkInteger(state, args, 1, "lrotate") & 31);
        return {Value(static_cast<double>(amount ? (value << amount) | (value >> (32 - amount)) : value))};
    });
    set(bit, "rrotate", [&state](Runtime &, Args args) -> Results {
        const auto value = toBits(checkNumber(state, args, 0, "rrotate"));
        const auto amount = static_cast<unsigned>(checkInteger(state, args, 1, "rrotate") & 31);
        return {Value(static_cast<double>(amount ? (value >> amount) | (value << (32 - amount)) : value))};
    });
    set(bit, "extract", [&state](Runtime &, Args args) -> Results {
        const auto value = toBits(checkNumber(state, args, 0, "extract"));
        const auto field = checkInteger(state, args, 1, "extract");
        const auto width = isNil(argument(args, 2)) ? 1 : checkInteger(state, args, 2, "extract");
        if (field < 0 || width <= 0 || field + width > 32) fail("trying to access non-existent bits");
        const std::uint32_t mask = width == 32 ? 0xffffffffu : ((1u << width) - 1);
        return {Value(static_cast<double>((value >> field) & mask))};
    });
    set(bit, "replace", [&state](Runtime &, Args args) -> Results {
        const auto value = toBits(checkNumber(state, args, 0, "replace"));
        const auto replacement = toBits(checkNumber(state, args, 1, "replace"));
        const auto field = checkInteger(state, args, 2, "replace");
        const auto width = isNil(argument(args, 3)) ? 1 : checkInteger(state, args, 3, "replace");
        if (field < 0 || width <= 0 || field + width > 32) fail("trying to access non-existent bits");
        const std::uint32_t mask = (width == 32 ? 0xffffffffu : ((1u << width) - 1)) << field;
        return {Value(static_cast<double>((value & ~mask) | ((replacement << field) & mask)))};
    });

    const Value os = library("os");
    set(os, "time", [&state](Runtime &, Args args) -> Results {
        if (std::holds_alternative<TableReference>(argument(args, 0))) {
            auto &entry = state.table(argument(args, 0));
            auto field = [&](const char *name, int fallback) {
                const auto value = entry.get(Value(std::string(name)));
                const auto number = state.toNumber(value);
                return number ? static_cast<int>(*number) : fallback;
            };
            std::tm moment{};
            moment.tm_year = field("year", 1970) - 1900;
            moment.tm_mon = field("month", 1) - 1;
            moment.tm_mday = field("day", 1);
            moment.tm_hour = field("hour", 12);
            moment.tm_min = field("min", 0);
            moment.tm_sec = field("sec", 0);
            moment.tm_isdst = -1;
            return {Value(static_cast<double>(std::mktime(&moment)))};
        }
        return {Value(static_cast<double>(std::time(nullptr)))};
    });
    set(os, "clock", [](Runtime &, Args) -> Results {
        return {Value(static_cast<double>(std::clock()) / CLOCKS_PER_SEC)};
    });
    set(os, "difftime", [&state](Runtime &, Args args) -> Results {
        return {Value(checkNumber(state, args, 0, "difftime") - optNumber(state, args, 1, "difftime", 0))};
    });
    set(os, "date", [&state](Runtime &, Args args) -> Results {
        auto format = isNil(argument(args, 0)) ? std::string("%c") : checkString(args, 0, "date");
        const std::time_t moment = isNil(argument(args, 1)) ? std::time(nullptr) : static_cast<std::time_t>(checkNumber(state, args, 1, "date"));
        bool utc = false;
        if (!format.empty() && format[0] == '!') {
            utc = true;
            format.erase(0, 1);
        }
        std::tm parts{};
        if (utc) gmtime_r(&moment, &parts);
        else localtime_r(&moment, &parts);
        if (format.starts_with("*t")) {
            const auto reference = state.makeTable();
            auto &entry = state.tables[reference.index];
            entry.set(Value(std::string("year")), Value(static_cast<double>(parts.tm_year + 1900)));
            entry.set(Value(std::string("month")), Value(static_cast<double>(parts.tm_mon + 1)));
            entry.set(Value(std::string("day")), Value(static_cast<double>(parts.tm_mday)));
            entry.set(Value(std::string("hour")), Value(static_cast<double>(parts.tm_hour)));
            entry.set(Value(std::string("min")), Value(static_cast<double>(parts.tm_min)));
            entry.set(Value(std::string("sec")), Value(static_cast<double>(parts.tm_sec)));
            entry.set(Value(std::string("wday")), Value(static_cast<double>(parts.tm_wday + 1)));
            entry.set(Value(std::string("yday")), Value(static_cast<double>(parts.tm_yday + 1)));
            entry.set(Value(std::string("isdst")), Value(parts.tm_isdst > 0));
            return {Value(reference)};
        }
        char buffer[256];
        const auto length = std::strftime(buffer, sizeof buffer, format.c_str(), &parts);
        return {Value(std::string(buffer, length))};
    });
}

Runtime::Runtime() : state_(std::make_unique<State>()) {
    state_->owner = this;
    state_->installLibraries();
    collectGarbage();
}

Runtime::~Runtime() = default;

Runtime::Runtime(Runtime &&other) noexcept : state_(std::move(other.state_)) {
    if (state_) state_->owner = this;
}

Runtime &Runtime::operator=(Runtime &&other) noexcept {
    state_ = std::move(other.state_);
    if (state_) state_->owner = this;
    return *this;
}

void Runtime::raise(std::string message) { fail(std::move(message)); }

void Runtime::pause() {
    if (!state_->pausable) fail("a script can only pause at a call that stands alone");
    state_->paused = true;
}

struct Routine::Run final : Roots {
    struct Step {
        const Block *block;
        std::size_t next;
        const Stat *loop = nullptr;
        bool begun = false;
        double value = 0;
        double limit = 0;
        double step = 1;
        std::array<Value, 3> iteration{};
    };

    struct Call {
        Value function;
        Frame frame;
        std::vector<Step> steps;
    };

    explicit Run(Runtime::State &owner) : state(owner) { state.roots.push_back(this); }
    ~Run() {
        if (alive) std::erase(state.roots, this);
    }
    Run(const Run &) = delete;
    Run &operator=(const Run &) = delete;

    Runtime::State &state;
    std::vector<std::unique_ptr<Call>> calls;
    std::string error;
    bool alive = true;

    void forget() override {
        alive = false;
        calls.clear();
        if (error.empty()) error = "the runtime of this routine has ended";
    }

    void reach(const std::function<void(const Value &)> &reach) const override {
        for (const auto &call : calls) {
            reach(call->function);
            for (const auto &box : call->frame.slots) {
                if (box) reach(*box);
            }
            std::ranges::for_each(call->frame.varargs, reach);
            std::ranges::for_each(call->frame.returns, reach);
            for (const auto &step : call->steps) std::ranges::for_each(step.iteration, reach);
        }
    }

    void enter(const Value &function, std::vector<Value> arguments) {
        if (calls.size() > 190) state.error("stack overflow");
        const Function &called = state.functions[std::get<FunctionReference>(function).index];
        auto &call = *calls.emplace_back(std::make_unique<Call>(Call{function, Runtime::State::enter(called, std::move(arguments)), {}}));
        call.steps.push_back({&called.proto->body, 0});
        state.frames.push_back(&call.frame);
    }

    void leave() {
        calls.pop_back();
        state.frames.pop_back();
    }

    double number(const Expr &expression, Frame &frame, const char *what) {
        const auto value = state.toNumber(state.evaluate(expression, frame));
        if (!value) state.error(std::string("'for' ") + what + " must be a number");
        return *value;
    }

    bool repeats(Step &step, Frame &frame) {
        if (step.loop == nullptr) return false;
        const Stat &loop = *step.loop;
        frame.line = loop.line;
        const bool first = !std::exchange(step.begun, true);
        switch (loop.kind) {
        case StatKind::While: return truthy(state.evaluate(*loop.expression, frame));
        case StatKind::Repeat: return first || !truthy(state.evaluate(*loop.expression, frame));
        case StatKind::NumericFor:
            if (!first) step.value += step.step;
            if (step.step > 0 ? step.value > step.limit : step.value < step.limit) return false;
            frame.slots[static_cast<std::size_t>(loop.slots[0])] = std::make_shared<Value>(step.value);
            return true;
        default: {
            auto results = state.call(step.iteration[0], {step.iteration[1], step.iteration[2]});
            if (results.empty() || isNil(results[0])) return false;
            step.iteration[2] = results[0];
            results.resize(std::max(results.size(), loop.slots.size()));
            for (std::size_t i = 0; i < loop.slots.size(); ++i) frame.slots[static_cast<std::size_t>(loop.slots[i])] = std::make_shared<Value>(results[i]);
            return true;
        }
        }
    }

    Step begin(const Stat &loop, Frame &frame) {
        Step step{&loop.blocks[0], loop.blocks[0].statements.size(), &loop};
        if (loop.kind == StatKind::NumericFor) {
            step.value = number(*loop.values[0], frame, "initial value");
            step.limit = number(*loop.values[1], frame, "limit");
            if (loop.values.size() > 2) step.step = number(*loop.values[2], frame, "step");
            if (step.step == 0) state.error("'for' step is zero");
        } else if (loop.kind == StatKind::GenericFor) {
            auto values = state.evaluateList(loop.values, frame);
            values.resize(std::max(values.size(), step.iteration.size()));
            std::move(values.begin(), values.begin() + 3, step.iteration.begin());
        }
        return step;
    }

    void jump(Call &call, const std::string &label) {
        for (; !call.steps.empty(); call.steps.pop_back()) {
            auto &step = call.steps.back();
            const auto &statements = step.block->statements;
            const auto found = std::ranges::find_if(statements, [&](const StatPtr &statement) { return statement->kind == StatKind::Label && statement->label == label; });
            if (found == statements.end()) continue;
            step.next = static_cast<std::size_t>(found - statements.begin());
            return;
        }
        state.error("no visible label '" + label + "' for goto");
    }

    bool advance() {
        state.spend();
        state.safePoint();
        Call &call = *calls.back();
        Frame &frame = call.frame;
        if (call.steps.empty()) {
            leave();
            return true;
        }
        Step &step = call.steps.back();
        if (step.next == step.block->statements.size()) {
            if (repeats(step, frame)) step.next = 0;
            else call.steps.pop_back();
            return true;
        }
        const Stat &statement = *step.block->statements[step.next++];
        frame.line = statement.line;
        switch (statement.kind) {
        case StatKind::Call: return perform(*statement.expression, frame);
        case StatKind::Do: call.steps.push_back({&statement.blocks[0], 0}); break;
        case StatKind::If: {
            std::size_t chosen = 0;
            while (chosen < statement.conditions.size() && !truthy(state.evaluate(*statement.conditions[chosen], frame))) ++chosen;
            if (chosen < statement.blocks.size()) call.steps.push_back({&statement.blocks[chosen], 0});
            break;
        }
        case StatKind::While:
        case StatKind::Repeat:
        case StatKind::NumericFor:
        case StatKind::GenericFor: call.steps.push_back(begin(statement, frame)); break;
        case StatKind::Break:
            while (!call.steps.empty() && call.steps.back().loop == nullptr) call.steps.pop_back();
            if (call.steps.empty()) state.error("break outside a loop");
            call.steps.pop_back();
            break;
        case StatKind::Goto: jump(call, statement.label); break;
        case StatKind::Return:
            state.execute(statement, frame);
            leave();
            break;
        default: state.execute(statement, frame);
        }
        return true;
    }

    bool perform(const Expr &expression, Frame &frame) {
        auto called = state.prepare(expression, frame);
        const auto reference = std::get_if<FunctionReference>(&called.function);
        if (reference != nullptr && !state.functions[reference->index].native) {
            enter(called.function, std::move(called.arguments));
            return true;
        }
        state.pausable = reference != nullptr;
        state.call(called.function, std::move(called.arguments));
        state.pausable = false;
        return !std::exchange(state.paused, false);
    }

    void fail(std::string reason) {
        error = std::move(reason);
        calls.clear();
    }
};

Routine::Routine(Runtime &runtime, const Value &function, std::span<const Value> arguments) : run_(std::make_unique<Run>(*runtime.state_)) {
    const auto reference = std::get_if<FunctionReference>(&function);
    if (reference == nullptr || reference->index >= run_->state.functions.size() || run_->state.functions[reference->index].native) {
        run_->error = "only a function of a script can run as a routine";
        return;
    }
    run_->enter(function, {arguments.begin(), arguments.end()});
    run_->state.frames.pop_back();
}

Routine::~Routine() = default;
Routine::Routine(Routine &&) noexcept = default;
Routine &Routine::operator=(Routine &&) noexcept = default;

const std::string &Routine::error() const { return run_->error; }

Routine::Progress Routine::resume(std::size_t &steps) {
    if (!run_->alive) return Progress::Failed;
    auto &state = run_->state;
    struct Guard {
        Runtime::State &state;
        std::size_t frames;
        int depth;
        bool pausable;
        bool paused;
        std::size_t *steps;
        ~Guard() {
            state.frames.resize(frames);
            state.depth = depth;
            state.pausable = pausable;
            state.paused = paused;
            state.steps = steps;
        }
    } guard{state, state.frames.size(), state.depth, std::exchange(state.pausable, false), std::exchange(state.paused, false), std::exchange(state.steps, &steps)};
    for (const auto &call : run_->calls) state.frames.push_back(&call->frame);
    try {
        while (!run_->calls.empty()) {
            if (!run_->advance()) return Progress::Paused;
        }
    } catch (const LuaError &failure) {
        run_->fail(std::holds_alternative<std::string>(failure.value) ? std::get<std::string>(failure.value) : "error object is not a string");
    } catch (const std::exception &failure) {
        run_->fail(failure.what());
    } catch (const Halted &) {
        run_->fail("halted");
    }
    return run_->error.empty() ? Progress::Finished : Progress::Failed;
}

bool Runtime::execute(std::string_view source, std::string &error) { return execute(source, "chunk", error); }

bool Runtime::execute(std::string_view source, std::string_view chunkName, std::string &error) {
    error.clear();
    std::shared_ptr<Proto> proto;
    try {
        Parser parser(source, std::string(chunkName));
        proto = parser.chunk();
    } catch (const LuaError &failure) {
        error = state_->toStringValue(failure.value);
        return false;
    }
    Function function;
    function.proto = proto;
    function.name = "main chunk";
    const auto reference = state_->makeFunction(std::move(function));
    std::vector<Value> results;
    return call(Value(reference), {}, results, error);
}

bool Runtime::call(const Value &function, std::span<const Value> arguments, std::vector<Value> &results, std::string &error) {
    error.clear();
    state_->trace.clear();
    const auto frames = state_->frames.size();
    const auto depth = state_->depth;
    try {
        results = state_->call(function, std::vector<Value>(arguments.begin(), arguments.end()));
        return true;
    } catch (const LuaError &failure) {
        state_->frames.resize(frames);
        state_->depth = depth;
        try {
            error = state_->toStringValue(failure.value);
        } catch (const LuaError &) {
            error = "error object is not a string";
        }
    } catch (const std::exception &failure) {
        state_->frames.resize(frames);
        state_->depth = depth;
        error = failure.what();
    } catch (const Halted &) {
        state_->frames.resize(frames);
        state_->depth = depth;
        error = "halted";
    }
    return false;
}

void Runtime::setLoader(Loader loader) {
    state_->loader = std::move(loader);
    if (state_->modules) return;
    state_->modules = state_->makeTable().index;
    setGlobal("require", state_->native("require", [state = state_.get()](Runtime &, Args args) -> Results {
        return {state->require(checkString(args, 0, "require"))};
    }));
}

void Runtime::collectGarbage() {
    state_->lastingTables = state_->tables.size();
    state_->lastingFunctions = state_->functions.size();
    state_->made = 0;
    state_->cells = 0;
    state_->collectAt = kCollectAfter;
}

void Runtime::keep(Value value) { state_->kept.push_back(std::move(value)); }

std::size_t Runtime::objects() const {
    return state_->tables.size() - state_->freeTables.size() + state_->functions.size() - state_->freeFunctions.size();
}

void Runtime::halt() { state_->halted = true; }

void Runtime::quit() {
    halt();
    throw Halted{};
}

std::vector<Runtime::Place> Runtime::places() const { return state_->places(); }

const std::vector<Runtime::Place> &Runtime::trace() const { return state_->trace; }

Value Runtime::global(std::string_view name) const {
    return state_->tables[state_->globals].get(Value(std::string(name)));
}

void Runtime::setGlobal(std::string_view name, Value value) {
    state_->cells += state_->tables[state_->globals].set(Value(std::string(name)), std::move(value));
}

namespace {
Value fromKey(const Key &key) {
    return std::visit([](const auto &value) -> Value { return value; }, key);
}
}

Value Runtime::field(const Value &table, const Key &key) const {
    const auto reference = std::get_if<TableReference>(&table);
    if (reference == nullptr || reference->index >= state_->tables.size()) return {};
    return state_->tables[reference->index].get(fromKey(key));
}

void Runtime::setField(const Value &table, const Key &key, Value value) {
    const auto reference = std::get_if<TableReference>(&table);
    if (reference == nullptr || reference->index >= state_->tables.size()) return;
    state_->cells += state_->tables[reference->index].set(fromKey(key), std::move(value));
}

std::vector<std::pair<Key, Value>> Runtime::entries(const Value &table) const {
    std::vector<std::pair<Key, Value>> result;
    const auto reference = std::get_if<TableReference>(&table);
    if (reference == nullptr || reference->index >= state_->tables.size()) return result;
    const auto &entry = state_->tables[reference->index];
    for (std::size_t i = 0; i < entry.array.size(); ++i) {
        if (!isNil(entry.array[i])) result.emplace_back(static_cast<double>(i + 1), entry.array[i]);
    }
    for (const auto &[key, value] : entry.nodes) {
        if (isNil(value)) continue;
        if (const auto flag = std::get_if<bool>(&key)) result.emplace_back(*flag, value);
        else if (const auto number = std::get_if<double>(&key)) result.emplace_back(*number, value);
        else if (const auto text = std::get_if<std::string>(&key)) result.emplace_back(*text, value);
    }
    return result;
}

Value Runtime::newTable() { return state_->makeTable(); }

Value Runtime::function(Native native) { return state_->native("native", std::move(native)); }

std::string Runtime::toString(const Value &value) const {
    try {
        return state_->toStringValue(value);
    } catch (const LuaError &) {
        return "?";
    }
}

void Runtime::setPrint(std::function<void(std::string_view)> print) { state_->print = std::move(print); }

}
