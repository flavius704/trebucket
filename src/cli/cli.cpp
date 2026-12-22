// SPDX-License-Identifier: EUPL-1.2
#include "cli.h"
#include "mcp.h"
#include "projectilehost.h"

#include "core/archive.h"
#include "core/bps.h"
#include "core/rtpatch.h"
#include "core/build.h"
#include "core/convert.h"
#include "core/datastore.h"
#include "core/disc.h"
#include "core/discs.h"
#include "core/floppy.h"
#include "core/game.h"
#include "core/hash.h"
#include "core/jsonpath.h"
#include "core/launchspec.h"
#include "core/library.h"
#include "core/libs.h"
#include "core/localcopy.h"
#include "core/lock.h"
#include "core/migrate.h"
#include "core/padmap.h"
#include "core/gamenetwork.h"
#include "core/players.h"
#include "core/patch.h"
#include "core/profiles.h"
#include "core/projectile.h"
#include "core/projectilerun.h"
#include "core/process.h"
#include "core/schema.h"
#include "core/settings.h"
#include "core/supervisor.h"
#include "core/util.h"
#include "core/validate.h"
#include "core/wineprefix.h"
#ifdef TREBUCKET_HAVE_SDL
#include "pad/padmonitor.h"
#include "pad/sdlreader.h"
#include "shared/quitsignals.h"
#endif
#include "serve/http.h"
#include "serve/serve.h"
#include "remote/remote.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QRegularExpression>
#include <QSet>
#include <QThread>
#include <QTimer>
#include <QUrl>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <algorithm>
#include <cmath>
#include <termios.h>
#include <sys/wait.h>
#include <unistd.h>

namespace tb {

QString guiSocketPath() { return runtimeDir() + QStringLiteral("/gui.sock"); }

namespace cli {

namespace {

enum Rc { Ok = 0, Error = 1, Usage = 2, NotFound = 3, Locked = 4, Invalid = 5, NeedsAnswer = 6 };

void writeOut(const QByteArray &b)
{
    fwrite(b.constData(), 1, size_t(b.size()), stdout);
    fflush(stdout);
}
void writeErr(const QByteArray &b)
{
    fwrite(b.constData(), 1, size_t(b.size()), stderr);
    fflush(stderr);
}
void outLine(const QString &s) { writeOut(s.toUtf8() + '\n'); }
void errLine(const QString &s) { writeErr(s.toUtf8() + '\n'); }

QString shellQuote(const QString &s)
{
    if (s.isEmpty())
        return QStringLiteral("''");
    static const QString safe = QStringLiteral("@%+=:,./-_");
    bool plain = true;
    for (QChar c : s)
        if (!(c.isLetterOrNumber() && c.unicode() < 128) && !safe.contains(c))
            plain = false;
    if (plain)
        return s;
    QString q = s;
    q.replace(QLatin1String("'"), QLatin1String("'\\''"));
    return QLatin1Char('\'') + q + QLatin1Char('\'');
}

QString shellQuote(const QStringList &argv)
{
    QStringList out;
    for (const QString &a : argv)
        out << shellQuote(a);
    return out.join(QLatin1Char(' '));
}

QString jsonText(const QJsonValue &v)
{
    if (v.isString())
        return v.toString();
    return QString::fromUtf8(toJson(v, true));
}

// trebucket.json for a read-modify-write: upgraded to the current schema, so
// what is written back is current. A file newer than this build is refused.
std::optional<QJsonObject> readGameDoc(const QString &path, QString *err)
{
    auto doc = readJsonObject(path, err);
    if (doc && !migrateDocument(*doc, err))
        return std::nullopt;
    return doc;
}

// ---- verify -------------------------------------------------------------------

// Every layer gets a content hash (its files after strip/include/exclude);
// archive layers also get the sha256 of the archive and a test read of every
// entry. A sha256 mismatch with matching content is a repack: fine, and
// --store updates the sha256 without --force.
struct LayerCheck {
    int layer;
    bool archive;
    QStringList extractor;   // unpacked by this program: only the sha256 is checked
    QString path, sha, expected, content, expectedContent;
    bool shaMatch = true, contentMatch = true, repacked = false;
    ExtractResult test;
    bool ok() const { return test.ok && contentMatch && (shaMatch || repacked); }
    bool changed() const { return (archive && expected != sha) || (extractor.isEmpty() && expectedContent != content); }
};

// Results per archive file and per (file, mapping), so `verify --all` reads
// an archive shared by several versions or games once.
struct VerifyCache {
    QHash<QString, QString> sha;
    struct Read { ExtractResult test; QString content; };
    QHash<QString, Read> reads;
};

// ---- argument parsing -------------------------------------------------------

const QSet<QString> &valueOptions()
{
    static const QSet<QString> s{QStringLiteral("filter"), QStringLiteral("columns"), QStringLiteral("title"),
                                 QStringLiteral("template"), QStringLiteral("patch"), QStringLiteral("output"),
                                 QStringLiteral("id"), QStringLiteral("timeout"), QStringLiteral("label"),
                                 QStringLiteral("from"), QStringLiteral("source"), QStringLiteral("executable"),
                                 QStringLiteral("listen"), QStringLiteral("as"), QStringLiteral("players"),
                                 QStringLiteral("into"), QStringLiteral("accept"), QStringLiteral("answer"),
                                 QStringLiteral("file"), QStringLiteral("drive"), QStringLiteral("network")};
    return s;
}

const QSet<QString> &globalOptions()
{
    static const QSet<QString> s{QStringLiteral("json"), QStringLiteral("yes"), QStringLiteral("dry-run"),
                                 QStringLiteral("help")};
    return s;
}

// Options each command accepts besides the global ones.
QSet<QString> commandOptions(const QString &cmd)
{
    static const QHash<QString, QStringList> t{
        {QStringLiteral("list"), {QStringLiteral("filter"), QStringLiteral("columns")}},
        {QStringLiteral("show"), {}},
        {QStringLiteral("add"), {}},
        {QStringLiteral("new"), {QStringLiteral("title"), QStringLiteral("template"), QStringLiteral("id"),
                                 QStringLiteral("source"), QStringLiteral("executable"), QStringLiteral("force"),
                                 QStringLiteral("no-keep-build")}},
        {QStringLiteral("remove"), {}},
        {QStringLiteral("get"), {}},
        {QStringLiteral("set"), {QStringLiteral("force"), QStringLiteral("delete")}},
        {QStringLiteral("edit"), {QStringLiteral("patch"), QStringLiteral("force")}},
        {QStringLiteral("version"), {QStringLiteral("from"), QStringLiteral("label"), QStringLiteral("patch"),
                                     QStringLiteral("force"), QStringLiteral("no-keep-build")}},
        {QStringLiteral("build"), {QStringLiteral("all"), QStringLiteral("force"), QStringLiteral("detach")}},
        {QStringLiteral("validate"), {QStringLiteral("all")}},
        {QStringLiteral("migrate"), {QStringLiteral("all")}},
        {QStringLiteral("schema"), {}},
        {QStringLiteral("cmdline"), {}},
        {QStringLiteral("launch"), {QStringLiteral("wait"), QStringLiteral("detach"), QStringLiteral("foreground"),
                                    QStringLiteral("events"), QStringLiteral("update"), QStringLiteral("players"),
                                    QStringLiteral("network")}},
        {QStringLiteral("remote"), {QStringLiteral("clear"), QStringLiteral("key"), QStringLiteral("delete"),
                                    QStringLiteral("check")}},
        {QStringLiteral("running"), {}},
        {QStringLiteral("stop"), {QStringLiteral("timeout")}},
        {QStringLiteral("disc"), {QStringLiteral("drive")}},
        {QStringLiteral("data"), {QStringLiteral("list"), QStringLiteral("diff"), QStringLiteral("reset")}},
        {QStringLiteral("verify"), {QStringLiteral("store"), QStringLiteral("force"), QStringLiteral("all")}},
        {QStringLiteral("prefix"), {QStringLiteral("path"), QStringLiteral("reset"), QStringLiteral("force")}},
        {QStringLiteral("logs"), {QStringLiteral("last")}},
        {QStringLiteral("pad"), {}},
        {QStringLiteral("convert"), {QStringLiteral("output")}},
        {QStringLiteral("projectile"), {QStringLiteral("into"), QStringLiteral("fetch"), QStringLiteral("from"),
                                        QStringLiteral("accept"), QStringLiteral("answer"), QStringLiteral("file"),
                                        QStringLiteral("events")}},
        {QStringLiteral("lib"), {QStringLiteral("force")}},
        {QStringLiteral("patch"), {QStringLiteral("bps"), QStringLiteral("output"), QStringLiteral("force"), QStringLiteral("as")}},
        {QStringLiteral("help"), {}},
        {QStringLiteral("import-dbgl"), {}},
        {QStringLiteral("config"), {QStringLiteral("reset"), QStringLiteral("use-existing"), QStringLiteral("replace"),
                                    QStringLiteral("delete")}},
        {QStringLiteral("mcp"), {QStringLiteral("http"), QStringLiteral("listen"), QStringLiteral("new"), QStringLiteral("ha")}},
        {QStringLiteral("serve"), {QStringLiteral("listen"), QStringLiteral("no-http"), QStringLiteral("no-sessions"),
                                   QStringLiteral("quiet"), QStringLiteral("new"), QStringLiteral("delete"), QStringLiteral("ha")}},
        {QStringLiteral("kiosk"), {QStringLiteral("windowed")}},
        {QStringLiteral("sync"), {QStringLiteral("light"), QStringLiteral("use-local"), QStringLiteral("keep")}},
        {QStringLiteral("profile"), {QStringLiteral("id"), QStringLiteral("admin"), QStringLiteral("password-stdin"),
                                     QStringLiteral("clear"), QStringLiteral("off"), QStringLiteral("local")}},
    };
    const QStringList l = t.value(cmd);
    return QSet<QString>(l.begin(), l.end());
}

struct Args {
    QString command;
    QStringList pos;
    QSet<QString> flags;
    QHash<QString, QString> opts;       // the last value of each
    QHash<QString, QStringList> every;  // all of them, for those that repeat

    bool flag(const char *n) const { return flags.contains(QLatin1String(n)); }
    bool has(const char *n) const { return opts.contains(QLatin1String(n)); }
    QString opt(const char *n) const { return opts.value(QLatin1String(n)); }
    QStringList all(const char *n) const { return every.value(QLatin1String(n)); }
};

bool parseArgs(const QStringList &argv, Args *a, QString *err)
{
    bool endOfOpts = false;
    for (int i = 0; i < argv.size(); ++i) {
        const QString &s = argv.at(i);
        if (!endOfOpts && s == QLatin1String("--")) {
            endOfOpts = true;
            continue;
        }
        if (!endOfOpts && (s == QLatin1String("-h"))) {
            a->flags.insert(QStringLiteral("help"));
            continue;
        }
        if (!endOfOpts && s.startsWith(QLatin1String("--")) && s.size() > 2) {
            QString name = s.mid(2), value;
            bool hasValue = false;
            const int eq = name.indexOf(QLatin1Char('='));
            if (eq >= 0) {
                value = name.mid(eq + 1);
                name = name.left(eq);
                hasValue = true;
            }
            if (valueOptions().contains(name)) {
                if (!hasValue) {
                    if (i + 1 >= argv.size()) {
                        *err = QStringLiteral("--%1 needs a value").arg(name);
                        return false;
                    }
                    value = argv.at(++i);
                }
                a->opts.insert(name, value);
                a->every[name] << value;
            } else {
                if (hasValue) {
                    *err = QStringLiteral("--%1 takes no value").arg(name);
                    return false;
                }
                a->flags.insert(name);
            }
            continue;
        }
        if (!endOfOpts && s.startsWith(QLatin1Char('-')) && s.size() > 1 && s != QLatin1String("-")) {
            *err = QStringLiteral("unknown option %1").arg(s);
            return false;
        }
        if (a->command.isEmpty())
            a->command = s;
        else
            a->pos << s;
    }
    if (a->command.isEmpty())
        return true;
    const QSet<QString> allowed = commandOptions(a->command);
    for (const QString &f : a->flags)
        if (!globalOptions().contains(f) && !allowed.contains(f)) {
            *err = QStringLiteral("unknown option --%1 for '%2'").arg(f, a->command);
            return false;
        }
    for (auto it = a->opts.cbegin(); it != a->opts.cend(); ++it)
        if (!allowed.contains(it.key())) {
            *err = QStringLiteral("unknown option --%1 for '%2'").arg(it.key(), a->command);
            return false;
        }
    return true;
}

// ---- the commands ---------------------------------------------------------

struct Target {
    Game g;
    std::optional<Version> v;
    QString versionId;           // as given after ':' (empty if none)
    bool explicitVersion = false;
};

class Cli {
public:
    explicit Cli(Args a) : a(std::move(a)) {}
    int run();

private:
    Args a;
    Library lib;

    bool json() const { return a.flag("json"); }
    bool dryRun() const { return a.flag("dry-run"); }

    int fail(int rc, const QString &code, const QString &message);
    int usage(const QString &message) { return fail(Usage, QStringLiteral("usage"), message); }
    void print(const QJsonValue &v) { writeOut(toJson(v, false)); }
    void warn(const QString &w) const
    {
        if (!a.flag("json"))
            errLine(QStringLiteral("warning: ") + w);
    }
    int needPos(int min, int max, const QString &synopsis);

    // Resolves "<game>[:<version>]". With wantVersion the version (explicit
    // or default) must exist.
    int resolve(const QString &ref, bool wantVersion, Target *t);
    int checkGame(const Game &g);
    int writeDoc(Game &g, const std::function<bool(QJsonObject &, QString *, int *)> &change,
                 QJsonObject extra = QJsonObject());

    int cmdList();
    int cmdShow();
    int cmdAdd();
    int cmdNew();
    int cmdRemove();
    int cmdGet();
    int cmdSet();
    int cmdEdit();
    int cmdVersion();
    int cmdValidate();
    int cmdSchema();
    int cmdMigrate();
    int cmdVerifyAll();
    int checkLayers(const Game &g, const Version &v, QList<LayerCheck> *checks, VerifyCache *cache, QString *code,
                    QString *err);
    int cmdCmdline();
    int cmdLaunch();
    int cmdRunning();
    int cmdStop();
    int cmdDisc();
    int cmdData();
    int cmdVerify();
    int cmdPrefix();
    int cmdLogs();
    int cmdPad();
    int cmdConvert();
    int cmdProjectile();
    int cmdLib();
    int projectileInspect();
    int projectileApply();
    int projectileHash();
    int projectileHashCompare();
    int openProjectile(const QString &path, projectile::Package *out);
    int cmdPatch();
    int cmdPatchText();
    int cmdConfig();
    int cmdMcp();
    int cmdServe();
    int cmdKioskVolume();
    int cmdProfile();
    int cmdBuild();
    int cmdSync();
    int cmdRemote();
    int remoteFail(const remote::Error &e);

