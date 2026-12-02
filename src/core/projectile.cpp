// SPDX-License-Identifier: EUPL-1.2
#include "projectile.h"
#include "glob.h"
#include "libs.h"
#include "schema.h"

#include <QRegularExpression>
#include <QSet>
#include <QStringDecoder>
#include <QUrl>

namespace tb::projectile {

QString Issue::text() const
{
    return QStringLiteral("%1:%2:%3: %4").arg(QLatin1String(kScriptFile)).arg(pos.line).arg(pos.col).arg(message);
}

namespace {

enum class Tok {
    End, Name, Str, Int, Dec, LParen, RParen, LBrace, RBrace, LBracket, RBracket, Comma, Semi, Assign,
    Append, Dot, Not, Minus, Eq, Ne, Same, NotSame, AndAnd, OrOr, Elvis
};

struct Token {
    Tok kind = Tok::End;
    Pos pos;
    QByteArray text;
};

struct SyntaxError {
    Issue issue;
};

[[noreturn]] void syntaxError(Pos pos, const QString &message)
{
    throw SyntaxError{{pos, message}};
}

bool validUtf8(const QByteArray &b)
{
    QStringDecoder d(QStringDecoder::Utf8, QStringDecoder::Flag::Stateless);
    const QString s = d(b);
    return !d.hasError();
}

// What cannot stand in a source file: anything a viewer would show as
// something other than what it is (escape sequences, carriage returns
// inside a line, reordering of the text).
int hiddenChar(const QByteArray &src, Pos *pos)
{
    int line = 1, col = 1;
    const QString s = QString::fromUtf8(src);
    for (int i = 0; i < s.size(); ++i) {
        const char16_t c = s.at(i).unicode();
        const bool crlf = c == u'\r' && i + 1 < s.size() && s.at(i + 1) == QLatin1Char('\n');
        if (c == u'\n') {
            ++line;
            col = 0;
        } else if (((c < 0x20 || (c >= 0x7f && c < 0xa0)) && c != u'\t' && !crlf)
                   || (c >= 0x202a && c <= 0x202e) || (c >= 0x2066 && c <= 0x2069) || c == 0x200e || c == 0x200f
                   || c == 0x061c) {
            *pos = {line, col};
            return c;
        }
        if (!s.at(i).isLowSurrogate())
            ++col;
    }
    return -1;
}

class Lexer {
public:
    explicit Lexer(const QByteArray &src) : m_s(src) {}

    Token next()
    {
        skip();
        Token t;
        t.pos = here();
        if (m_i >= m_s.size())
            return t;
        const char c = m_s.at(m_i);
        if (isNameStart(c)) {
            const int b = m_i;
            while (m_i < m_s.size() && isNameChar(m_s.at(m_i)))
                advance();
            t.kind = Tok::Name;
            t.text = m_s.mid(b, m_i - b);
            return t;
        }
        if (c >= '0' && c <= '9') {
            const int b = m_i;
            while (m_i < m_s.size() && m_s.at(m_i) >= '0' && m_s.at(m_i) <= '9')
                advance();
            t.kind = Tok::Int;
            if (m_i < m_s.size() && m_s.at(m_i) == '.' && peek() >= '0' && peek() <= '9') {
                advance();
                while (m_i < m_s.size() && m_s.at(m_i) >= '0' && m_s.at(m_i) <= '9')
                    advance();
                t.kind = Tok::Dec;
            }
            t.text = m_s.mid(b, m_i - b);
            return t;
        }
        if (c == '"') {
            t.kind = Tok::Str;
            t.text = string();
            return t;
        }
        if (c == '\'' && m_bracket > 0) {
            t.kind = Tok::Str;
            t.text = key();
            return t;
        }
        const auto two = [&](char a, char b) { return c == a && peek() == b; };
        const auto take = [&](Tok k, int n) {
            for (int i = 0; i < n; ++i)
                advance();
            t.kind = k;
            return t;
        };
        if (c == '=' && peek() == '=')
            return peek(2) == '=' ? take(Tok::Same, 3) : take(Tok::Eq, 2);
        if (c == '!' && peek() == '=')
            return peek(2) == '=' ? take(Tok::NotSame, 3) : take(Tok::Ne, 2);
        if (two('.', '='))
            return take(Tok::Append, 2);
        if (two('&', '&'))
            return take(Tok::AndAnd, 2);
        if (two('|', '|'))
            return take(Tok::OrOr, 2);
        if (two('?', ':'))
            return take(Tok::Elvis, 2);
        switch (c) {
        case '(': return take(Tok::LParen, 1);
        case ')': return take(Tok::RParen, 1);
        case '{': return take(Tok::LBrace, 1);
        case '}': return take(Tok::RBrace, 1);
        case '[':
            ++m_bracket;
            return take(Tok::LBracket, 1);
        case ']':
            --m_bracket;
            return take(Tok::RBracket, 1);
        case '-': return take(Tok::Minus, 1);
        case ',': return take(Tok::Comma, 1);
        case ';': return take(Tok::Semi, 1);
        case '=': return take(Tok::Assign, 1);
        case '.': return take(Tok::Dot, 1);
        case '!': return take(Tok::Not, 1);
        case '\'': syntaxError(t.pos, QStringLiteral("strings use double quotes"));
        case '$': syntaxError(t.pos, QStringLiteral("variable names have no $"));
        case '/':
            if (peek() == '/' || peek() == '*')
                syntaxError(t.pos, QStringLiteral("comments start with #"));
            break;
        case '?': syntaxError(t.pos, QStringLiteral("there is no ternary, only ?:"));
        case '&': syntaxError(t.pos, QStringLiteral("unexpected '&'; did you mean &&?"));
        case '|': syntaxError(t.pos, QStringLiteral("unexpected '|'; did you mean ||?"));
        default: break;
        }
        const int n = (uchar(c) & 0xE0) == 0xC0 ? 2 : (uchar(c) & 0xF0) == 0xE0 ? 3 : (uchar(c) & 0xF8) == 0xF0 ? 4 : 1;
        syntaxError(t.pos, QStringLiteral("unexpected '%1'").arg(cleanText(m_s.mid(m_i, n))));
    }

private:
    const QByteArray &m_s;
    int m_i = 0, m_line = 1, m_col = 1;
    int m_bracket = 0;       // inside [ ], where a key may be 'quoted'

    static bool isNameStart(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
    static bool isNameChar(char c) { return isNameStart(c) || (c >= '0' && c <= '9'); }
    Pos here() const { return {m_line, m_col}; }
    char peek(int n = 1) const { return m_i + n < m_s.size() ? m_s.at(m_i + n) : '\0'; }

    void advance()
    {
        const char c = m_s.at(m_i++);
        if (c == '\n') {
            ++m_line;
            m_col = 1;
        } else if ((uchar(c) & 0xC0) != 0x80) {
            ++m_col;  // a character, not a byte of one
        }
    }

    void skip()
    {
        while (m_i < m_s.size()) {
            const char c = m_s.at(m_i);
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                advance();
            } else if (c == '#') {
                while (m_i < m_s.size() && m_s.at(m_i) != '\n')
                    advance();
            } else {
                return;
            }
        }
    }

