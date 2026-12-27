// Decompiler: the tree of the JavaScript to write, and its printer.

#include "decompiler/ast.h"
#include "decompiler/expression.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <unordered_map>
#include <vector>

namespace hbc::js {

namespace {

constexpr uint32_t ALL_TYPES = (1u << 9) - 1;

int typesIn(uint32_t mask) {
    int count = 0;
    for (uint32_t i = 0; i < 9; i++) count += (mask >> i) & 1u;
    return count;
}

// How tightly an expression holds together, as in the grammar of the language: one
// that is looser than its place asks for goes in parentheses.
enum Precedence : int {
    ANY = 0, ASSIGNMENT, OR, AND, BIT_OR, BIT_XOR, BIT_AND, EQUALITY, RELATIONAL, SHIFT,
    ADDITIVE, MULTIPLICATIVE, POWER, UNARY, POSTFIX, CALL, MEMBER, PRIMARY,
};

int binaryPrecedence(const std::string& op) {
    static const std::unordered_map<std::string, int> TABLE = {
        {"||", OR}, {"&&", AND}, {"|", BIT_OR}, {"^", BIT_XOR}, {"&", BIT_AND},
        {"==", EQUALITY}, {"!=", EQUALITY}, {"===", EQUALITY}, {"!==", EQUALITY},
        {"<", RELATIONAL}, {"<=", RELATIONAL}, {">", RELATIONAL}, {">=", RELATIONAL},
        {"instanceof", RELATIONAL}, {"in", RELATIONAL},
        {"<<", SHIFT}, {">>", SHIFT}, {">>>", SHIFT}, {"+", ADDITIVE}, {"-", ADDITIVE},
        {"*", MULTIPLICATIVE}, {"/", MULTIPLICATIVE}, {"%", MULTIPLICATIVE}, {"**", POWER},
    };
    const auto it = TABLE.find(op);
    return it == TABLE.end() ? ANY : it->second;
}

int precedence(const Node& n) {
    switch (n.kind) {
        case Kind::Literal:     return n.text[0] == '-' ? UNARY : PRIMARY;
        case Kind::Member:
        case Kind::Index:
            // `new a.b()` constructs a.b, but `new a().b()` constructs a.
            return precedence(*n.kids[0]) == CALL ? CALL : MEMBER;
        case Kind::Call:        return CALL;
        case Kind::New:         return MEMBER;
        case Kind::Postfix:     return POSTFIX;
        case Kind::Unary:       return UNARY;
        case Kind::Binary:      return binaryPrecedence(n.text);
        case Kind::TypeIs: {
            const int types = typesIn(n.number & ALL_TYPES);
            return types == 0 || types == 9 ? PRIMARY : types > 4 ? UNARY : types > 1 ? OR : AND;
        }
        case Kind::Conditional:
        case Kind::Assign:
        case Kind::Yield:
        case Kind::Code:
        case Kind::Function:
        case Kind::Class:       return ASSIGNMENT;
        case Kind::Spread:
        case Kind::Sequence:
        case Kind::Raw:         return ANY;
        default:                return PRIMARY;
    }
}

class Printer {
public:
    explicit Printer(std::string& out, int level = 0) : out_(out), level_(level) {}