    int launchViaGui(const Target &t, bool *handled, const QStringList &players = {}, std::optional<bool> network = {});
    int launchSupervised(const Target &t, bool detach, bool buildOnly = false, bool update = false,
                         const QStringList &players = {}, std::optional<bool> network = {});
    int relayEvent(const QJsonObject &ev, QJsonObject *ended);
    // Usage error when profiles are in use but none is picked here.
    int needProfile();
};

int Cli::needProfile()
{
    if (const QString p = profileProblem(); !p.isEmpty())
        return fail(Usage, QStringLiteral("no_profile"), p);
    return Ok;
}

// A JSON string, or null when empty.
static QJsonValue nullIfEmpty(const QString &s) { return s.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(s); }

// " for <profile>" when a run lock belongs to one: for messages.
QString forProfile(const RunInfo &r)
{
    return r.profile.isEmpty() ? QString() : QStringLiteral(" for ") + r.profile;
}

int Cli::fail(int rc, const QString &code, const QString &message)
{
    if (json())
        writeErr(toJson(QJsonValue(QJsonObject{{QStringLiteral("error"), code}, {QStringLiteral("message"), message}}),
                        true)
                 + '\n');
    else
        errLine(QStringLiteral("trebucket: ") + message);
    return rc;
}

int Cli::needPos(int min, int max, const QString &synopsis)
{
    if (a.pos.size() < min || (max >= 0 && a.pos.size() > max))
        return usage(QStringLiteral("usage: trebucket %1").arg(synopsis));
    return Ok;
}

int Cli::checkGame(const Game &g)
{
    if (g.missing)
        return fail(NotFound, QStringLiteral("missing"),
                    QStringLiteral("game folder %1 is missing or has no trebucket.json").arg(g.folder));
    if (!g.loadError.isEmpty())
        return fail(Invalid, QStringLiteral("invalid_json"), g.loadError);
    return Ok;
}

int Cli::resolve(const QString &ref, bool wantVersion, Target *t)
{
    QString err;
    Library::ResolveError code = Library::ResolveError::None;
    auto g = lib.resolve(ref, &err, &code, true);
    if (!g) {
        const int colon = ref.lastIndexOf(QLatin1Char(':'));
        if (colon > 0) {
            QString err2;
            Library::ResolveError code2 = Library::ResolveError::None;
            g = lib.resolve(ref.left(colon), &err2, &code2, true);
            if (g) {
                t->versionId = ref.mid(colon + 1);
                t->explicitVersion = true;
            } else {
                err = err2;
                code = code2;
            }
        }
    }
    if (!g)
        return fail(NotFound, code == Library::ResolveError::Ambiguous ? QStringLiteral("ambiguous") : QStringLiteral("not_found"),
                    err);
    t->g = *g;
    if (const int rc = checkGame(t->g))
        return rc;
    if (t->explicitVersion && t->versionId.isEmpty())
        return usage(QStringLiteral("empty version after ':' in %1").arg(ref));
    if (wantVersion || t->explicitVersion) {
        const QString vid = t->explicitVersion ? t->versionId : t->g.defaultVersionId();
        t->v = t->g.version(vid);
        if (!t->v && wantVersion) {
            QStringList ids;
            for (const Version &v : t->g.versions())
                ids << v.id;
            return fail(NotFound, QStringLiteral("no_version"),
                        QStringLiteral("%1 has no version '%2' (versions: %3)")
                            .arg(t->g.id(), vid, ids.join(QLatin1String(", "))));
        }
    }
    return Ok;
}

// Read-modify-write of trebucket.json under its write lock. `change` edits
// the document (and may set an exit code). Validation errors block unless
// --force. --dry-run prints the diff only.
int Cli::writeDoc(Game &g, const std::function<bool(QJsonObject &, QString *, int *)> &change, QJsonObject extra)
{
    QString err;
    std::unique_ptr<FileLock> lk;
    if (!dryRun()) {
        lk = lockForWrite(g.filePath(), &err);
        if (!lk)
            return fail(Error, QStringLiteral("lock_failed"), err);
    }
    const auto fresh = readGameDoc(g.filePath(), &err);
    if (!fresh)
        return fail(Error, QStringLiteral("read_failed"), err);
    QJsonObject doc = *fresh;
    int rc = Error;
    if (!change(doc, &err, &rc))
        return fail(rc, rc == NotFound ? QStringLiteral("not_found") : rc == Usage ? QStringLiteral("usage") : QStringLiteral("error"), err);

    const QJsonArray diff = jsonDiff(*fresh, doc);
    ValidateOptions vo;
    vo.otherIds = lib.ids(g.folder);
    vo.checkFiles = false;
    const Issues blocking = validateDocument(doc, g.folder, vo);
    vo.checkFiles = true;
    Issues all = validateDocument(doc, g.folder, vo);
    QJsonArray issues;
    for (const Issue &i : all)
        issues.append(i.toJson());
    // Issues that only the file checks found are reported, but do not block.
    const bool blocked = hasErrors(blocking);

    QJsonObject res = extra;
    res.insert(QStringLiteral("game"), doc.value(QLatin1String("id")).toString());
    res.insert(QStringLiteral("file"), g.filePath());
    res.insert(QStringLiteral("changed"), !diff.isEmpty());
    res.insert(QStringLiteral("diff"), diff);
    res.insert(QStringLiteral("issues"), issues);
    if (dryRun())
        res.insert(QStringLiteral("dryRun"), true);

    if (blocked && !a.flag("force") && !dryRun()) {
        if (json())
            print(res);
        QStringList msgs;
        for (const Issue &i : blocking)
            if (i.level == Issue::Error)
                msgs << (i.path.isEmpty() ? i.message : i.path + QStringLiteral(": ") + i.message);
        return fail(Invalid, QStringLiteral("validation_failed"),
                    QStringLiteral("not saved, the result would be invalid (use --force to save anyway):\n  ")
                        + msgs.join(QLatin1String("\n  ")));
    }
    if (!dryRun() && !diff.isEmpty()) {
        if (!atomicWrite(g.filePath(), toJson(doc), &err))
            return fail(Error, QStringLiteral("write_failed"), err);
        g.doc = doc;
    }
    if (json()) {
        print(res);
    } else {
        if (diff.isEmpty())
            outLine(QStringLiteral("no change"));
        for (const QJsonValue &d : diff) {
            const QJsonObject o = d.toObject();
            const QString p = o.value(QLatin1String("path")).toString();
            if (!o.contains(QLatin1String("old")))
                outLine(QStringLiteral("+ %1 = %2").arg(p, jsonText(o.value(QLatin1String("new")))));
            else if (!o.contains(QLatin1String("new")))
                outLine(QStringLiteral("- %1 (was %2)").arg(p, jsonText(o.value(QLatin1String("old")))));
            else
                outLine(QStringLiteral("~ %1: %2 -> %3")
                            .arg(p, jsonText(o.value(QLatin1String("old"))), jsonText(o.value(QLatin1String("new")))));
        }
        for (const Issue &i : all)
            warn(QStringLiteral("%1%2").arg(i.path.isEmpty() ? QString() : i.path + QStringLiteral(": "), i.message));
        if (dryRun())
            outLine(QStringLiteral("(dry run: nothing written)"));
    }
    return dryRun() && blocked ? Invalid : Ok;
}

// ---- list / show ------------------------------------------------------------

QJsonObject gameRow(const Game &g, const QSet<QString> &runningFolders)
{
    QJsonObject r;
    r.insert(QStringLiteral("folder"), g.folder);
    r.insert(QStringLiteral("missing"), g.missing);
    if (g.offline)
        r.insert(QStringLiteral("offline"), true);
    if (!g.loadError.isEmpty())
        r.insert(QStringLiteral("loadError"), g.loadError);
    if (g.missing || !g.loadError.isEmpty()) {
        r.insert(QStringLiteral("id"), QJsonValue::Null);
        r.insert(QStringLiteral("title"), QFileInfo(g.folder).fileName());
        return r;
    }
    r.insert(QStringLiteral("id"), g.id());
    r.insert(QStringLiteral("title"), g.title());
    for (const char *k : {"developer", "publisher", "genre", "platform", "status"})
        r.insert(QLatin1String(k), g.str(k));
    r.insert(QStringLiteral("year"), g.doc.value(QLatin1String("year")).isDouble() ? g.doc.value(QLatin1String("year")) : QJsonValue(QJsonValue::Null));
    r.insert(QStringLiteral("favourite"), g.doc.value(QLatin1String("favourite")).toBool());
    QJsonArray vids;
    for (const Version &v : g.versions())
        vids.append(v.id);
    r.insert(QStringLiteral("versions"), vids);
    r.insert(QStringLiteral("defaultVersion"), g.defaultVersionId());
    r.insert(QStringLiteral("runner"), g.runnerSummary());
    r.insert(QStringLiteral("source"), g.sourceSummary());
    r.insert(QStringLiteral("playSeconds"), double(g.stats.totalSeconds()));
    r.insert(QStringLiteral("lastPlayed"), g.stats.lastPlayed().isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(g.stats.lastPlayed()));
    r.insert(QStringLiteral("running"), runningFolders.contains(g.folder));
    if (g.doc.contains(QLatin1String("custom")))
        r.insert(QStringLiteral("custom"), g.doc.value(QLatin1String("custom")));
    return r;
}

QString cellText(const QJsonValue &v, const QString &col)
{
    if (v.isNull() || v.isUndefined())
        return QString();
    if (col == QLatin1String("playSeconds"))
        return formatDuration(v.toInteger());
    if (col == QLatin1String("lastPlayed"))
        return v.toString().left(10);
    if (v.isBool())
        return v.toBool() ? QStringLiteral("yes") : QString();
    if (v.isDouble())
        return QString::number(v.toDouble(), 'g', 12);
    if (v.isArray()) {
        QStringList l;
        for (const QJsonValue &x : v.toArray())
            l << jsonText(x);
        return l.join(QLatin1Char(','));
    }
    return jsonText(v);
}

void printTable(const QStringList &headers, const QList<QStringList> &rows)
{
    QList<int> w;
    for (const QString &h : headers)
        w << int(h.size());
    for (const QStringList &r : rows)
        for (int i = 0; i < r.size() && i < w.size(); ++i)
            w[i] = qMax(w[i], qMin(int(r.at(i).size()), 60));
    auto line = [&](const QStringList &cells) {
        QString s;
        for (int i = 0; i < cells.size(); ++i) {
            QString c = cells.at(i);
            if (c.size() > 60)
                c = c.left(59) + QChar(0x2026);
            s += i + 1 < cells.size() ? c.leftJustified(w[i] + 2) : c;
        }
        while (s.endsWith(QLatin1Char(' ')))
            s.chop(1);
        outLine(s);
    };
    line(headers);
    for (const QStringList &r : rows)
        line(r);
}

int Cli::cmdList()
{
    if (const int rc = needPos(0, 0, QStringLiteral("list [--filter TEXT] [--columns a,b,...]")))
        return rc;
    QSet<QString> running;
    for (const SessionInfo &s : runningSessions())
        running.insert(s.gameFolder);
    const QString filter = a.opt("filter");
    QStringList cols = a.opt("columns").split(QLatin1Char(','), Qt::SkipEmptyParts);
    for (QString &c : cols)
        c = c.trimmed();

    QJsonArray rows;
    for (const Game &g : lib.loadGames()) {
        const QJsonObject r = gameRow(g, running);
        if (!filter.isEmpty()) {
            // Substring match on the text fields; "key=value" matches one field
            // (custom fields as custom.<name>).
            bool match = false;
            const int eq = filter.indexOf(QLatin1Char('='));
            if (eq > 0) {
                const auto v = jsonGet(r, filter.left(eq));
                match = v && cellText(*v, filter.left(eq)).contains(filter.mid(eq + 1), Qt::CaseInsensitive);
            } else {
                QStringList hay;
                for (const char *k : {"id", "title", "developer", "publisher", "genre", "platform", "status", "folder"})
                    hay << r.value(QLatin1String(k)).toString();
                hay << cellText(r.value(QLatin1String("year")), QString());
                for (const QJsonValue &c : r.value(QLatin1String("custom")).toObject())
                    hay << jsonText(c);
                match = hay.join(QLatin1Char('\n')).contains(filter, Qt::CaseInsensitive);
            }
            if (!match)
                continue;
        }
        if (!cols.isEmpty()) {
            QJsonObject sel;
            for (const QString &c : cols) {
                const auto v = jsonGet(r, c);
                sel.insert(c, v ? *v : QJsonValue(QJsonValue::Null));
            }
            sel.insert(QStringLiteral("folder"), r.value(QLatin1String("folder")));
            sel.insert(QStringLiteral("missing"), r.value(QLatin1String("missing")));
            rows.append(sel);
        } else {
            rows.append(r);
        }
    }
    if (json()) {
        print(rows);
        return Ok;
    }
    const QStringList show = cols.isEmpty() ? QStringList{QStringLiteral("id"), QStringLiteral("title"), QStringLiteral("year"),
                                                          QStringLiteral("runner"), QStringLiteral("versions"),
                                                          QStringLiteral("playSeconds"), QStringLiteral("lastPlayed")}
                                            : cols;
    QStringList headers;
    for (const QString &c : show)
        headers << (c == QLatin1String("playSeconds") ? QStringLiteral("played") : c);
    headers << QString();
    QList<QStringList> table;
    for (const QJsonValue &rv : rows) {
        const QJsonObject r = rv.toObject();
        QStringList cells;
        for (const QString &c : show) {
            const auto v = jsonGet(r, c);
            cells << (v ? cellText(*v, c) : QString());
        }
        QString mark;
        if (r.value(QLatin1String("missing")).toBool())
            mark = QStringLiteral("[missing: %1]").arg(r.value(QLatin1String("folder")).toString());
        else if (r.contains(QLatin1String("loadError")))
            mark = QStringLiteral("[invalid trebucket.json]");
        else if (r.value(QLatin1String("running")).toBool())
            mark = QStringLiteral("[running]");
        else if (r.value(QLatin1String("offline")).toBool())
            mark = QStringLiteral("[offline]");
        cells << mark;
        table << cells;
    }
    if (table.isEmpty()) {
        outLine(lib.folders.isEmpty() ? QStringLiteral("The library is empty. Add a game with: trebucket add <folder>")
                                      : QStringLiteral("No game matches."));
        return Ok;
    }
    printTable(headers, table);
    return Ok;
}

QJsonObject versionInfo(const Game &g, const Version &v)
{
    QJsonObject o;
    o.insert(QStringLiteral("id"), v.id);
    o.insert(QStringLiteral("label"), v.label);
    o.insert(QStringLiteral("default"), v.id == g.defaultVersionId());
    o.insert(QStringLiteral("runner"), v.runner);
    o.insert(QStringLiteral("mode"), v.sourceType);
    o.insert(QStringLiteral("source"), g.sourcePath(v));
    if (v.isLayered()) {
        QJsonArray layers;
        for (const Layer &l : v.layers) {
            QJsonObject lo{{QStringLiteral("type"), l.type}, {QStringLiteral("path"), g.layerPath(l)}};
            if (l.isLib()) {
                QString err;
                const auto info = findLib(l.lib, l.libVersion, &err);
                lo.insert(QStringLiteral("lib"), l.lib);
                lo.insert(QStringLiteral("version"), info ? info->version : l.libVersion);
                if (!info)
                    lo.insert(QStringLiteral("missing"), true);
            }
            if (!l.sha256.isEmpty())
                lo.insert(QStringLiteral("sha256"), l.sha256);
            if (!l.contentHash.isEmpty())
                lo.insert(QStringLiteral("contentHash"), l.contentHash);
            if (const QStringList x = layerExtractor(l); !x.isEmpty())
                lo.insert(QStringLiteral("extractor"), QJsonArray::fromStringList(x));
            if (l.strip > 0)
                lo.insert(QStringLiteral("strip"), l.strip);
            if (!l.into.isEmpty())
                lo.insert(QStringLiteral("into"), l.into);
            if (!l.include.isEmpty())
                lo.insert(QStringLiteral("include"), QJsonArray::fromStringList(l.include));
            if (!l.exclude.isEmpty())
                lo.insert(QStringLiteral("exclude"), QJsonArray::fromStringList(l.exclude));
            layers.append(lo);
        }
        o.insert(QStringLiteral("layers"), layers);
    }
    if (!v.patches.isEmpty()) {
        QJsonArray patches;
        for (const PatchRef &p : v.patches) {
            QJsonObject po{{QStringLiteral("path"), g.patchPath(p)}};
            if (isBpsPath(p.path))
                po.insert(QStringLiteral("file"), p.file);
            else if (!isRtpPath(p.path))
                po.insert(QStringLiteral("strip"), p.strip);
            else if (!p.skip.isEmpty())
                po.insert(QStringLiteral("skip"), QJsonArray::fromStringList(p.skip));
            patches.append(po);
        }
        o.insert(QStringLiteral("patches"), patches);
    }
    if (v.isArchive()) {
        QJsonArray dirs;
        for (const QString &d : g.dataDirs(v))
            dirs.append(QJsonObject{{QStringLiteral("path"), d},
                                    {QStringLiteral("exists"), QFileInfo(d).isDir()},
                                    {QStringLiteral("sharedWith"), QJsonArray::fromStringList(g.versionsUsingDataDir(d, v.id))}});
        o.insert(QStringLiteral("dataDirs"), dirs);
        o.insert(QStringLiteral("workRoot"), workRootFor(g, v));
    }
    if (v.isWine()) {
        const QString p = g.winePrefix(v);
        o.insert(QStringLiteral("winePrefix"), p);
        o.insert(QStringLiteral("winePrefixExists"), QFileInfo(p).isDir());
        o.insert(QStringLiteral("wineBinary"), resolveWineBinary(v.wine.binary));
    }
    const QString problem = runnerProblem(v);
    o.insert(QStringLiteral("runnerProblem"), problem.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(problem));
    const VersionStats st = g.stats.versions.value(v.id);
    o.insert(QStringLiteral("stats"), QJsonObject{{QStringLiteral("playSeconds"), double(st.playSeconds)},
                                                  {QStringLiteral("launches"), st.launches},
                                                  {QStringLiteral("lastPlayed"), st.lastPlayed.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(st.lastPlayed)}});
    return o;
}

int Cli::cmdShow()
{
    if (const int rc = needPos(1, 1, QStringLiteral("show <game>")))
        return rc;
    Target t;
    if (const int rc = resolve(a.pos.at(0), false, &t))
        return rc;
    const Game &g = t.g;
    QJsonObject running;
    for (const SessionInfo &s : runningSessions())
        if (s.gameFolder == g.folder)
            running = s.toJson();
    QJsonArray versions;
    for (const Version &v : g.versions())
        versions.append(versionInfo(g, v));
    QJsonObject o{{QStringLiteral("id"), g.id()},
                  {QStringLiteral("title"), g.title()},
                  {QStringLiteral("folder"), g.folder},
                  {QStringLiteral("file"), g.filePath()},
                  {QStringLiteral("inLibrary"), lib.folders.contains(g.folder)},
                  {QStringLiteral("offline"), g.offline},
                  {QStringLiteral("document"), g.doc},
                  {QStringLiteral("versions"), versions},
                  {QStringLiteral("stats"), g.stats.toJson()},
                  {QStringLiteral("profile"), nullIfEmpty(currentProfile())},
                  {QStringLiteral("running"), running.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(running)},
                  {QStringLiteral("paths"), QJsonObject{{QStringLiteral("logs"), g.logsDir()},
                                                        {QStringLiteral("cover"), g.coverDir()},
                                                        {QStringLiteral("screenshots"), g.screenshotsDir()},
                                                        {QStringLiteral("wineSaves"), g.wineSavesDir()}}}};
    if (json()) {
        print(o);
        return Ok;
    }
    outLine(QStringLiteral("%1  (%2)").arg(g.title(), g.id()));
    outLine(QStringLiteral("folder:   %1%2%3")
                .arg(g.folder, lib.folders.contains(g.folder) ? QString() : QStringLiteral("  (not in the library)"),
                     g.offline ? QStringLiteral("  (offline: read from the local copy)") : QString()));
    for (const char *k : {"developer", "publisher", "year", "genre", "platform", "status"}) {
        const QJsonValue v = g.doc.value(QLatin1String(k));
        if (!v.isUndefined() && !v.isNull() && !cellText(v, QString()).isEmpty())
            outLine(QStringLiteral("%1 %2").arg((QLatin1String(k) + QLatin1Char(':')).leftJustified(9), cellText(v, QString())));
    }
    const QJsonObject custom = g.doc.value(QLatin1String("custom")).toObject();
    for (auto it = custom.begin(); it != custom.end(); ++it)
        outLine(QStringLiteral("%1: %2").arg(it.key(), jsonText(it.value())));
    if (g.stats.totalSeconds() > 0)
        outLine(QStringLiteral("played:   %1, last %2").arg(formatDuration(g.stats.totalSeconds()), g.stats.lastPlayed().left(10)));
    if (!running.isEmpty())
        outLine(QStringLiteral("RUNNING:  version %1 since %2 (supervisor pid %3)")
                    .arg(running.value(QLatin1String("version")).toString(), running.value(QLatin1String("started")).toString())
                    .arg(running.value(QLatin1String("pid")).toInteger()));
    for (const QJsonValue &vv : versions) {
        const QJsonObject v = vv.toObject();
        outLine(QString());
        outLine(QStringLiteral("version %1%2%3").arg(v.value(QLatin1String("id")).toString(),
                                                    v.value(QLatin1String("label")).toString().isEmpty() ? QString() : QStringLiteral(" \"%1\"").arg(v.value(QLatin1String("label")).toString()),
                                                    v.value(QLatin1String("default")).toBool() ? QStringLiteral(" (default)") : QString()));
        outLine(QStringLiteral("  runner:  %1, %2 mode").arg(v.value(QLatin1String("runner")).toString(), v.value(QLatin1String("mode")).toString()));
        if (v.value(QLatin1String("runnerProblem")).isString())
            outLine(QStringLiteral("  CANNOT START HERE: %1").arg(v.value(QLatin1String("runnerProblem")).toString()));
        if (v.contains(QLatin1String("layers"))) {
            const QJsonArray ls = v.value(QLatin1String("layers")).toArray();
            for (int i = 0; i < ls.size(); ++i) {
                const QJsonObject lo = ls[i].toObject();
                QStringList extra;
                if (lo.contains(QLatin1String("strip")))
                    extra << QStringLiteral("strip %1").arg(lo.value(QLatin1String("strip")).toInt());
                if (lo.contains(QLatin1String("into")))
                    extra << QStringLiteral("into %1").arg(lo.value(QLatin1String("into")).toString());
                for (const char *k : {"include", "exclude"})
                    if (lo.contains(QLatin1String(k))) {
                        QStringList g;
                        for (const QJsonValue &x : lo.value(QLatin1String(k)).toArray())
                            g << x.toString();
                        extra << QStringLiteral("%1 %2").arg(QLatin1String(k), g.join(QLatin1Char(' ')));
                    }
                if (lo.contains(QLatin1String("lib")))
                    extra.prepend(lo.value(QLatin1String("missing")).toBool()
                                      ? QStringLiteral("library %1 %2, NOT INSTALLED").arg(lo.value(QLatin1String("lib")).toString(), lo.value(QLatin1String("version")).toString())
                                      : QStringLiteral("library %1 %2").arg(lo.value(QLatin1String("lib")).toString(), lo.value(QLatin1String("version")).toString()));
                outLine(QStringLiteral("  %1 %2 %3%4")
                            .arg(i == 0 ? QStringLiteral("layers: ") : QStringLiteral("        "))
                            .arg(i + 1)
                            .arg(lo.value(QLatin1String("path")).toString(),
                                 extra.isEmpty() ? QString() : QStringLiteral(" (%1)").arg(extra.join(QLatin1String("; ")))));
            }
        } else {
            outLine(QStringLiteral("  source:  %1").arg(v.value(QLatin1String("source")).toString()));
        }
        const QJsonArray ps = v.value(QLatin1String("patches")).toArray();
        for (int i = 0; i < ps.size(); ++i) {
            const QJsonObject po = ps[i].toObject();
            const int strip = po.value(QLatin1String("strip")).toInt(1);
            QStringList skip;
            for (const QJsonValue &s : po.value(QLatin1String("skip")).toArray())
                skip << s.toString();
            const QString extra = !skip.isEmpty() ? QStringLiteral(" (skip %1)").arg(skip.join(QLatin1String(", ")))
                                  : strip == 1    ? QString()
                                                  : QStringLiteral(" (strip %1)").arg(strip);
            outLine(QStringLiteral("  %1 %2 %3%4")
                        .arg(i == 0 ? QStringLiteral("patches:") : QStringLiteral("        "))
                        .arg(i + 1)
                        .arg(po.value(QLatin1String("path")).toString(), extra));
        }
        for (const QJsonValue &d : v.value(QLatin1String("dataDirs")).toArray()) {
            const QJsonObject dd = d.toObject();
            QStringList shared;
            for (const QJsonValue &s : dd.value(QLatin1String("sharedWith")).toArray())
                shared << s.toString();
            outLine(QStringLiteral("  data:    %1%2").arg(dd.value(QLatin1String("path")).toString(),
                                                          shared.isEmpty() ? QString() : QStringLiteral("  (shared with %1)").arg(shared.join(QLatin1String(", ")))));
        }
        if (v.contains(QLatin1String("winePrefix")))
            outLine(QStringLiteral("  prefix:  %1%2").arg(v.value(QLatin1String("winePrefix")).toString(),
                                                         v.value(QLatin1String("winePrefixExists")).toBool() ? QString() : QStringLiteral("  (not created yet)")));
        const QJsonObject st = v.value(QLatin1String("stats")).toObject();
        if (st.value(QLatin1String("launches")).toInt() > 0)
            outLine(QStringLiteral("  played:  %1 in %2 launches").arg(formatDuration(st.value(QLatin1String("playSeconds")).toInteger())).arg(st.value(QLatin1String("launches")).toInt()));
    }
    const QString notes = g.str("notes");
    if (!notes.isEmpty()) {
        outLine(QString());
        outLine(notes.trimmed());
    }
    return Ok;
}

// ---- add / new / remove -------------------------------------------------------

int Cli::cmdAdd()
{
    if (const int rc = needPos(1, 1, QStringLiteral("add <folder>")))
        return rc;
    const QString folder = canonicalFolder(a.pos.at(0));
    if (!QFileInfo(folder).isDir())
        return fail(NotFound, QStringLiteral("not_found"), QStringLiteral("no such folder: %1").arg(folder));
    if (!QFileInfo::exists(folder + QLatin1Char('/') + QLatin1String(kGameFile)))
        return fail(NotFound, QStringLiteral("no_metadata"),
                    QStringLiteral("%1 has no trebucket.json; create one with: trebucket new %2 --title \"...\"")
                        .arg(folder, shellQuote(folder)));
    const Game g = Game::load(folder);
    if (!g.loadError.isEmpty())
        return fail(Invalid, QStringLiteral("invalid_json"), g.loadError);
    for (const QString &f : lib.folders)
        if (canonicalFolder(f) == folder) {
            QJsonObject o{{QStringLiteral("added"), false}, {QStringLiteral("id"), g.id()}, {QStringLiteral("folder"), folder}};
            if (json())
                print(o);
            else
                outLine(QStringLiteral("%1 is already in the library (%2)").arg(folder, g.id()));
            return Ok;
        }
    ValidateOptions vo;
    vo.otherIds = lib.ids();
    const Issues issues = validateGame(g, vo);
    for (const Issue &i : issues)
        if (i.level == Issue::Error && i.path == QLatin1String("id") && vo.otherIds.contains(g.id()))
            return fail(Invalid, QStringLiteral("duplicate_id"),
                        QStringLiteral("the id '%1' is already used in the library; change it first: trebucket set %2 id NEW-ID")
                            .arg(g.id(), shellQuote(folder)));
    QJsonArray ia;
    for (const Issue &i : issues)
        ia.append(i.toJson());
    if (!dryRun()) {
        QString err;
        const bool ok = Library::modify([&](QStringList &fs) {
            for (const QString &f : fs)
                if (canonicalFolder(f) == folder)
                    return false;
            fs << folder;
            return true;
        }, &err);
        if (!ok && !err.isEmpty())
            return fail(Error, QStringLiteral("write_failed"), err);
    }
    QJsonObject o{{QStringLiteral("added"), true}, {QStringLiteral("id"), g.id()}, {QStringLiteral("folder"), folder},
                  {QStringLiteral("issues"), ia}};
    if (dryRun())
        o.insert(QStringLiteral("dryRun"), true);
    if (json()) {
        print(o);
    } else {
        outLine(QStringLiteral("%1 %2 (%3)").arg(dryRun() ? QStringLiteral("would add") : QStringLiteral("added"), g.id(), folder));
        for (const Issue &i : issues)
            warn(QStringLiteral("%1%2").arg(i.path.isEmpty() ? QString() : i.path + QStringLiteral(": "), i.message));
    }
    return Ok;
}

QString guessExe(const QString &folder, const QStringList &suffixes)
{
    QStringList found;
    for (const QFileInfo &fi : QDir(folder).entryInfoList(QDir::Files))
        for (const QString &s : suffixes)
            if (fi.fileName().endsWith(s, Qt::CaseInsensitive) && !fi.fileName().startsWith(QLatin1String("unins"), Qt::CaseInsensitive)
                && !fi.fileName().contains(QLatin1String("setup"), Qt::CaseInsensitive))
                found << fi.fileName();
    return found.size() == 1 ? found.first() : QString();
}

int Cli::cmdNew()
{
    if (const int rc = needPos(1, 1, QStringLiteral("new <folder> --title T [--template wine|dosbox-x|native|custom] [--id ID] [--source PATH] [--executable PROG]")))
        return rc;
    if (!a.has("title") || a.opt("title").trimmed().isEmpty())
        return usage(QStringLiteral("new needs --title"));
    const QString folder = canonicalFolder(a.pos.at(0));
    if (!QFileInfo(folder).isDir())
        return fail(NotFound, QStringLiteral("not_found"), QStringLiteral("no such folder: %1").arg(folder));
    const QString file = folder + QLatin1Char('/') + QLatin1String(kGameFile);
    if (QFileInfo::exists(file))
        return fail(Error, QStringLiteral("exists"),
                    QStringLiteral("%1 already exists; add it with: trebucket add %2").arg(file, shellQuote(folder)));
    const QString tmpl = a.has("template") ? a.opt("template") : QStringLiteral("native");
    if (!QStringList{QStringLiteral("wine"), QStringLiteral("dosbox-x"), QStringLiteral("native"), QStringLiteral("custom")}.contains(tmpl))
        return usage(QStringLiteral("unknown template '%1' (wine, dosbox-x, native, custom)").arg(tmpl));

    const QString title = a.opt("title").trimmed();
    QString id;
    if (a.has("id")) {
        id = a.opt("id");
        if (lib.ids(folder).contains(id))
            return fail(Invalid, QStringLiteral("duplicate_id"), QStringLiteral("the id '%1' is already used in the library").arg(id));
    } else {
        id = lib.uniqueId(slugify(title), folder);
    }

    // Source: a folder (default: the game folder) or a .zip/.7z archive.
    QJsonObject source{{QStringLiteral("type"), QStringLiteral("folder")}, {QStringLiteral("path"), QStringLiteral(".")}};
    QString sourceDir = folder;
    if (a.has("source")) {
        const QString abs = resolvePath(folder, expandTilde(a.opt("source")));
        const QString asWritten = isInside(abs, folder) ? relativeTo(abs, folder) : abs;
        const bool isArc = isArchiveFileName(abs);
        source = QJsonObject{{QStringLiteral("type"), isArc ? QStringLiteral("archive") : QStringLiteral("folder")},
                             {QStringLiteral("path"), asWritten.isEmpty() ? QStringLiteral(".") : asWritten}};
        sourceDir = isArc ? QString() : abs;
    }

    QJsonObject v{{QStringLiteral("id"), QStringLiteral("main")}, {QStringLiteral("runner"), tmpl}};
    QString exe = a.opt("executable");
    if (tmpl == QLatin1String("wine")) {
        if (exe.isEmpty() && !sourceDir.isEmpty())
            exe = guessExe(sourceDir, {QStringLiteral(".exe")});
        v.insert(QStringLiteral("executable"), exe.isEmpty() ? QStringLiteral("game.exe") : exe);
        v.insert(QStringLiteral("wine"), QJsonObject{{QStringLiteral("prefix"), QStringLiteral("game")},
                                                     {QStringLiteral("arch"), QStringLiteral("win64")}});
    } else if (tmpl == QLatin1String("dosbox-x")) {
        if (exe.isEmpty() && !sourceDir.isEmpty())
            exe = guessExe(sourceDir, {QStringLiteral(".exe"), QStringLiteral(".com"), QStringLiteral(".bat")});
        v.insert(QStringLiteral("executable"), QStringLiteral("dosbox-x"));
        QJsonArray args{QStringLiteral("-fastlaunch"), QStringLiteral("-c"), QStringLiteral("MOUNT C \"{root}\""),
                        QStringLiteral("-c"), QStringLiteral("C:")};
        if (!exe.isEmpty())
            args << QStringLiteral("-c") << exe << QStringLiteral("-c") << QStringLiteral("EXIT");
        v.insert(QStringLiteral("arguments"), args);
    } else {
        if (exe.isEmpty() && !sourceDir.isEmpty())
            exe = guessExe(sourceDir, {QStringLiteral(".sh"), QStringLiteral(".x86_64"), QStringLiteral(".AppImage")});
        if (!exe.isEmpty() && !exe.contains(QLatin1Char('/')) && tmpl == QLatin1String("native"))
            exe = QStringLiteral("./") + exe;
        v.insert(QStringLiteral("executable"), exe.isEmpty() ? QStringLiteral("./start.sh") : exe);
    }
    v.insert(QStringLiteral("source"), source);
    // New versions keep their build (archive mode only).
    if (source.value(QLatin1String("type")).toString() == QLatin1String("archive"))
        v.insert(QStringLiteral("keepBuild"), !a.flag("no-keep-build"));

    QJsonObject doc{{QStringLiteral("schema"), kSchemaVersion},
                    {QStringLiteral("id"), id},
                    {QStringLiteral("title"), title},
                    {QStringLiteral("versions"), QJsonArray{v}}};

    ValidateOptions vo;
    vo.otherIds = lib.ids(folder);
    const Issues issues = validateDocument(doc, folder, vo);
    QJsonArray ia;
    for (const Issue &i : issues)
        ia.append(i.toJson());
    QJsonObject o{{QStringLiteral("created"), !dryRun()}, {QStringLiteral("id"), id}, {QStringLiteral("folder"), folder},
                  {QStringLiteral("file"), file}, {QStringLiteral("document"), doc}, {QStringLiteral("issues"), ia}};
    if (dryRun()) {
        o.insert(QStringLiteral("dryRun"), true);
    } else {
        QString err;
        if (!atomicWrite(file, toJson(doc), &err))
            return fail(Error, QStringLiteral("write_failed"), err);
        const bool ok = Library::modify([&](QStringList &fs) {
            for (const QString &f : fs)
                if (canonicalFolder(f) == folder)
                    return false;
            fs << folder;
            return true;
        }, &err);
        if (!ok && !err.isEmpty())
            return fail(Error, QStringLiteral("write_failed"), err);
    }
    if (json()) {
        print(o);
    } else {
        if (dryRun())
            writeOut(toJson(doc));
        outLine(QStringLiteral("%1 %2 (%3)").arg(dryRun() ? QStringLiteral("would create") : QStringLiteral("created"), id, file));
        for (const Issue &i : issues)
            warn(QStringLiteral("%1%2").arg(i.path.isEmpty() ? QString() : i.path + QStringLiteral(": "), i.message));
        if (!dryRun())
            outLine(QStringLiteral("check the command with: trebucket cmdline %1").arg(id));
    }
    return Ok;
}

int Cli::cmdRemove()
{
    if (const int rc = needPos(1, 1, QStringLiteral("remove <game>")))
        return rc;
    // A missing game can be removed too, so resolve without checkGame.
    QString err;
    Library::ResolveError code = Library::ResolveError::None;
    const auto g = lib.resolve(a.pos.at(0), &err, &code, false);
    QString folder;
    if (g) {
        folder = g->folder;
    } else {
        const QString want = canonicalFolder(a.pos.at(0));
        for (const QString &f : lib.folders)
            if (canonicalFolder(f) == want)
                folder = f;
        if (folder.isEmpty())
            return fail(NotFound, code == Library::ResolveError::Ambiguous ? QStringLiteral("ambiguous") : QStringLiteral("not_found"), err);
    }
    if (const QList<RunInfo> held = RunLock::probeAll(folder); !held.isEmpty())
        return fail(Locked, QStringLiteral("running"),
                    QStringLiteral("version %1 is running%2%3; stop it first")
                        .arg(held.first().version, forProfile(held.first()), held.first().where()));
    if (!dryRun()) {
        if (!Library::modify([&](QStringList &fs) {
                const qsizetype before = fs.size();
                fs.removeIf([&](const QString &f) { return canonicalFolder(f) == canonicalFolder(folder); });
                return fs.size() != before;
            }, &err) && !err.isEmpty())
            return fail(Error, QStringLiteral("write_failed"), err);
    }
    const QString id = g ? g->id() : QString();
    QJsonObject o{{QStringLiteral("removed"), true}, {QStringLiteral("id"), id}, {QStringLiteral("folder"), folder}};
    if (dryRun())
        o.insert(QStringLiteral("dryRun"), true);
    if (json())
        print(o);
    else
        outLine(QStringLiteral("%1 %2 from the library (no files were deleted)")
                    .arg(dryRun() ? QStringLiteral("would remove") : QStringLiteral("removed"), id.isEmpty() ? folder : id));
    return Ok;
}

// ---- get / set / edit / version ------------------------------------------------

int Cli::cmdGet()
{
    if (const int rc = needPos(1, 2, QStringLiteral("get <game> [<json-path>]")))
        return rc;
    Target t;
    if (const int rc = resolve(a.pos.at(0), false, &t))
        return rc;
    QString err;
    const auto v = jsonGet(t.g.doc, a.pos.value(1), &err);
    if (!v)
        return fail(NotFound, QStringLiteral("no_field"), err);
    if (json())
        print(*v);
    else if (v->isString())
        outLine(v->toString());
    else
        writeOut(toJson(*v, false));
    return Ok;
}

int Cli::cmdSet()
{
    const bool del = a.flag("delete");
    if (const int rc = needPos(del ? 2 : 3, del ? 2 : 3, QStringLiteral("set <game> <json-path> <value>  |  set <game> <json-path> --delete")))
        return rc;
    Target t;
    if (const int rc = resolve(a.pos.at(0), false, &t))
        return rc;
    const QString path = a.pos.at(1);
    const QJsonValue value = del ? QJsonValue() : parseCliValue(a.pos.at(2));
    return writeDoc(t.g, [&](QJsonObject &doc, QString *err, int *rc) {
        if (del && !jsonGet(doc, path, err)) {
            *rc = NotFound;
            return false;
        }
        *rc = NotFound;
        return jsonSet(doc, path, value, err, del);
    });
}

std::optional<QJsonValue> readPatch(const QString &src, QString *err)
{
    QByteArray data;
    if (src == QLatin1String("-")) {
        QFile in;
        if (!in.open(stdin, QIODevice::ReadOnly)) {
            *err = QStringLiteral("cannot read stdin");
            return std::nullopt;
        }
        data = in.readAll();
    } else {
        QFile f(expandTilde(src));
        if (!f.open(QIODevice::ReadOnly)) {
            *err = QStringLiteral("cannot read %1: %2").arg(src, f.errorString());
            return std::nullopt;
        }
        data = f.readAll();
    }
    QJsonParseError pe;
    const QJsonDocument d = QJsonDocument::fromJson(data, &pe);
    if (pe.error != QJsonParseError::NoError || !d.isObject()) {
        *err = pe.error != QJsonParseError::NoError
                   ? QStringLiteral("patch is not valid JSON: %1 at offset %2").arg(pe.errorString()).arg(pe.offset)
                   : QStringLiteral("patch must be a JSON object");
        return std::nullopt;
    }
    return QJsonValue(d.object());
}

int Cli::cmdEdit()
{
    if (const int rc = needPos(1, 1, QStringLiteral("edit <game> --patch FILE|-")))
        return rc;
    if (!a.has("patch"))
        return usage(QStringLiteral("edit needs --patch FILE (or - for stdin)"));
    Target t;
    if (const int rc = resolve(a.pos.at(0), false, &t))
        return rc;
    QString err;
    const auto patch = readPatch(a.opt("patch"), &err);
    if (!patch)
        return fail(Usage, QStringLiteral("bad_patch"), err);
    return writeDoc(t.g, [&](QJsonObject &doc, QString *, int *) {
        doc = mergePatch(doc, *patch).toObject();
        return true;
    });
}

int versionIndex(const QJsonObject &doc, const QString &id)
{
    const QJsonArray vs = doc.value(QLatin1String("versions")).toArray();
    for (int i = 0; i < vs.size(); ++i)
        if (vs.at(i).toObject().value(QLatin1String("id")).toString() == id)
            return i;
    return -1;
}

int Cli::cmdVersion()
{
    const QString synopsis = QStringLiteral("version add <game>:<new-id> [--from VERSION] [--label L] [--patch FILE|-]\n"
                                            "       trebucket version remove <game>:<version>\n"
                                            "       trebucket version default <game>:<version>");
    if (a.pos.size() != 2)
        return usage(QStringLiteral("usage: trebucket %1").arg(synopsis));
    const QString sub = a.pos.at(0), ref = a.pos.at(1);
    if (sub != QLatin1String("add") && sub != QLatin1String("remove") && sub != QLatin1String("default"))
        return usage(QStringLiteral("usage: trebucket %1").arg(synopsis));
    Target t;
    if (const int rc = resolve(ref, false, &t))
        return rc;
    if (!t.explicitVersion)
        return usage(QStringLiteral("give the version as <game>:<version>"));
    const QString vid = t.versionId;

    if (sub == QLatin1String("add")) {
        if (t.g.version(vid))
            return fail(Error, QStringLiteral("exists"), QStringLiteral("%1 already has a version '%2'").arg(t.g.id(), vid));
        std::optional<QJsonValue> patch;
        if (a.has("patch")) {
            QString err;
            patch = readPatch(a.opt("patch"), &err);
            if (!patch)
                return fail(Usage, QStringLiteral("bad_patch"), err);
        }
        const QString from = a.has("from") ? a.opt("from") : t.g.defaultVersionId();
        if (a.has("from") && !t.g.version(from))
            return fail(NotFound, QStringLiteral("no_version"), QStringLiteral("%1 has no version '%2'").arg(t.g.id(), from));
        return writeDoc(t.g, [&](QJsonObject &doc, QString *err, int *rc) {
            QJsonArray vs = doc.value(QLatin1String("versions")).toArray();
            const int fi = versionIndex(doc, from);
            QJsonObject nv = fi >= 0 ? vs.at(fi).toObject() : QJsonObject();
            // A copy gets its own data dir unless the patch says otherwise.
            nv.remove(QStringLiteral("data"));
            nv.remove(QStringLiteral("label"));
            nv.insert(QStringLiteral("id"), vid);
            if (a.has("label"))
                nv.insert(QStringLiteral("label"), a.opt("label"));
            // A new version keeps its build unless told otherwise; a copy of
            // one that says so either way keeps that.
            const QString type = nv.value(QLatin1String("source")).toObject().value(QLatin1String("type")).toString();
            const bool archiveMode = type == QLatin1String("archive") || type == QLatin1String("layers");
            if (a.flag("no-keep-build"))
                nv.insert(QStringLiteral("keepBuild"), false);
            else if (archiveMode && !nv.contains(QLatin1String("keepBuild")))
                nv.insert(QStringLiteral("keepBuild"), true);
            if (patch)
                nv = mergePatch(nv, *patch).toObject();
            if (nv.value(QLatin1String("id")).toString() != vid) {
                *err = QStringLiteral("the patch must not change the version id");
                *rc = Usage;
                return false;
            }
            vs.append(nv);
            doc.insert(QStringLiteral("versions"), vs);
            return true;
        }, QJsonObject{{QStringLiteral("version"), vid}, {QStringLiteral("from"), from}});
    }

    if (!t.g.version(vid))
        return fail(NotFound, QStringLiteral("no_version"), QStringLiteral("%1 has no version '%2'").arg(t.g.id(), vid));

    if (sub == QLatin1String("remove")) {
        for (const RunInfo &r : RunLock::probeAll(t.g.folder))
            if (r.version == vid)
                return fail(Locked, QStringLiteral("running"),
                            QStringLiteral("version %1 is running%2%3").arg(vid, forProfile(r), r.where()));
        QJsonObject extra{{QStringLiteral("version"), vid}};
        const Version v = *t.g.version(vid);
        if (v.isArchive()) {
            QJsonArray kept;
            for (const QString &d : t.g.dataDirs(v))
                if (QFileInfo(d).isDir() && t.g.versionsUsingDataDir(d, vid).isEmpty())
                    kept.append(d);
            extra.insert(QStringLiteral("keptDataDirs"), kept);
            for (const QJsonValue &d : kept)
                warn(QStringLiteral("the data dir %1 is kept; delete it by hand if it is no longer needed").arg(d.toString()));
        }
        return writeDoc(t.g, [&](QJsonObject &doc, QString *err, int *rc) {
            QJsonArray vs = doc.value(QLatin1String("versions")).toArray();
            const int i = versionIndex(doc, vid);
            if (i < 0) {
                *err = QStringLiteral("no version '%1'").arg(vid);
                *rc = NotFound;
                return false;
            }
            if (vs.size() == 1) {
                *err = QStringLiteral("cannot remove the only version");
                *rc = Error;
                return false;
            }
            vs.removeAt(i);
            doc.insert(QStringLiteral("versions"), vs);
            if (doc.value(QLatin1String("defaultVersion")).toString() == vid)
                doc.remove(QStringLiteral("defaultVersion"));
            return true;
        }, extra);
    }

    return writeDoc(t.g, [&](QJsonObject &doc, QString *, int *) {
        if (versionIndex(doc, vid) == 0)
            doc.remove(QStringLiteral("defaultVersion"));
        else
            doc.insert(QStringLiteral("defaultVersion"), vid);
        return true;
    }, QJsonObject{{QStringLiteral("version"), vid}});
}

// ---- validate / schema / cmdline ---------------------------------------------

int Cli::cmdValidate()
{
    if (const int rc = needPos(0, 1, QStringLiteral("validate [<game>|<folder>|--all]")))
        return rc;
    QList<Game> games;
    if (a.pos.isEmpty() || a.flag("all")) {
        if (!a.pos.isEmpty())
            return usage(QStringLiteral("give a game or --all, not both"));
        games = lib.loadGames();
    } else {
        QString ref = a.pos.at(0);
        if (ref.endsWith(QLatin1String("/") + QLatin1String(kGameFile)) || ref == QLatin1String(kGameFile))
            ref = QFileInfo(ref).absolutePath();
        QString err;
        Library::ResolveError code = Library::ResolveError::None;
        auto g = lib.resolve(ref, &err, &code, true);
        if (!g && QFileInfo::exists(canonicalFolder(ref) + QLatin1Char('/') + QLatin1String(kGameFile)))
            g = Game::load(canonicalFolder(ref));
        if (!g)
            return fail(NotFound, code == Library::ResolveError::Ambiguous ? QStringLiteral("ambiguous") : QStringLiteral("not_found"), err);
        games << *g;
    }
    bool ok = true;
    QJsonArray out;
    for (const Game &g : games) {
        Issues issues;
        if (g.missing)
            issues << Issue{Issue::Error, QString(), QStringLiteral("folder or trebucket.json is missing")};
        else if (!g.loadError.isEmpty())
            issues << Issue{Issue::Error, QString(), g.loadError};
        else {
            ValidateOptions vo;
            vo.otherIds = lib.ids(g.folder);
            issues = validateGame(g, vo);
        }
        QJsonArray ia;
        for (const Issue &i : issues)
            ia.append(i.toJson());
        const bool gameOk = !hasErrors(issues);
        ok = ok && gameOk;
        out.append(QJsonObject{{QStringLiteral("id"), g.missing || !g.loadError.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(g.id())},
                               {QStringLiteral("folder"), g.folder},
                               {QStringLiteral("ok"), gameOk},
                               {QStringLiteral("issues"), ia}});
        if (!json()) {
            const QString name = g.missing || !g.loadError.isEmpty() ? g.folder : g.id();
            if (issues.isEmpty())
                outLine(QStringLiteral("%1: ok").arg(name));
            else
                outLine(QStringLiteral("%1: %2").arg(name, gameOk ? QStringLiteral("ok, with warnings") : QStringLiteral("INVALID")));
            for (const Issue &i : issues)
                outLine(QStringLiteral("  %1 %2%3").arg(i.level == Issue::Error ? QStringLiteral("error:  ") : QStringLiteral("warning:"),
                                                       i.path.isEmpty() ? QString() : i.path + QStringLiteral(": "), i.message));
        }
    }
    if (json())
        print(QJsonObject{{QStringLiteral("ok"), ok}, {QStringLiteral("games"), out}});
    return ok ? Ok : Invalid;
}

int Cli::cmdMigrate()
{
    if (const int rc = needPos(0, 1, QStringLiteral("migrate <game>|--all")))
        return rc;
    QList<Game> games;
    if (a.flag("all")) {
        if (!a.pos.isEmpty())
            return usage(QStringLiteral("give a game or --all, not both"));
        games = lib.loadGames();
    } else {
        if (a.pos.isEmpty())
            return usage(QStringLiteral("usage: trebucket migrate <game>|--all"));
        QString err;
        Library::ResolveError code = Library::ResolveError::None;
        auto g = lib.resolve(a.pos.at(0), &err, &code, true);
        if (!g)
            return fail(NotFound, code == Library::ResolveError::Ambiguous ? QStringLiteral("ambiguous") : QStringLiteral("not_found"), err);
        games << *g;
    }
    bool ok = true;
    int migrated = 0;
    QJsonArray out;
    for (const Game &g : games) {
        QJsonObject r{{QStringLiteral("folder"), g.folder}, {QStringLiteral("file"), g.filePath()}};
        const QString name = g.missing ? g.folder : g.id();
        const auto bad = [&](const QString &msg) {
            ok = false;
            r.insert(QStringLiteral("error"), msg);
            out.append(r);
            if (!json())
                outLine(QStringLiteral("%1: %2").arg(name, msg));
        };
        if (g.missing) {
            bad(QStringLiteral("folder or trebucket.json is missing"));
            continue;
        }
        r.insert(QStringLiteral("id"), g.id());
        QString err;
        std::unique_ptr<FileLock> lk;
        if (!dryRun() && !(lk = lockForWrite(g.filePath(), &err))) {
            bad(err);
            continue;
        }
        auto doc = readJsonObject(g.filePath(), &err);
        if (!doc) {
            bad(err);
            continue;
        }
        const auto m = migrateDocument(*doc, &err);
        if (!m) {
            bad(err);
            continue;
        }
        r.insert(QStringLiteral("from"), m->from);
        r.insert(QStringLiteral("to"), m->to);
        r.insert(QStringLiteral("changed"), m->changed());
        r.insert(QStringLiteral("notes"), QJsonArray::fromStringList(m->notes));
        if (m->changed() && !dryRun()) {
            if (!atomicWrite(g.filePath(), toJson(*doc), &err)) {
                bad(err);
                continue;
            }
        }
        if (m->changed())
            ++migrated;
        r.insert(QStringLiteral("written"), m->changed() && !dryRun());
        out.append(r);
        if (!json()) {
            if (!m->changed())
                outLine(QStringLiteral("%1: up to date (schema %2)").arg(name).arg(m->to));
            else
                outLine(QStringLiteral("%1: %2schema %3 -> %4").arg(name, dryRun() ? QStringLiteral("would upgrade ") : QString())
                            .arg(m->from).arg(m->to));
            for (const QString &n : m->notes)
                outLine(QStringLiteral("  ") + n);
        }
    }
    if (json()) {
        QJsonObject res{{QStringLiteral("ok"), ok}, {QStringLiteral("schema"), currentSchema()},
                        {QStringLiteral("migrated"), migrated}, {QStringLiteral("games"), out}};
        if (dryRun())
            res.insert(QStringLiteral("dryRun"), true);
        print(res);
    }
    return ok ? Ok : Invalid;
}

int Cli::cmdSchema()
{
    if (const int rc = needPos(0, 0, QStringLiteral("schema")))
        return rc;
    print(trebucketSchema());
    return Ok;
}

int Cli::cmdCmdline()
{
    if (const int rc = needPos(1, 1, QStringLiteral("cmdline <game>[:<version>]")))
        return rc;
    Target t;
    if (const int rc = resolve(a.pos.at(0), true, &t))
        return rc;
    const Version &v = *t.v;
    // In archive mode {root} is a work dir created at launch; show its pattern.
    const QString root = v.isArchive() ? workRootFor(t.g, v) + QStringLiteral("/%1-%2-XXXXXX").arg(t.g.id(), v.id)
                                       : t.g.sourcePath(v);
    const LaunchSpec s = buildLaunchSpec(t.g, v, root);
    QJsonObject env;
    for (const auto &e : s.env)
        env.insert(e.first, e.second);
    QJsonArray pre, post;
    for (const QStringList &c : s.pre)
        pre.append(QJsonArray::fromStringList(c));
    for (const QStringList &c : s.post)
        post.append(QJsonArray::fromStringList(c));
    QJsonObject o{{QStringLiteral("game"), t.g.id()},
                  {QStringLiteral("version"), v.id},
                  {QStringLiteral("mode"), v.sourceType},
                  {QStringLiteral("root"), root},
                  {QStringLiteral("workingDir"), s.workingDir},
                  {QStringLiteral("argv"), QJsonArray::fromStringList(s.argv)},
                  {QStringLiteral("env"), env},
                  {QStringLiteral("pre"), pre},
                  {QStringLiteral("post"), post},
                  {QStringLiteral("errors"), QJsonArray::fromStringList(s.errors)},
                  {QStringLiteral("warnings"), QJsonArray::fromStringList(s.warnings)}};
    if (v.isArchive())
        o.insert(QStringLiteral("data"), s.ph.data);
    if (v.isWine()) {
        o.insert(QStringLiteral("winePrefix"), s.winePrefix);
        o.insert(QStringLiteral("wineserver"), s.wineserver);
    }
    if (json()) {
        print(o);
    } else {
        if (v.isArchive())
            outLine(QStringLiteral("# archive mode: {root} is a fresh work dir per launch"));
        auto quoted = [](const QStringList &argv) {
            QStringList q;
            for (const QString &x : argv)
                q << shellQuote(x);
            return q.join(QLatin1Char(' '));
        };
        outLine(QStringLiteral("cd %1").arg(shellQuote(s.workingDir)));
        for (const auto &e : s.env)
            outLine(QStringLiteral("export %1=%2").arg(e.first, shellQuote(e.second)));
        for (const QStringList &c : s.pre)
            outLine(QStringLiteral("%1   # pre").arg(quoted(c)));
        outLine(quoted(s.argv));
        for (const QStringList &c : s.post)
            outLine(QStringLiteral("%1   # post").arg(quoted(c)));
        for (const QString &e : s.errors)
            errLine(QStringLiteral("error: ") + e);
        for (const QString &w : s.warnings)
            warn(w);
    }
    return s.errors.isEmpty() ? Ok : Invalid;
}

// ---- launch -------------------------------------------------------------------

int rcFromEnded(const QJsonObject &ended)
{
    if (ended.value(QLatin1String("ok")).toBool())
        return Ok;
    const QString e = ended.value(QLatin1String("error")).toString();
    if (e == QLatin1String("not_found"))
        return NotFound;
    if (e == QLatin1String("locked"))
        return Locked;
    return Error;
}

QString endedSummary(const QJsonObject &e)
{
    QStringList parts;
    if (!e.value(QLatin1String("ok")).toBool())
        return QStringLiteral("failed: %1").arg(e.value(QLatin1String("message")).toString());
    if (e.contains(QLatin1String("built")))
        return QStringLiteral("built %1:%2").arg(e.value(QLatin1String("game")).toString(),
                                                 e.value(QLatin1String("version")).toString());
    const qint64 secs = e.value(QLatin1String("playSeconds")).toInteger();
    parts << QStringLiteral("played %1").arg(secs > 0 ? formatDuration(secs) : QStringLiteral("0s"));
    if (e.contains(QLatin1String("exitCode")) && e.value(QLatin1String("exitCode")).toInt() != 0)
        parts << QStringLiteral("game exit code %1").arg(e.value(QLatin1String("exitCode")).toInt());
    if (e.contains(QLatin1String("signal")))
        parts << QStringLiteral("game killed by signal %1").arg(e.value(QLatin1String("signal")).toInt());
    if (e.value(QLatin1String("stopped")).toBool())
        parts << QStringLiteral("stopped");
    if (e.contains(QLatin1String("saved"))) {
        const QJsonObject s = e.value(QLatin1String("saved")).toObject();
        parts << QStringLiteral("saved %1 changed, %2 new, %3 deleted")
                     .arg(s.value(QLatin1String("changed")).toInt())
                     .arg(s.value(QLatin1String("new")).toInt())
                     .arg(s.value(QLatin1String("deleted")).toInt());
    }
    if (e.contains(QLatin1String("registry"))) {
        const QJsonObject r = e.value(QLatin1String("registry")).toObject();
        const int keys = r.value(QLatin1String("keys")).toInt();
        if (r.contains(QLatin1String("error")))
            parts << QStringLiteral("registry not saved: %1").arg(r.value(QLatin1String("error")).toString());
        else
            parts << QStringLiteral("registry %1 key%2").arg(keys).arg(keys == 1 ? "" : "s");
    }
    return parts.join(QLatin1String(", "));
}

// Prints one supervisor event (text mode on stderr, or a JSON line with
// --events). Returns 1 when the event was "ended".
int Cli::relayEvent(const QJsonObject &ev, QJsonObject *ended)
{
    const QString type = ev.value(QLatin1String("event")).toString();
    if (a.flag("events")) {
        writeOut(toJson(QJsonValue(ev), true) + '\n');
    } else if (!json()) {
        if (type == QLatin1String("status"))
            errLine(ev.value(QLatin1String("message")).toString());
        else if (type == QLatin1String("running"))
            errLine(QStringLiteral("running (pid %1), log: %2")
                        .arg(ev.value(QLatin1String("pid")).toInteger())
                        .arg(ev.value(QLatin1String("log")).toString()));
        else if (type == QLatin1String("checkpoint"))
            errLine(QStringLiteral("checkpoint: %1 changed, %2 new, %3 deleted")
                        .arg(ev.value(QLatin1String("changed")).toInt())
                        .arg(ev.value(QLatin1String("new")).toInt())
                        .arg(ev.value(QLatin1String("deleted")).toInt()));
        else if (type == QLatin1String("warning"))
            errLine(QStringLiteral("warning: ") + ev.value(QLatin1String("message")).toString());
        else if (type == QLatin1String("error"))
            errLine(QStringLiteral("error: ") + ev.value(QLatin1String("message")).toString());
    }
    if (type == QLatin1String("ended")) {
        *ended = ev;
        return 1;
    }
    return 0;
}

int Cli::launchViaGui(const Target &t, bool *handled, const QStringList &players, std::optional<bool> network)
{
    *handled = false;
    QLocalSocket sock;
    sock.connectToServer(guiSocketPath());
    if (!sock.waitForConnected(1000))
        return Ok;
    QJsonObject req{{QStringLiteral("cmd"), QStringLiteral("launch")},
                    {QStringLiteral("folder"), t.g.folder},
                    {QStringLiteral("version"), t.v->id},
                    {QStringLiteral("wait"), a.flag("wait")},
                    {QStringLiteral("update"), a.flag("update")},
                    {QStringLiteral("profile"), currentProfile()},
                    {QStringLiteral("players"), QJsonArray::fromStringList(players)}};
    if (network)
        req.insert(QStringLiteral("network"), *network);
    sock.write(toJson(QJsonValue(req), true) + '\n');
    if (!sock.waitForBytesWritten(2000))
        return Ok;
    *handled = true;
    QByteArray buf;
    bool accepted = false;
    QJsonObject ended;
    QJsonObject acceptedMsg;
    for (;;) {
        while (!buf.contains('\n')) {
            if (sock.state() != QLocalSocket::ConnectedState && sock.bytesAvailable() == 0) {
                if (!accepted) {
                    *handled = false;  // the GUI went away: supervise here
                    return Ok;
                }
                return fail(Error, QStringLiteral("gui_disconnected"),
                            QStringLiteral("the GUI closed the connection; the game keeps running there"));
            }
            if (!sock.waitForReadyRead(accepted ? -1 : 10000) && sock.bytesAvailable() == 0) {
                if (!accepted && sock.state() == QLocalSocket::ConnectedState)
                    return fail(Error, QStringLiteral("gui_timeout"), QStringLiteral("the GUI did not answer the launch request"));
            }
            buf += sock.readAll();
        }
        const int nl = buf.indexOf('\n');
        const QByteArray line = buf.left(nl);
        buf.remove(0, nl + 1);
        const QJsonObject ev = QJsonDocument::fromJson(line).object();
        if (ev.isEmpty())
            continue;
        if (!accepted) {
            if (ev.contains(QLatin1String("error")) && !ev.contains(QLatin1String("event")))
                return fail(ev.value(QLatin1String("exit")).toInt(Error), ev.value(QLatin1String("error")).toString(),
                            ev.value(QLatin1String("message")).toString());
            if (ev.value(QLatin1String("event")).toString() == QLatin1String("accepted")) {
                accepted = true;
                acceptedMsg = ev;
                if (!a.flag("wait")) {
                    QJsonObject o{{QStringLiteral("launched"), true},
                                  {QStringLiteral("via"), QStringLiteral("gui")},
                                  {QStringLiteral("game"), t.g.id()},
                                  {QStringLiteral("version"), t.v->id},
                                  {QStringLiteral("supervisor"), ev.value(QLatin1String("supervisor"))}};
                    if (json())
                        print(o);
                    else
                        outLine(QStringLiteral("started %1:%2 in the trebucket window").arg(t.g.id(), t.v->id));
                    return Ok;
                }
                continue;
            }
        }
        if (relayEvent(ev, &ended)) {
            if (json() && !a.flag("events"))
                print(ended);
            else if (!json())
                outLine(endedSummary(ended));
            return rcFromEnded(ended);
        }
    }
}

volatile sig_atomic_t g_supervisorPid = 0;

extern "C" void forwardSignal(int sig)
{
    if (g_supervisorPid > 0)
        ::kill(pid_t(g_supervisorPid), sig);
}

int Cli::launchSupervised(const Target &t, bool detach, bool buildOnly, bool update, const QStringList &players,
                          std::optional<bool> network)
{
    if (!codeExecutionAllowed())
        return fail(Error, QStringLiteral("code_execution_forbidden"), codeExecutionRefusal());
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) != 0)
        return fail(Error, QStringLiteral("error"), QStringLiteral("pipe: %1").arg(dec(strerror(errno))));
    SpawnSpec sp;
    sp.argv = QStringList{selfExecutable(), QStringLiteral("__supervise"), t.g.folder, t.v->id};
    if (buildOnly)
        sp.argv << QStringLiteral("--build-only");
    if (update)
        sp.argv << QStringLiteral("--update");
    if (!players.isEmpty())
        sp.argv << QStringLiteral("--players=") + players.join(QLatin1Char(','));
    if (network)
        sp.argv << (*network ? QStringLiteral("--network=on") : QStringLiteral("--network=off"));
    sp.stdoutFd = fds[1];
    sp.newSession = detach;
    QString err;
    if (!detach) {
        // Ctrl+C reaches the supervisor directly (same process group) and
        // stops the game; this process waits for the final report.
        signal(SIGINT, SIG_IGN);
        signal(SIGQUIT, SIG_IGN);
    }
    const pid_t pid = spawnProcess(sp, &err);
    ::close(fds[1]);
    if (pid <= 0) {
        ::close(fds[0]);
        return fail(Error, QStringLiteral("spawn_failed"), err);
    }
    if (!detach) {
        g_supervisorPid = pid;
        struct sigaction sa {};
        sa.sa_handler = forwardSignal;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGTERM, &sa, nullptr);
    }