    // 'developer': a key has nothing to escape.
    QByteArray key()
    {
        const Pos start = here();
        advance();
        const int b = m_i;
        while (m_i < m_s.size() && m_s.at(m_i) != '\'' && m_s.at(m_i) != '\n' && m_s.at(m_i) != '\r')
            advance();
        if (m_i >= m_s.size() || m_s.at(m_i) != '\'')
            syntaxError(start, QStringLiteral("key not closed on its line"));
        const QByteArray out = m_s.mid(b, m_i - b);
        advance();
        return out;
    }

    QByteArray string()
    {
        const Pos start = here();
        QByteArray out;
        advance();
        for (;;) {
            if (m_i >= m_s.size() || m_s.at(m_i) == '\n' || m_s.at(m_i) == '\r')
                syntaxError(start, QStringLiteral("string not closed on its line"));
            const char c = m_s.at(m_i);
            if (c == '"') {
                advance();
                return out;
            }
            if (c != '\\') {
                out += c;
                advance();
                continue;
            }
            const Pos at = here();
            advance();
            const char e = m_i < m_s.size() ? m_s.at(m_i) : '\0';
            switch (e) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'x': {
                const int hi = isHex(peek(1)) ? hexValue(peek(1)) : -1;
                const int lo = isHex(peek(2)) ? hexValue(peek(2)) : -1;
                if (hi < 0 || lo < 0)
                    syntaxError(at, QStringLiteral("\\x takes two hex digits"));
                out += char(hi * 16 + lo);
                advance();
                advance();
                break;
            }
            default:
                syntaxError(at, QStringLiteral("unknown escape; a backslash is written \\\\"));
            }
            advance();
        }
    }

    static bool isHex(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
    static int hexValue(char c)
    {
        if (c >= '0' && c <= '9')
            return c - '0';
        return (c | 0x20) - 'a' + 10;
    }
};

bool isReserved(const QByteArray &n)
{
    return n == "if" || n == "else" || n == "true" || n == "false" || n == "CI" || n == kBundleVar ||
           n.startsWith(QByteArray(kBundleVar) + '_');
}

// The built-ins that take CI as an extra last argument: their paths are then
// matched to what is on disk whatever the case.
bool takesCi(const QByteArray &n)
{
    return n == "fexs" || n == "fcpy" || n == "fmov" || n == "fput" || n == "frem" || n == "frdr" || n == "flib" || n == "verify" ||
           n == "unpack" || n == "pack" || n == "strip_data_track" || n == "fpch";
}

struct Builtin {
    const char *name;
    int minArgs, maxArgs;    // maxArgs < 0: no limit
};

constexpr Builtin kBuiltins[] = {
    {"fget", 2, 2}, {"fask", 1, 1}, {"dask", 1, 1}, {"fint", 1, 1}, {"fbnd", 1, 2}, {"fcpy", 2, 2}, {"fmov", 2, 2}, {"fput", 2, 2},
    {"frem", 1, 1}, {"frdr", 1, 1}, {"fexs", 1, 1}, {"flib", 2, 2}, {"fdsc", 2, 2}, {"fflp", 2, 2}, {"verify", 2, -1}, {"unpack", 2, 3}, {"pack", 2, 3}, {"strip_data_track", 2, 4}, {"fpch", 2, 3}, {"ask", 1, 1}, {"echo", 1, 1},
    {"stop", 1, 1}, {"build_config", 0, 0},
};

const Builtin *findBuiltin(const QByteArray &n)
{
    for (const Builtin &b : kBuiltins)
        if (n == b.name)
            return &b;
    return nullptr;
}

bool isHeaderWord(const QByteArray &n)
{
    return n == "projectile" || n == "workdir" || n == "bundle";
}

class Parser {
public:
    explicit Parser(const QByteArray &src) : m_lex(src) { shift(); }

    void file(Script *s)
    {
        header(s);
        while (m_t.kind != Tok::End) {
            if (m_t.kind == Tok::RBrace)
                syntaxError(m_t.pos, QStringLiteral("'}' with no block to close"));
            statement(0, s->body);
        }
    }

private:
    Lexer m_lex;
    Token m_t;
    int m_depth = 0;

    void shift() { m_t = m_lex.next(); }
    bool at(Tok k) const { return m_t.kind == k; }
    bool atWord(const char *w) const { return m_t.kind == Tok::Name && m_t.text == w; }

    void expect(Tok k, const char *what)
    {
        if (!at(k))
            syntaxError(m_t.pos, QStringLiteral("expected %1").arg(QLatin1String(what)));
        shift();
    }

    QByteArray stringLiteral(const char *what)
    {
        if (!at(Tok::Str))
            syntaxError(m_t.pos, QStringLiteral("%1 must be a plain string").arg(QLatin1String(what)));
        const QByteArray s = m_t.text;
        shift();
        return s;
    }

    void header(Script *s)
    {
        if (!atWord("projectile"))
            syntaxError(m_t.pos, QStringLiteral("a script starts with projectile(%1, \"name\", \"version\");").arg(kLanguage));
        shift();
        expect(Tok::LParen, "'('");
        if (!at(Tok::Int))
            syntaxError(m_t.pos, QStringLiteral("the language version is a number"));
        bool ok = false;
        const Pos langPos = m_t.pos;
        const int language = m_t.text.size() < 8 ? m_t.text.toInt(&ok) : 0;
        if (!ok || language < 1)
            syntaxError(langPos, QStringLiteral("bad language version %1").arg(QString::fromLatin1(m_t.text)));
        if (language > kLanguage)
            syntaxError(langPos, QStringLiteral("this script needs language %1, and this trebucket understands up to %2")
                                     .arg(language)
                                     .arg(kLanguage));
        s->language = language;
        shift();
        expect(Tok::Comma, "','");
        const Pos namePos = m_t.pos;
        s->name = stringLiteral("the name");
        expect(Tok::Comma, "','");
        const Pos versionPos = m_t.pos;
        s->version = stringLiteral("the version");
        expect(Tok::RParen, "')'");
        expect(Tok::Semi, "';'");
        for (const auto &[v, p, what] : {std::tuple{s->name, namePos, "name"}, std::tuple{s->version, versionPos, "version"}})
            if (v.isEmpty() || !validUtf8(v) || cleanText(v) != QString::fromUtf8(v))
                syntaxError(p, QStringLiteral("the %1 must be plain, non-empty text").arg(QLatin1String(what)));

        // Then workdir() and the bundle() pins, in any order. Without
        // workdir() the run happens in a scratch folder that goes when it
        // ends: a script that only installs libraries.
        bool workdir = false;
        while (atWord("workdir") || atWord("bundle")) {
            const bool isWorkdir = atWord("workdir");
            const Pos wordPos = m_t.pos;
            shift();
            expect(Tok::LParen, "'('");
            const Pos argPos = m_t.pos;
            if (isWorkdir) {
                if (workdir)
                    syntaxError(wordPos, QStringLiteral("workdir() comes once"));
                workdir = true;
                s->workdir = stringLiteral("the working folder");
                if (const QString why = workdirError(s->workdir); !why.isEmpty())
                    syntaxError(argPos, why);
            } else {
                // bundle("sha256:...") or bundle("name", "sha256:...").
                QString pin = QString::fromUtf8(stringLiteral("the bundle's hash"));
                QString bundleName;
                Pos pinPos = argPos;
                if (at(Tok::Comma)) {
                    shift();
                    bundleName = pin;
                    static const QRegularExpression nameRe(QStringLiteral("^[a-z0-9]{1,32}$"));
                    if (!nameRe.match(bundleName).hasMatch())
                        syntaxError(argPos, QStringLiteral("a bundle's name is 1 to 32 lowercase letters and digits"));
                    pinPos = m_t.pos;
                    pin = QString::fromUtf8(stringLiteral("the bundle's hash"));
                }
                static const QRegularExpression re(QStringLiteral("^sha256:[0-9a-f]{64}$"));
                if (!re.match(pin).hasMatch())
                    syntaxError(pinPos, QStringLiteral("a bundle is pinned by sha256: and 64 lowercase hex digits"));
                if (s->bundlePins.value(bundleName).contains(pin))
                    syntaxError(pinPos, QStringLiteral("that bundle is pinned already"));
                qsizetype pins = 0;
                for (const QStringList &l : std::as_const(s->bundlePins))
                    pins += l.size();
                if (pins >= kMaxBundlePins)
                    syntaxError(wordPos, QStringLiteral("more than %1 bundle() pins").arg(kMaxBundlePins));
                s->bundlePins[bundleName] << pin;
            }
            expect(Tok::RParen, "')'");
            expect(Tok::Semi, "';'");
        }
    }