    void print(const Node& n) {
        switch (n.kind) {
            case Kind::Reg: case Kind::Name: case Kind::Literal: case Kind::Captured: case Kind::Code:
                out_ += n.text;
                break;
            case Kind::Function:
                out_.append(n.text).append("\n");
                lines(n.kids[0]->kids, level_ + 1);
                indent(level_);
                out_ += '}';
                break;
            case Kind::Class:
                out_ += n.text;
                if (n.kids.size() > 1) { out_ += " extends "; print(*n.kids[1], CALL); }
                out_ += " {\n";
                indent(++level_);
                print(*n.kids[0]);
                out_ += '\n';
                indent(--level_);
                out_ += '}';
                break;
            case Kind::Member:
                object(*n.kids[0]);
                propertyAccess(n.text);
                break;
            case Kind::Index:
                object(*n.kids[0]);
                out_ += '[';
                print(*n.kids[1]);
                out_ += ']';
                break;
            case Kind::Call:
                print(*n.kids[0], CALL);
                arguments(n);
                break;
            case Kind::New:
                out_ += "new ";
                print(*n.kids[0], MEMBER);
                arguments(n);
                break;
            case Kind::Unary: {
                out_ += n.text;
                const size_t at = out_.size();
                print(*n.kids[0], UNARY);
                // `- -x`, or it would read as `--x`.
                if (at < out_.size() && out_[at] == n.text.back() && (n.text == "-" || n.text == "+")) out_.insert(at, " ");
                break;
            }
            case Kind::Postfix:
                print(*n.kids[0], POSTFIX);
                out_ += n.text;
                break;
            case Kind::Binary: {
                const int p = binaryPrecedence(n.text);
                // `**` groups to the right, and takes no unary operator on its left.
                print(*n.kids[0], p == POWER ? POSTFIX : p);
                out_.append(" ").append(n.text).append(" ");
                print(*n.kids[1], p == POWER ? p : p + 1);
                break;
            }
            case Kind::TypeIs: {
                std::string value;
                Printer(value, level_).print(*n.kids[0], UNARY);
                out_ += typeIsText(value, n.number);
                break;
            }
            case Kind::Conditional:
                print(*n.kids[0], OR);
                out_ += " ? ";
                print(*n.kids[1], ASSIGNMENT);
                out_ += " : ";
                print(*n.kids[2], ASSIGNMENT);
                break;
            case Kind::Assign:
                print(*n.kids[0]);
                out_ += " = ";
                print(*n.kids[1]);
                break;
            case Kind::Array:
            case Kind::Object: {
                const bool isArray = n.kind == Kind::Array;
                out_ += isArray ? '[' : '{';
                if (n.number == ON_LINES) onLines(n);
                else commas(n, 0);
                out_ += isArray ? ']' : '}';
                break;
            }
            case Kind::Property:
                out_ += n.text;
                print(*n.kids[0]);
                out_ += n.text.empty() ? ": " : "]: ";
                print(*n.kids[1], ASSIGNMENT);
                break;
            case Kind::Method: print(*n.kids[0]); print(*n.kids[1]); break;
            case Kind::Sequence: commas(n, 0); break;
            case Kind::Spread:
                out_ += "...";
                print(*n.kids[0], ASSIGNMENT);
                break;
            case Kind::Yield: out_ += n.text; print(*n.kids[0], ASSIGNMENT); break;
            case Kind::Paren: out_ += '('; print(*n.kids[0]); out_ += ')'; break;
            case Kind::Raw:
                for (size_t i = 0; i < n.text.size(); i++) {
                    if (n.text[i] != '%' || i + 1 == n.text.size()) { out_ += n.text[i]; continue; }
                    const char which = n.text[++i];
                    if (which >= 'a') print(*n.kids.at(static_cast<size_t>(which - 'a')));
                    else print(*n.kids.at(static_cast<size_t>(which - '1')), CALL);
                }
                break;
            case Kind::Expression: print(*n.kids[0]); out_ += ';'; break;
            case Kind::Return:
                out_ += "return";
                if (!n.kids.empty()) { out_ += ' '; print(*n.kids[0]); }
                out_ += ';';
                break;
            case Kind::Throw:  out_ += "throw ";  print(*n.kids[0]); out_ += ';'; break;
            case Kind::If:
                out_ += "if (";
                print(*n.kids[0]);
                out_ += ") ";
                print(*n.kids[1]);
                if (n.kids.size() > 2) { out_ += " else "; print(*n.kids[2]); }
                break;
            case Kind::Var:     out_.append("var ").append(n.text).append(";"); break;
            case Kind::Let:     out_.append("let ").append(n.text).append(";"); break;
            case Kind::Declaration: declaration(n); out_ += ';'; break;
            case Kind::NewScope: break;
            case Kind::Comment: out_.append("/* ").append(n.text).append(" */"); break;
            case Kind::Break:
            case Kind::Continue:
                out_ += n.kind == Kind::Break ? "break" : "continue";
                if (!n.text.empty()) out_.append(" ").append(n.text);
                out_ += ';';
                break;
            case Kind::Line:
                for (size_t i = 0; i < n.kids.size(); i++) {
                    if (i) out_ += ' ';
                    print(*n.kids[i]);
                }
                out_ += n.text;
                break;
            default: statement(n, level_); break;
        }
    }