    QByteArray buf;
    QJsonObject ended, runningEv;
    char chunk[4096];
    bool done = false;
    while (!done) {
        const ssize_t n = ::read(fds[0], chunk, sizeof(chunk));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        buf.append(chunk, n);
        int nl;
        while ((nl = buf.indexOf('\n')) >= 0) {
            const QJsonObject ev = QJsonDocument::fromJson(buf.left(nl)).object();
            buf.remove(0, nl + 1);
            if (ev.isEmpty())
                continue;
            if (relayEvent(ev, &ended)) {
                done = true;
                break;
            }
            if (detach && ev.value(QLatin1String("event")).toString() == QLatin1String(buildOnly ? "building" : "running")) {
                runningEv = ev;
                done = true;
                break;
            }
        }
    }
    ::close(fds[0]);

    if (detach && !runningEv.isEmpty()) {
        // Reap nothing: the supervisor outlives us (it is in its own session).
        if (buildOnly) {
            if (json() && !a.flag("events"))
                print(QJsonObject{{QStringLiteral("building"), true}, {QStringLiteral("game"), t.g.id()},
                                  {QStringLiteral("version"), t.v->id}, {QStringLiteral("supervisor"), double(pid)},
                                  {QStringLiteral("dir"), runningEv.value(QLatin1String("dir"))},
                                  {QStringLiteral("log"), runningEv.value(QLatin1String("log"))}});
            else if (!json())
                outLine(QStringLiteral("rebuilding %1:%2 in the background (supervisor pid %3); see: trebucket build list")
                            .arg(t.g.id(), t.v->id)
                            .arg(pid));
            return Ok;
        }
        QJsonObject o{{QStringLiteral("launched"), true},
                      {QStringLiteral("via"), QStringLiteral("detached")},
                      {QStringLiteral("game"), t.g.id()},
                      {QStringLiteral("version"), t.v->id},
                      {QStringLiteral("supervisor"), double(pid)},
                      {QStringLiteral("pid"), runningEv.value(QLatin1String("pid"))},
                      {QStringLiteral("log"), runningEv.value(QLatin1String("log"))}};
        if (json() && !a.flag("events"))
            print(o);
        else if (!json())
            outLine(QStringLiteral("started %1:%2 in the background (supervisor pid %3); stop it with: trebucket stop %1")
                        .arg(t.g.id(), t.v->id)
                        .arg(pid));
        return Ok;
    }

    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
    }
    g_supervisorPid = 0;
    if (ended.isEmpty()) {
        return fail(Error, QStringLiteral("supervisor_failed"),
                    QStringLiteral("the session supervisor ended without a report (%1)").arg(describeWaitStatus(st)));
    }
    if (json() && !a.flag("events"))
        print(ended);
    else if (!json())
        outLine(endedSummary(ended));
    if (WIFEXITED(st))
        return WEXITSTATUS(st);
    return rcFromEnded(ended);
}

int Cli::cmdLaunch()
{
    if (const int rc = needPos(1, 1, QStringLiteral("launch <game>[:<version>] [--wait|--detach|--foreground]")))
        return rc;
    const int modes = int(a.flag("detach")) + int(a.flag("foreground"));
    if (modes > 1 || (a.flag("detach") && a.flag("wait")))
        return usage(QStringLiteral("--detach, --foreground and --wait exclude each other (except --foreground --wait)"));
    Target t;
    if (const int rc = resolve(a.pos.at(0), true, &t))
        return rc;
    if (const int rc = needProfile())
        return rc;
    // Who plays a split game; without it, one player on every pad.
    QStringList players;
    if (const QString refs = a.opt("players"); !refs.isEmpty()) {
        QString why;
        const auto checked = playersFor(multiplayerOf(t.g.doc, t.v->id), refs.split(QLatin1Char(','), Qt::SkipEmptyParts), &why);
        if (!checked)
            return fail(Usage, QStringLiteral("players"), why);
        for (const Player &p : *checked)
            players << p.profile;
    }
    // This launch's network, over trebucket.json (core/gamenetwork.h).
    std::optional<bool> network;
    if (a.has("network")) {
        network = parseNetworkSwitch(a.opt("network"));
        if (!network)
            return usage(QStringLiteral("--network takes on or off"));
    }
    if (!dryRun() && !codeExecutionAllowed())
        return fail(Error, QStringLiteral("code_execution_forbidden"), codeExecutionRefusal());
    if (const auto r = launchBlocker(t.g.folder, t.v->isArchive() ? currentProfile() : QString()))
        return fail(Locked, QStringLiteral("running"),
                    r->remote ? QStringLiteral("version %1 of %2 is running%3 on %4").arg(r->version, t.g.id(), forProfile(*r), r->host)
                              : QStringLiteral("version %1 of %2 is running%3 (pid %4)").arg(r->version, t.g.id(), forProfile(*r)).arg(r->pid));
    if (const QString problem = runnerProblem(*t.v); !problem.isEmpty())
        return fail(Error, QStringLiteral("runner"), QStringLiteral("%1:%2 cannot start here: %3").arg(t.g.id(), t.v->id, problem));
    if (dryRun()) {
        const GameNetwork net = gameNetwork(t.g.doc, t.v->id, network);
        const QJsonObject o{{QStringLiteral("game"), t.g.id()}, {QStringLiteral("version"), t.v->id},
                            {QStringLiteral("network"), !net.blocked}, {QStringLiteral("networkWhy"), net.why},
                            {QStringLiteral("dryRun"), true}};
        if (json())
            print(o);
        else
            outLine(QStringLiteral("would launch %1:%2%3")
                        .arg(t.g.id(), t.v->id, net.blocked ? QStringLiteral(" cut off the network (%1)").arg(net.why) : QString()));
        return Ok;
    }
    // With the window open, --detach hands over too (that returns at once).
    if (!a.flag("foreground")) {
        bool handled = false;
        const int rc = launchViaGui(t, &handled, players, network);
        if (handled)
            return rc;
    }
    return launchSupervised(t, a.flag("detach"), false, a.flag("update"), players, network);
}

// ---- running / stop ------------------------------------------------------------

int Cli::cmdRunning()
{
    if (const int rc = needPos(0, 0, QStringLiteral("running")))
        return rc;
    const QList<SessionInfo> ss = runningSessions();
    if (json()) {
        QJsonArray arr;
        for (const SessionInfo &s : ss)
            arr.append(s.toJson());
        print(arr);
        return Ok;
    }
    if (ss.isEmpty()) {
        outLine(QStringLiteral("nothing is running"));
        return Ok;
    }
    const bool profiles = std::any_of(ss.begin(), ss.end(), [](const SessionInfo &s) { return !s.profile.isEmpty(); });
    QList<QStringList> rows;
    for (const SessionInfo &s : ss) {
        const QDateTime started = QDateTime::fromString(s.started, Qt::ISODate);
        QStringList row{s.gameId, s.version, s.state, formatDuration(started.secsTo(QDateTime::currentDateTime())),
                        QString::number(s.pid), s.title};
        if (profiles)
            row.insert(2, s.profile);
        rows << row;
    }
    QStringList head{QStringLiteral("game"), QStringLiteral("version"), QStringLiteral("state"), QStringLiteral("for"),
                     QStringLiteral("pid"), QStringLiteral("title")};
    if (profiles)
        head.insert(2, QStringLiteral("profile"));
    printTable(head, rows);
    return Ok;
}

int Cli::cmdStop()
{
    if (const int rc = needPos(1, 1, QStringLiteral("stop <game>[:<version>] [--timeout SECONDS]")))
        return rc;
    Target t;
    if (const int rc = resolve(a.pos.at(0), false, &t))
        return rc;
    bool okNum = true;
    const int timeout = a.has("timeout") ? a.opt("timeout").toInt(&okNum) : 30;
    if (!okNum || timeout < 0)
        return usage(QStringLiteral("--timeout needs a number of seconds"));
    // The session on this machine, else one elsewhere (to say where).
    std::optional<RunInfo> holder;
    for (const RunInfo &r : RunLock::probeAll(t.g.folder))
        if (!t.explicitVersion || r.version == t.versionId)
            if (!holder || (holder->remote && !r.remote))
                holder = r;
    if (!holder && t.explicitVersion)
        if (const QList<RunInfo> held = RunLock::probeAll(t.g.folder); !held.isEmpty())
            return fail(NotFound, QStringLiteral("not_running"),
                        QStringLiteral("%1:%2 is not running (version %3 is%4)")
                            .arg(t.g.id(), t.versionId, held.first().version, held.first().where()));
    if (!holder)
        return fail(NotFound, QStringLiteral("not_running"), QStringLiteral("%1 is not running").arg(t.g.id()));
    if (t.explicitVersion && holder->version != t.versionId)
        return fail(NotFound, QStringLiteral("not_running"),
                    QStringLiteral("%1:%2 is not running (version %3 is%4)").arg(t.g.id(), t.versionId, holder->version, holder->where()));
    if (holder->remote)
        return fail(Locked, QStringLiteral("remote"),
                    QStringLiteral("%1:%2 is running on %3; stop it there").arg(t.g.id(), holder->version, holder->host));
    // Two profiles may play one game at once: the session that holds the lock
    // found above, not any of the game's.
    qint64 pid = 0;
    for (const SessionInfo &s : runningSessions())
        if (s.gameFolder == t.g.folder && s.pid == holder->pid)
            pid = s.pid;
    if (pid <= 0)
        return fail(Locked, QStringLiteral("locked"),
                    QStringLiteral("%1 is locked by pid %2, which is not a game session").arg(t.g.id()).arg(holder->pid));
    QJsonObject o{{QStringLiteral("game"), t.g.id()}, {QStringLiteral("version"), holder->version}, {QStringLiteral("supervisor"), double(pid)}};
    if (dryRun()) {
        o.insert(QStringLiteral("dryRun"), true);
        if (json())
            print(o);
        else
            outLine(QStringLiteral("would stop %1:%2 (supervisor pid %3)").arg(t.g.id(), holder->version).arg(pid));
        return Ok;
    }
    if (::kill(pid_t(pid), SIGTERM) != 0)
        return fail(Error, QStringLiteral("error"), QStringLiteral("cannot signal pid %1: %2").arg(pid).arg(dec(strerror(errno))));
    if (!json())
        errLine(QStringLiteral("stopping %1:%2 ...").arg(t.g.id(), holder->version));
    QElapsedTimer timer;
    timer.start();
    const auto stillRunning = [&] {
        for (const RunInfo &r : RunLock::probeAll(t.g.folder))
            if (!r.remote && r.pid == holder->pid)
                return true;
        return false;
    };
    while (stillRunning()) {
        if (timer.elapsed() > qint64(timeout) * 1000) {
            o.insert(QStringLiteral("stopped"), false);
            if (json())
                print(o);
            return fail(Error, QStringLiteral("timeout"),
                        QStringLiteral("%1 is still running after %2 s (saving can take a while; check `trebucket running`)")
                            .arg(t.g.id())
                            .arg(timeout));
        }
        QThread::msleep(100);
    }
    o.insert(QStringLiteral("stopped"), true);
    if (json())
        print(o);
    else
        outLine(QStringLiteral("stopped %1:%2").arg(t.g.id(), holder->version));
    return Ok;
}

int Cli::cmdDisc()
{
    if (const int rc = needPos(1, 2, QStringLiteral("disc <game>[:<version>] [next|previous|eject|N] [--drive LETTER]")))
        return rc;
    Target t;
    if (const int rc = resolve(a.pos.at(0), false, &t))
        return rc;
    std::optional<SessionInfo> session;
    for (const SessionInfo &s : runningSessions())
        if (s.gameFolder == t.g.folder && (!t.explicitVersion || s.version == t.versionId))
            session = s;
    if (!session) {
        for (const RunInfo &r : RunLock::probeAll(t.g.folder))
            if (r.remote)
                return fail(Locked, QStringLiteral("remote"),
                            QStringLiteral("%1:%2 is running on %3; change the disc there").arg(t.g.id(), r.version, r.host));
        return fail(NotFound, QStringLiteral("not_running"), QStringLiteral("%1 is not running").arg(t.g.id()));
    }
    const auto discs = sessionDiscs(*session);
    if (!discs)
        return fail(NotFound, QStringLiteral("no_discs"),
                    QStringLiteral("%1:%2 has no discs").arg(t.g.id(), session->version));
    QString drive = a.opt("drive");
    if (drive.endsWith(QLatin1Char(':')))
        drive.chop(1);
    if (a.has("drive") && (drive.size() != 1 || !drive.at(0).isLetter()))
        return usage(QStringLiteral("--drive needs a drive letter, such as d"));
    drive = drive.toLower();

    const auto drivesJson = [&](const SessionDiscs &d) {
        QJsonArray arr;
        for (const SessionDrive &dr : d.drives) {
            QJsonArray list;
            for (int i : dr.discs)
                list.append(QJsonObject{{QStringLiteral("number"), i + 1}, {QStringLiteral("name"), d.names.at(i)}});
            QJsonObject o{{QStringLiteral("letter"), dr.letter}, {QStringLiteral("discs"), list}};
            o.insert(QStringLiteral("inserted"), dr.inserted >= 0 ? QJsonValue(dr.inserted + 1)
                                                 : dr.inserted == -1 ? QJsonValue(QJsonValue::Null)
                                                                     : QJsonValue(QStringLiteral("unknown")));
            arr.append(o);
        }
        return arr;
    };
    QJsonObject o{{QStringLiteral("game"), t.g.id()}, {QStringLiteral("version"), session->version},
                  {QStringLiteral("runner"), discs->runner}, {QStringLiteral("changeable"), discs->changeable}};

    if (a.pos.size() == 1) {
        if (drive.size() == 1 && std::none_of(discs->drives.begin(), discs->drives.end(),
                                               [&](const SessionDrive &d) { return d.letter == drive; }))
            return fail(NotFound, QStringLiteral("no_drive"),
                        QStringLiteral("drive %1: holds none of the discs").arg(drive.toUpper()));
        if (json()) {
            o.insert(QStringLiteral("drives"), drivesJson(*discs));
            print(o);
            return Ok;
        }
        for (const SessionDrive &dr : discs->drives) {
            if (!drive.isEmpty() && dr.letter != drive)
                continue;
            outLine(QStringLiteral("drive %1:%2").arg(dr.letter.toUpper(),
                                                       dr.inserted == -1 ? QStringLiteral(" (empty)")
                                                       : dr.inserted == kUnknownDisc ? QStringLiteral(" (holds something else)")
                                                                                     : QString()));
            for (int i : dr.discs)
                outLine(QStringLiteral("  %1 %2  %3").arg(i == dr.inserted ? QStringLiteral("*") : QStringLiteral(" "))
                            .arg(i + 1).arg(discs->names.at(i)));
        }
        if (!discs->changeable)
            errLine(QStringLiteral("%1 reads the disc images itself; change the disc there").arg(discs->runner));
        return Ok;
    }

    const QString target = a.pos.at(1).toLower();
    if (dryRun()) {
        o.insert(QStringLiteral("dryRun"), true);
        o.insert(QStringLiteral("target"), target);
        if (!drive.isEmpty())
            o.insert(QStringLiteral("drive"), drive);
        if (json())
            print(o);
        else
            outLine(QStringLiteral("would change the disc of %1:%2 (%3%4)")
                        .arg(t.g.id(), session->version, target,
                             drive.isEmpty() ? QString() : QStringLiteral(" in drive %1:").arg(drive.toUpper())));
        return Ok;
    }
    QString done, err;
    if (!changeDisc(*session, drive, target, DiscChangeContext{}, &done, &err))
        return fail(Error, QStringLiteral("disc_change_failed"), err);
    if (json()) {
        o.insert(QStringLiteral("message"), done);
        if (const auto after = sessionDiscs(*session))
            o.insert(QStringLiteral("drives"), drivesJson(*after));
        print(o);
    } else {
        outLine(done);
    }
    return Ok;
}