    void statement(int nesting, std::vector<Stmt> &out)
    {
        if (atWord("if")) {
            out.push_back(ifStatement(nesting));
            return;
        }
        if (!at(Tok::Name))
            syntaxError(m_t.pos, QStringLiteral("expected a statement"));
        Stmt st;
        st.pos = m_t.pos;
        const Token name = m_t;
        if (name.text == "else")
            syntaxError(name.pos, QStringLiteral("'else' with no 'if'"));
        shift();
        if (name.text == "json") {
            jsonStatement(name, out);
            return;
        }
        if (at(Tok::Assign) || at(Tok::Append)) {
            if (isReserved(name.text))
                syntaxError(name.pos, QStringLiteral("cannot assign to '%1'").arg(QString::fromLatin1(name.text)));
            st.kind = at(Tok::Assign) ? Stmt::Assign : Stmt::Append;
            st.name = name.text;
            shift();
            st.value = expression();
        } else if (at(Tok::LParen)) {
            st.kind = Stmt::Call;
            st.value = call(name);
        } else {
            syntaxError(m_t.pos, QStringLiteral("expected '=', '.=' or '(' after '%1'").arg(QString::fromLatin1(name.text)));
        }
        semicolon();
        out.push_back(std::move(st));
    }

    // json['a'][1] = value; or json['a'][1] { ['b'] = value; ... }, which is
    // only a way of not repeating the start: each line is one assignment.
    void jsonStatement(const Token &name, std::vector<Stmt> &out)
    {
        if (!at(Tok::LBracket))
            syntaxError(name.pos, QStringLiteral("json is assigned by key: json['title'] = ..."));
        std::vector<JsonKey> prefix;
        jsonKeys(prefix);
        if (!at(Tok::LBrace)) {
            jsonValue(name.pos, std::move(prefix), out);
            return;
        }
        if (prefix.back().kind == JsonKey::Append)
            syntaxError(prefix.back().pos, QStringLiteral("a block needs a number here: [] would start a new element on every line"));
        shift();
        while (!at(Tok::RBrace)) {
            if (at(Tok::End))
                syntaxError(m_t.pos, QStringLiteral("block not closed"));
            if (!at(Tok::LBracket))
                syntaxError(m_t.pos, QStringLiteral("inside a json block, statements start with ["));
            const Pos pos = m_t.pos;
            std::vector<JsonKey> keys = prefix;
            jsonKeys(keys);
            if (at(Tok::LBrace))
                syntaxError(m_t.pos, QStringLiteral("json blocks do not nest"));
            jsonValue(pos, std::move(keys), out);
        }
        shift();
    }

    void jsonKeys(std::vector<JsonKey> &keys)
    {
        while (at(Tok::LBracket)) {
            const Pos open = m_t.pos;
            shift();
            if (!keys.empty() && keys.back().kind == JsonKey::Append)
                syntaxError(open, QStringLiteral("[] only comes last: a list of objects uses numbers, as in ['versions'][1]['id']"));
            if (keys.size() >= size_t(kMaxKeys))
                syntaxError(open, QStringLiteral("more than %1 keys in a row").arg(kMaxKeys));
            JsonKey k;
            k.pos = m_t.pos;
            if (at(Tok::RBracket)) {
                k.kind = JsonKey::Append;
            } else if (at(Tok::Str)) {
                k.text = m_t.text;
                shift();
            } else if (at(Tok::Int)) {
                k.kind = JsonKey::Index;
                if (m_t.text.size() > 9)
                    syntaxError(m_t.pos, QStringLiteral("that number is too long"));
                k.index = m_t.text.toInt();
                shift();
            } else if (at(Tok::Name)) {
                syntaxError(m_t.pos, QStringLiteral("a key is a constant: write it in quotes"));
            } else {
                syntaxError(m_t.pos, QStringLiteral("expected a key, a number or ]"));
            }
            expect(Tok::RBracket, "']'");
            keys.push_back(std::move(k));
        }
    }

    void jsonValue(Pos pos, std::vector<JsonKey> keys, std::vector<Stmt> &out)
    {
        if (at(Tok::Append))
            syntaxError(m_t.pos, QStringLiteral("json keys are assigned whole; build the text in a variable with .= first"));
        expect(Tok::Assign, "'='");
        Stmt st;
        st.kind = Stmt::Json;
        st.pos = pos;
        st.keys = std::move(keys);
        if (at(Tok::Int) || at(Tok::Dec) || at(Tok::Minus)) {
            st.value.kind = Expr::Num;
            st.value.pos = m_t.pos;
            if (at(Tok::Minus)) {
                st.value.text = "-";
                shift();
                if (!at(Tok::Int) && !at(Tok::Dec))
                    syntaxError(m_t.pos, QStringLiteral("expected a number after '-'"));
            }
            st.value.text += m_t.text;
            shift();
        } else {
            st.value = expression();
        }
        semicolon();
        out.push_back(std::move(st));
    }

    void semicolon()
    {
        if (at(Tok::Assign))
            syntaxError(m_t.pos, QStringLiteral("assignment is a statement, not part of an expression"));
        expect(Tok::Semi, "';'");
    }

    Stmt ifStatement(int nesting)
    {
        if (nesting >= kMaxNesting)
            syntaxError(m_t.pos, QStringLiteral("blocks nest deeper than %1").arg(kMaxNesting));
        Stmt st;
        st.kind = Stmt::If;
        st.pos = m_t.pos;
        for (;;) {
            shift();  // "if"
            expect(Tok::LParen, "'(' after 'if'");
            Arm arm;
            arm.cond = expression();
            if (at(Tok::Assign))
                syntaxError(m_t.pos, QStringLiteral("'=' assigns; use == to compare"));
            expect(Tok::RParen, "')'");
            arm.body = block(nesting + 1);
            st.arms.push_back(std::move(arm));
            if (!atWord("else"))
                return st;
            shift();
            if (atWord("if"))
                continue;
            st.otherwise = block(nesting + 1);
            return st;
        }
    }

    std::vector<Stmt> block(int nesting)
    {
        if (!at(Tok::LBrace))
            syntaxError(m_t.pos, QStringLiteral("expected '{': braces are always required"));
        shift();
        std::vector<Stmt> out;
        while (!at(Tok::RBrace)) {
            if (at(Tok::End))
                syntaxError(m_t.pos, QStringLiteral("block not closed"));
            statement(nesting, out);
        }
        shift();
        return out;
    }