    void lines(const Lines& all, int level) {
        const int outside = level_;
        level_ = level;
        for (const auto& n : all) statement(*n, level);
        level_ = outside;
    }

private:
    // A statement on lines of its own.
    void statement(const Node& n, int level) {
        indent(level);
        if (n.kind == Kind::Labeled) {
            out_.append(n.text).append(": ");
            compound(*n.kids[0], level);
        } else {
            compound(n, level);
        }
    }

    // The rest of a statement, after the indentation and the label.
    void compound(const Node& n, int level) {
        switch (n.kind) {
            case Kind::Note: out_.append("// ").append(n.text); break;
            case Kind::Line: print(n); break;
            case Kind::Block: body(n, level); break;
            case Kind::If:
                out_ += "if (";
                print(*n.kids[0]);
                out_ += ") ";
                body(*n.kids[1], level, n.text);
                if (n.kids.size() > 2) {
                    out_ += " else ";
                    if (n.kids[2]->kind == Kind::If) { compound(*n.kids[2], level); return; }
                    body(*n.kids[2], level);
                }
                break;
            case Kind::While:
                out_ += "while (";
                print(*n.kids[0]);
                out_ += ") ";
                body(*n.kids[1], level);
                break;
            case Kind::DoWhile:
                out_ += "do ";
                body(*n.kids[0], level);
                out_ += " while (";
                print(*n.kids[1]);
                out_ += ");";
                break;
            case Kind::For:
                out_ += "for (";
                n.kids[0]->kind == Kind::Declaration ? declaration(*n.kids[0]) : print(*n.kids[0]);
                out_.append(" ").append(n.text).append(" ");
                print(*n.kids[1], ASSIGNMENT);
                out_ += ") ";
                body(*n.kids[2], level);
                break;
            case Kind::Try:
                out_ += "try ";
                body(*n.kids[0], level);
                out_.append(" catch (").append(n.text).append(") ");
                body(*n.kids[1], level);
                break;
            case Kind::Switch:
                out_ += "switch (";
                print(*n.kids[0]);
                out_ += ") {\n";
                for (size_t i = 1; i < n.kids.size(); i++) oneCase(*n.kids[i], level + 1);
                indent(level);
                out_ += '}';
                break;
            default: print(n); break;
        }
        out_ += '\n';
    }

    void declaration(const Node& n) {
        out_ += n.text;
        for (const auto& k : n.kids) {
            out_ += k == n.kids.front() ? " " : ", ";
            print(*k);
        }
    }

    void body(const Node& block, int level, const std::string& comment = {}) {
        out_.append("{").append(comment).append("\n");
        lines(block.kids, level + 1);
        indent(level);
        out_ += '}';
    }

    void oneCase(const Node& n, int level) {
        for (size_t i = 0; i + 1 < n.kids.size(); i++) {
            indent(level);
            out_ += "case ";
            print(*n.kids[i]);
            out_ += ":\n";
        }
        if (!n.text.empty()) { indent(level); out_.append(n.text).append(":\n"); }
        lines(n.kids.back()->kids, level + 1);
    }

    void indent(int level) { out_.append(static_cast<size_t>(level) * 2, ' '); }

    void print(const Node& n, int atLeast) {
        // At the start of a statement, the `{` of an object would open a block.
        const bool parens = precedence(n) < atLeast || (n.kind == Kind::Object && atLeast >= CALL);
        if (parens) out_ += '(';
        print(n);
        if (parens) out_ += ')';
    }

    // Before `.x` or `[x]`. Digits would take the dot as their own.
    void object(const Node& n) {
        const bool digits = n.kind == Kind::Literal && isAsciiDigit(n.text[0]);
        if (digits) out_ += '(';
        print(n, CALL);
        if (digits) out_ += ')';
    }

    void propertyAccess(const std::string& name) {
        if (isIdentifierName(name)) out_.append(".").append(name);
        else out_.append("[").append(jsStringLiteral(name)).append("]");
    }

    void arguments(const Node& n) { out_ += '('; commas(n, 1); out_ += ')'; }

    void commas(const Node& n, size_t from) {
        for (size_t i = from; i < n.kids.size(); i++) {
            if (i > from) out_ += ", ";
            print(*n.kids[i], n.kids[i]->kind == Kind::Spread ? ANY : ASSIGNMENT);
        }
    }

    void onLines(const Node& n) {
        level_++;
        for (const auto& k : n.kids) {
            out_ += '\n';
            indent(level_);
            print(*k, k->kind == Kind::Spread ? ANY : ASSIGNMENT);
            out_ += ',';
        }
        out_.back() = '\n';
        indent(--level_);
    }