// ---- data / verify / prefix / logs / convert -------------------------------------

int Cli::cmdData()
{
    if (const int rc = needPos(1, 1, QStringLiteral("data <game>[:<version>] [--list|--diff|--reset]")))
        return rc;
    if (int(a.flag("list")) + int(a.flag("diff")) + int(a.flag("reset")) > 1)
        return usage(QStringLiteral("give one of --list, --diff, --reset"));
    Target t;
    if (const int rc = resolve(a.pos.at(0), true, &t))
        return rc;
    const Version &v = *t.v;
    if (!v.isArchive())
        return fail(Error, QStringLiteral("not_archive"),
                    QStringLiteral("%1:%2 runs from a folder; only archive-mode versions have data dirs").arg(t.g.id(), v.id));
    if (const int rc = needProfile())
        return rc;
    const DataStore store = DataStore::forVersion(t.g, v);

    QJsonArray dirs;
    for (const DataStore::Dir &d : store.dirs())
        dirs.append(QJsonObject{{QStringLiteral("path"), d.path},
                                {QStringLiteral("exists"), QFileInfo(d.path).isDir()},
                                {QStringLiteral("sharedWith"), QJsonArray::fromStringList(t.g.versionsUsingDataDir(d.path, v.id))}});

    if (a.flag("reset")) {
        QJsonArray moves;
        for (const DataStore::Dir &d : store.dirs())
            if (QFileInfo(d.path).isDir())
                moves.append(QJsonObject{{QStringLiteral("dir"), d.path},
                                         {QStringLiteral("sharedWith"), QJsonArray::fromStringList(t.g.versionsUsingDataDir(d.path, v.id))}});
        QJsonObject o{{QStringLiteral("game"), t.g.id()}, {QStringLiteral("version"), v.id},
                      {QStringLiteral("profile"), nullIfEmpty(currentProfile())}};
        if (dryRun() || moves.isEmpty()) {
            o.insert(QStringLiteral("reset"), false);
            o.insert(QStringLiteral("wouldMove"), moves);
            if (dryRun())
                o.insert(QStringLiteral("dryRun"), true);
            if (json())
                print(o);
            else if (moves.isEmpty())
                outLine(QStringLiteral("nothing to reset: no data dir exists"));
            else
                for (const QJsonValue &m : moves)
                    outLine(QStringLiteral("would move %1 to %1.bak-<date>").arg(m.toObject().value(QLatin1String("dir")).toString()));
            return Ok;
        }
        if (!a.flag("yes"))
            return fail(Usage, QStringLiteral("confirmation_required"),
                        QStringLiteral("this moves the saved data of %1:%2 aside (to <dir>.bak-<date>); add --yes to do it").arg(t.g.id(), v.id));
        QString err;
        auto lock = RunLock::acquire(t.g.folder, QStringLiteral("(data reset)"), &err, currentProfile());
        if (!lock)
            return fail(Locked, QStringLiteral("running"), err);
        // Changes of a crashed session belong to the data that is reset.
        QStringList logLines, warns;
        if (!recoverWorkDirs(t.g, &logLines, &warns, &err))
            return fail(Error, QStringLiteral("recovery_failed"), err);
        for (const QString &w : warns)
            warn(w);
        QJsonArray done;
        for (const QJsonValue &m : moves) {
            const QString dir = m.toObject().value(QLatin1String("dir")).toString();
            const auto bak = moveAside(dir, &err);
            if (!bak)
                return fail(Error, QStringLiteral("move_failed"), err);
            done.append(QJsonObject{{QStringLiteral("dir"), dir}, {QStringLiteral("backup"), *bak}});
        }
        o.insert(QStringLiteral("reset"), true);
        o.insert(QStringLiteral("moved"), done);
        if (json())
            print(o);
        else
            for (const QJsonValue &m : done)
                outLine(QStringLiteral("moved %1 to %2").arg(m.toObject().value(QLatin1String("dir")).toString(),
                                                             m.toObject().value(QLatin1String("backup")).toString()));
        return Ok;
    }

    const QList<DataStore::Item> items = store.list();
    QMap<QString, QByteArray> archiveHashes;
    QSet<QString> inArchive;
    if (a.flag("diff")) {
        QString err;
        const QList<LayerSource> layers = layerSources(t.g, v);
        QMap<QString, CompositeEntry> composite;
        if (!compositeEntries(layers, &composite, &err))
            return fail(Error, QStringLiteral("archive_error"), err);
        for (auto it = composite.cbegin(); it != composite.cend(); ++it)
            inArchive.insert(it.key());
        QMap<int, QMap<QString, QString>> wanted;  // layer -> name in layer -> work-dir path
        for (const DataStore::Item &i : items)
            if (!i.deleted && i.type == EntryType::File && composite.contains(i.path)) {
                const CompositeEntry &c = composite[i.path];
                wanted[c.layer].insert(c.from, i.path);
            }
        for (auto it = wanted.cbegin(); it != wanted.cend(); ++it) {
            const LayerSource &l = layers[it.key()];
            if (!l.archive) {
                for (auto f = it.value().cbegin(); f != it.value().cend(); ++f)
                    archiveHashes.insert(f.value(), hashFile(l.path + QLatin1Char('/') + f.key()));
                continue;
            }
            const QStringList names = it.value().keys();
            const auto h = hashArchiveEntries(l.path, l.encoding, QSet<QString>(names.begin(), names.end()), &err);
            if (!h)
                return fail(Error, QStringLiteral("archive_error"), err);
            for (auto f = h->cbegin(); f != h->cend(); ++f)
                archiveHashes.insert(it.value().value(f.key()), f.value());
        }
    }
    QJsonArray arr;
    QList<QStringList> rows;
    for (const DataStore::Item &i : items) {
        QJsonObject o{{QStringLiteral("path"), i.path},
                      {QStringLiteral("dir"), i.dir},
                      {QStringLiteral("deleted"), i.deleted},
                      {QStringLiteral("type"), QString(QChar(char(i.type)))},
                      {QStringLiteral("size"), double(i.size)}};
        QString status = i.deleted ? QStringLiteral("deleted") : QString();
        if (a.flag("diff")) {
            if (i.deleted)
                status = inArchive.contains(i.path) ? QStringLiteral("deleted") : QStringLiteral("deleted (not in archive)");
            else if (!inArchive.contains(i.path))
                status = QStringLiteral("new");
            else if (i.type == EntryType::File) {
                const QByteArray mine = hashFile(DataStore::filesDir(i.dir) + QLatin1Char('/') + i.path);
                status = mine == archiveHashes.value(i.path) ? QStringLiteral("same") : QStringLiteral("changed");
            } else {
                status = QStringLiteral("changed");
            }
            o.insert(QStringLiteral("status"), status);
        }
        arr.append(o);
        rows << QStringList{a.flag("diff") ? status : (i.deleted ? QStringLiteral("deleted") : QString()),
                            i.path, i.deleted ? QString() : QString::number(i.size), relativeTo(i.dir, t.g.folder)};
    }
    if (json()) {
        print(QJsonObject{{QStringLiteral("game"), t.g.id()}, {QStringLiteral("version"), v.id},
                          {QStringLiteral("profile"), nullIfEmpty(currentProfile())},
                          {QStringLiteral("dirs"), dirs}, {QStringLiteral("items"), arr}});
        return Ok;
    }
    if (rows.isEmpty()) {
        outLine(QStringLiteral("no saved data for %1:%2").arg(t.g.id(), v.id));
        return Ok;
    }
    printTable({a.flag("diff") ? QStringLiteral("status") : QString(), QStringLiteral("path"), QStringLiteral("size"),
                QStringLiteral("data dir")},
               rows);
    return Ok;
}

// Hashes and test-reads the layers of an archive-mode version. Returns Ok,
// or an exit code with `code` and `err` set.
int Cli::checkLayers(const Game &g, const Version &v, QList<LayerCheck> *checks, VerifyCache *cache, QString *code,
                     QString *err)
{
    const QList<LayerSource> sources = layerSources(g, v);
    for (int i = 0; i < v.layers.size(); ++i) {
        LayerCheck c;
        c.layer = i;
        c.archive = v.layers[i].isArchive();
        c.extractor = sources[i].extractor;
        c.path = sources[i].path;
        if (c.archive ? !QFileInfo(c.path).isFile() : !QFileInfo(c.path).isDir()) {
            *code = QStringLiteral("not_found");
            *err = QStringLiteral("%1 not found: %2").arg(c.archive ? QStringLiteral("archive") : QStringLiteral("folder"), c.path);
            return NotFound;
        }
        checks->append(c);
    }
    for (LayerCheck &c : *checks) {
        const Layer &l = v.layers[c.layer];
        const LayerSource &src = sources[c.layer];
        const QString key = layerKey(src);
        c.expectedContent = l.contentHash.toLower();
        if (c.archive) {
            c.expected = l.sha256.toLower();
            const QString shaKey = key.section(QChar(2), 0, 0);
            if (cache->sha.contains(shaKey)) {
                c.sha = cache->sha.value(shaKey);
            } else {
                if (!json())
                    errLine(QStringLiteral("hashing %1 ...").arg(c.path));
                c.sha = QString::fromLatin1(sha256File(c.path, err));
                if (c.sha.isEmpty()) {
                    *code = QStringLiteral("read_failed");
                    return Error;
                }
                cache->sha.insert(shaKey, c.sha);
            }
            c.shaMatch = c.expected.isEmpty() || c.expected == c.sha;
            if (!c.extractor.isEmpty()) {
                // Reading it would mean running the program; the sha256
                // pins the file.
                c.test.ok = true;
                c.content = c.expectedContent;
            } else if (const auto it = cache->reads.constFind(key); it != cache->reads.cend()) {
                c.test = it->test;
                c.content = it->content;
            } else {
                if (!json())
                    errLine(QStringLiteral("testing every entry ..."));
                c.test = testArchive(c.path, src.encoding, &src.map, &c.content);
                cache->reads.insert(key, {c.test, c.content});
            }
        } else {
            if (const auto it = cache->reads.constFind(key); it != cache->reads.cend()) {
                c.content = it->content;
            } else {
                if (!json())
                    errLine(QStringLiteral("hashing the files of %1 ...").arg(c.path));
                const auto h = folderContentHash(c.path, src.map, err);
                if (!h) {
                    *code = QStringLiteral("read_failed");
                    return Error;
                }
                c.content = *h;
                cache->reads.insert(key, {ExtractResult{}, c.content});
            }
            c.test.ok = true;
        }
        c.contentMatch = !c.test.ok || c.expectedContent.isEmpty() || c.expectedContent == c.content;
        c.repacked = c.archive && c.extractor.isEmpty() && !c.shaMatch && !c.expectedContent.isEmpty() && c.test.ok
                     && c.contentMatch;
    }
    return Ok;
}

// Every archive-mode version of every game, one line each. Read-only:
// --store needs one version at a time.
int Cli::cmdVerifyAll()
{
    if (!a.pos.isEmpty())
        return usage(QStringLiteral("give a game or --all, not both"));
    if (a.flag("store"))
        return usage(QStringLiteral("--store works on one version at a time; run verify <game>:<version> --store"));
    VerifyCache cache;
    int checked = 0, failed = 0, unpinned = 0;
    QJsonArray out;
    for (const Game &g : lib.loadGames()) {
        if (g.missing || !g.loadError.isEmpty())
            continue;  // validate reports these
        for (const Version &v : g.versions()) {
            if (!v.isArchive())
                continue;
            QList<LayerCheck> checks;
            QString err, code;
            const int rc = checkLayers(g, v, &checks, &cache, &code, &err);
            QJsonObject o{{QStringLiteral("game"), g.id()}, {QStringLiteral("version"), v.id}};
            QStringList problems;
            bool pinned = true;
            if (rc != Ok) {
                problems << err;
            } else {
                QJsonArray layers;
                for (const LayerCheck &c : checks) {
                    const QString pre = v.isLayered() ? QStringLiteral("layer %1: ").arg(c.layer + 1) : QString();
                    if (!c.test.ok)
                        problems << pre + QStringLiteral("archive error: ") + c.test.error;
                    else if (!c.contentMatch)
                        problems << pre + QStringLiteral("content mismatch");
                    else if (!c.shaMatch && !c.repacked)
                        problems << pre + QStringLiteral("sha256 mismatch");
                    const bool cPinned = (!c.expectedContent.isEmpty() || !c.extractor.isEmpty())
                                         && (!c.archive || !c.expected.isEmpty());
                    pinned = pinned && cPinned;
                    layers.append(QJsonObject{{QStringLiteral("layer"), c.layer},
                                              {QStringLiteral("path"), c.path},
                                              {QStringLiteral("ok"), c.ok()},
                                              {QStringLiteral("repacked"), c.repacked},
                                              {QStringLiteral("pinned"), cPinned}});
                }
                o.insert(QStringLiteral("layers"), layers);
            }
            const bool vok = problems.isEmpty();
            ++checked;
            if (!vok)
                ++failed;
            if (vok && !pinned)
                ++unpinned;
            o.insert(QStringLiteral("ok"), vok);
            o.insert(QStringLiteral("pinned"), rc == Ok && pinned);
            if (!vok)
                o.insert(QStringLiteral("problems"), QJsonArray::fromStringList(problems));
            out.append(o);
            if (!json()) {
                const QString name = g.id() + QLatin1Char(':') + v.id;
                if (!vok)
                    outLine(QStringLiteral("%1: FAILED: %2").arg(name, problems.join(QLatin1String("; "))));
                else
                    outLine(QStringLiteral("%1: ok%2").arg(name, pinned ? QString() : QStringLiteral(" (no hashes stored; verify %1 --store)").arg(name)));
            }
        }
    }
    if (json())
        print(QJsonObject{{QStringLiteral("ok"), failed == 0}, {QStringLiteral("checked"), checked},
                          {QStringLiteral("failed"), failed}, {QStringLiteral("unpinned"), unpinned},
                          {QStringLiteral("versions"), out}});
    else
        outLine(QStringLiteral("%1 version(s) checked, %2 failed, %3 without stored hashes").arg(checked).arg(failed).arg(unpinned));
    return failed == 0 ? Ok : Invalid;
}

// Sets key in the source of the version with this id, or in its layer
// `layer` when the version is layered. The version is found by its id in the
// file, never through a dotted path: an id can have dots or be all digits.
static bool setSourceKey(QJsonObject &doc, const QString &versionId, bool layered, int layer, const QString &key,
                         const QString &value, QString *err)
{
    QJsonArray vs = doc.value(QLatin1String("versions")).toArray();
    const int vi = versionIndex(doc, versionId);
    if (vi < 0) {
        *err = QStringLiteral("version %1 is no longer in the file").arg(versionId);
        return false;
    }
    QJsonObject ver = vs.at(vi).toObject();
    QJsonObject src = ver.value(QLatin1String("source")).toObject();
    if (layered) {
        QJsonArray layers = src.value(QLatin1String("layers")).toArray();
        if (layer < 0 || layer >= layers.size() || !layers.at(layer).isObject()) {
            *err = QStringLiteral("version %1 no longer has a layer %2").arg(versionId).arg(layer);
            return false;
        }
        QJsonObject l = layers.at(layer).toObject();
        l.insert(key, value);
        layers.replace(layer, l);
        src.insert(QStringLiteral("layers"), layers);
    } else {
        src.insert(key, value);
    }
    ver.insert(QStringLiteral("source"), src);
    vs.replace(vi, ver);
    doc.insert(QStringLiteral("versions"), vs);
    return true;
}

int Cli::cmdVerify()
{
    if (a.flag("all"))
        return cmdVerifyAll();
    if (const int rc = needPos(1, 1, QStringLiteral("verify <game>[:<version>]|--all [--store]")))
        return rc;
    Target t;
    if (const int rc = resolve(a.pos.at(0), true, &t))
        return rc;
    const Version &v = *t.v;
    if (!v.isArchive())
        return fail(Error, QStringLiteral("not_archive"), QStringLiteral("%1:%2 does not use an archive").arg(t.g.id(), v.id));
    QList<LayerCheck> checks;
    VerifyCache cache;
    QString err, code;
    if (const int rc = checkLayers(t.g, v, &checks, &cache, &code, &err))
        return fail(rc, code, err);
    using Check = LayerCheck;
    const QList<LayerSource> sources = layerSources(t.g, v);
    bool ok = true;
    for (const Check &c : checks)
        ok = ok && c.ok();
    const auto storeable = [&](const Check &c) { return c.test.ok && c.changed() && (c.ok() || a.flag("force")); };
    QSet<int> stored;
    QMap<int, QStringList> alsoStored;   // layer -> other versions given the same hashes
    bool anyStoreable = false;
    for (const Check &c : checks)
        anyStoreable = anyStoreable || storeable(c);
    if (a.flag("store") && anyStoreable && !dryRun()) {
        auto lk = lockForWrite(t.g.filePath(), &err);
        if (!lk)
            return fail(Error, QStringLiteral("lock_failed"), err);
        auto doc = readGameDoc(t.g.filePath(), &err);
        if (!doc)
            return fail(Error, QStringLiteral("read_failed"), err);
        const QJsonObject original = *doc;
        for (const Check &c : checks) {
            if (!storeable(c))
                continue;
            if ((c.archive && !setSourceKey(*doc, v.id, v.isLayered(), c.layer, QStringLiteral("sha256"), c.sha, &err))
                || (c.extractor.isEmpty()
                    && !setSourceKey(*doc, v.id, v.isLayered(), c.layer, QStringLiteral("contentHash"), c.content, &err)))
                return fail(Error, QStringLiteral("error"), err);
            stored.insert(c.layer);
            // Other versions built from the same archive or folder get the
            // same hashes, so one run covers them all. The sha256 only needs
            // the same file; the content hash also the same strip, into,
            // include, exclude and encoding. A value that is neither empty
            // nor the old one was set on purpose and is left alone.
            const LayerSource &src = sources[c.layer];
            for (const Version &ov : t.g.versions()) {
                if (ov.id == v.id || !ov.isArchive())
                    continue;
                const QList<LayerSource> os = layerSources(t.g, ov);
                for (int j = 0; j < ov.layers.size() && j < os.size(); ++j) {
                    if (QFileInfo(os[j].path).canonicalFilePath() != QFileInfo(src.path).canonicalFilePath()
                        || os[j].archive != src.archive)
                        continue;
                    const Layer &ol = ov.layers[j];
                    const QString oldSha = ol.sha256.toLower(), oldContent = ol.contentHash.toLower();
                    bool did = false;
                    if (c.archive && oldSha != c.sha && (oldSha.isEmpty() || oldSha == c.expected)) {
                        if (!setSourceKey(*doc, ov.id, ov.isLayered(), j, QStringLiteral("sha256"), c.sha, &err))
                            return fail(Error, QStringLiteral("error"), err);
                        did = true;
                    }
                    const bool sameMap = os[j].encoding == src.encoding && os[j].map.strip == src.map.strip
                        && os[j].map.into == src.map.into && os[j].map.include == src.map.include
                        && os[j].map.exclude == src.map.exclude;
                    if (sameMap && c.extractor.isEmpty() && oldContent != c.content
                        && (oldContent.isEmpty() || oldContent == c.expectedContent)) {
                        if (!setSourceKey(*doc, ov.id, ov.isLayered(), j, QStringLiteral("contentHash"), c.content, &err))
                            return fail(Error, QStringLiteral("error"), err);
                        did = true;
                    }
                    if (did && !alsoStored[c.layer].contains(ov.id))
                        alsoStored[c.layer] << ov.id;
                }
            }
        }
        // Like set: nothing is written that would make the file invalid.
        // Errors the file already had are not this run's doing and do not
        // block it; --force here means storing hashes that do not match,
        // never saving a broken file.
        ValidateOptions vo;
        vo.otherIds = lib.ids(t.g.folder);
        vo.checkFiles = false;
        const auto errorsOf = [&](const QJsonObject &d) {
            QStringList out;
            for (const Issue &i : validateDocument(d, t.g.folder, vo))
                if (i.level == Issue::Error)
                    out << (i.path.isEmpty() ? i.message : i.path + QStringLiteral(": ") + i.message);
            return out;
        };
        const QStringList before = errorsOf(original);
        QStringList added;
        for (const QString &e : errorsOf(*doc))
            if (!before.contains(e))
                added << e;
        if (!added.isEmpty())
            return fail(Invalid, QStringLiteral("validation_failed"),
                        QStringLiteral("hashes not stored, the result would be invalid:\n  ") + added.join(QLatin1String("\n  ")));
        if (!atomicWrite(t.g.filePath(), toJson(*doc), &err))
            return fail(Error, QStringLiteral("write_failed"), err);
    }

    const auto orNull = [](bool has, const QJsonValue &v) { return has ? v : QJsonValue(QJsonValue::Null); };
    const auto checkJson = [&](const Check &c) {
        const bool hasExpected = !c.expected.isEmpty();
        const bool hasContent = !c.expectedContent.isEmpty();
        QJsonObject o{{QStringLiteral("type"), c.archive ? QStringLiteral("archive") : QStringLiteral("folder")},
                      {QStringLiteral("path"), c.path},
                      {QStringLiteral("sha256"), orNull(c.archive, c.sha)},
                      {QStringLiteral("expected"), orNull(hasExpected, c.expected)},
                      {QStringLiteral("match"), orNull(hasExpected, c.shaMatch)},
                      {QStringLiteral("contentHash"), c.content},
                      {QStringLiteral("expectedContentHash"), orNull(hasContent, c.expectedContent)},
                      {QStringLiteral("contentMatch"), orNull(hasContent, c.contentMatch)},
                      {QStringLiteral("repacked"), c.repacked},
                      {QStringLiteral("extractor"), orNull(!c.extractor.isEmpty(), QJsonArray::fromStringList(c.extractor))},
                      {QStringLiteral("test"), orNull(c.archive && c.extractor.isEmpty(), QJsonObject{{QStringLiteral("ok"), c.test.ok},
                                                                             {QStringLiteral("files"), double(c.test.files)},
                                                                             {QStringLiteral("bytes"), double(c.test.bytes)},
                                                                             {QStringLiteral("error"), c.test.error}})},
                      {QStringLiteral("ok"), c.ok()},
                      {QStringLiteral("stored"), stored.contains(c.layer)},
                      {QStringLiteral("alsoStoredFor"), QJsonArray::fromStringList(alsoStored.value(c.layer))}};
        if (c.archive)
            o.insert(QStringLiteral("archive"), c.path);
        return o;
    };
    if (json()) {
        QJsonObject o{{QStringLiteral("game"), t.g.id()}, {QStringLiteral("version"), v.id}};
        if (v.isLayered()) {
            QJsonArray arr;
            for (const Check &c : checks) {
                QJsonObject co = checkJson(c);
                co.insert(QStringLiteral("layer"), c.layer);
                arr.append(co);
            }
            o.insert(QStringLiteral("layers"), arr);
            o.insert(QStringLiteral("stored"), !stored.isEmpty());
        } else {
            const QJsonObject co = checkJson(checks.first());
            for (auto it = co.begin(); it != co.end(); ++it)
                o.insert(it.key(), it.value());
        }
        o.insert(QStringLiteral("ok"), ok);
        print(o);
        return ok ? Ok : Invalid;
    }
    for (const Check &c : checks) {
        const QString pre = v.isLayered() ? QStringLiteral("layer %1: ").arg(c.layer + 1) : QString();
        if (v.isLayered())
            outLine(QStringLiteral("layer %1  %2").arg(c.layer + 1).arg(c.path));
        if (c.archive) {
            outLine(QStringLiteral("%1sha256   %2").arg(pre, c.sha));
            if (c.expected.isEmpty())
                outLine(pre + QStringLiteral("no sha256 stored in trebucket.json"));
            else if (c.shaMatch)
                outLine(pre + QStringLiteral("matches the stored sha256"));
            else if (c.repacked)
                outLine(pre + QStringLiteral("repacked: the archive differs from the stored sha256 but holds the same files"));
            else
                outLine(pre + QStringLiteral("MISMATCH: trebucket.json says %1").arg(c.expected));
        }
        if (!c.extractor.isEmpty()) {
            outLine(pre + QStringLiteral("content not read: %1 unpacks it at build time")
                              .arg(QFileInfo(c.extractor.first()).fileName()));
        } else if (c.test.ok) {
            outLine(QStringLiteral("%1content  %2").arg(pre, c.content));
            if (c.expectedContent.isEmpty())
                outLine(pre + QStringLiteral("no content hash stored in trebucket.json"));
            else
                outLine(pre + (c.contentMatch ? QStringLiteral("matches the stored content hash")
                                              : QStringLiteral("CONTENT MISMATCH: trebucket.json says %1").arg(c.expectedContent)));
        }
        if (c.archive && c.extractor.isEmpty())
            outLine(pre + (c.test.ok ? QStringLiteral("all %1 entries read back fine").arg(c.test.files)
                                     : QStringLiteral("ARCHIVE ERROR: %1").arg(c.test.error)));
        if (stored.contains(c.layer))
            outLine(pre + QStringLiteral("stored the hashes in trebucket.json")
                    + (alsoStored.contains(c.layer)
                           ? QStringLiteral(" (also for %1, which use the same %2)")
                                 .arg(alsoStored.value(c.layer).join(QStringLiteral(", ")),
                                      c.archive ? QStringLiteral("archive") : QStringLiteral("folder"))
                           : QString()));
        else if (a.flag("store") && c.changed() && !c.ok() && c.test.ok && !a.flag("force"))
            outLine(pre + QStringLiteral("not stored: the layer does not match (use --force to store the new hashes)"));
    }
    if (!a.flag("store")) {
        bool missing = false;
        for (const Check &c : checks)
            missing = missing || (c.expectedContent.isEmpty() && c.extractor.isEmpty()) || (c.archive && c.expected.isEmpty());
        if (missing)
            outLine(QStringLiteral("add the missing hashes with --store"));
    }
    return ok ? Ok : Invalid;
}

QJsonObject serveJson();