    Expr expression()
    {
        if (++m_depth > kMaxDepth)
            syntaxError(m_t.pos, QStringLiteral("expression nests deeper than %1").arg(kMaxDepth));
        Expr e = chain(Expr::Elvis, Tok::Elvis, [this] {
            return chain(Expr::Or, Tok::OrOr, [this] {
                return chain(Expr::And, Tok::AndAnd, [this] { return equality(); });
            });
        });
        --m_depth;
        return e;
    }

    template <typename Next>
    Expr chain(Expr::Kind kind, Tok op, Next next)
    {
        Expr first = next();
        if (!at(op))
            return first;
        Expr e;
        e.kind = kind;
        e.pos = m_t.pos;
        e.args.push_back(std::move(first));
        while (at(op)) {
            shift();
            e.args.push_back(next());
        }
        return e;
    }

    static bool isComparison(Tok k) { return k == Tok::Eq || k == Tok::Ne || k == Tok::Same || k == Tok::NotSame; }

    Expr equality()
    {
        Expr left = chain(Expr::Join, Tok::Dot, [this] { return unary(); });
        if (!isComparison(m_t.kind))
            return left;
        Expr e;
        e.kind = Expr::Compare;
        e.pos = m_t.pos;
        e.text = at(Tok::Eq) ? "==" : at(Tok::Ne) ? "!=" : at(Tok::Same) ? "===" : "!==";
        shift();
        e.args.push_back(std::move(left));
        e.args.push_back(chain(Expr::Join, Tok::Dot, [this] { return unary(); }));
        if (isComparison(m_t.kind))
            syntaxError(m_t.pos, QStringLiteral("comparisons do not chain; use &&"));
        return e;
    }

    Expr unary()
    {
        if (!at(Tok::Not))
            return primary();
        Expr e;
        e.kind = Expr::Not;
        e.pos = m_t.pos;
        while (at(Tok::Not)) {
            e.flag = !e.flag;
            shift();
        }
        e.args.push_back(primary());
        return e;
    }

    Expr primary()
    {
        Expr e;
        e.pos = m_t.pos;
        switch (m_t.kind) {
        case Tok::Str:
            e.kind = Expr::Str;
            e.text = m_t.text;
            shift();
            return e;
        case Tok::LParen: {
            shift();
            Expr inner = expression();
            if (at(Tok::Assign))
                syntaxError(m_t.pos, QStringLiteral("'=' assigns; use == to compare"));
            expect(Tok::RParen, "')'");
            return inner;
        }
        case Tok::Int:
        case Tok::Dec:
            syntaxError(m_t.pos, QStringLiteral("there are no numbers; write a string"));
        case Tok::Name: {
            const Token name = m_t;
            if (name.text == "true" || name.text == "false") {
                e.kind = Expr::Bool;
                e.flag = name.text == "true";
                shift();
                return e;
            }
            if (name.text == "if" || name.text == "else")
                syntaxError(name.pos, QStringLiteral("'%1' cannot be used here").arg(QString::fromLatin1(name.text)));
            if (name.text == "json")
                syntaxError(name.pos, QStringLiteral("json can be assigned to, not read"));
            shift();
            if (at(Tok::LParen))
                return call(name);
            e.kind = Expr::Var;
            e.text = name.text;
            return e;
        }
        default:
            syntaxError(m_t.pos, QStringLiteral("expected a value"));
        }
    }

    Expr call(const Token &name)
    {
        Expr e;
        e.kind = Expr::Call;
        e.pos = name.pos;
        e.text = name.text;
        shift();  // "("
        if (!at(Tok::RParen)) {
            for (;;) {
                e.args.push_back(expression());
                if (!at(Tok::Comma))
                    break;
                shift();
            }
        }
        expect(Tok::RParen, "')' or ','");
        // A bare CI last is a flag, not an argument: it does not count
        // towards the arity.
        if (!e.args.empty() && e.args.back().kind == Expr::Var && e.args.back().text == "CI") {
            e.args.pop_back();
            e.flag = true;
        }
        return e;
    }
};

class Checker {
public:
    Checker(Script &s, const QStringList *bundled) : m_s(s), m_bundled(bundled) {}

    QList<Issue> run()
    {
        m_seen.insert(kBundleVar);
        for (auto it = m_s.bundlePins.cbegin(); it != m_s.bundlePins.cend(); ++it)
            m_seen.insert(bundleVar(it.key()));
        count(m_s.body);
        visit(m_s.body, true);
        if (m_json.line && !m_built)
            issue(m_json, QStringLiteral("the script needs build_config(); as its last statement"));
        else if (m_built && !m_json.line)
            issue(m_buildPos, QStringLiteral("build_config() has nothing to build: no json assignments"));
        if (m_s.workdir.isEmpty() && (m_json.line || m_built))
            issue(m_json.line ? m_json : m_buildPos,
                  QStringLiteral("a game needs a folder: put workdir(\"folder\"); after projectile(...)"));
        return m_issues;
    }

private:
    Script &m_s;
    const QStringList *m_bundled;
    QList<Issue> m_issues;
    QHash<QByteArray, int> m_assigned;   // how many statements assign each name
    QSet<QByteArray> m_seen;             // names assigned so far, in file order
    int m_fgets = 0;
    Pos m_json;                          // the first json assignment
    Pos m_buildPos;
    bool m_built = false;

    void issue(Pos p, const QString &m) { m_issues.append({p, m}); }
    static QString name(const QByteArray &n) { return QString::fromUtf8(n); }

    void count(const std::vector<Stmt> &body)
    {
        for (const Stmt &st : body) {
            if (st.kind == Stmt::Assign || st.kind == Stmt::Append)
                ++m_assigned[st.name];
            for (const Arm &a : st.arms)
                count(a.body);
            count(st.otherwise);
        }
    }

    void visit(const std::vector<Stmt> &body, bool top)
    {
        for (const Stmt &st : body) {
            switch (st.kind) {
            case Stmt::Assign:
            case Stmt::Append:
                expr(st.value);
                if (findBuiltin(st.name) || isHeaderWord(st.name))
                    issue(st.pos, QStringLiteral("'%1' is a built-in function and cannot be assigned to").arg(name(st.name)));
                if (st.kind == Stmt::Append && !m_seen.contains(st.name))
                    issue(st.pos, QStringLiteral("'%1' is not assigned before this line").arg(name(st.name)));
                if (st.kind == Stmt::Assign && top && m_assigned.value(st.name) == 1)
                    if (const auto v = constant(st.value))
                        m_s.constants.insert(st.name, *v);
                m_seen.insert(st.name);
                break;
            case Stmt::Call:
                if (st.value.text != "build_config") {
                    expr(st.value);
                    break;
                }
                if (!st.value.args.empty() || st.value.flag)
                    issue(st.pos, QStringLiteral("build_config() takes no arguments"));
                if (!top || &st != &body.back())
                    issue(st.pos, kBuildOnce());
                m_built = true;
                m_buildPos = st.pos;
                break;
            case Stmt::If:
                for (const Arm &a : st.arms) {
                    expr(a.cond);
                    visit(a.body, false);
                }
                visit(st.otherwise, false);
                break;
            case Stmt::Json:
                jsonAssign(st);
                break;
            }
        }
    }

