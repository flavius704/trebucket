// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <optional>
#include <vector>

// The projectile language: lexer, parser and checker. docs/projectile-syntax.md
// is the specification. A script is untrusted input, so nothing here runs
// anything: the checker finds what it can before a run starts, and
// projectilerun.h does the rest.
namespace tb::projectile {

inline constexpr int kLanguage = 1;
inline constexpr qint64 kMaxScript = 512 * 1024;
inline constexpr int kMaxNesting = 16;    // blocks inside blocks
inline constexpr int kMaxFget = 64;
inline constexpr int kMaxDepth = 64;      // brackets inside an expression
inline constexpr int kMaxString = 1 << 20;
inline constexpr int kMaxKeys = 16;       // steps in one json[...]...
inline constexpr int kMaxBundlePins = 16;

inline constexpr char kScriptFile[] = "projectile.txt";
// The variable that says a pinned bundle is there; set by the run, not the script.
// A named bundle has its own: _BUNDLE_<NAME>, the name in capitals.
inline constexpr char kBundleVar[] = "_BUNDLE";
inline constexpr char kStateDir[] = ".projectile";
inline constexpr char kGameFile[] = "trebucket.json";

struct Pos {
    int line = 0;
    int col = 0;
};

struct Issue {
    Pos pos;
    QString message;
    // "projectile.txt:12:8: unknown function 'fgte'"
    QString text() const;
};

struct Expr {
    enum Kind { Str, Bool, Num, Var, Call, Not, Join, Compare, And, Or, Elvis };
    Kind kind = Bool;
    Pos pos;
    QByteArray text;         // Str: the bytes; Var, Call: the name; Compare: the operator; Num: as written
    bool flag = false;       // Bool: the value; Not: odd number of "!"; Call: ended in CI
    // Long chains are one node with many operands, not one node per operator,
    // so a 512 KiB "a . a . a ..." cannot exhaust the stack.
    std::vector<Expr> args;
};

// One step of json['versions'][1]['arguments'][].
struct JsonKey {
    enum Kind { Key, Index, Append };
    Kind kind = Key;
    Pos pos;
    QByteArray text;         // Key
    int index = 0;           // Index: a label to sort by, not a position
};

struct Stmt;

struct Arm {
    Expr cond;
    std::vector<Stmt> body;
};

struct Stmt {
    enum Kind { Assign, Append, Call, If, Json };
    Kind kind = Call;
    Pos pos;
    QByteArray name;         // Assign, Append
    Expr value;              // Assign, Append, Call, Json
    std::vector<JsonKey> keys;   // Json; a block is flattened into one each
    std::vector<Arm> arms;   // If: "if" and each "else if"
    std::vector<Stmt> otherwise;
};

struct Script {
    int language = 0;
    QByteArray name, version, workdir;
    // bundle([name,] "sha256:...") lines: by bundle name ("" = the main
    // <base>.bundle, else <base>-<name>.bundle), the hashes the script
    // trusts, any one of them. Only pinned names are keys.
    QMap<QString, QStringList> bundlePins;
    std::vector<Stmt> body;
    QHash<QByteArray, QByteArray> constants;   // filled by check()
};

// Parses and checks `source`. Empty result = a script that may run. A syntax
// error ends the parse, so it comes alone; the checker reports all it finds.
// `bundled` lists the package's files (for fint); null skips that check.
// fbnd() paths are not checked against a bundle: it is optional.
QList<Issue> parse(const QByteArray &source, Script *out, const QStringList *bundled = nullptr);

// _BUNDLE for the main bundle (""), _BUNDLE_GRAY for "gray".
QByteArray bundleVar(const QString &name);

// A checked path argument, relative to the working folder and normalised:
// no "." parts, no trailing slash, "" for the folder itself. A path that is
// only read may name the game file; one that is written may not.
enum class PathUse { Read, Write };
std::optional<QString> checkPath(const QByteArray &path, PathUse use, QString *why);
// A single folder name, for workdir().
QString workdirError(const QByteArray &name);

// The file name a fget resource lands under; "" for a release asset (its name
// is known once the release is), nullopt with *why if the resource is wrong.
std::optional<QString> resourceName(const QByteArray &resource, const QByteArray &strategy, QString *why);

// A release resource "owner/repo[@tag] glob" taken apart.
struct ReleaseRef {
    QString repo, tag, glob;
};
std::optional<ReleaseRef> parseRelease(const QByteArray &resource);

// Text from a script or an archive made safe for a terminal: bytes that are
// not UTF-8, control characters and direction overrides are shown as \xHH, so
// nothing can rewrite a line already on screen. `lines` keeps line breaks.
QString cleanText(const QByteArray &bytes, bool lines = false);

// The fixed compression words of pack(); true if `word` is one.
bool isPackLevel(const QByteArray &word);

// Where a json assignment lands in the schema of trebucket.json.
struct JsonTarget {
    QJsonObject node;        // what the schema says of it
    QString label;           // json['versions'][1]['id']
    QStringList shape;       // versions, #, id: keys, with every number as "#"
};
std::optional<JsonTarget> jsonTarget(const std::vector<JsonKey> &keys, Issue *why);
// What is wrong with the value of an assignment; "" if nothing is. Against
// the schema, plus what no schema says: text a viewer can trust, and paths
// that stay in the game's folder.
QString jsonValueError(const JsonTarget &t, const QJsonValue &v);
// What is wrong with text going into the entry; "" if nothing is.
QString jsonTextError(const QByteArray &text);
// True for what the game runs: these must be constants, so that inspect can
// list all of it from the script alone.
bool jsonRuns(const QStringList &shape);
// A number literal; undefined if it is too large to be exact.
QJsonValue jsonNumber(const QByteArray &text);

// A hash verify() takes: "sha256:" (the file's bytes) or "disc-sha256:"
// (a disc's data track), which ask when nothing matches, or
// "discfs-sha256:" (the files on a disc, optionally "+audio:" and the
// audible length of each audio track in seconds), which never asks, nor
// does "redbook:" and those lengths alone (the audio, any data track).
bool validHash(const QString &h);
bool silentHash(const QString &h);

} // namespace tb::projectile