int Cli::cmdConfig()
{
    const QString sub = a.pos.value(0);
    const auto onOff = [](bool b) { return b ? QStringLiteral("on") : QStringLiteral("off"); };
    const auto runnersJson = [] {
        QJsonObject r;
        const auto m = runners();
        for (auto it = m.cbegin(); it != m.cend(); ++it)
            r.insert(it.key(), it.value());
        return r;
    };
    const auto extractorsJson = [] {
        QJsonObject r;
        const auto m = extractors();
        for (auto it = m.cbegin(); it != m.cend(); ++it)
            r.insert(it.key(), QJsonArray::fromStringList(it.value()));
        return r;
    };
    const auto summary = [&] {
        return QJsonObject{{QStringLiteral("dir"), configDir()},
                           {QStringLiteral("source"), configDirSource()},
                           {QStringLiteral("defaultDir"), defaultConfigDir()},
                           {QStringLiteral("library"), Library::path()},
                           {QStringLiteral("settings"), settingsFile()},
                           {QStringLiteral("localSettings"), localSettingsFile()},
                           {QStringLiteral("relativePaths"), relativeLibraryPaths()},
                           {QStringLiteral("workRoot"), globalWorkRoot()},
                           {QStringLiteral("buildExpiryDays"), buildExpiryDays()},
                           {QStringLiteral("gameNetwork"), gamesNetworkBlocked() ? QStringLiteral("block") : QStringLiteral("allow")},
                           {QStringLiteral("gameNetworkOverride"), gamesMayLiftNetworkBlock()},
                           {QStringLiteral("runners"), runnersJson()},
                           {QStringLiteral("extractors"), extractorsJson()},
                           {QStringLiteral("serve"), serveJson()},
                           {QStringLiteral("codeExecution"), codeExecutionSetting()},
                           {QStringLiteral("localCopy"),
                            localCopyEnabled()
                                ? QJsonValue(QJsonObject{{QStringLiteral("dir"), localCopyDir()},
                                                         {QStringLiteral("target"), configDirTarget()},
                                                         {QStringLiteral("offline"), configDirOffline()},
                                                         {QStringLiteral("conflicts"), int(LocalCopy::conflicts().size())}})
                                : QJsonValue(QJsonValue::Null)}};
    };

    if (sub.isEmpty()) {
        if (const int rc = needPos(0, 0, QStringLiteral("config")))
            return rc;
        if (json()) {
            print(summary());
            return Ok;
        }
        const QString src = configDirSource();
        outLine(QStringLiteral("config dir      %1 (%2)").arg(configDir(),
            src == QLatin1String("env") ? QStringLiteral("from $TREBUCKET_CONFIG_DIR")
            : src == QLatin1String("pointer") ? QStringLiteral("set in %1").arg(localSettingsFile())
                                              : QStringLiteral("default")));
        if (localCopyEnabled()) {
            const int n = int(LocalCopy::conflicts().size());
            outLine(QStringLiteral("local copy      %1 (%2%3)")
                        .arg(localCopyDir(),
                             configDirOffline() ? QStringLiteral("in use: %1 cannot be reached").arg(configDirTarget())
                                                : QStringLiteral("of %1").arg(configDirTarget()),
                             n ? QStringLiteral(", %1 conflict%2, see: trebucket sync status").arg(n).arg(n == 1 ? "" : "s")
                               : QString()));
        }
        outLine(QStringLiteral("library         %1").arg(Library::path()));
        outLine(QStringLiteral("settings        %1").arg(settingsFile()));
        outLine(QStringLiteral("relative paths  %1").arg(onOff(relativeLibraryPaths())));
        outLine(QStringLiteral("work root       %1").arg(globalWorkRoot()));
        outLine(QStringLiteral("build expiry    %1").arg(describeExpiry(buildExpiryDays())));
        outLine(QStringLiteral("game network    %1").arg(!gamesNetworkBlocked() ? QStringLiteral("allowed")
                                                      : gamesMayLiftNetworkBlock() ? QStringLiteral("blocked, games may lift it")
                                                                                   : QStringLiteral("blocked")));
        const auto m = runners();
        if (m.isEmpty())
            outLine(QStringLiteral("runners         (none)"));
        for (auto it = m.cbegin(); it != m.cend(); ++it)
            outLine(QStringLiteral("runner          %1 = %2").arg(it.key(), it.value()));
        const auto xs = extractors();
        for (auto it = xs.cbegin(); it != xs.cend(); ++it)
            outLine(QStringLiteral("extractor       .%1 = %2").arg(it.key(), shellQuote(it.value())));
        const ServeSettings ss = serveSettings();
        outLine(QStringLiteral("serve           %1, HTTP %2 on %3, key %4")
                    .arg(serveStatus().running ? QStringLiteral("running") : QStringLiteral("not running"),
                         ss.http ? QStringLiteral("on") : QStringLiteral("off"), ss.listen,
                         ss.key.isEmpty() ? QStringLiteral("not set") : QStringLiteral("set")));
        outLine(QStringLiteral("code execution  %1").arg(codeExecutionSetting()));
        return Ok;
    }

    if (sub == QLatin1String("code-execution")) {
        if (const int rc = needPos(1, 2, QStringLiteral("config code-execution [forbid --yes]")))
            return rc;
        const QString v = a.pos.value(1);
        const auto show = [&] {
            if (json())
                print(QJsonObject{{QStringLiteral("codeExecution"), codeExecutionSetting()},
                                  {QStringLiteral("file"), localSettingsFile()}});
            else
                outLine(codeExecutionSetting());
            return int(Ok);
        };
        if (v.isEmpty())
            return show();
        if (v == QLatin1String("allow"))
            return codeExecutionAllowed() ? show() : fail(Error, QStringLiteral("code_execution_forbidden"), codeExecutionRefusal());
        if (v != QLatin1String("forbid"))
            return usage(QStringLiteral("config code-execution [forbid --yes]"));
        if (dryRun()) {
            const QString what = QStringLiteral("would forbid code execution; only editing %1 by hand allows it again")
                                     .arg(localSettingsFile());
            if (json())
                print(QJsonObject{{QStringLiteral("dryRun"), true}, {QStringLiteral("message"), what}});
            else
                outLine(what);
            return Ok;
        }
        if (codeExecutionAllowed() && !a.flag("yes"))
            return fail(Error, QStringLiteral("confirm"),
                        QStringLiteral("this cannot be undone from trebucket: only editing %1 by hand allows it again; "
                                       "run it again with --yes").arg(localSettingsFile()));
        QString err;
        if (!forbidCodeExecution(&err))
            return fail(Error, QStringLiteral("write_error"), err);
        return show();
    }

    if (sub == QLatin1String("dir")) {
        if (const int rc = needPos(1, 2, QStringLiteral("config dir [DIR | --reset] [--use-existing | --replace]")))
            return rc;
        const bool reset = a.flag("reset");
        const QString dir = a.pos.value(1);
        if (dir.isEmpty() && !reset) {
            if (json())
                print(QJsonObject{{QStringLiteral("dir"), configDir()}, {QStringLiteral("source"), configDirSource()}});
            else
                outLine(configDir());
            return Ok;
        }
        if (reset && !dir.isEmpty())
            return usage(QStringLiteral("give a folder or --reset, not both"));
        if (a.flag("use-existing") && a.flag("replace"))
            return usage(QStringLiteral("--use-existing and --replace exclude each other"));
        const QString target = reset ? defaultConfigDir() : canonicalFolder(dir);
        const QString before = configDir();
        if (dryRun()) {
            const bool has = canonicalFolder(before) != target && configDirHasConfig(target);
            if (json())
                print(QJsonObject{{QStringLiteral("dir"), target}, {QStringLiteral("hasConfig"), has}, {QStringLiteral("dryRun"), true}});
            else
                outLine(has ? QStringLiteral("%1 already holds a trebucket config").arg(target)
                            : QStringLiteral("would copy the library and settings to %1").arg(target));
            return Ok;
        }
        const SwitchResult r = switchConfigDir(reset ? QString() : dir, a.flag("use-existing"), a.flag("replace"));
        if (!r.ok) {
            if (configDirHasConfig(target) && !a.flag("use-existing") && !a.flag("replace"))
                return fail(Usage, QStringLiteral("has_config"),
                            r.error + QStringLiteral(" (--use-existing or --replace)"));
            return fail(Error, QStringLiteral("error"), r.error);
        }
        if (json()) {
            QJsonObject o = summary();
            o.insert(QStringLiteral("previous"), before);
            o.insert(QStringLiteral("usedExisting"), r.usedExisting);
            print(o);
        } else if (canonicalFolder(before) == canonicalFolder(configDir())) {
            outLine(QStringLiteral("config dir is already %1").arg(configDir()));
        } else {
            outLine(QStringLiteral("config dir is now %1").arg(configDir()));
            outLine(r.usedExisting ? QStringLiteral("using the library and settings already there")
                                   : QStringLiteral("copied the library and settings from %1 (left in place)").arg(before));
        }
        return Ok;
    }

    if (sub == QLatin1String("relative-paths")) {
        if (const int rc = needPos(1, 2, QStringLiteral("config relative-paths [on|off]")))
            return rc;
        const QString v = a.pos.value(1).toLower();
        if (!v.isEmpty()) {
            if (v != QLatin1String("on") && v != QLatin1String("off"))
                return usage(QStringLiteral("usage: trebucket config relative-paths [on|off]"));
            if (!dryRun()) {
                setSetting(QStringLiteral("library/relativePaths"), v == QLatin1String("on"));
                QString err;
                if (QFileInfo::exists(Library::path()) && !Library::modify([](QStringList &) { return true; }, &err))
                    return fail(Error, QStringLiteral("write_failed"), err);
            }
        }
        if (json())
            print(QJsonObject{{QStringLiteral("relativePaths"), v.isEmpty() || dryRun() ? relativeLibraryPaths()
                                                                                       : v == QLatin1String("on")}});
        else
            outLine(QStringLiteral("relative paths %1").arg(v.isEmpty() || dryRun() ? onOff(relativeLibraryPaths()) : v));
        return Ok;
    }

    if (sub == QLatin1String("work-root")) {
        const QString syn = QStringLiteral("config work-root [DIR | --reset]");
        if (const int rc = needPos(1, 2, syn))
            return rc;
        const bool reset = a.flag("reset");
        const QString dir = a.pos.value(1);
        if (reset && !dir.isEmpty())
            return usage(QStringLiteral("give a folder or --reset, not both"));
        const QString before = globalWorkRoot();
        QString after = before;
        if (reset) {
            after = defaultWorkRoot();
            if (!dryRun())
                setSetting(QStringLiteral("archive/workRoot"), QVariant());
        } else if (!dir.isEmpty()) {
            after = QDir::cleanPath(QFileInfo(expandTilde(dir)).absoluteFilePath());
            QString err;
            if (!dryRun() && !mkpath(after, &err))
                return fail(Error, QStringLiteral("write_failed"), err);
            if (!dryRun())
                setSetting(QStringLiteral("archive/workRoot"), after);
        }
        const bool changed = QDir::cleanPath(before) != QDir::cleanPath(after);
        if (json()) {
            QJsonObject o{{QStringLiteral("workRoot"), after}, {QStringLiteral("default"), defaultWorkRoot()}};
            if (changed)
                o.insert(QStringLiteral("previous"), before);
            if (dryRun())
                o.insert(QStringLiteral("dryRun"), true);
            print(o);
        } else {
            outLine(dryRun() && changed ? QStringLiteral("would set the work root to %1").arg(after) : after);
            if (changed && !dryRun())
                outLine(QStringLiteral("kept builds under %1 are left where they are (remove them first with "
                                       "`trebucket build remove`, or by hand); the next launch builds again "
                                       "under the new root").arg(before));
        }
        return Ok;
    }

    if (sub == QLatin1String("build-expiry")) {
        const QString syn = QStringLiteral("config build-expiry [DAYSd | WEEKSw | MONTHS | never]");
        if (const int rc = needPos(1, 2, syn))
            return rc;
        int days = buildExpiryDays();
        if (a.pos.size() == 2) {
            const auto d = parseExpiry(a.pos.at(1));
            if (!d)
                return usage(QStringLiteral("usage: trebucket %1 (e.g. 14d, 2w, 3; up to %2 days)").arg(syn).arg(kMaxBuildExpiryDays));
            days = *d;
            if (!dryRun())
                setBuildExpiryDays(days);
        }
        if (json())
            print(QJsonObject{{QStringLiteral("buildExpiryDays"), days}});
        else
            outLine(days == 0 ? QStringLiteral("kept builds are never removed automatically")
                              : QStringLiteral("kept builds not launched for %1 are removed").arg(describeExpiry(days)));
        return Ok;
    }

    if (sub == QLatin1String("game-network")) {
        const QString syn = QStringLiteral("config game-network [allow|block]");
        if (const int rc = needPos(1, 2, syn))
            return rc;
        bool blocked = gamesNetworkBlocked();
        if (a.pos.size() == 2) {
            const QString v = a.pos.at(1).toLower();
            if (v != QLatin1String("allow") && v != QLatin1String("block"))
                return usage(QStringLiteral("usage: trebucket %1").arg(syn));
            blocked = v == QLatin1String("block");
            if (!dryRun())
                setSetting(QStringLiteral("network/blockGames"), blocked ? QVariant(true) : QVariant());
        }
        if (json())
            print(QJsonObject{{QStringLiteral("gameNetwork"), blocked ? QStringLiteral("block") : QStringLiteral("allow")}});
        else
            outLine(blocked ? QStringLiteral("games are cut off the network (internet and LAN)")
                            : QStringLiteral("games can reach the network"));
        return Ok;
    }

    if (sub == QLatin1String("game-network-override")) {
        const QString syn = QStringLiteral("config game-network-override [on|off]");
        if (const int rc = needPos(1, 2, syn))
            return rc;
        bool on = gamesMayLiftNetworkBlock();
        if (a.pos.size() == 2) {
            const QString v = a.pos.at(1).toLower();
            if (v != QLatin1String("on") && v != QLatin1String("off"))
                return usage(QStringLiteral("usage: trebucket %1").arg(syn));
            on = v == QLatin1String("on");
            if (!dryRun())
                setSetting(QStringLiteral("network/allowGameOverride"), on ? QVariant(true) : QVariant());
        }
        if (json())
            print(QJsonObject{{QStringLiteral("gameNetworkOverride"), on}});
        else
            outLine(on ? QStringLiteral("a game or version with \"network\": true reaches the network even when games are blocked")
                       : QStringLiteral("blocking games blocks them all; only \"network\": false counts in trebucket.json"));
        return Ok;
    }

    if (sub == QLatin1String("runner")) {
        if (const int rc = needPos(1, 3, QStringLiteral("config runner [NAME [PATH] | NAME --delete]")))
            return rc;
        const QString name = a.pos.value(1);
        QString path = a.pos.value(2);
        if (name.isEmpty()) {
            if (json()) {
                print(runnersJson());
                return Ok;
            }
            const auto m = runners();
            if (m.isEmpty())
                outLine(QStringLiteral("no runners set"));
            for (auto it = m.cbegin(); it != m.cend(); ++it)
                outLine(QStringLiteral("%1 = %2").arg(it.key(), it.value()));
            return Ok;
        }
        static const QRegularExpression nameRe(QStringLiteral("^[A-Za-z0-9][A-Za-z0-9._+-]*$"));
        if (!nameRe.match(name).hasMatch())
            return usage(QStringLiteral("runner names are letters, digits and . _ + - (got '%1')").arg(name));
        if (a.flag("delete")) {
            if (!path.isEmpty())
                return usage(QStringLiteral("--delete takes no path"));
            if (!dryRun())
                setRunner(name, QString());
            if (json())
                print(QJsonObject{{QStringLiteral("name"), name}, {QStringLiteral("deleted"), true}});
            else
                outLine(QStringLiteral("removed runner %1").arg(name));
            return Ok;
        }
        if (path.isEmpty()) {
            const QString p = runner(name);
            if (p.isEmpty())
                return fail(NotFound, QStringLiteral("not_found"), QStringLiteral("no runner '%1'").arg(name));
            if (json())
                print(QJsonObject{{QStringLiteral("name"), name}, {QStringLiteral("path"), p}});
            else
                outLine(p);
            return Ok;
        }
        path = QDir::cleanPath(QFileInfo(expandTilde(path)).absoluteFilePath());
        const QFileInfo fi(path);
        if (!fi.exists())
            warn(QStringLiteral("%1 does not exist").arg(path));
        else if (!fi.isDir() && !fi.isExecutable())
            warn(QStringLiteral("%1 is not executable").arg(path));
        if (!dryRun())
            setRunner(name, path);
        if (json())
            print(QJsonObject{{QStringLiteral("name"), name}, {QStringLiteral("path"), path}});
        else
            outLine(QStringLiteral("%1 = %2").arg(name, path));
        return Ok;
    }
    if (sub == QLatin1String("extractor")) {
        const QString syn = QStringLiteral("config extractor [.EXT [-- COMMAND {in} {out}...] | .EXT --delete]");
        QString ext = a.pos.value(1).toLower();
        if (ext.isEmpty()) {
            if (json()) {
                print(extractorsJson());
                return Ok;
            }
            const auto m = extractors();
            if (m.isEmpty())
                outLine(QStringLiteral("no extractors set"));
            for (auto it = m.cbegin(); it != m.cend(); ++it)
                outLine(QStringLiteral(".%1 = %2").arg(it.key(), shellQuote(it.value())));
            return Ok;
        }
        if (ext.startsWith(QLatin1Char('.')))
            ext.remove(0, 1);
        static const QRegularExpression extRe(QStringLiteral("^[a-z0-9_+-]+(\\.[a-z0-9_+-]+)*$"));
        if (!extRe.match(ext).hasMatch())
            return usage(QStringLiteral("an extension is letters, digits and _ + -, parts joined by dots: .rar, .tar.xz (got '%1')")
                             .arg(a.pos.value(1)));
        const QStringList command = a.pos.mid(2);
        if (a.flag("delete")) {
            if (!command.isEmpty())
                return usage(QStringLiteral("--delete takes no command"));
            if (!dryRun())
                setExtractor(ext, {});
            if (json())
                print(QJsonObject{{QStringLiteral("extension"), ext}, {QStringLiteral("deleted"), true}});
            else
                outLine(QStringLiteral("removed the extractor for .%1").arg(ext));
            return Ok;
        }
        if (command.isEmpty()) {
            const QStringList cmd = extractors().value(ext);
            if (cmd.isEmpty())
                return fail(NotFound, QStringLiteral("not_found"), QStringLiteral("no extractor for .%1").arg(ext));
            if (json())
                print(QJsonObject{{QStringLiteral("extension"), ext}, {QStringLiteral("command"), QJsonArray::fromStringList(cmd)}});
            else
                outLine(shellQuote(cmd));
            return Ok;
        }
        if (!command.join(QChar(1)).contains(QLatin1String("{out}")))
            return usage(QStringLiteral("the command must say where to unpack: {out} (usage: trebucket %1)").arg(syn));
        if (!command.join(QChar(1)).contains(QLatin1String("{in}")))
            warn(QStringLiteral("the command has no {in}: it is not told which file to unpack"));
        if (!command.first().contains(QLatin1Char('/')) && findExecutable(command.first()).isEmpty())
            warn(QStringLiteral("%1 is not in PATH").arg(command.first()));
        if (!dryRun())
            setExtractor(ext, command);
        if (json())
            print(QJsonObject{{QStringLiteral("extension"), ext}, {QStringLiteral("command"), QJsonArray::fromStringList(command)}});
        else
            outLine(QStringLiteral(".%1 = %2").arg(ext, shellQuote(command)));
        return Ok;
    }
    return usage(QStringLiteral("unknown config command '%1'; see: trebucket help config").arg(sub));
}

// Reads a password: from stdin, without echo on a terminal.
std::optional<QString> readPassword(const QString &prompt, QString *err)
{
    const bool tty = ::isatty(STDIN_FILENO);
    termios old{};
    bool quieted = false;
    if (tty) {
        writeErr(prompt.toUtf8());
        if (::tcgetattr(STDIN_FILENO, &old) == 0) {
            termios quiet = old;
            quiet.c_lflag &= ~tcflag_t(ECHO);
            quieted = ::tcsetattr(STDIN_FILENO, TCSAFLUSH, &quiet) == 0;
        }
    }
    QByteArray line;
    for (;;) {
        char c;
        const ssize_t n = ::read(STDIN_FILENO, &c, 1);
        if (n < 0 && errno == EINTR)
            continue;
        if (n != 1 || c == '\n')
            break;
        line += c;
    }
    if (tty) {
        if (quieted)
            ::tcsetattr(STDIN_FILENO, TCSAFLUSH, &old);
        writeErr("\n");
    }
    if (line.endsWith('\r'))
        line.chop(1);
    if (line.isEmpty()) {
        *err = QStringLiteral("no password given");
        return std::nullopt;
    }
    return QString::fromUtf8(line);
}

QJsonObject profileJson(const Profile &p, const QString &current)
{
    return QJsonObject{{QStringLiteral("id"), p.id},
                       {QStringLiteral("name"), p.displayName()},
                       {QStringLiteral("admin"), p.admin},
                       {QStringLiteral("password"), !p.password.isEmpty()},
                       {QStringLiteral("local"), p.local},
                       {QStringLiteral("pads"), QJsonArray::fromStringList(p.pads)},
                       {QStringLiteral("current"), p.id == current}};
}

int Cli::remoteFail(const remote::Error &e)
{
    return fail(e.code, e.unreachable ? QStringLiteral("unreachable") : QStringLiteral("remote"), e.message);
}

int Cli::cmdRemote()
{
    const QString sub = a.pos.value(0, QStringLiteral("status"));
    const QString here = currentProfile();
    const auto onOff = [](const QString &s, bool *v) {
        if (s == QLatin1String("on") || s == QLatin1String("true") || s == QLatin1String("yes"))
            *v = true;
        else if (s == QLatin1String("off") || s == QLatin1String("false") || s == QLatin1String("no"))
            *v = false;
        else
            return false;
        return true;
    };

    if (sub != QLatin1String("status") && isLocalProfile(here))
        return fail(Error, QStringLiteral("local_profile"), localProfileRefusal(here));
    if (sub == QLatin1String("status")) {
        if (const int rc = needPos(0, 1, QStringLiteral("remote [status]")))
            return rc;
        QString err;
        const RemoteConfig cfg = RemoteConfig::load(&err);
        if (!err.isEmpty())
            return fail(Error, QStringLiteral("remote"), err);
        QJsonObject o = cfg.toJson(false);
        o.insert(QStringLiteral("dir"), cfg.mirrorRoot());
        o.insert(QStringLiteral("profile"), here.isEmpty() ? QJsonValue() : QJsonValue(here));
        const RemoteSignIn *s = cfg.signIn(here);
        o.insert(QStringLiteral("signedIn"), s != nullptr);
        o.insert(QStringLiteral("pending"), remote::hasPending());
        if (json()) {
            print(o);
            return Ok;
        }
        outLine(QStringLiteral("server:       %1").arg(cfg.url.isEmpty() ? QStringLiteral("(not set)") : cfg.url));
        outLine(QStringLiteral("signed in:    %1")
                    .arg(!s ? QStringLiteral("no")
                         : s->key ? QStringLiteral("with the key")
                                  : QStringLiteral("as %1%2").arg(s->name.isEmpty() ? s->profile : s->name,
                                                                  s->admin ? QStringLiteral(" (admin)") : QString())));
        outLine(QStringLiteral("games in:     %1").arg(cfg.mirrorRoot()));
        outLine(QStringLiteral("keep sources: %1").arg(cfg.keepSources ? QStringLiteral("on") : QStringLiteral("off")));
        outLine(QStringLiteral("sync saves:   %1").arg(cfg.syncSaves ? QStringLiteral("on") : QStringLiteral("off")));
        for (const RemoteGame &g : cfg.games)
            outLine(QStringLiteral("game:         %1  %2").arg(g.id, g.folder));
        if (remote::hasPending())
            outLine(QStringLiteral("queued changes wait for the server (trebucket remote sync)"));
        return Ok;
    }
    if (sub == QLatin1String("url")) {
        if (const int rc = needPos(a.flag("clear") ? 1 : 2, a.flag("clear") ? 1 : 2,
                                   QStringLiteral("remote url URL | remote url --clear")))
            return rc;
        QString url, err;
        if (!a.flag("clear")) {
            const QUrl u(a.pos.at(1).trimmed());
            if (!u.isValid() || (u.scheme() != QLatin1String("http") && u.scheme() != QLatin1String("https"))
                || u.host().isEmpty())
                return usage(QStringLiteral("not an http(s) URL: %1").arg(a.pos.at(1)));
            url = u.toString(QUrl::RemoveQuery | QUrl::RemoveFragment | QUrl::StripTrailingSlash);
        }
        if (dryRun()) {
            outLine(QStringLiteral("would set the server to %1").arg(url.isEmpty() ? QStringLiteral("none") : url));
            return Ok;
        }
        bool changed = false;
        if (!RemoteConfig::modify(
                [&](RemoteConfig &c, QString *) {
                    changed = c.url != url;
                    if (changed)
                        c.signIns.clear();   // the old server's
                    c.url = url;
                    return true;
                },
                &err))
            return fail(Error, QStringLiteral("remote"), err);
        if (json())
            print(QJsonObject{{QStringLiteral("url"), url.isEmpty() ? QJsonValue() : QJsonValue(url)},
                              {QStringLiteral("signInsCleared"), changed}});
        else
            outLine(url.isEmpty() ? QStringLiteral("no server") : QStringLiteral("server: %1%2").arg(url, changed ? QStringLiteral(" (sign in again: trebucket remote login)") : QString()));
        return Ok;
    }
    if (sub == QLatin1String("set")) {
        if (const int rc = needPos(3, 3, QStringLiteral("remote set keep-sources|sync-saves on|off | remote set dir PATH")))
            return rc;
        const QString key = a.pos.at(1), value = a.pos.at(2);
        bool b = false;
        if ((key == QLatin1String("keep-sources") || key == QLatin1String("sync-saves")) && !onOff(value, &b))
            return usage(QStringLiteral("%1: on or off").arg(key));
        if (key != QLatin1String("keep-sources") && key != QLatin1String("sync-saves") && key != QLatin1String("dir"))
            return usage(QStringLiteral("unknown setting '%1' (keep-sources, sync-saves, dir)").arg(key));
        if (dryRun())
            return Ok;
        QString err;
        if (!RemoteConfig::modify(
                [&](RemoteConfig &c, QString *) {
                    if (key == QLatin1String("keep-sources"))
                        c.keepSources = b;
                    else if (key == QLatin1String("sync-saves"))
                        c.syncSaves = b;
                    else
                        c.dir = value.isEmpty() ? QString() : resolvePath(QDir::currentPath(), expandTilde(value));
                    return true;
                },
                &err))
            return fail(Error, QStringLiteral("remote"), err);
        if (key == QLatin1String("dir") && !json())
            outLine(QStringLiteral("games added from now on go to %1; those added already stay where they are")
                        .arg(RemoteConfig::load().mirrorRoot()));
        return Ok;
    }

    // Every profile's queue: no profile needed.
    if (sub == QLatin1String("sync")) {
        if (const int rc = needPos(1, 1, QStringLiteral("remote sync")))
            return rc;
        if (dryRun())
            return Ok;
        const QStringList errors = remote::syncPending();
        const bool left = remote::hasPending();
        if (json())
            print(QJsonObject{{QStringLiteral("errors"), QJsonArray::fromStringList(errors)}, {QStringLiteral("pending"), left}});
        else {
            for (const QString &x : errors)
                errLine(QStringLiteral("trebucket: ") + x);
            outLine(left ? QStringLiteral("some changes still wait for the server") : QStringLiteral("nothing waits"));
        }
        return errors.isEmpty() && !left ? Ok : Error;
    }
    if (const int rc = needProfile())
        return rc;

    if (sub == QLatin1String("login")) {
        if (const int rc = needPos(1, 2, QStringLiteral("remote login [NAME] [--key]")))
            return rc;
        QString name = a.pos.value(1);
        if (name.isEmpty() && !a.flag("key")) {
            if (here.isEmpty())
                return usage(QStringLiteral("usage: trebucket remote login NAME (the server profile to sign in as)"));
            name = here;   // the same profile on the server
        }
        QString err;
        const auto pw = readPassword(a.flag("key") ? QStringLiteral("key: ") : QStringLiteral("password: "), &err);
        if (!pw)
            return usage(err);
        if (dryRun())
            return Ok;
        RemoteSignIn s;
        remote::Error e;
        if (!remote::login(QString(), here, name, *pw, a.flag("key"), &s, &e))
            return remoteFail(e);
        if (json())
            print(s.toJson());
        else
            outLine(s.key ? QStringLiteral("signed in with the key")
                          : QStringLiteral("signed in as %1%2").arg(s.name.isEmpty() ? s.profile : s.name,
                                                                    s.admin ? QStringLiteral(" (admin)") : QString()));
        return Ok;
    }
    if (sub == QLatin1String("logout")) {
        if (const int rc = needPos(1, 1, QStringLiteral("remote logout")))
            return rc;
        remote::Error e;
        if (!dryRun() && !remote::logout(here, &e))
            return remoteFail(e);
        return Ok;
    }
    if (sub == QLatin1String("list")) {
        if (const int rc = needPos(1, 1, QStringLiteral("remote list")))
            return rc;
        remote::Error e;
        const auto l = remote::library(here, &e);
        if (!l)
            return remoteFail(e);
        if (json()) {
            print(*l);
            return Ok;
        }
        QList<QStringList> rows;
        for (const QJsonValue &v : *l) {
            const QJsonObject g = v.toObject();
            rows << QStringList{g.value(QLatin1String("id")).toString(), g.value(QLatin1String("title")).toString(),
                                g.value(QLatin1String("added")).isString() ? QStringLiteral("added") : QString()};
        }
        printTable({QStringLiteral("id"), QStringLiteral("title"), QString()}, rows);
        return Ok;
    }
    if (sub == QLatin1String("add")) {
        if (const int rc = needPos(2, 2, QStringLiteral("remote add ID")))
            return rc;
        if (dryRun()) {
            if (json())
                print(QJsonObject{{QStringLiteral("add"), a.pos.at(1)}, {QStringLiteral("dryRun"), true}});
            else
                outLine(QStringLiteral("would add %1").arg(a.pos.at(1)));
            return Ok;
        }
        remote::Error e;
        const auto folder = remote::add(here, a.pos.at(1), &e);
        if (!folder)
            return remoteFail(e);
        const Game g = Game::load(*folder);
        if (json())
            print(QJsonObject{{QStringLiteral("added"), g.id()}, {QStringLiteral("folder"), *folder}});
        else
            outLine(QStringLiteral("added %1 (%2); its files come with the first launch").arg(g.id(), *folder));
        return Ok;
    }
    if (sub == QLatin1String("remove")) {
        if (const int rc = needPos(2, 2, QStringLiteral("remote remove GAME [--delete --yes]")))
            return rc;
        if (a.flag("delete") && !a.flag("yes") && !dryRun())
            return usage(QStringLiteral("--delete deletes the downloaded files, saves and builds of this machine: add --yes"));
        if (dryRun()) {
            if (json())
                print(QJsonObject{{QStringLiteral("remove"), a.pos.at(1)}, {QStringLiteral("delete"), a.flag("delete")},
                                  {QStringLiteral("dryRun"), true}});
            else
                outLine(QStringLiteral("would remove %1%2").arg(a.pos.at(1), a.flag("delete") ? QStringLiteral(" and delete its files") : QString()));
            return Ok;
        }
        QString folder;
        remote::Error e;
        if (!remote::remove(a.pos.at(1), a.flag("delete"), &folder, &e))
            return remoteFail(e);
        if (json())
            print(QJsonObject{{QStringLiteral("removed"), a.pos.at(1)}, {QStringLiteral("folder"), folder},
                              {QStringLiteral("deleted"), a.flag("delete")}});
        else
            outLine(a.flag("delete") ? QStringLiteral("removed %1 and deleted %2").arg(a.pos.at(1), folder)
                                     : QStringLiteral("removed %1 (its files stay in %2)").arg(a.pos.at(1), folder));
        return Ok;
    }
    if (sub == QLatin1String("update")) {
        if (const int rc = needPos(2, 2, QStringLiteral("remote update GAME[:VERSION] [--check]")))
            return rc;
        Target t;
        if (const int rc = resolve(a.pos.at(1), true, &t))
            return rc;
        if (!isRemoteMirror(t.g.folder))
            return fail(Usage, QStringLiteral("not_remote"), QStringLiteral("%1 is not a remote game").arg(t.g.id()));
        const bool check = a.flag("check") || dryRun();
        QString err;
        std::unique_ptr<FileLock> lock;
        if (!check) {
            lock = lockGameHere(t.g.folder, &err);
            if (!lock)
                return fail(Locked, QStringLiteral("running"), QStringLiteral("%1 is running").arg(t.g.id()));
        }
        remote::Check c;
        remote::Error e;
        qint64 shown = -1;
        const bool tty = !json() && ::isatty(STDERR_FILENO);
        if (!remote::update(t.g.folder, t.v->id, here, check ? remote::Fetch::Check : remote::Fetch::Full, &c,
                            [&](qint64 done, qint64 total) {
                                const qint64 pct = total > 0 ? done * 100 / total : 100;
                                if (tty && pct != shown) {
                                    shown = pct;
                                    writeErr(QStringLiteral("\r%1%").arg(pct).toUtf8());
                                }
                            },
                            &e)) {
            if (shown >= 0)
                writeErr("\n");
            return remoteFail(e);
        }
        if (shown >= 0)
            writeErr("\n");
        QJsonObject o = c.toJson();
        o.insert(QStringLiteral("game"), t.g.id());
        o.insert(QStringLiteral("version"), t.v->id);
        o.insert(QStringLiteral("checked"), check);
        if (json())
            print(o);
        else if (check)
            outLine(!c.downloaded      ? QStringLiteral("%1:%2 is not downloaded yet (%3 file(s), %4 bytes)").arg(t.g.id(), t.v->id).arg(c.files).arg(c.bytes)
                    : c.available() ? QStringLiteral("%1:%2: an update is available (%3 file(s), %4 bytes, %5 removed)")
                                          .arg(t.g.id(), t.v->id).arg(c.files).arg(c.bytes).arg(c.removed)
                                    : QStringLiteral("%1:%2 is up to date").arg(t.g.id(), t.v->id));
        else
            outLine(c.files + c.removed == 0 ? QStringLiteral("%1:%2 is up to date").arg(t.g.id(), t.v->id)
                                             : QStringLiteral("%1:%2: %3 file(s) downloaded, %4 removed; rebuilt at the next launch")
                                                   .arg(t.g.id(), t.v->id).arg(c.files).arg(c.removed));
        return Ok;
    }
    return usage(QStringLiteral("unknown subcommand 'remote %1' (status, url, set, login, logout, list, add, remove, update, sync)").arg(sub));
}