    static QString kNoPins(const char *what)
    {
        return QStringLiteral("%1 is about a bundle, and the script pins none: put bundle(\"sha256:...\"); "
                              "after projectile(...)").arg(QLatin1String(what));
    }

    static QString kNoNamedPins(const QString &what, const QString &bundleName)
    {
        return QStringLiteral("%1 is about the bundle \"%2\", and the script pins none by that name: put "
                              "bundle(\"%2\", \"sha256:...\"); after projectile(...)").arg(what, bundleName);
    }

    static QString kBuildOnce() { return QStringLiteral("build_config() comes once, as the last statement of the file"); }

    void jsonAssign(const Stmt &st)
    {
        if (!m_json.line)
            m_json = st.pos;
        expr(st.value);
        Issue why;
        const auto t = jsonTarget(st.keys, &why);
        if (!t) {
            issue(why.pos, why.message);
            return;
        }
        const Expr &e = st.value;
        const auto text = constant(e);
        if (jsonRuns(t->shape) && !text && e.kind != Expr::Bool && e.kind != Expr::Num)
            issue(e.pos, QStringLiteral("what a game runs must be a constant, so inspect can show it"));
        QJsonValue v;
        if (e.kind == Expr::Bool) {
            v = e.flag;
        } else if (e.kind == Expr::Num) {
            v = jsonNumber(e.text);
            if (v.isUndefined()) {
                issue(e.pos, QStringLiteral("that number is too large"));
                return;
            }
        } else if (text) {
            if (const QString bad = jsonTextError(*text); !bad.isEmpty()) {
                issue(e.pos, bad);
                return;
            }
            v = QString::fromUtf8(*text);
        } else {
            return;  // known once the script runs
        }
        if (const QString bad = jsonValueError(*t, v); !bad.isEmpty())
            issue(e.pos, bad);
    }

    // The value of a constant expression; nullopt if it is not one. A join
    // may grow by doubling, so the length limit is applied here as well.
    std::optional<QByteArray> constant(const Expr &e)
    {
        switch (e.kind) {
        case Expr::Str:
            return e.text;
        case Expr::Var: {
            const auto it = m_s.constants.constFind(e.text);
            return it == m_s.constants.cend() ? std::nullopt : std::optional(*it);
        }
        case Expr::Join: {
            QByteArray out;
            for (const Expr &a : e.args) {
                const auto v = constant(a);
                if (!v)
                    return std::nullopt;
                if (out.size() + v->size() > kMaxString) {
                    issue(e.pos, QStringLiteral("string longer than %1 bytes").arg(kMaxString));
                    return std::nullopt;
                }
                out += *v;
            }
            return out;
        }
        default:
            return std::nullopt;
        }
    }

    void expr(const Expr &e)
    {
        if (e.kind == Expr::Var && e.text == "CI") {
            issue(e.pos, QStringLiteral("CI goes only last in a call, as in unpack(file, dir, CI)"));
        } else if (e.kind == Expr::Var && e.text == kBundleVar && !m_s.bundlePins.contains(QString())) {
            issue(e.pos, kNoPins(kBundleVar));
        } else if (e.kind == Expr::Var && isReserved(e.text) && !m_seen.contains(e.text)) {
            issue(e.pos, kNoNamedPins(QString::fromUtf8(e.text),
                                      QString::fromUtf8(e.text.mid(qstrlen(kBundleVar) + 1)).toLower()));
        } else if (e.kind == Expr::Var && !m_seen.contains(e.text)) {
            if (findBuiltin(e.text) || isHeaderWord(e.text))
                issue(e.pos, QStringLiteral("'%1' is a function and needs brackets").arg(name(e.text)));
            else
                issue(e.pos, QStringLiteral("'%1' is not assigned before this line").arg(name(e.text)));
        }
        for (const Expr &a : e.args)
            expr(a);
        if (e.kind == Expr::Call)
            call(e);
    }

    std::optional<QByteArray> mustBeConstant(const Expr &call, int i, const char *what)
    {
        const auto v = constant(call.args.at(size_t(i)));
        if (!v)
            issue(call.args.at(size_t(i)).pos, QStringLiteral("%1 must be a constant").arg(QLatin1String(what)));
        return v;
    }

    void pathArg(const Expr &call, int i, PathUse use)
    {
        const Expr &a = call.args.at(size_t(i));
        if (const auto v = constant(a)) {
            QString why;
            if (!checkPath(*v, use, &why))
                issue(a.pos, why);
        }
    }