    std::string& out_;
    int level_;  // indentation of the statement being printed
};

} // namespace

std::string typeIsText(const std::string& value, uint32_t mask) {
    static const char* const NAMES[] = {"undefined", "object", "string", "symbol", "boolean",
                                        "number", "bigint", "function"};
    constexpr uint32_t OBJECT = 1u << 1, NULL_BIT = 1u << 8;
    mask &= ALL_TYPES;
    if (mask == ALL_TYPES) return "true";
    auto any = [&](uint32_t bits) {
        std::vector<std::string> tests;
        for (uint32_t i = 0; i < 8; i++) {
            if (!(bits & (1u << i))) continue;
            std::string t = "typeof " + value + " === \"" + NAMES[i] + "\"";
            // "object" means non-null here, unless null is accepted as well.
            if ((1u << i) == OBJECT && !(bits & NULL_BIT)) t = "(" + t + " && " + value + " !== null)";
            tests.push_back(t);
        }
        if ((bits & NULL_BIT) && !(bits & OBJECT)) tests.push_back(value + " === null");
        std::string out;
        for (const auto& t : tests) out += (out.empty() ? "" : " || ") + t;
        return out.empty() ? std::string("false") : out;
    };
    return typesIn(mask) <= 4 ? any(mask) : "!(" + any(ALL_TYPES & ~mask) + ")";
}

NodePtr clone(const Node& n) {
    std::vector<NodePtr> kids;
    kids.reserve(n.kids.size());
    for (const auto& k : n.kids) kids.push_back(clone(*k));
    return node(n.kind, n.text, std::move(kids), n.number);
}

NodePtr negate(NodePtr c) {
    if (c->kind == Kind::Unary && c->text == "!" && c->kids[0]->kind == Kind::Paren)
        return std::move(c->kids[0]->kids[0]);
    // Written as `!(...)` when the types left out are fewer.
    if (c->kind == Kind::TypeIs)
        if (const int types = typesIn(c->number & ALL_TYPES); types > 4 && types < 9) {
            c->number = ALL_TYPES & ~c->number;
            return c;
        }
    return unary("!", paren(std::move(c)));
}

bool leaves(const Lines& lines) { return !lines.empty() && endsFlow(*lines.back()); }

bool endsFlow(const Node& line) {
    if (line.kind != Kind::Line || line.kids.empty()) return false;
    switch (line.kids.back()->kind) {
        case Kind::Return: case Kind::Throw: case Kind::Break: case Kind::Continue: return true;
        default: return false;
    }
}

bool fallsThrough(const Lines& lines) {
    for (size_t i = lines.size(); i-- > 0;) {
        const Node& n = *lines[i];
        if (n.kind == Kind::Note) continue;
        if (n.kind == Kind::If && n.kids.size() > 2) return fallsThrough(n.kids[1]->kids) || fallsThrough(n.kids[2]->kids);
        return !endsFlow(n);
    }
    return true;
}

bool continues(const Node& n, const std::string& label, bool inOtherLoop) {
    if (n.kind == Kind::Function) return false;
    if (n.kind == Kind::Continue) return n.text.empty() ? !inOtherLoop : n.text == label;
    const bool isLoop = n.kind == Kind::While || n.kind == Kind::DoWhile || n.kind == Kind::For;
    return std::any_of(n.kids.begin(), n.kids.end(),
                       [&](const NodePtr& k) { return continues(*k, label, inOtherLoop || isLoop); });
}

std::string print(const Node& n) {
    std::string out;
    Printer(out).print(n);
    return out;
}

bool mentions(const Node& n, const std::string& word) {
    auto inName = [&](size_t i) {
        return i < n.text.size() && (isAsciiLetter(n.text[i]) || isAsciiDigit(n.text[i]) || n.text[i] == '_' || n.text[i] == '$');
    };
    for (size_t i = n.text.find(word); i != std::string::npos; i = n.text.find(word, i + 1))
        if (!(i > 0 && inName(i - 1)) && !inName(i + word.size())) return true;
    return std::any_of(n.kids.begin(), n.kids.end(), [&](const NodePtr& k) { return mentions(*k, word); });
}

std::string printLines(const Lines& lines, int level) {
    std::string out;
    Printer(out).lines(lines, level);
    return out;
}

} // namespace hbc::js