int Cli::cmdSync()
{
    const QString sub = a.pos.value(0);
    if (!localCopyEnabled())
        return fail(Usage, QStringLiteral("no_local_copy"),
                    qgetenv("TREBUCKET_CONFIG_DIR").isEmpty()
                        ? QStringLiteral("there is no local copy: it is kept when the config folder is set with "
                                         "`trebucket config dir`")
                        : QStringLiteral("there is no local copy while $TREBUCKET_CONFIG_DIR is set"));
    const auto conflictsJson = [](const QList<SyncConflict> &l) {
        QJsonArray out;
        for (int i = 0; i < l.size(); ++i) {
            QJsonObject o = l[i].toJson();
            o.insert(QStringLiteral("index"), i + 1);
            out.append(o);
        }
        return out;
    };

    if (sub.isEmpty()) {
        if (const int rc = needPos(0, 0, QStringLiteral("sync [--light]")))
            return rc;
        const SyncReport r = LocalCopy::sync(a.flag("light") ? LocalCopy::Scope::Light : LocalCopy::Scope::Full);
        if (json()) {
            print(r.toJson());
        } else {
            if (!r.configOnline)
                outLine(QStringLiteral("%1 cannot be reached: using the local copy").arg(configDirTarget()));
            for (const QString &f : r.offlineGames)
                outLine(QStringLiteral("offline: %1").arg(f));
            outLine(r.summary());
            for (const SyncConflict &x : r.conflicts)
                outLine(QStringLiteral("conflict: %1 changed here and on the share; the shared one is kept, yours "
                                       "saved as %2").arg(x.file, x.copy));
            for (const QString &s : r.skipped)
                outLine(QStringLiteral("skipped: ") + s);
            for (const QString &e : r.errors)
                errLine(QStringLiteral("trebucket: ") + e);
        }
        return r.errors.isEmpty() ? Ok : Error;
    }

    if (sub == QLatin1String("status")) {
        if (const int rc = needPos(1, 1, QStringLiteral("sync status")))
            return rc;
        const bool online = !configDirOffline();
        QList<QPair<QString, QStringList>> probe;
        for (const QString &f : lib.folders)
            probe.append({QDir::cleanPath(f), {QLatin1String(kGameFile)}});
        probeDirs(probe);
        QStringList offline;
        for (const auto &p : probe)
            if (!dirReachable(p.first, p.second))
                offline << p.first;
        const QList<SyncConflict> cs = LocalCopy::conflicts();
        if (json()) {
            print(QJsonObject{{QStringLiteral("dir"), localCopyDir()},
                              {QStringLiteral("target"), configDirTarget()},
                              {QStringLiteral("configOnline"), online},
                              {QStringLiteral("offlineGames"), QJsonArray::fromStringList(offline)},
                              {QStringLiteral("conflicts"), conflictsJson(cs)}});
            return Ok;
        }
        outLine(QStringLiteral("local copy  %1").arg(localCopyDir()));
        outLine(QStringLiteral("config      %1 (%2)").arg(configDirTarget(), online ? QStringLiteral("reachable")
                                                                                 : QStringLiteral("cannot be reached")));
        for (const QString &f : offline)
            outLine(QStringLiteral("offline     %1").arg(f));
        if (cs.isEmpty())
            outLine(QStringLiteral("no conflicts"));
        for (int i = 0; i < cs.size(); ++i)
            outLine(QStringLiteral("%1. %2\n   yours: %3 (%4)").arg(i + 1).arg(cs[i].file, cs[i].copy, cs[i].when));
        if (!cs.isEmpty())
            outLine(QStringLiteral("pick with: trebucket sync resolve <n|all> --use-local | --keep"));
        return Ok;
    }

    if (sub == QLatin1String("resolve")) {
        if (const int rc = needPos(2, 2, QStringLiteral("sync resolve <n|all> --use-local | --keep")))
            return rc;
        if (a.flag("use-local") == a.flag("keep"))
            return usage(QStringLiteral("give --use-local (your version replaces the shared one) or --keep (the shared one stays)"));
        const bool useLocal = a.flag("use-local");
        const QList<SyncConflict> cs = LocalCopy::conflicts();
        QList<SyncConflict> done;
        QString err;
        if (a.pos.at(1) == QLatin1String("all")) {
            for (int i = 0; i < cs.size(); ++i) {
                if (!LocalCopy::resolve(0, useLocal, &err))
                    return fail(Error, QStringLiteral("error"), err);
                done << cs[i];
            }
        } else {
            bool ok = false;
            const int n = a.pos.at(1).toInt(&ok);
            if (!ok || n < 1)
                return usage(QStringLiteral("give a conflict number (see: trebucket sync status) or all"));
            if (n > cs.size())
                return fail(NotFound, QStringLiteral("not_found"),
                            QStringLiteral("no conflict %1 (there %2 %3)").arg(n).arg(cs.size() == 1 ? "is" : "are").arg(cs.size()));
            if (!LocalCopy::resolve(n - 1, useLocal, &err))
                return fail(Error, QStringLiteral("error"), err);
            done << cs[n - 1];
        }
        if (json()) {
            print(QJsonObject{{QStringLiteral("useLocal"), useLocal}, {QStringLiteral("resolved"), conflictsJson(done)}});
            return Ok;
        }
        for (const SyncConflict &x : done)
            outLine(useLocal ? QStringLiteral("%1: now your version").arg(x.file)
                             : QStringLiteral("%1: kept, your version deleted").arg(x.file));
        if (done.isEmpty())
            outLine(QStringLiteral("no conflicts"));
        return Ok;
    }
    return usage(QStringLiteral("unknown sync command '%1'; see: trebucket help sync").arg(sub));
}

int Cli::cmdProfile()
{
    const QString sub = a.pos.value(0, QStringLiteral("list"));
    const auto opResult = [&](const ProfileOp &r, const QString &done, const QString &would) {
        if (!r.ok)
            return fail(r.code == QLatin1String("not_found") ? NotFound
                        : r.code == QLatin1String("running") ? Locked
                        : r.code == QLatin1String("write_failed") ? Error
                                                                   : Invalid,
                        r.code, r.error);
        for (const QString &w : r.moved.warnings)
            warn(w);
        for (const QString &e : r.moved.errors)
            warn(e);
        QJsonObject o = profileJson(r.profile, currentProfile());
        o.insert(QStringLiteral("moved"), QJsonArray::fromStringList(r.moved.moved));
        if (!r.moved.errors.isEmpty())
            o.insert(QStringLiteral("errors"), QJsonArray::fromStringList(r.moved.errors));
        if (!r.notes.isEmpty())
            o.insert(QStringLiteral("notes"), QJsonArray::fromStringList(r.notes));
        if (dryRun())
            o.insert(QStringLiteral("dryRun"), true);
        if (json()) {
            print(o);
        } else {
            outLine((dryRun() ? would : done).arg(r.profile.displayName(), r.profile.id));
            for (const QString &m : r.moved.moved)
                outLine(QStringLiteral("  %1 %2").arg(dryRun() ? QStringLiteral("would move") : QStringLiteral("moved"), m));
            for (const QString &n : r.notes)
                outLine(QStringLiteral("note: ") + n);
        }
        return r.moved.errors.isEmpty() ? int(Ok) : int(Error);
    };

    if (sub == QLatin1String("list")) {
        if (const int rc = needPos(0, 1, QStringLiteral("profile [list]")))
            return rc;
        Profiles ps;
        QString err;
        if (!ps.load(&err))
            return fail(Invalid, QStringLiteral("invalid"), err);
        const ProfileState st = profileState();
        if (json()) {
            QJsonArray arr;
            for (const Profile &p : ps.list)
                arr.append(profileJson(p, st.id));
            print(QJsonObject{{QStringLiteral("profiles"), arr},
                              {QStringLiteral("current"), st.id.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(st.id)},
                              {QStringLiteral("source"), st.source},
                              {QStringLiteral("error"), st.error.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(st.error)},
                              {QStringLiteral("file"), Profiles::path()}});
            return Ok;
        }
        if (ps.isEmpty()) {
            outLine(QStringLiteral("no profiles: everyone shares the saves and stats (add one with `trebucket profile add NAME`)"));
            return Ok;
        }
        QList<QStringList> rows;
        for (const Profile &p : ps.list)
            rows << QStringList{p.id == st.id ? QStringLiteral("*") : QString(), p.id, p.displayName(),
                                p.local ? QStringLiteral("local") : p.admin ? QStringLiteral("admin") : QString(),
                                p.password.isEmpty() ? QString() : QStringLiteral("password"),
                                p.pads.isEmpty() ? QString() : QString::number(p.pads.size())};
        printTable({QString(), QStringLiteral("id"), QStringLiteral("name"), QStringLiteral("kind"), QStringLiteral("password"), QStringLiteral("pads")}, rows);
        if (!st.error.isEmpty())
            warn(st.error);
        else if (st.needsPick())
            warn(QStringLiteral("no profile picked on this machine: `trebucket profile use NAME`"));
        return Ok;
    }
    if (sub == QLatin1String("add")) {
        if (const int rc = needPos(2, 2, QStringLiteral("profile add NAME [--id ID] [--admin] [--password-stdin] [--local]")))
            return rc;
        QString password, err;
        if (a.flag("password-stdin")) {
            const auto pw = readPassword(QStringLiteral("password: "), &err);
            if (!pw)
                return usage(err);
            password = *pw;
        }
        return opResult(addProfile(a.pos.at(1), a.opt("id"), a.flag("admin"), password, dryRun(), a.flag("local")),
                        QStringLiteral("added %1 (%2)"), QStringLiteral("would add %1 (%2)"));
    }
    if (sub == QLatin1String("remove")) {
        if (const int rc = needPos(2, 2, QStringLiteral("profile remove NAME --yes")))
            return rc;
        if (!dryRun() && !a.flag("yes")) {
            const ProfileOp preview = removeProfile(a.pos.at(1), true);
            if (!preview.ok)
                return opResult(preview, QString(), QString());
            return fail(Usage, QStringLiteral("confirmation_required"),
                        Profiles::loadOrEmpty().list.size() == 1
                            ? QStringLiteral("%1 is the last profile: its data becomes everyone's again. Add --yes to remove it")
                                  .arg(preview.profile.displayName())
                            : QStringLiteral("this removes the profile %1 (its data stays on disk); add --yes to do it")
                                  .arg(preview.profile.displayName()));
        }
        return opResult(removeProfile(a.pos.at(1), dryRun()), QStringLiteral("removed %1 (%2)"),
                        QStringLiteral("would remove %1 (%2)"));
    }
    if (sub == QLatin1String("rename")) {
        if (const int rc = needPos(3, 3, QStringLiteral("profile rename NAME NEW-NAME")))
            return rc;
        return opResult(renameProfile(a.pos.at(1), a.pos.at(2), dryRun()), QStringLiteral("renamed to %1 (%2)"),
                        QStringLiteral("would rename to %1 (%2)"));
    }
    if (sub == QLatin1String("passwd")) {
        if (const int rc = needPos(2, 2, QStringLiteral("profile passwd NAME [--clear]")))
            return rc;
        QString password, err;
        if (!a.flag("clear")) {
            if (!Profiles::loadOrEmpty().find(a.pos.at(1)))
                return fail(NotFound, QStringLiteral("not_found"), QStringLiteral("no profile '%1'").arg(a.pos.at(1)));
            const auto pw = readPassword(QStringLiteral("new password: "), &err);
            if (!pw)
                return usage(err);
            password = *pw;
        }
        return opResult(setProfilePassword(a.pos.at(1), password, dryRun()),
                        a.flag("clear") ? QStringLiteral("cleared the password of %1 (%2)") : QStringLiteral("set the password of %1 (%2)"),
                        QStringLiteral("would change the password of %1 (%2)"));
    }
    if (sub == QLatin1String("admin")) {
        if (const int rc = needPos(2, 2, QStringLiteral("profile admin NAME [--off]")))
            return rc;
        return opResult(setProfileAdmin(a.pos.at(1), !a.flag("off"), dryRun()),
                        a.flag("off") ? QStringLiteral("%1 (%2) is no longer an admin") : QStringLiteral("%1 (%2) is an admin"),
                        QStringLiteral("would change the admin flag of %1 (%2)"));
    }
    if (sub == QLatin1String("use")) {
        if (const int rc = needPos(1, 2, QStringLiteral("profile use NAME | profile use --clear")))
            return rc;
        if (a.flag("clear") == (a.pos.size() == 2))
            return usage(QStringLiteral("usage: trebucket profile use NAME | profile use --clear"));
        QString id;
        if (!a.flag("clear")) {
            Profiles ps;
            QString err;
            if (!ps.load(&err))
                return fail(Invalid, QStringLiteral("invalid"), err);
            const Profile *p = ps.find(a.pos.at(1));
            if (!p)
                return fail(NotFound, QStringLiteral("not_found"), QStringLiteral("no profile '%1'").arg(a.pos.at(1)));
            id = p->id;
        }
        if (!dryRun())
            setLocalProfile(id);
        QJsonObject o{{QStringLiteral("profile"), id.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(id)},
                      {QStringLiteral("file"), localSettingsFile()}};
        if (dryRun())
            o.insert(QStringLiteral("dryRun"), true);
        if (json())
            print(o);
        else if (id.isEmpty())
            outLine(dryRun() ? QStringLiteral("would forget this machine's profile") : QStringLiteral("this machine has no profile picked now"));
        else
            outLine(QStringLiteral("%1 %2 on this machine").arg(dryRun() ? QStringLiteral("would use") : QStringLiteral("using"), id));
        if (!qEnvironmentVariableIsEmpty("TREBUCKET_PROFILE"))
            warn(QStringLiteral("$TREBUCKET_PROFILE (or --profile) still overrides it for this shell"));
        return Ok;
    }
    return usage(QStringLiteral("unknown profile command '%1'; see: trebucket help profile").arg(sub));
}

int Cli::cmdMcp()
{
    const QString sub = a.pos.value(0);
    if (sub == QLatin1String("key"))
        return cmdServe();   // `mcp key` is `serve key`
    if (!sub.isEmpty())
        return usage(QStringLiteral("unknown mcp command '%1'; see: trebucket help mcp").arg(sub));
    if (a.flag("http") || a.has("listen"))
        return usage(QStringLiteral("MCP over HTTP is served by `trebucket serve` now: turn HTTP on with "
                                    "`trebucket serve set http on` (or run `trebucket serve --listen HOST:PORT`); "
                                    "see: trebucket help serve"));
    if (json())
        return usage(QStringLiteral("mcp speaks JSON-RPC itself; --json does not apply"));
    return runMcpStdio();
}

QJsonObject serveJson()
{
    const ServeSettings s = serveSettings();
    const ServeStatus st = serveStatus();
    return QJsonObject{{QStringLiteral("running"), st.running},
                       {QStringLiteral("url"), st.httpUrl().isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(st.httpUrl())},
                       {QStringLiteral("http"), s.http},
                       {QStringLiteral("listen"), s.listen},
                       {QStringLiteral("hasKey"), !s.key.isEmpty()},
                       {QStringLiteral("hasHaKey"), !s.haKey.isEmpty()},
                       // Over mDNS (avahi-publish-service), while running.
                       {QStringLiteral("announced"), st.info.value(QLatin1String("http")).toObject().value(QLatin1String("announced")).toBool()},
                       {QStringLiteral("trustedProxies"), QJsonArray::fromStringList(s.trustedProxies)},
                       {QStringLiteral("sessions"), s.sessions},
                       {QStringLiteral("tokenDays"), s.tokenDays},
                       {QStringLiteral("autostart"), serveAutostart()}};
}

// `trebucket kiosk volume [up|down|mute]`: the running kiosk changes the
// volume and shows its bar (over the game, if one is in front).
int Cli::cmdKioskVolume()
{
    if (int rc = needPos(1, 2, QStringLiteral("kiosk volume [up|down|mute]")); rc != Ok)
        return rc;
    const QString step = a.pos.value(1);
    if (!step.isEmpty() && step != QLatin1String("up") && step != QLatin1String("down") && step != QLatin1String("mute"))
        return usage(QStringLiteral("usage: trebucket kiosk volume [up|down|mute]"));
    QLocalSocket sock;
    sock.connectToServer(guiSocketPath());
    if (!sock.waitForConnected(1000))
        return fail(Error, QStringLiteral("no_kiosk"), QStringLiteral("no kiosk is running here"));
    sock.write(toJson(QJsonValue(QJsonObject{{QStringLiteral("cmd"), QStringLiteral("volume")},
                                             {QStringLiteral("step"), step}}),
                      true)
               + '\n');
    sock.waitForBytesWritten(2000);
    QByteArray buf;
    // The kiosk answers once the sound server has the new level.
    while (!buf.contains('\n') && (sock.bytesAvailable() > 0 || sock.waitForReadyRead(15000)))
        buf += sock.readAll();
    const QJsonObject r = QJsonDocument::fromJson(buf.left(buf.indexOf('\n'))).object();
    if (r.value(QLatin1String("event")).toString() != QLatin1String("volume")) {
        if (r.value(QLatin1String("error")).toString() == QLatin1String("usage") && r.value(QLatin1String("message")).toString() == QLatin1String("unknown request"))
            return fail(Error, QStringLiteral("no_kiosk"), QStringLiteral("the trebucket listening here is a window, not the kiosk"));
        if (r.contains(QLatin1String("error")))
            return fail(r.value(QLatin1String("exit")).toInt(Error), r.value(QLatin1String("error")).toString(),
                        r.value(QLatin1String("message")).toString());
        return fail(Error, QStringLiteral("no_answer"), QStringLiteral("the kiosk did not answer"));
    }
    const int level = r.value(QLatin1String("level")).toInt();
    const bool muted = r.value(QLatin1String("muted")).toBool();
    if (json())
        print(QJsonObject{{QStringLiteral("level"), level}, {QStringLiteral("muted"), muted}});
    else
        outLine(muted ? QStringLiteral("%1% (muted)").arg(level) : QStringLiteral("%1%").arg(level));
    return Ok;
}

int Cli::cmdServe()
{
    // `mcp key` comes here too.
    const QString sub = a.pos.value(0);
    if (sub != QLatin1String("key") && a.flag("new"))
        return usage(QStringLiteral("--new goes with: serve key --new"));
    if (sub != QLatin1String("key") && a.flag("ha"))
        return usage(QStringLiteral("--ha goes with: serve key --ha"));
    if (sub.isEmpty()) {
        if (json())
            return usage(QStringLiteral("serve runs until stopped; --json does not apply (see: serve status)"));
        if (a.has("listen") && a.flag("no-http"))
            return usage(QStringLiteral("--listen and --no-http contradict each other"));
        if (a.has("listen")) {
            QHostAddress addr;
            quint16 port = 0;
            QString err;
            if (!parseListen(a.opt("listen"), &addr, &port, &err))
                return usage(err);
        }
        ServeDaemon::Options o;
        o.listen = a.opt("listen");
        o.noHttp = a.flag("no-http");
        o.noSessions = a.flag("no-sessions");
        o.quiet = a.flag("quiet");
        return runServe(o);
    }
    if (sub == QLatin1String("status")) {
        if (const int rc = needPos(1, 1, QStringLiteral("serve status")))
            return rc;
        const ServeStatus st = serveStatus();
        QJsonObject o = serveJson();
        o.insert(QStringLiteral("daemon"), st.running ? QJsonValue(st.info) : QJsonValue(QJsonValue::Null));
        if (json()) {
            print(o);
            return Ok;
        }
        const ServeSettings s = serveSettings();
        if (!st.running) {
            outLine(QStringLiteral("serve           not running (start: trebucket serve start)"));
        } else {
            const QJsonObject h = st.info.value(QLatin1String("http")).toObject();
            const QJsonObject se = st.info.value(QLatin1String("sessions")).toObject();
            outLine(QStringLiteral("serve           running, pid %1, since %2")
                        .arg(st.info.value(QLatin1String("pid")).toInteger())
                        .arg(st.info.value(QLatin1String("started")).toString()));
            outLine(QStringLiteral("http            %1")
                        .arg(!st.httpUrl().isEmpty() ? QStringLiteral("%1 (API at /api/v1%2)").arg(st.httpUrl(), mcpBuiltIn() ? QStringLiteral(", MCP at /mcp") : QString())
                             : h.contains(QLatin1String("error")) ? QStringLiteral("not serving: ") + h.value(QLatin1String("error")).toString()
                                                                  : QStringLiteral("off")));
            if (h.contains(QLatin1String("proxyError")))
                outLine(QStringLiteral("                %1").arg(h.value(QLatin1String("proxyError")).toString()));
            outLine(QStringLiteral("sessions        %1")
                        .arg(se.value(QLatin1String("listening")).toBool() ? QStringLiteral("taking the CLI's launches")
                             : se.value(QLatin1String("enabled")).toBool()
                                 ? QStringLiteral("waiting: ") + se.value(QLatin1String("error")).toString()
                                 : QStringLiteral("off")));
        }
        outLine(QStringLiteral("settings        HTTP %1 on %2, key %3, sessions %4")
                    .arg(s.http ? QStringLiteral("on") : QStringLiteral("off"), s.listen,
                         s.key.isEmpty() ? QStringLiteral("not set") : QStringLiteral("set"),
                         s.sessions ? QStringLiteral("on") : QStringLiteral("off")));
        outLine(QStringLiteral("trusted proxies %1").arg(s.trustedProxies.isEmpty() ? QStringLiteral("(none)")
                                                                                      : s.trustedProxies.join(QLatin1String(", "))));
        outLine(QStringLiteral("autostart       %1").arg(serveAutostart() ? serveAutostartFile() : QStringLiteral("off")));
        return Ok;
    }
    if (sub == QLatin1String("start")) {
        if (const int rc = needPos(1, 1, QStringLiteral("serve start")))
            return rc;
        if (const ServeStatus st = serveStatus(); st.running)
            return fail(Locked, QStringLiteral("running"),
                        QStringLiteral("trebucket serve is already running (pid %1)")
                            .arg(st.info.value(QLatin1String("pid")).toInteger()));
        if (dryRun()) {
            outLine(QStringLiteral("would start trebucket serve"));
            return Ok;
        }
        QString err;
        if (!startServeDetached(&err))
            return fail(Error, QStringLiteral("start_failed"), err);
        // Wait for it to say how it went.
        ServeStatus st;
        for (int i = 0; i < 50 && !(st = serveStatus()).running; ++i)
            QThread::msleep(100);
        if (!st.running)
            return fail(Error, QStringLiteral("start_failed"),
                        QStringLiteral("trebucket serve did not start; see %1/serve.log").arg(runtimeDir()));
        if (json())
            print(st.info);
        else
            outLine(QStringLiteral("trebucket serve started (pid %1)%2")
                        .arg(st.info.value(QLatin1String("pid")).toInteger())
                        .arg(st.httpUrl().isEmpty() ? QString() : QStringLiteral(", HTTP on ") + st.httpUrl()));
        return Ok;
    }
    if (sub == QLatin1String("stop")) {
        if (const int rc = needPos(1, 1, QStringLiteral("serve stop")))
            return rc;
        const ServeStatus st = serveStatus();
        if (!st.running)
            return fail(NotFound, QStringLiteral("not_running"), QStringLiteral("trebucket serve is not running"));
        const qint64 pid = st.info.value(QLatin1String("pid")).toInteger();
        if (dryRun()) {
            outLine(QStringLiteral("would stop trebucket serve (pid %1)").arg(pid));
            return Ok;
        }
        // Pid 0 or below would signal a whole process group.
        if (pid <= 0)
            return fail(Error, QStringLiteral("stop_failed"), QStringLiteral("trebucket serve did not say its pid"));
        if (::kill(pid_t(pid), SIGTERM) != 0)
            return fail(Error, QStringLiteral("stop_failed"),
                        QStringLiteral("cannot stop pid %1: %2").arg(pid).arg(QString::fromUtf8(strerror(errno))));
        for (int i = 0; i < 50 && serveStatus().running; ++i)
            QThread::msleep(100);
        if (json())
            print(QJsonObject{{QStringLiteral("stopped"), pid}});
        else
            outLine(QStringLiteral("trebucket serve stopped (pid %1); running games go on").arg(pid));
        return Ok;
    }
    if (sub == QLatin1String("autostart")) {
        if (const int rc = needPos(1, 2, QStringLiteral("serve autostart [on|off]")))
            return rc;
        const QString v = a.pos.value(1);
        if (!v.isEmpty()) {
            if (v != QLatin1String("on") && v != QLatin1String("off"))
                return usage(QStringLiteral("serve autostart on|off"));
            if (dryRun()) {
                outLine(QStringLiteral("would turn autostart %1 (%2)").arg(v, serveAutostartFile()));
                return Ok;
            }
            QString err;
            if (!setServeAutostart(v == QLatin1String("on"), &err))
                return fail(Error, QStringLiteral("write_failed"), err);
        }
        if (json())
            print(QJsonObject{{QStringLiteral("autostart"), serveAutostart()}, {QStringLiteral("file"), serveAutostartFile()}});
        else
            outLine(serveAutostart() ? QStringLiteral("on: %1").arg(serveAutostartFile()) : QStringLiteral("off"));
        return Ok;
    }
    if (sub == QLatin1String("key")) {
        if (const int rc = needPos(1, 1, QStringLiteral("serve key [--ha] [--new [--yes] | --delete]")))
            return rc;
        const bool ha = a.flag("ha");
        if (a.flag("delete")) {
            if (a.flag("new"))
                return usage(QStringLiteral("--new and --delete contradict each other"));
            if (!ha)
                return usage(QStringLiteral("only the Home Assistant key (--ha) is deleted this way"));
            if (!dryRun())
                setServeSetting(QStringLiteral("haKey"), QVariant());
            if (json())
                print(QJsonObject{{QStringLiteral("deleted"), true}});
            else
                outLine(dryRun() ? QStringLiteral("would delete the Home Assistant key")
                                 : QStringLiteral("deleted the Home Assistant key"));
            return Ok;
        }
        QString key = ha ? serveSettings().haKey : serveKey();
        const bool had = !key.isEmpty();
        if (a.flag("new")) {
            if (had && !a.flag("yes"))
                return usage(QStringLiteral("a key exists; replacing it locks out every client that uses it (--yes)"));
            if (dryRun()) {
                outLine(QStringLiteral("would generate a new key"));
                return Ok;
            }
            if (ha) {
                key = generateServeHaKey();
            } else {
                key = generateServeKey();
                // The key the window's MCP server kept in the (maybe shared)
                // config folder is replaced: no copy of a secret left behind.
                if (setting(QStringLiteral("mcp/key")).isValid())
                    setSetting(QStringLiteral("mcp/key"), QVariant());
            }
        } else if (!had) {
            return fail(NotFound, QStringLiteral("no_key"),
                        ha ? QStringLiteral("no Home Assistant key yet; create one with: serve key --ha --new")
                           : QStringLiteral("no serve key yet; create one with --new"));
        }
        if (json())
            print(QJsonObject{{QStringLiteral("key"), key}, {QStringLiteral("new"), a.flag("new")},
                              {QStringLiteral("ha"), ha}, {QStringLiteral("listen"), serveListen()}});
        else
            outLine(key);
        return Ok;
    }
    if (sub == QLatin1String("set")) {
        const QString name = a.pos.value(1);
        const bool del = a.flag("delete");
        if (const int rc = needPos(del ? 2 : 3, del ? 2 : 3,
                                   QStringLiteral("serve set http|sessions on|off | listen HOST:PORT | "
                                                  "trusted-proxies LIST | token-days N | NAME --delete")))
            return rc;
        const QString v = a.pos.value(2).trimmed();
        QString key;
        QVariant value;
        QString err;
        if (name == QLatin1String("http") || name == QLatin1String("sessions")) {
            key = name;
            if (!del && v != QLatin1String("on") && v != QLatin1String("off"))
                return usage(QStringLiteral("serve set %1 on|off").arg(name));
            value = v == QLatin1String("on");
        } else if (name == QLatin1String("listen")) {
            key = name;
            QHostAddress addr;
            quint16 port = 0;
            if (!del && !parseListen(v, &addr, &port, &err))
                return usage(err);
            value = v;
        } else if (name == QLatin1String("trusted-proxies")) {
            key = QStringLiteral("trustedProxies");
            const QStringList list = v.split(QRegularExpression(QStringLiteral("[,\\s]+")), Qt::SkipEmptyParts);
            if (!del && !parseTrustedProxies(list, nullptr, &err))
                return usage(err);
            value = list.join(QLatin1Char(','));
        } else if (name == QLatin1String("token-days")) {
            key = QStringLiteral("tokenDays");
            bool ok = false;
            const int days = v.toInt(&ok);
            if (!del && (!ok || days < 0 || days > kMaxTokenDays))
                return usage(QStringLiteral("serve set token-days N: 0 (never) to %1").arg(kMaxTokenDays));
            value = days;
        } else {
            return usage(QStringLiteral("unknown serve setting '%1' (http, listen, trusted-proxies, sessions, token-days)").arg(name));
        }
        if (dryRun()) {
            outLine(del ? QStringLiteral("would reset serve/%1").arg(key) : QStringLiteral("would set serve/%1 = %2").arg(key, v));
            return Ok;
        }
        setServeSetting(key, del ? QVariant() : value);
        if (json())
            print(serveJson());
        else if (serveStatus().running)
            outLine(QStringLiteral("set; the running trebucket serve picks it up"));
        return Ok;
    }
    return usage(QStringLiteral("unknown serve command '%1'; see: trebucket help serve").arg(sub));
}

int Cli::cmdPrefix()
{
    if (const int rc = needPos(1, 1, QStringLiteral("prefix <game>[:<version>] [--path|--reset]")))
        return rc;
    Target t;
    if (const int rc = resolve(a.pos.at(0), true, &t))
        return rc;
    const Version &v = *t.v;
    if (!v.isWine())
        return fail(Error, QStringLiteral("not_wine"), QStringLiteral("%1:%2 does not use the wine runner").arg(t.g.id(), v.id));
    const QString prefix = t.g.winePrefix(v);
    const bool exists = QFileInfo(prefix).isDir();
    const bool managed = exists && isManagedPrefix(prefix);
    QStringList usedBy;
    for (const Version &o : t.g.versions())
        if (o.isWine() && t.g.winePrefix(o) == prefix)
            usedBy << o.id;
    QJsonObject o{{QStringLiteral("game"), t.g.id()},
                  {QStringLiteral("version"), v.id},
                  {QStringLiteral("prefix"), prefix},
                  {QStringLiteral("exists"), exists},
                  {QStringLiteral("managed"), managed},
                  {QStringLiteral("usedBy"), QJsonArray::fromStringList(usedBy)}};
    if (a.flag("path")) {
        if (json())
            print(o);
        else
            outLine(prefix);
        return Ok;
    }
    if (!a.flag("reset")) {
        if (json()) {
            print(o);
        } else {
            outLine(prefix);
            outLine(exists ? (managed ? QStringLiteral("created by trebucket") : QStringLiteral("not created by trebucket"))
                           : QStringLiteral("not created yet (created on the next launch)"));
            outLine(QStringLiteral("used by: %1").arg(usedBy.join(QLatin1String(", "))));
        }
        return Ok;
    }
    if (!exists) {
        o.insert(QStringLiteral("reset"), false);
        if (json())
            print(o);
        else
            outLine(QStringLiteral("nothing to reset: %1 does not exist").arg(prefix));
        return Ok;
    }
    if (!managed && !a.flag("force"))
        return fail(Error, QStringLiteral("not_managed"),
                    QStringLiteral("%1 was not created by trebucket; add --force to delete it anyway").arg(prefix));
    if (dryRun()) {
        o.insert(QStringLiteral("reset"), false);
        o.insert(QStringLiteral("dryRun"), true);
        if (json())
            print(o);
        else
            outLine(QStringLiteral("would delete %1").arg(prefix));
        return Ok;
    }
    if (!a.flag("yes"))
        return fail(Usage, QStringLiteral("confirmation_required"),
                    QStringLiteral("this deletes the Wine prefix %1 (used by %2); linked save dirs are kept. Add --yes to do it")
                        .arg(prefix, usedBy.join(QLatin1String(", "))));
    QString err;
    // The prefix is this machine's: only sessions here use it.
    auto lock = lockGameHere(t.g.folder, &err);
    if (!lock)
        return fail(Locked, QStringLiteral("running"), err);
    if (!resetWinePrefix(prefix, !a.flag("force"), &err))
        return fail(Error, QStringLiteral("reset_failed"), err);
    o.insert(QStringLiteral("reset"), true);
    o.insert(QStringLiteral("exists"), false);
    if (json())
        print(o);
    else
        outLine(QStringLiteral("deleted %1; it is created again on the next launch").arg(prefix));
    return Ok;
}