    void call(const Expr &e)
    {
        const QByteArray &fn = e.text;
        if (isHeaderWord(fn)) {
            issue(e.pos, QStringLiteral("%1() is only allowed at the top of the file").arg(name(fn)));
            return;
        }
        const Builtin *b = findBuiltin(fn);
        if (!b) {
            issue(e.pos, QStringLiteral("unknown function '%1'").arg(name(fn)));
            return;
        }
        if (fn == "build_config") {
            issue(e.pos, kBuildOnce());
            return;
        }
        if (e.flag && !takesCi(fn))
            issue(e.pos, QStringLiteral("%1() takes no CI: it names no path in the working folder").arg(name(fn)));
        const int n = int(e.args.size());
        if (n < b->minArgs || (b->maxArgs >= 0 && n > b->maxArgs)) {
            const QString want = b->maxArgs < 0            ? QStringLiteral("at least %1").arg(b->minArgs)
                                 : b->maxArgs == b->minArgs ? QString::number(b->minArgs)
                                                            : QStringLiteral("%1 to %2").arg(b->minArgs).arg(b->maxArgs);
            issue(e.pos, QStringLiteral("%1() takes %2 argument(s), not %3").arg(name(fn), want).arg(n));
            return;
        }
        if (fn == "fget") {
            if (++m_fgets == kMaxFget + 1)
                issue(e.pos, QStringLiteral("more than %1 fget() calls").arg(kMaxFget));
            const auto resource = mustBeConstant(e, 0, "the resource");
            const auto strategy = mustBeConstant(e, 1, "the strategy");
            if (resource && strategy) {
                QString why;
                if (!resourceName(*resource, *strategy, &why))
                    issue(e.args.at(0).pos, why);
            }
        } else if (fn == "fask") {
            mustBeConstant(e, 0, "the text");
        } else if (fn == "dask") {
            if (const auto v = mustBeConstant(e, 0, "the folder's name")) {
                QString why;
                const auto p = checkPath(*v, PathUse::Write, &why);
                if (!p)
                    issue(e.args.at(0).pos, why);
                else if (p->isEmpty())
                    issue(e.args.at(0).pos, QStringLiteral("dask() takes a folder inside the working folder"));
            }
        } else if (fn == "fdsc") {
            mustBeConstant(e, 0, "the text");
            if (const auto f = mustBeConstant(e, 1, "the formats")) {
                const QStringList l = QString::fromUtf8(*f).split(QLatin1Char(','));
                const QStringList known{QStringLiteral("iso"), QStringLiteral("cue"), QStringLiteral("mds")};
                if (std::any_of(l.cbegin(), l.cend(), [&](const QString &x) { return !known.contains(x.trimmed()); }))
                    issue(e.args.at(1).pos, QStringLiteral("fdsc() formats are a comma list of iso, cue and mds"));
            }
        } else if (fn == "fflp") {
            mustBeConstant(e, 0, "the text");
            if (const auto f = mustBeConstant(e, 1, "the formats")) {
                const QStringList l = QString::fromUtf8(*f).split(QLatin1Char(','));
                const QStringList known{QStringLiteral("ima"), QStringLiteral("img"), QStringLiteral("imd")};
                if (std::any_of(l.cbegin(), l.cend(), [&](const QString &x) { return !known.contains(x.trimmed()); }))
                    issue(e.args.at(1).pos, QStringLiteral("fflp() formats are a comma list of ima, img and imd"));
            }
        } else if (fn == "ask") {
            mustBeConstant(e, 0, "the question");
        } else if (fn == "fint") {
            const auto v = mustBeConstant(e, 0, "the path");
            pathArg(e, 0, PathUse::Read);
            QString why;
            if (const auto p = v ? checkPath(*v, PathUse::Read, &why) : std::nullopt) {
                if (p->isEmpty())
                    issue(e.pos, QStringLiteral("fint() takes a file"));
                else if (m_bundled && !m_bundled->contains(*p))
                    issue(e.args.at(0).pos, QStringLiteral("'%1' is not in the projectile").arg(*p));
                else if (const QString base = p->section(QLatin1Char('/'), -1);
                         !checkPath(base.toUtf8(), PathUse::Write, &why))
                    issue(e.args.at(0).pos, why);
            }
        } else if (fn == "fbnd") {
            if (e.args.size() < 2) {
                if (!m_s.bundlePins.contains(QString()))
                    issue(e.pos, kNoPins("fbnd()"));
            } else if (const auto n = mustBeConstant(e, 1, "the bundle's name");
                       n && !m_s.bundlePins.contains(QString::fromUtf8(*n))) {
                issue(e.args.at(1).pos, kNoNamedPins(QStringLiteral("fbnd()"), cleanText(*n)));
            }
            const auto v = mustBeConstant(e, 0, "the path");
            pathArg(e, 0, PathUse::Read);
            QString why;
            if (const auto p = v ? checkPath(*v, PathUse::Read, &why) : std::nullopt) {
                if (p->isEmpty())
                    issue(e.pos, QStringLiteral("fbnd() takes a file"));
                else if (const QString base = p->section(QLatin1Char('/'), -1);
                         !checkPath(base.toUtf8(), PathUse::Write, &why))
                    issue(e.args.at(0).pos, why);
            }
        } else if (fn == "fcpy") {
            pathArg(e, 0, PathUse::Read);
            pathArg(e, 1, PathUse::Write);
        } else if (fn == "fmov") {
            pathArg(e, 0, PathUse::Write);
            pathArg(e, 1, PathUse::Write);
        } else if (fn == "fput") {
            pathArg(e, 1, PathUse::Write);
        } else if (fn == "fexs") {
            pathArg(e, 0, PathUse::Read);
        } else if (fn == "frem") {
            pathArg(e, 0, PathUse::Write);
            if (const auto v = constant(e.args.at(0))) {
                QString why;
                const auto p = checkPath(*v, PathUse::Write, &why);
                if (p && (p->isEmpty() || v->endsWith('/')))
                    issue(e.args.at(0).pos, QStringLiteral("frem() takes a file"));
            }
        } else if (fn == "frdr") {
            pathArg(e, 0, PathUse::Write);
            if (const auto v = constant(e.args.at(0))) {
                QString why;
                const auto p = checkPath(*v, PathUse::Write, &why);
                if (p && p->isEmpty())
                    issue(e.args.at(0).pos, QStringLiteral("frdr() cannot remove the working folder"));
            }
        } else if (fn == "flib") {
            pathArg(e, 0, PathUse::Read);
            if (const auto v = constant(e.args.at(0))) {
                QString why;
                const auto p = checkPath(*v, PathUse::Read, &why);
                if (p && p->isEmpty())
                    issue(e.args.at(0).pos, QStringLiteral("flib() takes a folder inside the working folder"));
            }
            if (const auto n = mustBeConstant(e, 1, "the library name"))
                if (!validLibName(QString::fromUtf8(*n)))
                    issue(e.args.at(1).pos,
                          QStringLiteral("a library name is lower-case letters, digits and . _ + - (up to 64)"));
        } else if (fn == "verify") {
            int silent = 0, asking = 0;
            for (int i = 1; i < n; ++i) {
                const auto h = mustBeConstant(e, i, "a hash");
                if (!h)
                    continue;
                const QString k = QString::fromUtf8(*h);
                if (!validHash(k)) {
                    issue(e.args.at(size_t(i)).pos,
                          QStringLiteral("a hash is sha256:, disc-sha256:, discfs-sha256:, floppy-sha256: or "
                                         "floppyfs-sha256: and 64 lowercase hex digits, or redbook: and "
                                         "audio track lengths in seconds"));
                    continue;
                }
                ++(silentHash(k) ? silent : asking);
            }
            if (silent && asking)
                issue(e.pos, QStringLiteral("verify() takes either hashes that ask when they do not match "
                                            "(sha256:, disc-sha256:, floppy-sha256:) or ones that do not "
                                            "(discfs-sha256:, floppyfs-sha256:, redbook:), "
                                            "not both"));
        } else if (fn == "unpack") {
            pathArg(e, 0, PathUse::Read);
            pathArg(e, 1, PathUse::Write);
            if (n == 3) {
                if (const auto g = constant(e.args.at(2)))
                    for (const QString &p : QString::fromUtf8(*g).split(QLatin1Char(' '), Qt::SkipEmptyParts))
                        if (const QString why = globError(p); !why.isEmpty())
                            issue(e.args.at(2).pos, why);
            }
        } else if (fn == "fpch") {
            pathArg(e, 0, n == 3 ? PathUse::Read : PathUse::Write);
            pathArg(e, 1, PathUse::Read);
            if (n == 3)
                pathArg(e, 2, PathUse::Write);
            if (const auto v = constant(e.args.at(1))) {
                const QByteArray l = v->toLower();
                const bool bps = l.endsWith(".bps");
                if (!bps && !l.endsWith(".patch") && !l.endsWith(".diff") && !l.endsWith(".rtp") && !l.endsWith(".exe"))
                    issue(e.args.at(1).pos, QStringLiteral("fpch() takes a .bps, .patch, .diff, .rtp or .exe patch"));
                else if (n == 3 && !bps)
                    issue(e.args.at(2).pos, QStringLiteral("only a .bps patch writes elsewhere; the others patch a folder in place"));
            }
        } else if (fn == "strip_data_track") {
            pathArg(e, 0, PathUse::Read);
            pathArg(e, 1, PathUse::Write);
            for (int i = 0; i < 2; ++i)
                if (const auto v = constant(e.args.at(size_t(i))); v && !v->toLower().endsWith(".cue"))
                    issue(e.args.at(size_t(i)).pos, QStringLiteral("strip_data_track() takes a .cue and writes one"));
            for (int i = 2; i < n; ++i)
                if (const auto g = constant(e.args.at(size_t(i))))
                    for (const QString &p : QString::fromUtf8(*g).split(QLatin1Char(' '), Qt::SkipEmptyParts))
                        if (const QString why = globError(p); !why.isEmpty())
                            issue(e.args.at(size_t(i)).pos, why);
        } else if (fn == "pack") {
            pathArg(e, 0, PathUse::Write);
            pathArg(e, 1, PathUse::Write);
            if (const auto a = constant(e.args.at(1)))
                if (!a->toLower().endsWith(".zip") && !a->toLower().endsWith(".7z"))
                    issue(e.args.at(1).pos, QStringLiteral("pack() writes .zip and .7z archives"));
            if (n == 3) {
                const auto level = mustBeConstant(e, 2, "the compression");
                if (level && !isPackLevel(*level))
                    issue(e.args.at(2).pos, QStringLiteral("the compression is store, fast, normal or max"));
            }
        }
    }
};

} // namespace

QByteArray bundleVar(const QString &name)
{
    return name.isEmpty() ? QByteArray(kBundleVar) : QByteArray(kBundleVar) + '_' + name.toUpper().toLatin1();
}

QList<Issue> parse(const QByteArray &source, Script *out, const QStringList *bundled)
{
    if (source.size() > kMaxScript)
        return {{{1, 1}, QStringLiteral("script larger than %1 bytes").arg(kMaxScript)}};
    if (source.startsWith("\xEF\xBB\xBF"))
        return {{{1, 1}, QStringLiteral("the script must not start with a byte order mark")}};
    if (!validUtf8(source))
        return {{{1, 1}, QStringLiteral("the script is not UTF-8")}};
    Pos at;
    if (const int c = hiddenChar(source, &at); c >= 0)
        return {{at, QStringLiteral("U+%1 cannot appear in a script: it can make text read as something else; "
                                    "write it as an escape in a string")
                         .arg(c, 4, 16, QLatin1Char('0'))
                         .toUpper()}};
    Script s;
    try {
        Parser(source).file(&s);
    } catch (const SyntaxError &e) {
        return {e.issue};
    }
    const QList<Issue> issues = Checker(s, bundled).run();
    if (issues.isEmpty())
        *out = std::move(s);
    return issues;
}

std::optional<QString> checkPath(const QByteArray &path, PathUse use, QString *why)
{
    const auto no = [&](const QString &m) -> std::optional<QString> {
        if (why)
            *why = QStringLiteral("path '%1': %2").arg(cleanText(path), m);
        return std::nullopt;
    };
    if (path.isEmpty())
        return no(QStringLiteral("empty"));
    if (!validUtf8(path))
        return no(QStringLiteral("not UTF-8"));
    const QString s = QString::fromUtf8(path);
    if (s.startsWith(QLatin1Char('/')))
        return no(QStringLiteral("must be relative to the working folder"));
    if (s.contains(QLatin1Char('\\')))
        return no(QStringLiteral("contains a backslash; use /"));
    if (s.size() >= 2 && s.at(1) == QLatin1Char(':') && s.at(0).isLetter())
        return no(QStringLiteral("starts with a drive letter"));
    if (cleanText(path) != s)
        return no(QStringLiteral("contains a control character"));
    QStringList parts;
    for (const QString &c : s.split(QLatin1Char('/'), Qt::SkipEmptyParts)) {
        if (c == QLatin1String(".."))
            return no(QStringLiteral("'..' is not allowed"));
        if (c != QLatin1String("."))
            parts << c;
    }
    if (!parts.isEmpty() && parts.first().compare(QLatin1String(kStateDir), Qt::CaseInsensitive) == 0)
        return no(QStringLiteral("%1 is reserved").arg(QLatin1String(kStateDir)));
    if (use == PathUse::Write && parts.size() == 1 && parts.first().compare(QLatin1String(kGameFile), Qt::CaseInsensitive) == 0)
        return no(QStringLiteral("a script cannot write %1").arg(QLatin1String(kGameFile)));
    return parts.join(QLatin1Char('/'));
}

QString workdirError(const QByteArray &name)
{
    if (name.isEmpty())
        return QStringLiteral("the working folder has no name");
    if (!validUtf8(name))
        return QStringLiteral("the working folder's name is not UTF-8");
    const QString s = QString::fromUtf8(name);
    if (s.contains(QLatin1Char('/')) || s.contains(QLatin1Char('\\')))
        return QStringLiteral("the working folder is a single name, without / or \\");
    if (s.startsWith(QLatin1Char('.')))
        return QStringLiteral("the working folder's name cannot start with a dot");
    if (cleanText(name) != s)
        return QStringLiteral("the working folder's name contains a control character");
    return QString();
}

std::optional<ReleaseRef> parseRelease(const QByteArray &resource)
{
    static const QRegularExpression re(QStringLiteral(R"(\A([A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+)(?:@(\S+))? +(\S.*)\z)"));
    const auto m = re.match(QString::fromUtf8(resource));
    if (!m.hasMatch())
        return std::nullopt;
    return ReleaseRef{m.captured(1), m.captured(2), m.captured(3)};
}

std::optional<QString> resourceName(const QByteArray &resource, const QByteArray &strategy, QString *why)
{
    const auto no = [&](const QString &m) -> std::optional<QString> {
        if (why)
            *why = m;
        return std::nullopt;
    };
    if (!validUtf8(resource))
        return no(QStringLiteral("the resource is not UTF-8"));
    const QString r = QString::fromUtf8(resource);
    const auto fileName = [&](const QString &last) -> std::optional<QString> {
        if (last.isEmpty())
            return no(QStringLiteral("'%1' does not end in a file name").arg(cleanText(resource)));
        if (!checkPath(last.toUtf8(), PathUse::Write, why))
            return std::nullopt;
        if (last.contains(QLatin1Char('/')) || last == QLatin1String("."))
            return no(QStringLiteral("'%1' is not a file name").arg(cleanText(last.toUtf8())));
        return last;
    };
    if (strategy == "url") {
        const QUrl u(r, QUrl::StrictMode);
        if (!u.isValid() || u.host().isEmpty() || (u.scheme() != QLatin1String("http") && u.scheme() != QLatin1String("https")))
            return no(QStringLiteral("'%1' is not an http or https URL").arg(cleanText(resource)));
        return fileName(u.path(QUrl::FullyDecoded).section(QLatin1Char('/'), -1));
    }
    if (strategy == "github_release") {
        const auto ref = parseRelease(resource);
        if (!ref)
            return no(QStringLiteral("a release is written \"owner/repo[@tag] glob\""));
        if (const QString e = globError(ref->glob); !e.isEmpty())
            return no(e);
        return QString();
    }
    if (strategy == "ia") {
        static const QRegularExpression re(QStringLiteral(R"(\A[A-Za-z0-9_.-]+/\S.*\z)"));
        if (!re.match(r).hasMatch())
            return no(QStringLiteral("an Internet Archive file is written \"identifier/path\""));
        const auto p = checkPath(resource, PathUse::Read, why);
        if (!p)
            return std::nullopt;
        return fileName(p->section(QLatin1Char('/'), -1));
    }
    if (strategy == "local")
        return fileName(r);
    return no(QStringLiteral("unknown strategy '%1'; it is url, github_release, ia or local").arg(cleanText(strategy)));
}

bool validHash(const QString &h)
{
    static const QRegularExpression re(QStringLiteral(
        "\\A(?:(?:disc-|floppy-|floppyfs-)?sha256:[0-9a-f]{64}"
        "|discfs-sha256:[0-9a-f]{64}(?:\\+audio:(?:[0-9]{1,5}(?:\\.[0-9])?(?:,[0-9]{1,5}(?:\\.[0-9])?)*)?)?"
        "|redbook:[0-9]{1,5}(?:\\.[0-9])?(?:,[0-9]{1,5}(?:\\.[0-9])?)*)\\z"));
    return re.match(h).hasMatch();
}

bool silentHash(const QString &h)
{
    return h.startsWith(QLatin1String("discfs-")) || h.startsWith(QLatin1String("floppyfs-"))
           || h.startsWith(QLatin1String("redbook:"));
}

QString cleanText(const QByteArray &bytes, bool lines)
{
    QString out;
    out.reserve(bytes.size());
    const auto hex = [&](uchar b) { out += QStringLiteral("\\x%1").arg(uint(b), 2, 16, QLatin1Char('0')); };
    QStringDecoder d(QStringDecoder::Utf8, QStringDecoder::Flag::Stateless);
    int i = 0;
    while (i < bytes.size()) {
        const uchar c = uchar(bytes.at(i));
        if (c < 0x80) {   // most text: no decoder needed
            if ((c < 0x20 || c == 0x7f) && !(lines && c == '\n'))
                hex(c);
            else
                out += QLatin1Char(char(c));
            ++i;
            continue;
        }
        const int n = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
        if (n == 0 || i + n > bytes.size()) {
            hex(c);
            ++i;
            continue;
        }
        const QByteArray one = bytes.mid(i, n);
        const QString s = d(one);
        if (d.hasError()) {
            d.resetState();
            hex(c);
            ++i;
            continue;
        }
        const char32_t u = s.toUcs4().value(0);
        const bool control = u < 0x20 || (u >= 0x7f && u < 0xa0) || (u >= 0x202a && u <= 0x202e)
                             || (u >= 0x2066 && u <= 0x2069) || u == 0x200e || u == 0x200f || u == 0x061c;
        if (control && !(lines && u == U'\n')) {
            for (const char b : one)
                hex(uchar(b));
        } else {
            out += s;
        }
        i += n;
    }
    return out;
}

bool isPackLevel(const QByteArray &word)
{
    return word == "store" || word == "fast" || word == "normal" || word == "max";
}

std::optional<JsonTarget> jsonTarget(const std::vector<JsonKey> &keys, Issue *why)
{
    JsonTarget t;
    t.node = trebucketSchema();
    t.label = QStringLiteral("json");
    const auto no = [&](Pos p, const QString &m) -> std::optional<JsonTarget> {
        *why = Issue{p, m};
        return std::nullopt;
    };
    for (size_t i = 0; i < keys.size(); ++i) {
        const JsonKey &k = keys[i];
        if (k.kind == JsonKey::Key) {
            const QString key = cleanText(k.text);
            if (k.text.isEmpty() || !validUtf8(k.text) || key != QString::fromUtf8(k.text))
                return no(k.pos, QStringLiteral("a key is plain, non-empty text"));
            if (i == 0 && key == QLatin1String("schema"))
                return no(k.pos, QStringLiteral("schema is filled in by build_config()"));
            const auto c = schemaChild(t.node, key);
            if (!c)
                return no(k.pos, QStringLiteral("'%1' is not a key of %2").arg(key, t.label));
            t.node = *c;
            t.label += QStringLiteral("['%1']").arg(key);
            t.shape << key;
            continue;
        }
        const auto item = schemaItem(t.node);
        if (!item)
            return no(k.pos, QStringLiteral("%1 is not a list").arg(t.label));
        if (k.kind == JsonKey::Append && item->value(QLatin1String("type")).toString() == QLatin1String("object"))
            return no(k.pos, QStringLiteral("a list of objects uses numbers: %1[1]").arg(t.label));
        t.node = *item;
        t.label += k.kind == JsonKey::Append ? QStringLiteral("[]") : QStringLiteral("[%1]").arg(k.index);
        t.shape << QStringLiteral("#");
    }
    return t;
}

// A path in the entry stays in the game's folder. What it may hold is what
// launchspec expands: a placeholder can start it, nothing can climb out.
static QString relativeError(const QString &value)
{
    if (value.startsWith(QLatin1Char('/')) || value.startsWith(QLatin1Char('~')))
        return QStringLiteral("must be relative to the game's folder");
    if (value.contains(QLatin1Char('\\')))
        return QStringLiteral("contains a backslash; use /");
    if (value.split(QLatin1Char('/')).contains(QStringLiteral("..")))
        return QStringLiteral("'..' is not allowed");
    return QString();
}

static QString pathRule(const QStringList &shape, const QString &value)
{
    const QString at = shape.join(QLatin1Char('.'));
    if (at == QLatin1String("links.#.url")) {
        static const QRegularExpression scheme(QStringLiteral("\\A[A-Za-z][A-Za-z0-9+.-]*:"));
        const auto m = scheme.match(value);
        if (!m.hasMatch())
            return relativeError(value);
        const QString s = m.captured().chopped(1).toLower();
        if (s == QLatin1String("http") || s == QLatin1String("https"))
            return QString();
        return QStringLiteral("a link is http, https or a file in the game's folder");
    }
    static const QRegularExpression re(QStringLiteral(
        "\\A(coverDir|screenshotsDir|links\\.#\\.archive|versions\\.#\\.(workingDir|data|workRoot|source\\.path"
        "|source\\.layers\\.#\\.(path|into)|patches\\.#(\\.path)?|wine\\.prefix|wine\\.registry\\.#"
        "|wine\\.drives\\.[^.]+\\.path|dataRules\\.#\\.dir|external\\.#\\.(path|target)|homeLinks\\.#"
        "|wine\\.saveDirs\\.#|checkpointWatch\\.#))\\z"));
    return re.match(at).hasMatch() ? relativeError(value) : QString();
}

QString jsonValueError(const JsonTarget &t, const QJsonValue &v)
{
    const tb::Issues bad = validateValue(v, t.node, t.label);
    if (!bad.isEmpty())
        return QStringLiteral("%1: %2").arg(t.label, bad.first().message);
    if (v.isString())
        if (const QString why = pathRule(t.shape, v.toString()); !why.isEmpty())
            return QStringLiteral("%1: %2").arg(t.label, why);
    return QString();
}

QString jsonTextError(const QByteArray &text)
{
    if (!validUtf8(text))
        return QStringLiteral("the text is not UTF-8");
    QByteArray t = text;
    t.replace('\t', ' ');
    if (cleanText(t, true) != QString::fromUtf8(t))
        return QStringLiteral("the text holds a control character");
    return QString();
}

bool jsonRuns(const QStringList &shape)
{
    if (shape.size() < 3 || shape.at(0) != QLatin1String("versions"))
        return false;
    const QString &k = shape.at(2);
    return k == QLatin1String("executable") || k == QLatin1String("arguments") || k == QLatin1String("pre")
           || k == QLatin1String("post") || k == QLatin1String("runner") || k == QLatin1String("env")
           || (k == QLatin1String("wine") && shape.size() > 3 && shape.at(3) == QLatin1String("binary"))
           || (k == QLatin1String("source") && shape.size() > 3
               && (shape.at(3) == QLatin1String("extractor")
                   || (shape.size() > 5 && shape.at(3) == QLatin1String("layers") && shape.at(5) == QLatin1String("extractor"))));
}

QJsonValue jsonNumber(const QByteArray &text)
{
    constexpr double kExact = 9007199254740992.0;  // 2^53
    bool ok = false;
    const double d = text.toDouble(&ok);
    if (!ok || d >= kExact || d <= -kExact)
        return QJsonValue(QJsonValue::Undefined);
    if (text.contains('.'))
        return d;
    return QJsonValue(text.toLongLong());
}

} // namespace tb::projectile