// ---- pad --------------------------------------------------------------------

namespace {

// One row per mapped input of a layer: {layer, input, action}.
void padRows(const QString &layer, const pad::Layer &l, QList<QStringList> &rows)
{
    for (int b = 0; b < pad::Guide; ++b) {
        const auto it = l.buttons.constFind(b);
        if (it != l.buttons.constEnd())
            rows << QStringList{layer, pad::buttonName(pad::Button(b)), pad::actionText(*it)};
    }
    if (l.left)
        rows << QStringList{layer, QStringLiteral("left stick"), pad::stickText(*l.left)};
    if (l.right)
        rows << QStringList{layer, QStringLiteral("right stick"), pad::stickText(*l.right)};
}

} // namespace

int Cli::cmdPad()
{
    const QString synopsis = QStringLiteral("pad keys | pad show <game>[:<version>] | pad defaults | pad test [<game>[:<version>]] | "
                                            "pad list | pad assign <pad> <profile> | pad unassign <pad>");
    if (a.pos.isEmpty())
        return usage(QStringLiteral("usage: trebucket ") + synopsis);
    const QString sub = a.pos.at(0);

    if (sub == QLatin1String("keys")) {
        if (const int rc = needPos(1, 1, QStringLiteral("pad keys")))
            return rc;
        const QStringList buttons = pad::mappableButtonNames(), keys = pad::keyNames();
        if (json()) {
            print(QJsonObject{{QStringLiteral("buttons"), QJsonArray::fromStringList(buttons)},
                              {QStringLiteral("keys"), QJsonArray::fromStringList(keys)}});
        } else {
            outLine(QStringLiteral("Buttons: ") + buttons.join(QLatin1Char(' ')));
            outLine(QString());
            outLine(QStringLiteral("Keys, mouse buttons and wheel (join with +, e.g. ctrl+s):"));
            QString line;
            for (const QString &k : keys) {
                if (!line.isEmpty() && line.size() + k.size() + 1 > 78) {
                    outLine(line);
                    line.clear();
                }
                line += (line.isEmpty() ? QStringLiteral("  ") : QStringLiteral(" ")) + k;
            }
            if (!line.isEmpty())
                outLine(line);
        }
        return Ok;
    }

    if (sub == QLatin1String("list")) {
        if (const int rc = needPos(1, 1, QStringLiteral("pad list")))
            return rc;
        const Profiles ps = Profiles::loadOrEmpty();
        struct Row { QString key, name; bool connected; };
        QList<Row> pads;
#ifdef TREBUCKET_HAVE_SDL
        {
            pad::SdlReader reader;
            QString err;
            if (!reader.start(&err))
                warn(QStringLiteral("cannot read gamepads: %1").arg(err));
            QTimer::singleShot(pad::SdlReader::kHotplugMs * 5, qApp, [] { QCoreApplication::exit(0); });
            QCoreApplication::exec();
            for (const pad::PadDevice &d : reader.devices())
                pads << Row{d.key(), d.name, true};
        }
#endif
        for (const Profile &p : ps.list)
            for (const QString &k : p.pads)
                if (std::none_of(pads.cbegin(), pads.cend(), [&k](const Row &r) { return r.key == k; }))
                    pads << Row{k, QString(), false};
        QJsonArray arr;
        QList<QStringList> rows;
        for (const Row &r : std::as_const(pads)) {
            const Profile *owner = padOwner(ps, r.key);
            arr.append(QJsonObject{{QStringLiteral("key"), r.key}, {QStringLiteral("name"), nullIfEmpty(r.name)},
                                   {QStringLiteral("connected"), r.connected},
                                   {QStringLiteral("profile"), owner ? QJsonValue(owner->id) : QJsonValue(QJsonValue::Null)}});
            rows << QStringList{r.key, r.connected ? r.name : QStringLiteral("(not connected)"),
                                owner ? owner->displayName() : QString()};
        }
        if (json())
            print(QJsonObject{{QStringLiteral("pads"), arr}});
        else if (rows.isEmpty())
            outLine(QStringLiteral("no gamepads"));
        else
            printTable({QStringLiteral("pad"), QStringLiteral("name"), QStringLiteral("profile")}, rows);
        return Ok;
    }

    if (sub == QLatin1String("assign") || sub == QLatin1String("unassign")) {
        const bool assign = sub == QLatin1String("assign");
        if (const int rc = needPos(assign ? 3 : 2, assign ? 3 : 2,
                                   assign ? QStringLiteral("pad assign <pad> <profile>") : QStringLiteral("pad unassign <pad>")))
            return rc;
        const QString key = a.pos.at(1), who = assign ? a.pos.at(2) : QString();
        const ProfileOp check = assignPad(key, who, true);
        if (!check.ok)
            return fail(check.code == QLatin1String("not_found") ? NotFound : Error, check.code, check.error);
        if (dryRun()) {
            outLine(assign ? QStringLiteral("would give %1 to %2").arg(key, check.profile.displayName())
                           : QStringLiteral("would take %1 from its profile").arg(key));
            return Ok;
        }
        if (const QString why = usePadFor(key, who); !why.isEmpty())
            return fail(Error, QStringLiteral("write_failed"), why);
        if (json())
            print(QJsonObject{{QStringLiteral("pad"), key}, {QStringLiteral("profile"), assign ? QJsonValue(check.profile.id) : QJsonValue(QJsonValue::Null)}});
        else
            outLine(assign ? QStringLiteral("%1 is %2's").arg(key, check.profile.displayName())
                           : QStringLiteral("%1 is nobody's").arg(key));
        return Ok;
    }

    if (sub == QLatin1String("defaults")) {
        if (const int rc = needPos(1, 1, QStringLiteral("pad defaults")))
            return rc;
        QString err;
        const QJsonObject d = pad::loadDefaults(&err);
        if (!err.isEmpty())
            return fail(Error, QStringLiteral("read_failed"), err);
        if (json()) {
            print(QJsonObject{{QStringLiteral("path"), pad::defaultsFile()}, {QStringLiteral("defaults"), d}});
        } else {
            outLine(pad::defaultsFile());
            if (d.isEmpty())
                outLine(QStringLiteral("(no runner defaults)"));
            else
                writeOut(QJsonDocument(d).toJson(QJsonDocument::Indented));
        }
        return Ok;
    }

    if (sub == QLatin1String("show")) {
        if (const int rc = needPos(2, 2, QStringLiteral("pad show <game>[:<version>]")))
            return rc;
        Target t;
        if (const int rc = resolve(a.pos.at(1), false, &t))
            return rc;
        QList<Version> versions;
        if (t.explicitVersion) {
            if (!t.v)
                return fail(NotFound, QStringLiteral("no_version"), QStringLiteral("%1 has no version '%2'").arg(t.g.id(), t.versionId));
            versions << *t.v;
        } else {
            versions = t.g.versions();
        }
        QString err;
        const QJsonObject defaults = pad::loadDefaults(&err);
        if (!err.isEmpty())
            warn(err);
        QJsonArray out;
        bool first = true, prevTable = false;
        for (const Version &v : versions) {
            const std::optional<QJsonObject> m = pad::resolve(t.g.doc, v, defaults);
            if (json()) {
                QJsonObject o{{QStringLiteral("version"), v.id}, {QStringLiteral("mapped"), m.has_value()}};
                if (m)
                    o.insert(QStringLiteral("gamepad"), *m);
                out.append(o);
                continue;
            }
            if (!first && (m || prevTable))
                outLine(QString());
            first = false;
            prevTable = m.has_value();
            if (!m) {
                outLine(QStringLiteral("%1: not mapped").arg(v.id));
                continue;
            }
            Issues issues;
            const pad::Mapping map = pad::parse(*m, &issues);
            outLine(QStringLiteral("%1 (runner default: %2)%3")
                        .arg(v.id, pad::runnerKey(v),
                             map.passthrough ? QStringLiteral(", the game sees the real pad too") : QString()));
            QList<QStringList> rows;
            padRows(QStringLiteral("base"), map.base, rows);
            for (auto it = map.layers.constBegin(); it != map.layers.constEnd(); ++it)
                padRows(it.key(), *it, rows);
            if (rows.isEmpty())
                outLine(QStringLiteral("  (nothing mapped yet)"));
            else
                printTable({QStringLiteral("LAYER"), QStringLiteral("INPUT"), QStringLiteral("ACTION")}, rows);
            for (const Issue &i : std::as_const(issues))
                warn(QStringLiteral("%1: %2").arg(i.path, i.message));
        }
        if (json())
            print(out);
        return Ok;
    }

    if (sub == QLatin1String("test")) {
        if (const int rc = needPos(1, 2, QStringLiteral("pad test [<game>[:<version>]]")))
            return rc;
        if (json())
            return usage(QStringLiteral("pad test has no --json output"));
        std::optional<pad::Mapping> mapping;
        if (a.pos.size() == 2) {
            Target t;
            if (const int rc = resolve(a.pos.at(1), true, &t))
                return rc;
            QString err;
            const QJsonObject defaults = pad::loadDefaults(&err);
            if (!err.isEmpty())
                warn(err);
            const std::optional<QJsonObject> m = pad::resolve(t.g.doc, *t.v, defaults);
            if (!m)
                return fail(NotFound, QStringLiteral("not_mapped"),
                            QStringLiteral("%1:%2 has no gamepad mapping").arg(t.g.id(), t.v->id));
            Issues issues;
            mapping = pad::parse(*m, &issues);
            for (const Issue &i : std::as_const(issues))
                warn(QStringLiteral("%1: %2").arg(i.path, i.message));
        }
#ifdef TREBUCKET_HAVE_SDL
        pad::PadMonitor mon(outLine, mapping);
        QString err;
        if (!mon.start(&err))
            return fail(Error, QStringLiteral("sdl_failed"), QStringLiteral("cannot read gamepads: %1").arg(err));
        outLine(mapping ? QStringLiteral("Press buttons to see what they would do (nothing is sent). Ctrl+C quits.")
                        : QStringLiteral("Press buttons and move the sticks. Ctrl+C quits."));
        onQuitSignals(&mon, [] { QCoreApplication::exit(0); });
        QCoreApplication::exec();
        return Ok;
#else
        return fail(Error, QStringLiteral("no_sdl"),
                    QStringLiteral("this build reads no gamepads (cmake -DTREBUCKET_SDL=ON)"));
#endif
    }

    return usage(QStringLiteral("unknown pad command '%1'; usage: trebucket %2").arg(sub, synopsis));
}

int Cli::cmdLogs()
{
    if (const int rc = needPos(1, 1, QStringLiteral("logs <game>[:<version>] [--last]")))
        return rc;
    Target t;
    if (const int rc = resolve(a.pos.at(0), false, &t))
        return rc;
    if (t.explicitVersion && !t.g.version(t.versionId))
        return fail(NotFound, QStringLiteral("no_version"), QStringLiteral("%1 has no version '%2'").arg(t.g.id(), t.versionId));
    const QStringList files = logFiles(t.g, t.explicitVersion ? t.versionId : QString());
    if (a.flag("last")) {
        if (files.isEmpty())
            return fail(NotFound, QStringLiteral("no_logs"), QStringLiteral("no logs for %1").arg(a.pos.at(0)));
        QFile f(files.first());
        if (!f.open(QIODevice::ReadOnly))
            return fail(Error, QStringLiteral("read_failed"), QStringLiteral("cannot read %1: %2").arg(f.fileName(), f.errorString()));
        const QByteArray content = f.readAll();
        if (json())
            print(QJsonObject{{QStringLiteral("path"), files.first()}, {QStringLiteral("content"), QString::fromUtf8(content)}});
        else
            writeOut(content);
        return Ok;
    }
    QJsonArray arr;
    QList<QStringList> rows;
    for (const QString &p : files) {
        const QFileInfo fi(p);
        const QString base = fi.completeBaseName();
        // <version>-yyyyMMdd-HHmmss
        const QString version = base.size() > 16 ? base.left(base.size() - 16) : QString();
        arr.append(QJsonObject{{QStringLiteral("path"), p},
                               {QStringLiteral("version"), version},
                               {QStringLiteral("size"), double(fi.size())},
                               {QStringLiteral("modified"), fi.lastModified().toString(Qt::ISODate)}});
        rows << QStringList{fi.lastModified().toString(QStringLiteral("yyyy-MM-dd HH:mm")), version, QString::number(fi.size()), p};
    }
    if (json()) {
        print(arr);
        return Ok;
    }
    if (rows.isEmpty()) {
        outLine(QStringLiteral("no logs"));
        return Ok;
    }
    printTable({QStringLiteral("date"), QStringLiteral("version"), QStringLiteral("bytes"), QStringLiteral("file")}, rows);
    return Ok;
}

// ---- projectile -------------------------------------------------------------

int Cli::openProjectile(const QString &path, projectile::Package *out)
{
    QList<projectile::Issue> issues;
    QString err;
    if (projectile::openPackage(projectile::projectileFile(path), out, &issues, &err))
        return Ok;
    if (issues.isEmpty())
        return fail(Error, QStringLiteral("cannot_open"), err);
    QStringList lines;
    for (const projectile::Issue &i : std::as_const(issues))
        lines << i.text();
    return fail(Invalid, QStringLiteral("invalid_projectile"), lines.join(QLatin1Char('\n')));
}

static void printPreview(const projectile::Package &p)
{
    const projectile::Preview v = projectile::preview(p);
    outLine(QStringLiteral("%1 %2").arg(QString::fromUtf8(p.script.name), QString::fromUtf8(p.script.version)));
    outLine(QStringLiteral("  file:      %1").arg(p.sha256));
    outLine(p.script.workdir.isEmpty() ? QStringLiteral("  builds in: a scratch folder, removed afterwards")
                                       : QStringLiteral("  builds in: %1").arg(QString::fromUtf8(p.script.workdir)));
    const auto section = [](const char *title, const QStringList &l) {
        if (l.isEmpty())
            return;
        outLine(QStringLiteral("  %1:").arg(QLatin1String(title)));
        for (const QString &s : l)
            outLine(QStringLiteral("    ") + s);
    };
    QStringList gets;
    for (const projectile::Preview::Get &g : v.gets)
        gets << (g.inBundle.isEmpty() ? QStringLiteral("%1  (%2)").arg(g.resource, g.strategy)
                                      : QStringLiteral("%1  (%2; in the bundle: %3)").arg(g.resource, g.strategy, g.inBundle));
    section("gets", gets);
    section("known hashes", v.hashes);
    section("asks", v.questions);
    section("asks for files", v.filePrompts);
    section("asks for discs (an image, or a drive to rip)", v.discs);
    section("asks for floppy disks (an image, or a drive to read)", v.floppies);
    section("asks for folders to copy in, into", v.folders);
    section("can run", v.runs);
    section("installs libraries", v.libs);
    section("bundled", p.files);
    for (const projectile::Package::Bundle &bd : p.bundles) {
        const QStringList pins = p.script.bundlePins.value(bd.name);
        if (pins.isEmpty() && !bd.found)
            continue;
        QStringList b;
        for (const QString &pin : pins)
            b << QStringLiteral("pinned: ") + pin;
        b << bd.note;
        if (bd.trusted)
            for (const QString &f : bd.files)
                b << QStringLiteral("  ") + f;
        const QByteArray title = bd.name.isEmpty() ? QByteArray("bundle") : "bundle " + bd.name.toUtf8();
        section(title.constData(), b);
        section(("reads from the " + title).constData(), v.bundleReads.value(bd.name));
    }
}

int Cli::projectileInspect()
{
    if (const int rc = needPos(2, 2, QStringLiteral("projectile inspect <file>")))
        return rc;
    projectile::Package p;
    if (const int rc = openProjectile(a.pos.at(1), &p))
        return rc;
    if (json()) {
        print(projectile::previewJson(p));
        return Ok;
    }
    outLine(projectile::trustNotice());
    outLine(QString());
    printPreview(p);
    outLine(QString());
    outLine(projectile::cleanText(p.source, true));
    return Ok;
}

int Cli::projectileApply()
{
    if (const int rc = needPos(2, 2, QStringLiteral("projectile apply <file> [--into DIR] [--fetch] [--from DIR] "
                                                    "[--accept sha256:...] [--answer QUESTION=Y|N] "
                                                    "[--file PROMPT=PATH] [--events]")))
        return rc;
    // It builds from downloads and may start innoextract on them; inspect reads.
    if (!dryRun() && !codeExecutionAllowed())
        return fail(Error, QStringLiteral("code_execution_forbidden"), codeExecutionRefusal());
    projectile::Package p;
    if (const int rc = openProjectile(a.pos.at(1), &p))
        return rc;
    const projectile::Preview v = projectile::preview(p.script);

    projectile::RunOptions o;
    o.network = a.flag("fetch");
    NetFetcher net;
    o.fetcher = &net;
    for (const QString &d : a.all("from")) {
        if (!QFileInfo(d).isDir())
            return usage(QStringLiteral("--from %1: no such folder").arg(d));
        o.fromDirs << QFileInfo(d).absoluteFilePath();
    }
    for (const QString &h : a.all("accept")) {
        if (!(h.startsWith(QLatin1String("sha256:")) && h.size() == 71)
            && !(h.startsWith(QLatin1String("disc-sha256:")) && h.size() == 76)
            && !(h.startsWith(QLatin1String("floppy-sha256:")) && h.size() == 78))
            return usage(QStringLiteral("--accept takes sha256:, disc-sha256: or floppy-sha256: and 64 hex digits, "
                                        "got '%1'").arg(h));
        o.accept.insert(h);
    }
    // Text and value are split where the script's own text ends, so either
    // may hold a "=", and a mistyped question is an error rather than ignored.
    const auto split = [](const QString &given, const QStringList &known, QString *text, QString *value) {
        for (const QString &k : known) {
            if (given.startsWith(k + QLatin1Char('='))) {
                *text = k;
                *value = given.mid(k.size() + 1);
                return true;
            }
        }
        return false;
    };
    for (const QString &s : a.all("answer")) {
        QString text, value;
        if (!split(s, v.questions, &text, &value))
            return usage(QStringLiteral("--answer: the script asks no such question: %1").arg(s));
        if (value.compare(QLatin1String("Y"), Qt::CaseInsensitive) != 0
            && value.compare(QLatin1String("N"), Qt::CaseInsensitive) != 0)
            return usage(QStringLiteral("--answer: '%1' is neither Y nor N").arg(value));
        o.answers.insert(text, value.compare(QLatin1String("Y"), Qt::CaseInsensitive) == 0);
    }
    for (const QString &s : a.all("file")) {
        QString text, value;
        if (!split(s, v.filePrompts + v.discs + v.floppies + v.folders + projectile::runnerPrompts(), &text, &value))
            return usage(QStringLiteral("--file: the script asks for no such file: %1").arg(s));
        o.files.insert(text, value);
    }

    const bool events = a.flag("events");
    if (events && json())
        return usage(QStringLiteral("--events and --json cannot be used together"));
    // A script without workdir() runs in a scratch folder: no games folder.
    const bool scratch = p.script.workdir.isEmpty();
    QString collection = a.opt("into");
    if (collection.isEmpty())
        collection = setting(QStringLiteral("library/gamesDir")).toString();
    if (collection.isEmpty() && !scratch && !events && !json() && ::isatty(STDIN_FILENO)) {
        writeErr("Folder for your games: ");
        QByteArray line;
        for (int c; (c = fgetc(stdin)) != EOF && c != '\n';)
            line.append(char(c));
        collection = QString::fromUtf8(line).trimmed();
    }
    if (collection.isEmpty() && !scratch)
        return usage(QStringLiteral("no folder for games: pass --into DIR or set library/gamesDir in the config"));
    if (!scratch)
        o.collection = QFileInfo(expandTilde(collection)).absoluteFilePath();

    if (dryRun()) {
        if (json()) {
            QJsonObject out = projectile::previewJson(p);
            out.insert(QStringLiteral("dryRun"), true);
            if (!p.script.workdir.isEmpty())
                out.insert(QStringLiteral("folder"), QDir(o.collection).filePath(QString::fromUtf8(p.script.workdir)));
            print(out);
        } else {
            printPreview(p);
            if (!p.script.workdir.isEmpty())
                outLine(QStringLiteral("would build in %1").arg(QDir(o.collection).filePath(QString::fromUtf8(p.script.workdir))));
        }
        return Ok;
    }

    const auto rcOf = [](const projectile::Report &r) {
        return r.outcome == projectile::Outcome::Done          ? int(Ok)
               : r.outcome == projectile::Outcome::NeedsAnswer ? int(NeedsAnswer)
                                                               : int(Error);
    };
    if (events) {
        EventHost host;
        const projectile::Report r = projectile::run(p, o, host);
        host.end(r.json());
        return rcOf(r);
    }
    if (json()) {
        CollectingHost host;
        const projectile::Report r = projectile::run(p, o, host);
        QJsonObject out = r.json();
        out.insert(QStringLiteral("output"), host.output);
        print(out);
        return rcOf(r);
    }

    outLine(projectile::trustNotice());
    outLine(QString());
    printPreview(p);
    outLine(QString());
    TerminalHost host;
    const projectile::Report r = projectile::run(p, o, host);
    for (const QString &s : r.soft)
        outLine(QStringLiteral("soft failure: ") + s);
    for (const auto &n : r.accepted)
        outLine(QStringLiteral("accepted at your own risk: %1 (%2)").arg(n.path, n.sha256));
    for (const auto &n : r.unverified)
        outLine(QStringLiteral("not verified: %1 (%2)").arg(n.path, n.sha256));
    if (r.outcome == projectile::Outcome::NeedsAnswer) {
        errLine(QStringLiteral("trebucket: %1").arg(r.message));
        if (r.needKind == QLatin1String("accept"))
            errLine(QStringLiteral("  inspect %1; if you accept it, run again with --accept %2").arg(r.needFile, r.needHash));
        else if (r.needKind == QLatin1String("config") || r.needKind == QLatin1String("library"))
            errLine(QStringLiteral("%1\n  if you accept it, run again with --accept %2").arg(r.needText, r.needHash));
        else if (r.needKind == QLatin1String("runner"))
            errLine(QStringLiteral("  set it with: trebucket config runner %1 PATH\n"
                                   "  or run again with --file \"%2=PATH\"").arg(r.needRunner, r.needText));
        else if (r.needKind == QLatin1String("disc")) {
            errLine(QStringLiteral("  run again with --file \"%1=IMAGE\" (a .iso, .cue or .mds)").arg(r.needText));
            for (const projectile::DriveChoice &d : r.needDrives)
                errLine(QStringLiteral("  or rip %1 with --file \"%2=%3\"\n    %4").arg(d.name, r.needText, d.device, d.note));
        }
        else if (r.needKind == QLatin1String("floppy")) {
            errLine(QStringLiteral("  run again with --file \"%1=IMAGE\" (a .ima, .img or .imd)").arg(r.needText));
            for (const projectile::DriveChoice &d : r.needDrives)
                errLine(QStringLiteral("  or read %1 with --file \"%2=%3\"\n    %4").arg(d.name, r.needText, d.device, d.note));
        }
        else if (r.needKind == QLatin1String("ask"))
            errLine(QStringLiteral("  run again with --answer \"%1=Y\" or =N").arg(r.needText));
        else if (r.needKind == QLatin1String("folder"))
            errLine(QStringLiteral("  run again with --file \"%1=FOLDER\"").arg(r.needText));
        else
            errLine(QStringLiteral("  run again with --file \"%1=PATH\"").arg(r.needText));
    } else if (r.outcome != projectile::Outcome::Done) {
        errLine(QStringLiteral("trebucket: %1").arg(r.message));
    }
    return rcOf(r);
}

int Cli::cmdProjectile()
{
    const QString sub = a.pos.value(0);
    if (sub == QLatin1String("inspect"))
        return projectileInspect();
    if (sub == QLatin1String("apply"))
        return projectileApply();
    if (sub == QLatin1String("hash"))
        return projectileHash();
    return usage(QStringLiteral("usage: trebucket projectile inspect|apply|hash <file>"));
}

// ---- shared libraries --------------------------------------------------------

int Cli::cmdLib()
{
    const QString sub = a.pos.value(0, QStringLiteral("list"));
    const QList<Game> games = lib.loadGames();
    if (sub == QLatin1String("list")) {
        if (const int rc = needPos(0, 1, QStringLiteral("lib [list]")))
            return rc;
        QStringList warnings;
        const QList<LibInfo> libs = installedLibs(&warnings);
        if (json()) {
            QJsonArray arr;
            for (const LibInfo &l : libs) {
                QJsonObject o = libJson(l);
                o.insert(QStringLiteral("users"), QJsonArray::fromStringList(libUsers(games, l.name, l.version)));
                arr.append(o);
            }
            print(QJsonObject{{QStringLiteral("libraries"), arr},
                              {QStringLiteral("warnings"), QJsonArray::fromStringList(warnings)}});
            return Ok;
        }
        for (const QString &w : warnings)
            warn(w);
        if (libs.isEmpty()) {
            outLine(QStringLiteral("no libraries installed (a projectile installs them with flib)"));
            return Ok;
        }
        QList<QStringList> rows;
        for (const LibInfo &l : libs) {
            const qsizetype users = libUsers(games, l.name, l.version).size();
            rows << QStringList{l.name, l.version, l.builtin ? QStringLiteral("bundled") : QString(),
                                users ? QString::number(users) : QString(),
                                projectile::cleanText(l.description.toUtf8())};
        }
        printTable({QStringLiteral("name"), QStringLiteral("version"), QStringLiteral("kind"), QStringLiteral("used by"),
                    QStringLiteral("description")},
                   rows);
        return Ok;
    }
    if (sub == QLatin1String("show")) {
        if (const int rc = needPos(2, 3, QStringLiteral("lib show NAME [VERSION]")))
            return rc;
        QString err;
        const auto l = findLib(a.pos.at(1), a.pos.value(2), &err);
        if (!l)
            return fail(NotFound, QStringLiteral("not_found"), err);
        const QStringList users = libUsers(games, l->name, l->version);
        QStringList older;
        for (const LibInfo &o : installedLibs())
            if (o.name == l->name && o.version != l->version)
                older << o.version;
        if (json()) {
            QJsonObject o = libJson(*l);
            o.insert(QStringLiteral("users"), QJsonArray::fromStringList(users));
            o.insert(QStringLiteral("otherVersions"), QJsonArray::fromStringList(older));
            QJsonObject reg;
            for (const QString &r : l->registry)
                reg.insert(QFileInfo(r).fileName(), QJsonArray::fromStringList(libRegistryLines(r)));
            o.insert(QStringLiteral("registryText"), reg);
            print(o);
            return Ok;
        }
        outLine(libShowText(*l, users, older));
        return Ok;
    }
    if (sub == QLatin1String("remove")) {
        if (const int rc = needPos(3, 3, QStringLiteral("lib remove NAME VERSION --yes [--force]")))
            return rc;
        const QString name = a.pos.at(1), version = a.pos.at(2);
        QString err;
        const auto l = findLib(name, version, &err);
        if (!l)
            return fail(NotFound, QStringLiteral("not_found"), err);
        if (l->builtin)
            return fail(Invalid, QStringLiteral("builtin"),
                        QStringLiteral("%1 %2 comes with trebucket and cannot be removed").arg(name, version));
        const QStringList users = libUsers(games, name, version);
        if (!users.isEmpty() && !a.flag("force"))
            return fail(Locked, QStringLiteral("in_use"),
                        QStringLiteral("%1 %2 is used by %3; add --force to remove it anyway")
                            .arg(name, version, users.join(QStringLiteral(", "))));
        if (!dryRun() && !a.flag("yes"))
            return fail(Usage, QStringLiteral("confirmation_required"),
                        QStringLiteral("this deletes %1; add --yes to do it").arg(l->dir));
        if (!dryRun() && !removeLib(name, version, &err))
            return fail(Error, QStringLiteral("write_failed"), err);
        QJsonObject o{{QStringLiteral("removed"), true}, {QStringLiteral("name"), name},
                      {QStringLiteral("version"), version}, {QStringLiteral("dir"), l->dir},
                      {QStringLiteral("users"), QJsonArray::fromStringList(users)}};
        if (dryRun())
            o.insert(QStringLiteral("dryRun"), true);
        if (json())
            print(o);
        else
            outLine(QStringLiteral("%1 %2 %3").arg(dryRun() ? QStringLiteral("would remove") : QStringLiteral("removed"), name, version));
        if (!users.isEmpty())
            warn(QStringLiteral("it was used by %1; an unpinned layer takes the newest version left, a pinned one "
                                "fails until it is installed again")
                     .arg(users.join(QStringLiteral(", "))));
        return Ok;
    }
    return usage(QStringLiteral("unknown lib command '%1'; see: trebucket help lib").arg(sub));
}

// The hashes verify() takes for a file: its sha256 and, for a disc image,
// the hash of the disc's file system, which any rip of that disc shares.
int Cli::projectileHash()
{
    if (a.pos.size() == 3)
        return projectileHashCompare();
    if (a.pos.size() != 2)
        return usage(QStringLiteral("usage: trebucket projectile hash <file> [<other image>]"));
    const QString file = QFileInfo(a.pos.at(1)).absoluteFilePath();
    if (!QFileInfo(file).isFile())
        return fail(Error, QStringLiteral("not_found"), QStringLiteral("%1 is not a file").arg(a.pos.at(1)));
    QString err;
    const QByteArray sha = sha256File(file, &err);
    if (sha.isEmpty())
        return fail(Error, QStringLiteral("read_failed"), err);
    QJsonObject o{{QStringLiteral("file"), file}, {QStringLiteral("sha256"), QStringLiteral("sha256:") + QString::fromLatin1(sha)}};
    QString why;
    if (isFloppyImage(file)) {
        int missing = 0;
        if (const auto fh = floppyHash(file, &why, &missing)) {
            o.insert(QStringLiteral("floppySha256"), *fh);
            o.insert(QStringLiteral("missingSectors"), missing);
        } else {
            o.insert(QStringLiteral("floppyError"), why);
        }
        QString fsWhy;
        if (const auto m = imageFsManifest(file, &fsWhy)) {
            o.insert(QStringLiteral("floppyfsSha256"), QStringLiteral("floppyfs-sha256:") + fsManifestHash(*m));
            o.insert(QStringLiteral("floppyfsFiles"),
                     double(std::count_if(m->cbegin(), m->cend(), [](const FsEntry &e) { return !e.dir; })));
        } else {
            o.insert(QStringLiteral("floppyfsError"), fsWhy);
        }
    } else if (isDiscImageName(file)) {
        if (const auto dh = discDataHash(file, &why)) {
            o.insert(QStringLiteral("discSha256"), *dh);
            if (const auto l = discLayout(file, nullptr))
                o.insert(QStringLiteral("dataFile"), l->data);
        } else {
            o.insert(QStringLiteral("discError"), why);
        }
        // The audio's lengths, whatever the data track holds: "+audio:" on
        // the discfs hash, and on their own as "redbook:".
        QString lengths;
        QString audioWhy;
        if (const auto audio = discAudioLengths(file, &audioWhy); audio && !audio->isEmpty()) {
            QStringList l;
            QJsonArray ja;
            for (double d : *audio) {
                l << QString::number(d, 'f', 1);
                ja.append(std::round(d * 10) / 10);
            }
            o.insert(QStringLiteral("audioLengths"), ja);
            lengths = l.join(QLatin1Char(','));
            o.insert(QStringLiteral("redbook"), QStringLiteral("redbook:") + lengths);
        }
        QString fsWhy;
        if (const auto m = imageFsManifest(file, &fsWhy)) {
            QString fs = QStringLiteral("discfs-sha256:") + fsManifestHash(*m);
            o.insert(QStringLiteral("discfsFiles"), double(std::count_if(m->cbegin(), m->cend(), [](const FsEntry &e) { return !e.dir; })));
            if (!lengths.isEmpty())
                fs += QStringLiteral("+audio:") + lengths;
            o.insert(QStringLiteral("discfsSha256"), fs);
        } else {
            o.insert(QStringLiteral("discfsError"), fsWhy);
        }
        QString tocWhy;
        if (const auto toc = discToc(file, &tocWhy)) {
            QJsonArray tracks;
            for (const DiscTrack &t : toc->tracks)
                tracks.append(QJsonObject{{QStringLiteral("number"), t.number},
                                          {QStringLiteral("audio"), t.audio},
                                          {QStringLiteral("lba"), double(t.lba)},
                                          {QStringLiteral("sectors"), double(t.sectors)},
                                          {QStringLiteral("pregap"), double(t.pregap)}});
            o.insert(QStringLiteral("tracks"), tracks);
            o.insert(QStringLiteral("leadout"), double(toc->leadout));
        }
    }
    if (json()) {
        print(o);
        return Ok;
    }
    outLine(o.value(QLatin1String("sha256")).toString());
    if (o.contains(QLatin1String("discSha256")))
        outLine(o.value(QLatin1String("discSha256")).toString());
    else if (o.contains(QLatin1String("discError")))
        warn(QStringLiteral("no disc hash: %1").arg(why));
    if (o.contains(QLatin1String("floppySha256"))) {
        outLine(o.value(QLatin1String("floppySha256")).toString());
        if (const int n = o.value(QLatin1String("missingSectors")).toInt())
            warn(QStringLiteral("the image has no data for %1 sector(s); they are hashed as zeros").arg(n));
    } else if (o.contains(QLatin1String("floppyError"))) {
        warn(QStringLiteral("no floppy hash: %1").arg(o.value(QLatin1String("floppyError")).toString()));
    }
    if (o.contains(QLatin1String("floppyfsSha256")))
        outLine(o.value(QLatin1String("floppyfsSha256")).toString());
    else if (o.contains(QLatin1String("floppyfsError")))
        warn(QStringLiteral("no file system hash: %1").arg(o.value(QLatin1String("floppyfsError")).toString()));
    if (o.contains(QLatin1String("discfsSha256")))
        outLine(o.value(QLatin1String("discfsSha256")).toString());
    else if (o.contains(QLatin1String("discfsError")))
        warn(QStringLiteral("no file system hash: %1").arg(o.value(QLatin1String("discfsError")).toString()));
    if (o.contains(QLatin1String("redbook")))
        outLine(o.value(QLatin1String("redbook")).toString());
    const QJsonArray tracks = o.value(QLatin1String("tracks")).toArray();
    for (const QJsonValue &v : tracks) {
        const QJsonObject t = v.toObject();
        const qint64 lba = qint64(t.value(QLatin1String("lba")).toDouble());
        const qint64 n = qint64(t.value(QLatin1String("sectors")).toDouble());
        outLine(QStringLiteral("  track %1  %2  %3  %4 sectors (%5:%6)")
                    .arg(t.value(QLatin1String("number")).toInt(), 2)
                    .arg(t.value(QLatin1String("audio")).toBool() ? QStringLiteral("audio") : QStringLiteral("data "))
                    .arg(QStringLiteral("at %1").arg(lba), -10)
                    .arg(n, 7)
                    .arg(n / 4500, 2, 10, QLatin1Char('0'))
                    .arg(n / 75 % 60, 2, 10, QLatin1Char('0')));
    }
    if (!tracks.isEmpty())
        outLine(QStringLiteral("  lead-out at %1").arg(qint64(o.value(QLatin1String("leadout")).toDouble())));
    return Ok;
}

// Two images file by file: what only one has and what differs.
int Cli::projectileHashCompare()
{
    FsManifest m[2];
    QString files[2];
    for (int i = 0; i < 2; ++i) {
        files[i] = QFileInfo(a.pos.at(1 + i)).absoluteFilePath();
        if (!QFileInfo(files[i]).isFile())
            return fail(Error, QStringLiteral("not_found"), QStringLiteral("%1 is not a file").arg(a.pos.at(1 + i)));
        QString why;
        const auto got = imageFsManifest(files[i], &why);
        if (!got)
            return fail(Error, QStringLiteral("read_failed"), why);
        m[i] = *got;
    }
    const FsDiff d = compareFsManifests(m[0], m[1]);
    // The two lists are the same kind of thing either way; only the name
    // says which a verify() would take.
    const auto kind = [](const QString &f) {
        return isFloppyImage(f) ? QStringLiteral("floppyfs-sha256:") : QStringLiteral("discfs-sha256:");
    };
    const QString ha = kind(files[0]) + fsManifestHash(m[0]);
    const QString hb = kind(files[1]) + fsManifestHash(m[1]);
    if (json()) {
        print(QJsonObject{{QStringLiteral("a"), files[0]},
                          {QStringLiteral("b"), files[1]},
                          {QStringLiteral("aSha256"), ha},
                          {QStringLiteral("bSha256"), hb},
                          {QStringLiteral("same"), fsManifestHash(m[0]) == fsManifestHash(m[1])},
                          {QStringLiteral("onlyA"), QJsonArray::fromStringList(d.onlyA)},
                          {QStringLiteral("onlyB"), QJsonArray::fromStringList(d.onlyB)},
                          {QStringLiteral("differ"), QJsonArray::fromStringList(d.differ)}});
        return Ok;
    }
    outLine(QStringLiteral("A %1").arg(ha));
    outLine(QStringLiteral("B %1").arg(hb));
    for (const QString &p : d.onlyA)
        outLine(QStringLiteral("only in A  %1").arg(p));
    for (const QString &p : d.onlyB)
        outLine(QStringLiteral("only in B  %1").arg(p));
    for (const QString &p : d.differ)
        outLine(QStringLiteral("differs    %1").arg(p));
    outLine(fsManifestHash(m[0]) == fsManifestHash(m[1]) ? QStringLiteral("same files") : QStringLiteral("%1 only in A, %2 only in B, %3 differ")
                                                          .arg(d.onlyA.size()).arg(d.onlyB.size()).arg(d.differ.size()));
    return Ok;
}

int Cli::cmdConvert()
{
    if (const int rc = needPos(1, 1, QStringLiteral("convert <game>[:<version>] [--output FILE.zip]")))
        return rc;
    Target t;
    if (const int rc = resolve(a.pos.at(0), true, &t))
        return rc;
    const Version v = *t.v;
    const ConvertPlan plan = planConversion(t.g, v, a.opt("output"));
    if (!plan.error.isEmpty())
        return fail(Error, QStringLiteral("cannot_convert"), plan.error);
    QJsonObject o{{QStringLiteral("game"), t.g.id()},
                  {QStringLiteral("version"), v.id},
                  {QStringLiteral("sourceFolder"), plan.sourceFolder},
                  {QStringLiteral("archive"), plan.output},
                  {QStringLiteral("excluded"), QJsonArray::fromStringList(plan.excluded)}};
    if (dryRun()) {
        o.insert(QStringLiteral("dryRun"), true);
        o.insert(QStringLiteral("converted"), false);
        if (json()) {
            print(o);
        } else {
            outLine(QStringLiteral("would pack %1 into %2").arg(plan.sourceFolder, plan.output));
            for (const QString &e : plan.excluded)
                outLine(QStringLiteral("  leaving out %1").arg(e));
        }
        return Ok;
    }
    QString err;
    const auto locks = lockWholeGame(t.g.folder, QStringLiteral("(convert)"), &err);
    if (locks.empty())
        return fail(Locked, QStringLiteral("running"), err);
    int lastPct = -1;
    const ConvertResult r = writeZipFromFolder(plan, [&](qint64 done, qint64 total) {
        if (json() || total <= 0)
            return;
        const int pct = int(done * 100 / total);
        if (pct != lastPct) {
            lastPct = pct;
            writeErr(QStringLiteral("\rpacking ... %1%").arg(pct).toUtf8());
        }
    });
    if (!json() && lastPct >= 0)
        writeErr("\n");
    if (!r.ok)
        return fail(Error, QStringLiteral("convert_failed"), r.error);
    for (const QString &w : r.warnings)
        warn(w);
    o.insert(QStringLiteral("files"), double(r.files));
    o.insert(QStringLiteral("bytes"), double(r.bytes));
    o.insert(QStringLiteral("sha256"), r.sha256);
    o.insert(QStringLiteral("warnings"), QJsonArray::fromStringList(r.warnings));

    // Switch the version to the archive.
    auto lk = lockForWrite(t.g.filePath(), &err);
    if (!lk)
        return fail(Error, QStringLiteral("lock_failed"), err);
    auto doc = readGameDoc(t.g.filePath(), &err);
    if (!doc)
        return fail(Error, QStringLiteral("read_failed"), err);
    QJsonArray vs = doc->value(QLatin1String("versions")).toArray();
    const int i = versionIndex(*doc, v.id);
    if (i < 0)
        return fail(Error, QStringLiteral("error"), QStringLiteral("version %1 disappeared from trebucket.json").arg(v.id));
    const QJsonObject before = vs.at(i).toObject();
    vs.replace(i, convertedVersion(before, t.g, plan, r.sha256));
    QJsonObject newDoc = *doc;
    newDoc.insert(QStringLiteral("versions"), vs);
    if (!atomicWrite(t.g.filePath(), toJson(newDoc), &err))
        return fail(Error, QStringLiteral("write_failed"),
                    QStringLiteral("%1 (the archive %2 was written; point the version at it by hand)").arg(err, plan.output));
    o.insert(QStringLiteral("converted"), true);
    o.insert(QStringLiteral("diff"), jsonDiff(*doc, newDoc));
    if (json()) {
        print(o);
    } else {
        outLine(QStringLiteral("wrote %1 (%2 files, %3 bytes, verified)").arg(plan.output).arg(r.files).arg(r.bytes));
        outLine(QStringLiteral("%1:%2 now runs from the archive. The folder %3 was not touched; delete the game files there by hand once the archive works.")
                    .arg(t.g.id(), v.id, plan.sourceFolder));
    }
    return Ok;
}

int Cli::cmdPatch()
{
    const QString use = QStringLiteral("patch make <original> <modified> [--bps] [--as REL] [--output FILE] [--force]");
    if (a.pos.value(0) != QLatin1String("make"))
        return usage(QStringLiteral("usage: trebucket ") + use);
    if (const int rc = needPos(3, 3, use))
        return rc;
    if (!a.flag("bps"))
        return cmdPatchText();
    if (a.has("as"))
        return usage(QStringLiteral("--as is for text patches; a .bps patch names its file in the game (\"file\")"));
    const QString orig = a.pos.at(1), mod = a.pos.at(2);
    const QString output = a.has("output") ? a.opt("output") : mod + QStringLiteral(".bps");
    // Mapped, not read: an ISO is often over a GiB.
    MappedFile om, mm;
    for (const auto &[path, mf] : {std::pair{orig, &om}, std::pair{mod, &mm}}) {
        if (!QFileInfo(path).isFile())
            return fail(NotFound, QStringLiteral("not_found"), QStringLiteral("%1 is not a file").arg(path));
        QString err;
        if (!mf->open(path, &err))
            return fail(Error, QStringLiteral("read_failed"), err);
        if (mf->size() > kBpsMaxFile)
            return fail(Error, QStringLiteral("too_large"), QStringLiteral("%1 is over 1 TiB").arg(path));
    }
    if (QFileInfo(output).absoluteFilePath() == QFileInfo(orig).absoluteFilePath()
        || QFileInfo(output).absoluteFilePath() == QFileInfo(mod).absoluteFilePath())
        return usage(QStringLiteral("--output must not be one of the two files"));
    if (QFileInfo::exists(output) && !a.flag("force") && !dryRun())
        return fail(Error, QStringLiteral("exists"), QStringLiteral("%1 already exists (--force replaces it)").arg(output));
    const bool linear = bpsLinearFor(om.size(), mm.size());
    const QByteArray patch = bpsMake(om.data(), om.size(), mm.data(), mm.size());
    QString err;
    if (!bpsReproduces(patch, om.data(), om.size(), mm.data(), mm.size(), &err))
        return fail(Error, QStringLiteral("internal"),
                    QStringLiteral("the patch does not reproduce %1 (%2); this is a bug").arg(mod, err));
    const bool write = !dryRun();
    if (write && !atomicWrite(output, patch, &err))
        return fail(Error, QStringLiteral("write_failed"), err);
    // The patch's trailer holds both CRCs.
    const auto crcHex = [&](int at) {
        const auto *p = reinterpret_cast<const uchar *>(patch.constData()) + patch.size() - 12 + at;
        const quint32 v = quint32(p[0]) | quint32(p[1]) << 8 | quint32(p[2]) << 16 | quint32(p[3]) << 24;
        return QStringLiteral("%1").arg(v, 8, 16, QLatin1Char('0'));
    };
    const QString method = linear ? QStringLiteral("linear") : QStringLiteral("search");
    if (json()) {
        print(QJsonObject{{QStringLiteral("original"), orig},
                          {QStringLiteral("modified"), mod},
                          {QStringLiteral("output"), output},
                          {QStringLiteral("originalSize"), double(om.size())},
                          {QStringLiteral("modifiedSize"), double(mm.size())},
                          {QStringLiteral("originalCrc32"), crcHex(0)},
                          {QStringLiteral("modifiedCrc32"), crcHex(4)},
                          {QStringLiteral("patchSize"), double(patch.size())},
                          {QStringLiteral("method"), method},
                          {QStringLiteral("written"), write}});
    } else {
        outLine(QStringLiteral("%1 %2 (%3 bytes; %4 → %5, %6, checked)")
                    .arg(write ? QStringLiteral("wrote") : QStringLiteral("would write"), output)
                    .arg(patch.size())
                    .arg(crcHex(0), crcHex(4),
                         linear ? QStringLiteral("compared in place") : QStringLiteral("searched for moved data")));
    }
    return Ok;
}

int Cli::cmdPatchText()
{
    const QString orig = a.pos.at(1), mod = a.pos.at(2);
    const QFileInfo oi(orig), mi(mod);
    for (const QFileInfo &fi : {oi, mi})
        if (!fi.exists())
            return fail(NotFound, QStringLiteral("not_found"), QStringLiteral("%1 not found").arg(fi.filePath()));
    if (oi.isDir() != mi.isDir())
        return usage(QStringLiteral("give two files or two folders"));
    if (oi.isDir() && a.has("as"))
        return usage(QStringLiteral("--as is for two files; folders give their own paths"));
    QString path = a.has("as") ? a.opt("as") : mi.fileName();
    if (!oi.isDir()) {
        QString why;
        const auto safe = safeEntryPath(path, &why);
        if (!safe || safe->isEmpty())
            return usage(QStringLiteral("--as '%1' is not a valid relative path (%2)").arg(path, why));
        path = *safe;
    }
    const QString output = a.has("output") ? a.opt("output")
                                           : (oi.isDir() ? QDir::cleanPath(mi.absoluteFilePath()) : mod) + QStringLiteral(".patch");
    const QString outAbs = QFileInfo(output).absoluteFilePath();
    for (const QFileInfo &fi : {oi, mi})
        if (outAbs == fi.absoluteFilePath() || (fi.isDir() && outAbs.startsWith(fi.absoluteFilePath() + QLatin1Char('/'))))
            return usage(QStringLiteral("--output must not be one of the inputs or inside them"));
    if (QFileInfo::exists(output) && !a.flag("force") && !dryRun())
        return fail(Error, QStringLiteral("exists"), QStringLiteral("%1 already exists (--force replaces it)").arg(output));
    QString err;
    int files = 0;
    const auto patch = makePatch(orig, mod, path, &files, &err);
    if (!patch)
        return fail(Error, QStringLiteral("make_failed"), err);
    if (files == 0)
        return fail(Error, QStringLiteral("no_changes"), QStringLiteral("%1 and %2 are the same").arg(orig, mod));
    if (!checkPatch(*patch, orig, mod, path, &err))
        return fail(Error, QStringLiteral("internal"), QStringLiteral("%1; this is a bug").arg(err));
    const bool write = !dryRun();
    if (write && !atomicWrite(output, *patch, &err))
        return fail(Error, QStringLiteral("write_failed"), err);
    if (json()) {
        print(QJsonObject{{QStringLiteral("original"), orig},
                          {QStringLiteral("modified"), mod},
                          {QStringLiteral("output"), output},
                          {QStringLiteral("format"), QStringLiteral("git")},
                          {QStringLiteral("strip"), 1},
                          {QStringLiteral("files"), files},
                          {QStringLiteral("patchSize"), double(patch->size())},
                          {QStringLiteral("written"), write}});
    } else {
        outLine(QStringLiteral("%1 %2 (%3 file%4, %5 bytes, strip 1, checked)")
                    .arg(write ? QStringLiteral("wrote") : QStringLiteral("would write"), output)
                    .arg(files)
                    .arg(files == 1 ? QString() : QStringLiteral("s"))
                    .arg(patch->size()));
    }
    return Ok;
}

// ---- build ---------------------------------------------------------------------

static QString sizeText(qint64 bytes)
{
    if (bytes >= (qint64(1) << 30))
        return QStringLiteral("%1 GB").arg(double(bytes) / double(qint64(1) << 30), 0, 'f', 1);
    if (bytes >= (1 << 20))
        return QStringLiteral("%1 MB").arg(double(bytes) / double(1 << 20), 0, 'f', 1);
    return QStringLiteral("%1 KB").arg((bytes + 1023) / 1024);
}

int Cli::cmdBuild()
{
    const QString synopsis = QStringLiteral("build list\n"
                                            "       trebucket build remove <game>[:<version>] [--force]\n"
                                            "       trebucket build remove --all --yes [--force]\n"
                                            "       trebucket build prune [--dry-run]\n"
                                            "       trebucket build rebuild <game>[:<version>] [--detach]");
    const QString sub = a.pos.value(0);
    const QList<Game> games = lib.loadGames();
    const QStringList roots = buildRoots(games);

    if (sub == QLatin1String("list")) {
        if (a.pos.size() != 1)
            return usage(QStringLiteral("usage: trebucket %1").arg(synopsis));
        const QList<BuildInfo> bs = listBuilds(roots);
        if (json()) {
            QJsonArray arr;
            qint64 total = 0;
            for (const BuildInfo &b : bs) {
                arr.append(b.toJson());
                total += b.record.bytes;
            }
            print(QJsonObject{{QStringLiteral("builds"), arr}, {QStringLiteral("bytes"), double(total)},
                              {QStringLiteral("roots"), QJsonArray::fromStringList(roots)},
                              {QStringLiteral("expiryDays"), buildExpiryDays()}});
            return Ok;
        }
        if (bs.isEmpty()) {
            outLine(QStringLiteral("no kept builds"));
            return Ok;
        }
        qint64 total = 0;
        for (const BuildInfo &b : bs) {
            total += b.record.bytes;
            const QDateTime used = b.record.lastUsed();
            outLine(QStringLiteral("%1:%2  %3  %4  %5  %6")
                        .arg(b.record.gameId, b.record.version, b.status, sizeText(b.record.bytes),
                             b.record.lastLaunch.isEmpty() ? QStringLiteral("never launched")
                                                           : QStringLiteral("launched %1").arg(used.toString(QStringLiteral("yyyy-MM-dd"))),
                             b.record.dir));
            for (const QString &n : b.notes)
                outLine(QStringLiteral("    ") + n);
        }
        outLine(QStringLiteral("%1 build%2, %3").arg(bs.size()).arg(bs.size() == 1 ? QString() : QStringLiteral("s"), sizeText(total)));
        return Ok;
    }

    if (sub == QLatin1String("remove")) {
        const bool all = a.flag("all");
        if (all ? a.pos.size() != 1 : a.pos.size() != 2)
            return usage(QStringLiteral("usage: trebucket %1").arg(synopsis));
        QList<BuildInfo> targets;
        const QList<BuildInfo> bs = listBuilds(roots);
        if (all) {
            if (!a.flag("yes") && !dryRun())
                return usage(QStringLiteral("this removes %1; add --yes to do it").arg(bs.size() == 1 ? QStringLiteral("the one kept build") : QStringLiteral("all %1 kept builds").arg(bs.size())));
            targets = bs;
        } else {
            Target t;
            if (const int rc = resolve(a.pos.at(1), false, &t))
                return rc;
            for (const BuildInfo &b : bs)
                if (QDir::cleanPath(b.record.gameFolder) == QDir::cleanPath(t.g.folder)
                    && (!t.explicitVersion || b.record.version == t.versionId))
                    targets << b;
            if (targets.isEmpty())
                return fail(NotFound, QStringLiteral("no_build"),
                            t.explicitVersion ? QStringLiteral("%1:%2 has no kept build").arg(t.g.id(), t.versionId)
                                              : QStringLiteral("%1 has no kept builds").arg(t.g.id()));
        }
        QJsonArray removed, failed;
        qint64 bytes = 0;
        for (const BuildInfo &b : targets) {
            QString e;
            if (!dryRun() && !removeBuild(b.record.dir, b.root, a.flag("force"), &e)) {
                failed.append(QJsonObject{{QStringLiteral("dir"), b.record.dir}, {QStringLiteral("message"), e}});
                if (!json())
                    errLine(QStringLiteral("trebucket: ") + e);
                continue;
            }
            removed.append(b.record.dir);
            bytes += b.record.bytes;
            if (!json())
                outLine(QStringLiteral("%1 %2:%3 (%4) %5")
                            .arg(dryRun() ? QStringLiteral("would remove") : QStringLiteral("removed"), b.record.gameId,
                                 b.record.version, sizeText(b.record.bytes), b.record.dir));
        }
        if (json()) {
            QJsonObject o{{QStringLiteral("removed"), removed}, {QStringLiteral("bytes"), double(bytes)}};
            if (!failed.isEmpty())
                o.insert(QStringLiteral("failed"), failed);
            if (dryRun())
                o.insert(QStringLiteral("dryRun"), true);
            print(o);
        } else if (targets.isEmpty()) {
            outLine(QStringLiteral("no kept builds"));
        }
        return failed.isEmpty() ? Ok : Error;
    }

    if (sub == QLatin1String("prune")) {
        if (a.pos.size() != 1)
            return usage(QStringLiteral("usage: trebucket %1").arg(synopsis));
        const int days = buildExpiryDays();
        const PruneResult r = pruneBuilds(roots, days, QString(), dryRun());
        if (json()) {
            QJsonObject o{{QStringLiteral("days"), days},
                          {QStringLiteral("removed"), QJsonArray::fromStringList(r.removed)},
                          {QStringLiteral("kept"), QJsonArray::fromStringList(r.kept)},
                          {QStringLiteral("bytes"), double(r.bytes)}};
            if (dryRun())
                o.insert(QStringLiteral("dryRun"), true);
            print(o);
            return Ok;
        }
        if (days == 0) {
            outLine(QStringLiteral("automatic removal is off (trebucket config build-expiry); nothing pruned"));
            return Ok;
        }
        for (const QString &d : r.removed)
            outLine(QStringLiteral("%1 %2").arg(dryRun() ? QStringLiteral("would remove") : QStringLiteral("removed"), d));
        for (const QString &k : r.kept)
            outLine(QStringLiteral("kept %1").arg(k));
        outLine(QStringLiteral("%1 build%2 not launched for %3 %4 (%5)")
                    .arg(r.removed.size())
                    .arg(r.removed.size() == 1 ? QString() : QStringLiteral("s"))
                    .arg(describeExpiry(days))
                    .arg(dryRun() ? QStringLiteral("would be removed") : QStringLiteral("removed"), sizeText(r.bytes)));
        return Ok;
    }

    if (sub == QLatin1String("rebuild")) {
        if (a.pos.size() != 2)
            return usage(QStringLiteral("usage: trebucket %1").arg(synopsis));
        Target t;
        if (const int rc = resolve(a.pos.at(1), true, &t))
            return rc;
        if (!t.v->isArchive() || !t.v->keepBuild)
            return fail(Invalid, QStringLiteral("not_kept"),
                        QStringLiteral("%1:%2 does not keep its build (needs archive mode and keepBuild)").arg(t.g.id(), t.v->id));
        if (const int rc = needProfile())
            return rc;
        if (const auto r = launchBlocker(t.g.folder, currentProfile()))
            return fail(Locked, QStringLiteral("running"),
                        QStringLiteral("version %1 of %2 is running%3%4").arg(r->version, t.g.id(), forProfile(*r), r->where()));
        if (dryRun()) {
            if (json())
                print(QJsonObject{{QStringLiteral("game"), t.g.id()}, {QStringLiteral("version"), t.v->id},
                                  {QStringLiteral("dir"), keptBuildDir(t.g, *t.v)}, {QStringLiteral("dryRun"), true}});
            else
                outLine(QStringLiteral("would rebuild %1:%2 in %3").arg(t.g.id(), t.v->id, keptBuildDir(t.g, *t.v)));
            return Ok;
        }
        return launchSupervised(t, a.flag("detach"), true);
    }
    return usage(QStringLiteral("usage: trebucket %1").arg(synopsis));
}

int Cli::run()
{
    if (a.command.isEmpty() || a.command == QLatin1String("help") || a.flag("help")) {
        const QString topic = a.command == QLatin1String("help") ? a.pos.value(0) : a.command;
        if (!topic.isEmpty() && !isCommand(topic))
            return usage(QStringLiteral("unknown command '%1'; see: trebucket help").arg(topic));
        writeOut(helpText(topic).toUtf8());
        return Ok;
    }
    if (!isCommand(a.command))
        return usage(QStringLiteral("unknown command '%1'; see: trebucket help").arg(a.command));
    if (a.command == QLatin1String("schema"))
        return cmdSchema();
    if (a.command == QLatin1String("config"))
        return cmdConfig();
    if (a.command == QLatin1String("mcp"))
        return cmdMcp();
    if (a.command == QLatin1String("serve"))
        return cmdServe();
    if (a.command == QLatin1String("patch"))
        return cmdPatch();
    if (a.command == QLatin1String("kiosk") && a.pos.value(0) == QLatin1String("volume"))
        return cmdKioskVolume();
    // main() runs the kiosk itself when it is built in.
    if (a.command == QLatin1String("kiosk"))
        return fail(Error, QStringLiteral("not_built"),
                    QStringLiteral("this trebucket was built without the kiosk (TREBUCKET_KIOSK=OFF)"));
    // A --profile or $TREBUCKET_PROFILE that names no profile is a mistake
    // for every command but `profile` itself (which lists and fixes them).
    if (a.command != QLatin1String("profile")) {
        const ProfileState ps = profileState();
        if (!ps.error.isEmpty())
            return fail(Usage, QStringLiteral("no_profile"), ps.error);
    }
    // The local copy of a shared config folder (localcopy.h): the config
    // and each game's trebucket.json and play time, before the command.
    if (localCopyEnabled() && a.command != QLatin1String("sync") && a.command != QLatin1String("running")
        && a.command != QLatin1String("stop")) {
        const SyncReport r = LocalCopy::sync(LocalCopy::Scope::Light);
        if (!json()) {
            if (!r.configOnline)
                errLine(QStringLiteral("trebucket: %1 cannot be reached; using the local copy").arg(configDirTarget()));
            for (const SyncConflict &x : r.conflicts)
                errLine(QStringLiteral("trebucket: %1 changed here and on the share; the shared one is kept, yours "
                                       "saved as %2 (see: trebucket sync status)")
                            .arg(x.file, x.copy));
        }
    }
    QString err;
    if (!lib.load(&err))
        return fail(Error, QStringLiteral("library_error"), err);

    const QString &c = a.command;
    if (c == QLatin1String("list")) return cmdList();
    if (c == QLatin1String("show")) return cmdShow();
    if (c == QLatin1String("add")) return cmdAdd();
    if (c == QLatin1String("new")) return cmdNew();
    if (c == QLatin1String("remove")) return cmdRemove();
    if (c == QLatin1String("get")) return cmdGet();
    if (c == QLatin1String("set")) return cmdSet();
    if (c == QLatin1String("edit")) return cmdEdit();
    if (c == QLatin1String("version")) return cmdVersion();
    if (c == QLatin1String("validate")) return cmdValidate();
    if (c == QLatin1String("migrate")) return cmdMigrate();
    if (c == QLatin1String("cmdline")) return cmdCmdline();
    if (c == QLatin1String("launch")) return cmdLaunch();
    if (c == QLatin1String("running")) return cmdRunning();
    if (c == QLatin1String("stop")) return cmdStop();
    if (c == QLatin1String("disc")) return cmdDisc();
    if (c == QLatin1String("data")) return cmdData();
    if (c == QLatin1String("verify")) return cmdVerify();
    if (c == QLatin1String("prefix")) return cmdPrefix();
    if (c == QLatin1String("profile")) return cmdProfile();
    if (c == QLatin1String("logs")) return cmdLogs();
    if (c == QLatin1String("pad")) return cmdPad();
    if (c == QLatin1String("convert")) return cmdConvert();
    if (c == QLatin1String("projectile")) return cmdProjectile();
    if (c == QLatin1String("lib")) return cmdLib();
    if (c == QLatin1String("build")) return cmdBuild();
    if (c == QLatin1String("sync")) return cmdSync();
    if (c == QLatin1String("remote")) return cmdRemote();
    if (c == QLatin1String("import-dbgl"))
        return fail(Error, QStringLiteral("not_implemented"), QStringLiteral("import-dbgl is not implemented yet"));
    return usage(QStringLiteral("unknown command '%1'").arg(c));
}

} // namespace

int run(const QStringList &args)
{
    // Run by the session supervisor around a remote game's session.
    if (args.value(0) == QLatin1String("__remote"))
        return remote::runHelper(args.mid(1));
    Args a;
    QString err;
    if (!parseArgs(args, &a, &err)) {
        const bool json = args.contains(QLatin1String("--json"));
        if (json)
            writeErr(toJson(QJsonValue(QJsonObject{{QStringLiteral("error"), QStringLiteral("usage")},
                                                   {QStringLiteral("message"), err}}),
                            true)
                     + '\n');
        else
            errLine(QStringLiteral("trebucket: %1 (see: trebucket help)").arg(err));
        return Usage;
    }
    Cli c(std::move(a));
    return c.run();
}

} // namespace cli
} // namespace tb
