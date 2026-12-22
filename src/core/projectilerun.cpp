// SPDX-License-Identifier: EUPL-1.2
#include "projectilerun.h"
#include "archive.h"
#include "bps.h"
#include "convert.h"
#include "disc.h"
#include "discstrip.h"
#include "floppy.h"
#include "game.h"
#include "glob.h"
#include "hash.h"
#include "bukadat.h"
#include "iscab.h"
#include "library.h"
#include "libs.h"
#include "rip.h"
#include "rtpatch.h"
#include "lock.h"
#include "patch.h"
#include "process.h"
#include "schema.h"
#include "settings.h"
#include "util.h"
#include "validate.h"

#include <QCryptographicHash>
#include <QCoreApplication>
#include <QDir>
#include <QRegularExpression>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QUrl>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <sys/stat.h>
#include <unistd.h>

namespace tb::projectile {

Host::~Host() = default;

std::optional<QString> Host::askDisc(const QString &text, const QList<DriveChoice> &, const QString &)
{
    return askFile(text);
}

std::optional<QString> Host::askFolder(const QString &text)
{
    return askFile(text);
}
Fetcher::~Fetcher() = default;

QString trustNotice()
{
    return QStringLiteral("Projectiles, like all software, can be careless or hostile. Inspect this one or get it "
                          "from someone you trust. trebucket tries to protect you, but can't guarantee it.");
}

QString bundledProjectilesDir()
{
    const QString app = selfDir();
    if (app.isEmpty())
        return QString();
    const QString d = QDir::cleanPath(app + QStringLiteral("/../share/trebucket/projectiles"));
    return QFileInfo(d).isDir() ? d : QString();
}

QString projectileFile(const QString &arg)
{
    if (QFileInfo::exists(arg) || !validLibName(arg))
        return arg;
    const QString dir = bundledProjectilesDir();
    const QString f = dir + QLatin1Char('/') + arg + QStringLiteral(".projectile");
    return !dir.isEmpty() && QFileInfo(f).isFile() ? f : arg;
}

QString bundleFileFor(const QString &packagePath, const QString &name)
{
    const QFileInfo fi(packagePath);
    return fi.absoluteDir().filePath(fi.completeBaseName() + (name.isEmpty() ? QString() : QLatin1Char('-') + name) +
                                     QStringLiteral(".bundle"));
}

const Package::Bundle &Package::bundle(const QString &name) const
{
    static const Bundle none;
    const auto it = bundles.constFind(name);
    return it == bundles.cend() ? none : *it;
}

namespace {

// Never fails: a bundle that cannot be used is left out, and the note says why.
void openBundle(Package *p, const QString &name)
{
    Package::Bundle &b = p->bundles[name];
    b.name = name;
    b.path = bundleFileFor(p->path, name);
    const QStringList pins = p->script.bundlePins.value(name);
    if (!QFileInfo(b.path).isFile()) {
        b.note = pins.isEmpty() ? QString() : QStringLiteral("no bundle next to the projectile (%1)").arg(b.path);
        return;
    }
    b.found = true;
    QString err;
    const QByteArray h = sha256File(b.path, &err);
    if (h.isEmpty()) {
        b.note = QStringLiteral("%1 cannot be read, so it is left out: %2").arg(b.path, err);
        return;
    }
    b.sha256 = QStringLiteral("sha256:") + QString::fromLatin1(h);
    if (pins.isEmpty()) {
        b.note = QStringLiteral("%1 is left out: the projectile pins no bundle").arg(b.path);
        return;
    }
    if (!pins.contains(b.sha256)) {
        b.note = QStringLiteral("%1 is left out: it is not the bundle the projectile pins (it is %2)").arg(b.path, b.sha256);
        return;
    }
    QList<ArchiveEntryInfo> entries;
    if (!listArchive(b.path, QStringLiteral("UTF-8"), &entries, &err)) {
        b.note = QStringLiteral("%1 is left out: %2").arg(b.path, err);
        return;
    }
    for (const ArchiveEntryInfo &e : entries)
        if (e.type == EntryType::File)
            b.files << e.path;
    b.trusted = true;
    b.note = QStringLiteral("%1, pinned by the projectile").arg(b.path);
}

} // namespace

bool openPackage(const QString &path, Package *out, QList<Issue> *issues, QString *error)
{
    if (!QFileInfo(path).isFile()) {
        *error = QStringLiteral("%1: no such file").arg(path);
        return false;
    }
    QList<ArchiveEntryInfo> entries;
    if (!listArchive(path, QStringLiteral("UTF-8"), &entries, error))
        return false;
    Package p;
    p.path = QFileInfo(path).absoluteFilePath();
    bool hasScript = false;
    for (const ArchiveEntryInfo &e : entries) {
        if (e.type != EntryType::File)
            continue;
        if (e.path == QLatin1String(kScriptFile)) {
            hasScript = true;
            if (e.size > kMaxScript) {
                issues->append({{1, 1}, QStringLiteral("script larger than %1 bytes").arg(kMaxScript)});
                return false;
            }
        } else {
            p.files << e.path;
        }
    }
    if (!hasScript) {
        *error = QStringLiteral("%1 has no %2 at its root").arg(path, QLatin1String(kScriptFile));
        return false;
    }
    QTemporaryDir tmp;
    if (!tmp.isValid()) {
        *error = QStringLiteral("cannot make a temporary folder: %1").arg(tmp.errorString());
        return false;
    }
    const QString file = tmp.filePath(QStringLiteral("script"));
    if (!extractEntry(path, QStringLiteral("UTF-8"), QLatin1String(kScriptFile), file, error))
        return false;
    QFile f(file);
    if (!f.open(QIODevice::ReadOnly)) {
        *error = f.errorString();
        return false;
    }
    p.source = f.read(kMaxScript + 1);
    *issues = parse(p.source, &p.script, &p.files);
    if (!issues->isEmpty())
        return false;
    p.sha256 = QStringLiteral("sha256:") + QString::fromLatin1(sha256File(path, error));
    if (p.sha256.size() <= 7)
        return false;
    openBundle(&p, QString());
    for (auto it = p.script.bundlePins.cbegin(); it != p.script.bundlePins.cend(); ++it)
        if (!it.key().isEmpty())
            openBundle(&p, it.key());
    *out = std::move(p);
    return true;
}

namespace {

void walkCalls(const Expr &e, const std::function<void(const Expr &)> &fn)
{
    if (e.kind == Expr::Call)
        fn(e);
    for (const Expr &a : e.args)
        walkCalls(a, fn);
}

void walkCalls(const std::vector<Stmt> &body, const std::function<void(const Expr &)> &fn)
{
    for (const Stmt &st : body) {
        if (st.kind != Stmt::If)
            walkCalls(st.value, fn);
        for (const Arm &a : st.arms) {
            walkCalls(a.cond, fn);
            walkCalls(a.body, fn);
        }
        walkCalls(st.otherwise, fn);
    }
}

void walkJson(const std::vector<Stmt> &body, const std::function<void(const Stmt &)> &fn)
{
    for (const Stmt &st : body) {
        if (st.kind == Stmt::Json)
            fn(st);
        for (const Arm &a : st.arms)
            walkJson(a.body, fn);
        walkJson(st.otherwise, fn);
    }
}

// The value of an argument the checker knows to be constant.
QByteArray constantOf(const Script &s, const Expr &e)
{
    switch (e.kind) {
    case Expr::Str:
        return e.text;
    case Expr::Var:
        return s.constants.value(e.text);
    case Expr::Join: {
        QByteArray out;
        for (const Expr &a : e.args)
            out += constantOf(s, a);
        return out;
    }
    default:
        return QByteArray();
    }
}

// One line per thing a version runs, read from every branch. A list keeps
// to one line, so a command reads as a command.
QStringList runsOf(const Script &s)
{
    struct Line {
        int version;
        QString key;
        bool list;
        QStringList values;
    };
    QList<Line> lines;
    QHash<int, QString> ids;
    walkJson(s.body, [&](const Stmt &st) {
        const std::vector<JsonKey> &k = st.keys;
        if (k.size() < 3 || k[0].text != "versions" || k[1].kind != JsonKey::Index)
            return;
        if (k.size() == 3 && k[2].text == "id")
            ids.insert(k[1].index, cleanText(constantOf(s, st.value)));
        QStringList shape{QStringLiteral("versions"), QStringLiteral("#")};
        QStringList path;
        for (size_t i = 2; i < k.size(); ++i) {
            const bool key = k[i].kind == JsonKey::Key;
            shape << (key ? cleanText(k[i].text) : QStringLiteral("#"));
            if (key)
                path << cleanText(k[i].text);
            else if (k[i].kind == JsonKey::Index && i + 1 < k.size())
                path << QString::number(k[i].index);
        }
        if (!jsonRuns(shape))
            return;
        const bool list = k.back().kind != JsonKey::Key;
        const QString key = path.join(QLatin1Char('.'));
        const QString value = cleanText(constantOf(s, st.value));
        for (Line &l : lines) {
            if (l.version != k[1].index || l.key != key || l.list != list)
                continue;
            if (list) {
                l.values << value;
                return;
            }
            if (l.values.contains(value))
                return;
        }
        lines.append({k[1].index, key, list, {value}});
    });
    std::stable_sort(lines.begin(), lines.end(), [](const Line &a, const Line &b) { return a.version < b.version; });
    QStringList out;
    for (const Line &l : std::as_const(lines)) {
        const QString who = ids.value(l.version, QStringLiteral("version %1").arg(l.version));
        out << QStringLiteral("%1: %2: %3").arg(who, l.key, l.values.join(QLatin1Char(' ')));
    }
    return out;
}

// The file a trusted bundle has at its root for fget(resource, strategy),
// "" if it has none. A release asset is the one root file its glob matches.
QString bundledGet(const Package::Bundle &b, const QByteArray &resource, const QByteArray &strategy)
{
    if (!b.trusted)
        return QString();
    QStringList root;
    for (const QString &f : b.files)
        if (!f.contains(QLatin1Char('/')) && checkPath(f.toUtf8(), PathUse::Write, nullptr))
            root << f;
    if (strategy == "github_release") {
        const auto ref = parseRelease(resource);
        if (!ref)
            return QString();
        QStringList hit;
        for (const QString &f : std::as_const(root))
            if (globMatch(ref->glob, f))
                hit << f;
        return hit.size() == 1 ? hit.first() : QString();
    }
    const auto name = resourceName(resource, strategy, nullptr);
    return name && root.contains(*name) ? *name : QString();
}

} // namespace

Preview preview(const Script &s)
{
    Preview p;
    const auto add = [](QStringList &l, const QString &t) {
        if (!l.contains(t))
            l << t;
    };
    walkCalls(s.body, [&](const Expr &c) {
        if (c.text == "fget")
            p.gets.append({cleanText(constantOf(s, c.args.at(1))), cleanText(constantOf(s, c.args.at(0))), QString()});
        else if (c.text == "ask")
            add(p.questions, cleanText(constantOf(s, c.args.at(0))));
        else if (c.text == "fask")
            add(p.filePrompts, cleanText(constantOf(s, c.args.at(0))));
        else if (c.text == "dask")
            add(p.folders, cleanText(constantOf(s, c.args.at(0))));
        else if (c.text == "verify")
            for (size_t i = 1; i < c.args.size(); ++i)
                add(p.hashes, QString::fromUtf8(constantOf(s, c.args.at(i))));
        else if (c.text == "flib")
            add(p.libs, cleanText(constantOf(s, c.args.at(1))));
        else if (c.text == "fdsc")
            add(p.discs, cleanText(constantOf(s, c.args.at(0))));
        else if (c.text == "fflp")
            add(p.floppies, cleanText(constantOf(s, c.args.at(0))));
        else if (c.text == "fbnd")
            add(p.bundleReads[c.args.size() > 1 ? cleanText(constantOf(s, c.args.at(1))) : QString()],
                cleanText(constantOf(s, c.args.at(0))));
    });
    p.runs = runsOf(s);
    return p;
}

Preview preview(const Package &p)
{
    Preview v = preview(p.script);
    if (!p.bundle().trusted)
        return v;
    int i = 0;
    walkCalls(p.script.body, [&](const Expr &c) {
        if (c.text != "fget")
            return;
        Preview::Get &g = v.gets[i++];
        g.inBundle = cleanText(bundledGet(p.bundle(), constantOf(p.script, c.args.at(0)),
                                          constantOf(p.script, c.args.at(1))).toUtf8());
    });
    return v;
}

QJsonObject previewJson(const Package &p)
{
    const Preview v = preview(p);
    QJsonArray gets;
    for (const Preview::Get &g : v.gets) {
        QJsonObject o{{QStringLiteral("strategy"), g.strategy}, {QStringLiteral("resource"), g.resource}};
        if (!g.inBundle.isEmpty())
            o.insert(QStringLiteral("inBundle"), g.inBundle);
        gets.append(o);
    }
    QJsonArray bundles;
    for (const Package::Bundle &b : p.bundles) {
        QJsonObject o{{QStringLiteral("name"), b.name},
                      {QStringLiteral("pins"), QJsonArray::fromStringList(p.script.bundlePins.value(b.name))},
                      {QStringLiteral("path"), b.path},
                      {QStringLiteral("found"), b.found},
                      {QStringLiteral("trusted"), b.trusted},
                      {QStringLiteral("files"), QJsonArray::fromStringList(b.files)},
                      {QStringLiteral("reads"), QJsonArray::fromStringList(v.bundleReads.value(b.name))}};
        if (b.found)
            o.insert(QStringLiteral("sha256"), b.sha256);
        if (!b.note.isEmpty())
            o.insert(QStringLiteral("note"), b.note);
        bundles.append(o);
    }
    return QJsonObject{{QStringLiteral("path"), p.path},
                       {QStringLiteral("sha256"), p.sha256},
                       {QStringLiteral("language"), p.script.language},
                       {QStringLiteral("name"), QString::fromUtf8(p.script.name)},
                       {QStringLiteral("version"), QString::fromUtf8(p.script.version)},
                       {QStringLiteral("workdir"), QString::fromUtf8(p.script.workdir)},
                       {QStringLiteral("bundled"), QJsonArray::fromStringList(p.files)},
                       {QStringLiteral("bundles"), bundles},
                       {QStringLiteral("gets"), gets},
                       {QStringLiteral("hashes"), QJsonArray::fromStringList(v.hashes)},
                       {QStringLiteral("questions"), QJsonArray::fromStringList(v.questions)},
                       {QStringLiteral("filePrompts"), QJsonArray::fromStringList(v.filePrompts)},
                       {QStringLiteral("runs"), QJsonArray::fromStringList(v.runs)},
                       {QStringLiteral("libs"), QJsonArray::fromStringList(v.libs)},
                       {QStringLiteral("discs"), QJsonArray::fromStringList(v.discs)},
                       {QStringLiteral("floppies"), QJsonArray::fromStringList(v.floppies)},
                       {QStringLiteral("folders"), QJsonArray::fromStringList(v.folders)},
                       {QStringLiteral("script"), cleanText(p.source, true)}};
}

QJsonObject Report::json() const
{
    const auto notes = [](const QList<FileNote> &l) {
        QJsonArray a;
        for (const FileNote &n : l)
            a.append(QJsonObject{{QStringLiteral("path"), n.path},
                                 {QStringLiteral("sha256"), n.sha256},
                                 {QStringLiteral("state"), n.state}});
        return a;
    };
    QJsonObject o{{QStringLiteral("outcome"), outcome == Outcome::Done        ? QStringLiteral("done")
                                              : outcome == Outcome::Stopped   ? QStringLiteral("stopped")
                                              : outcome == Outcome::NeedsAnswer ? QStringLiteral("needs_answer")
                                                                                : QStringLiteral("failed")},
                  {QStringLiteral("folder"), folder},
                  {QStringLiteral("softFailures"), QJsonArray::fromStringList(soft)},
                  {QStringLiteral("unverified"), notes(unverified)},
                  {QStringLiteral("accepted"), notes(accepted)}};
    if (!message.isEmpty())
        o.insert(QStringLiteral("message"), message);
    if (outcome == Outcome::NeedsAnswer) {
        QJsonObject need{{QStringLiteral("kind"), needKind}, {QStringLiteral("text"), needText}};
        if (!needHash.isEmpty())
            need.insert(QStringLiteral("sha256"), needHash);
        if (!needFile.isEmpty()) {
            need.insert(QStringLiteral("file"), needFile);
            need.insert(QStringLiteral("known"), QJsonArray::fromStringList(needKnown));
        }
        if (!needRunner.isEmpty())
            need.insert(QStringLiteral("runner"), needRunner);
        if (needKind == QLatin1String("disc") || needKind == QLatin1String("floppy")) {
            QJsonArray drives;
            for (const DriveChoice &d : needDrives)
                drives.append(QJsonObject{{QStringLiteral("device"), d.device},
                                          {QStringLiteral("name"), d.name},
                                          {QStringLiteral("note"), d.note}});
            need.insert(QStringLiteral("drives"), drives);
        }
        o.insert(QStringLiteral("need"), need);
    }
    if (!gameId.isEmpty())
        o.insert(QStringLiteral("game"), QJsonObject{{QStringLiteral("id"), gameId}, {QStringLiteral("title"), gameTitle}});
    return o;
}

namespace {

struct Value {
    bool isBool = true;
    bool b = false;
    QByteArray s;
    static Value of(bool v)
    {
        Value r;
        r.b = v;
        return r;
    }
    static Value of(const QByteArray &v)
    {
        Value r;
        r.isBool = false;
        r.s = v;
        return r;
    }
    bool truthy() const { return isBool ? b : !s.isEmpty(); }
    QByteArray text() const { return isBool ? (b ? QByteArray("1") : QByteArray()) : s; }
};

// Thrown to end a run; the report already says why.
struct Halt {};

struct FileRec {
    QString resource;        // what it came from ("" if the script made it)
    QString sha256;
    QString state;           // unverified, verified, audio-verified, accepted, declined, bundled
};

// What the json assignments have built so far. Numbers in a list are labels
// to sort by; assembling the array closes the gaps a skipped `if` leaves.
struct JsonNode {
    Pos pos;
    std::optional<QJsonValue> leaf;
    std::map<QString, JsonNode> keys;
    std::map<qint64, JsonNode> items;
};

constexpr qint64 kAppended = 1LL << 40;    // a [] sorts after every number

constexpr int kStateFormat = 1;
constexpr qint64 kMaxFile = 64LL << 30;
constexpr qint64 kMaxApiReply = 8 << 20;

// The texts of the prompts for helper programs; --file answers them like a
// fask.
QString innoPrompt()
{
    return QStringLiteral("Unpacking an installer needs innoextract, and it is not on PATH. "
                          "Path to innoextract (it is saved as the innoextract runner)");
}
QString cdrdaoPrompt()
{
    return QStringLiteral("Ripping a disc with audio tracks needs cdrdao, and it is not on PATH. "
                          "Path to cdrdao (it is saved as the cdrdao runner)");
}

class Runner {
public:
    Runner(const Package &p, const RunOptions &o, Host &h) : m_p(p), m_o(o), m_host(h) {}

    Report run()
    {
        try {
            for (const Package::Bundle &b : m_p.bundles) {
                m_vars.insert(bundleVar(b.name), Value::of(b.trusted));
                if (!b.note.isEmpty())
                    say(b.name.isEmpty() ? QStringLiteral("Bundle: %1").arg(b.note)
                                         : QStringLiteral("Bundle \"%1\": %2").arg(b.name, b.note));
            }
            prepare();
            exec(m_p.script.body);
            finish();
            m_r.outcome = Outcome::Done;
        } catch (const Halt &) {
        }
        if (!m_scratch.isEmpty()) {
            m_lock.reset();
            QString err;
            if (!removeTree(m_scratch, QFileInfo(m_scratch).path(), &err))
                say(QStringLiteral("cannot remove the scratch folder: %1").arg(err));
            QDir().rmdir(QFileInfo(m_scratch).path());   // only if no other run uses it
        }
        for (auto it = m_files.cbegin(); it != m_files.cend(); ++it)
            if (it->state == QLatin1String("unverified") || it->state == QLatin1String("declined"))
                m_r.unverified.append({it.key(), it->sha256, it->state});
        return m_r;
    }

private:
    const Package &m_p;
    const RunOptions &m_o;
    Host &m_host;
    Report m_r;
    QString m_root;          // the working folder, symlinks resolved
    QString m_state;         // <root>/.projectile
    QString m_scratch;       // no workdir(): the folder removed at the end
    std::unique_ptr<FileLock> m_lock;
    QHash<QByteArray, Value> m_vars;
    QMap<QString, FileRec> m_files;
    QMap<QString, QString> m_folders;   // dask(): the folder in the working folder, and where it came from
    QString m_started;
    JsonNode m_json;

    // ---- saying things ------------------------------------------------------

    void say(const QString &s) { m_host.say(cleanText(s.toUtf8()), false); }

    void scriptSay(const QByteArray &text)
    {
        const QStringList lines = cleanText(text, true).split(QLatin1Char('\n'));
        for (const QString &l : lines)
            m_host.say(l, true);
    }

    [[noreturn]] void halt(Outcome o, const QString &message)
    {
        m_r.outcome = o;
        m_r.message = cleanText(message.toUtf8(), true);
        throw Halt{};
    }

    [[noreturn]] void fatal(Pos pos, const QString &message)
    {
        halt(Outcome::Failed, Issue{pos, message}.text());
    }

    Value soft(Pos pos, const QString &message)
    {
        const QString text = cleanText(Issue{pos, message}.text().toUtf8());
        m_host.say(text, false);
        m_r.soft << text;
        return Value::of(false);
    }

    // ---- the folder -----------------------------------------------------------

    // No workdir(): a fresh folder under the config dir, gone when the run
    // ends; nothing carries on from an earlier run.
    void prepareScratch()
    {
        QString err;
        const QString parent = configDir() + QStringLiteral("/scratch");
        if (!mkpath(parent, &err))
            halt(Outcome::Failed, err);
        QByteArray tmpl = enc(parent + QStringLiteral("/projectile-XXXXXX"));
        if (!mkdtemp(tmpl.data()))
            halt(Outcome::Failed, QStringLiteral("cannot create a scratch folder in %1: %2").arg(parent, dec(strerror(errno))));
        m_scratch = dec(tmpl.constData());
        char real[PATH_MAX];
        if (!realpath(tmpl.constData(), real))
            halt(Outcome::Failed, QStringLiteral("%1: %2").arg(m_scratch, dec(strerror(errno))));
        m_root = dec(real);
        m_state = m_root + QLatin1Char('/') + QLatin1String(kStateDir);
        if (!mkpath(m_state, &err))
            halt(Outcome::Failed, err);
        m_lock = FileLock::acquire(m_state + QStringLiteral("/lock"), 0, &err);
        if (!m_lock)
            halt(Outcome::Failed, err);
        m_started = nowIso();
        say(QStringLiteral("Working in a scratch folder, removed at the end"));
        save(QStringLiteral("unfinished"));
    }

    void prepare()
    {
        if (m_p.script.workdir.isEmpty())
            return prepareScratch();
        if (m_o.collection.isEmpty())
            halt(Outcome::Failed, QStringLiteral("no folder for games: set library/gamesDir or use --into"));
        QString err;
        if (!mkpath(m_o.collection, &err))
            halt(Outcome::Failed, err);
        const QString wanted = QDir(m_o.collection).filePath(QString::fromUtf8(m_p.script.workdir));
        m_r.folder = wanted;
        struct stat st;
        const bool exists = lstat(enc(wanted).constData(), &st) == 0;
        const QString state = wanted + QLatin1Char('/') + QLatin1String(kStateDir) + QStringLiteral("/state.json");
        if (exists) {
            if (!S_ISDIR(st.st_mode))
                halt(Outcome::Failed, QStringLiteral("%1 exists and is not a folder").arg(wanted));
            const auto doc = QFileInfo(state).isFile() ? readJsonObject(state, &err) : std::nullopt;
            if (!doc)
                halt(Outcome::Failed, QStringLiteral("%1 already exists").arg(wanted));
            if (doc->value(QLatin1String("status")).toString() != QLatin1String("unfinished")
                || doc->value(QLatin1String("sha256")).toString() != m_p.sha256)
                halt(Outcome::Failed, QStringLiteral("%1 already exists, built by %2")
                                          .arg(wanted, doc->value(QLatin1String("status")).toString()
                                                               == QLatin1String("unfinished")
                                                           ? QStringLiteral("another projectile")
                                                           : QStringLiteral("a finished run")));
            load(*doc);
        } else if (::mkdir(enc(wanted).constData(), 0755) != 0) {
            halt(Outcome::Failed, QStringLiteral("cannot create %1: %2").arg(wanted, dec(strerror(errno))));
        }
        char real[PATH_MAX];
        if (!realpath(enc(wanted).constData(), real))
            halt(Outcome::Failed, QStringLiteral("%1: %2").arg(wanted, dec(strerror(errno))));
        m_root = dec(real);
        m_state = m_root + QLatin1Char('/') + QLatin1String(kStateDir);
        if (!mkpath(m_state, &err))
            halt(Outcome::Failed, err);
        m_lock = FileLock::acquire(m_state + QStringLiteral("/lock"), 0, &err);
        if (!m_lock)
            halt(Outcome::Failed, QStringLiteral("another run is working in %1").arg(wanted));
        if (exists) {
            say(QStringLiteral("Carrying on in %1").arg(wanted));
        } else {
            m_started = nowIso();
            say(QStringLiteral("Building in %1").arg(wanted));
        }
        // Left by a run that was killed.
        for (const QString &f : QDir(m_state).entryList({QStringLiteral("part.*"), QStringLiteral("tmp.*")}, QDir::AllEntries | QDir::Hidden))
            removeTree(m_state + QLatin1Char('/') + f, m_state);
        save(QStringLiteral("unfinished"));
    }

    void load(const QJsonObject &doc)
    {
        m_started = doc.value(QLatin1String("started")).toString();
        const QJsonObject files = doc.value(QLatin1String("files")).toObject();
        for (auto it = files.begin(); it != files.end(); ++it) {
            const QJsonObject o = it.value().toObject();
            FileRec r{o.value(QLatin1String("resource")).toString(), o.value(QLatin1String("sha256")).toString(),
                      o.value(QLatin1String("state")).toString()};
            // A refusal holds for its run: asked again, the answer may differ.
            if (r.state == QLatin1String("declined"))
                r.state = QStringLiteral("unverified");
            m_files.insert(it.key(), r);
        }
        const QJsonObject folders = doc.value(QLatin1String("folders")).toObject();
        for (auto it = folders.begin(); it != folders.end(); ++it)
            m_folders.insert(it.key(), it.value().toObject().value(QLatin1String("from")).toString());
    }

    void save(const QString &status)
    {
        QJsonObject files;
        QJsonArray accepted;
        for (auto it = m_files.cbegin(); it != m_files.cend(); ++it) {
            files.insert(it.key(), QJsonObject{{QStringLiteral("resource"), it->resource},
                                               {QStringLiteral("sha256"), it->sha256},
                                               {QStringLiteral("state"), it->state}});
            if (it->state == QLatin1String("accepted"))
                accepted.append(QJsonObject{{QStringLiteral("path"), it.key()}, {QStringLiteral("sha256"), it->sha256}});
        }
        QJsonObject folders;
        for (auto it = m_folders.cbegin(); it != m_folders.cend(); ++it)
            folders.insert(it.key(), QJsonObject{{QStringLiteral("from"), it.value()}});
        const QJsonObject doc{{QStringLiteral("format"), kStateFormat},
                              {QStringLiteral("name"), QString::fromUtf8(m_p.script.name)},
                              {QStringLiteral("version"), QString::fromUtf8(m_p.script.version)},
                              {QStringLiteral("sha256"), m_p.sha256},
                              {QStringLiteral("status"), status},
                              {QStringLiteral("started"), m_started},
                              {QStringLiteral("files"), files},
                              {QStringLiteral("folders"), folders},
                              {QStringLiteral("accepted"), accepted}};
        QString err;
        if (!atomicWrite(m_state + QStringLiteral("/state.json"), toJson(doc), &err))
            halt(Outcome::Failed, err);
    }

    void finish()
    {
        for (auto it = m_files.cbegin(); it != m_files.cend(); ++it)
            if (it->state == QLatin1String("accepted"))
                m_r.accepted.append({it.key(), it->sha256, it->state});
        save(QStringLiteral("finished"));
        say(m_scratch.isEmpty() ? QStringLiteral("Finished: %1").arg(m_r.folder) : QStringLiteral("Finished"));
    }

    // The checked path as it is on disk, relative to the folder. Links are
    // followed here: a link unpacked from an archive must not carry a path
    // out of the folder or into the run's own state.
    QString onDisk(Pos pos, const QString &rel, PathUse use)
    {
        QStringList parts = rel.split(QLatin1Char('/'), Qt::SkipEmptyParts);
        QStringList rest;
        QString existing = m_root;
        struct stat st;
        while (!parts.isEmpty()) {
            const QString candidate = m_root + QLatin1Char('/') + parts.join(QLatin1Char('/'));
            if (lstat(enc(candidate).constData(), &st) == 0) {
                existing = candidate;
                break;
            }
            rest.prepend(parts.takeLast());
        }
        char real[PATH_MAX];
        if (!realpath(enc(existing).constData(), real))
            fatal(pos, QStringLiteral("cannot follow '%1': %2").arg(rel, dec(strerror(errno))));
        const QString full = dec(real);
        if (!isInside(full, m_root))
            fatal(pos, QStringLiteral("'%1' leads outside the working folder").arg(rel));
        QString out = relativeTo(full, m_root);
        if (out == QLatin1String("."))
            out.clear();
        for (const QString &r : rest)
            out += (out.isEmpty() ? QString() : QStringLiteral("/")) + r;
        QString why;
        if (!out.isEmpty() && !checkPath(out.toUtf8(), use, &why))
            fatal(pos, QStringLiteral("'%1' leads to: %2").arg(rel, why));
        return out;
    }

    QString abs(const QString &rel) const { return rel.isEmpty() ? m_root : m_root + QLatin1Char('/') + rel; }

    QByteArray stringArg(const Value &v, Pos pos, const char *fn)
    {
        if (v.isBool && !v.b)
            fatal(pos, QStringLiteral("%1() got false instead of a string; an earlier step failed").arg(QLatin1String(fn)));
        return v.text();
    }

    // With CI: the one entry of folder `dir` whose name is `name` in any
    // case; "" if there is none. An exact match wins; several that differ
    // only in case, and none exact, is an error.
    QString ciMatch(Pos pos, const QString &dir, const QString &name)
    {
        struct stat st;
        const QString exact = dir.isEmpty() ? name : dir + QLatin1Char('/') + name;
        if (lstat(enc(abs(exact)).constData(), &st) == 0)
            return name;
        DIR *d = opendir(enc(abs(dir)).constData());
        if (!d)
            return QString();
        QStringList found;
        while (const dirent *e = readdir(d)) {
            const QString n = dec(e->d_name);
            if (n != QLatin1String(".") && n != QLatin1String("..") && n.compare(name, Qt::CaseInsensitive) == 0)
                found << n;
        }
        closedir(d);
        if (found.size() > 1) {
            found.sort();
            fatal(pos, QStringLiteral("'%1' could be any of %2: they differ only in case")
                           .arg(exact, found.join(QStringLiteral(", "))));
        }
        return found.isEmpty() ? QString() : found.first();
    }

    // onDisk(), and with CI each part that is not there as written is
    // spelled as it is on disk, if it is there in another case. The rest
    // stays as written, for a path that is about to be made.
    QString resolve(Pos pos, const QString &rel, PathUse use, bool ci)
    {
        QString out = onDisk(pos, rel, use);
        if (!ci)
            return out;
        for (;;) {
            QStringList parts = out.split(QLatin1Char('/'), Qt::SkipEmptyParts);
            QString pre;
            int k = 0;
            struct stat st;
            for (; k < parts.size(); ++k) {
                const QString next = pre.isEmpty() ? parts.at(k) : pre + QLatin1Char('/') + parts.at(k);
                if (lstat(enc(abs(next)).constData(), &st) != 0)
                    break;
                pre = next;
            }
            if (k == parts.size())
                return out;
            const QString m = ciMatch(pos, pre, parts.at(k));
            if (m.isEmpty())
                return out;
            // Through onDisk() again: the match may be a link.
            parts[k] = m;
            out = onDisk(pos, parts.join(QLatin1Char('/')), use);
        }
    }

    QString pathArg(const Value &v, Pos pos, const char *fn, PathUse use, bool ci = false)
    {
        QString why;
        const auto p = checkPath(stringArg(v, pos, fn), use, &why);
        if (!p)
            fatal(pos, why);
        return resolve(pos, *p, use, ci);
    }

    bool isRegular(const QString &rel) const
    {
        struct stat st;
        return lstat(enc(abs(rel)).constData(), &st) == 0 && S_ISREG(st.st_mode);
    }

    QString newTemp(const char *prefix) const
    {
        return m_state + QLatin1Char('/') + QLatin1String(prefix) + QLatin1Char('.') + QString::number(getpid());
    }

    void makeParent(Pos pos, const QString &rel)
    {
        QString err;
        if (!mkpath(QFileInfo(abs(rel)).absolutePath(), &err))
            fatal(pos, err);
    }

    // Copies a file to a temporary name, then into place: an interrupted
    // copy never looks like a finished one.
    // `step`, if given, is told each block instead of the host's progress.
    bool copyInto(const QString &from, const QString &to, unsigned mode, QString *why,
                  const std::function<void(qint64)> &step = {})
    {
        const QString tmp = newTemp("part");
        const int in = ::open(enc(from).constData(), O_RDONLY | O_CLOEXEC);
        if (in < 0) {
            *why = QStringLiteral("cannot read %1: %2").arg(from, dec(strerror(errno)));
            return false;
        }
        struct stat st;
        if (fstat(in, &st) != 0)
            st.st_size = 0;   // only the progress uses it
        const int out = ::open(enc(tmp).constData(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (out < 0) {
            *why = QStringLiteral("cannot write %1: %2").arg(tmp, dec(strerror(errno)));
            ::close(in);
            return false;
        }
        QByteArray buf(1 << 20, Qt::Uninitialized);
        qint64 done = 0;
        bool ok = true;
        const QString what = QFileInfo(to).fileName();
        for (;;) {
            const ssize_t n = ::read(in, buf.data(), size_t(buf.size()));
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0) {
                *why = QStringLiteral("cannot read %1: %2").arg(from, dec(strerror(errno)));
                ok = false;
                break;
            }
            if (n == 0)
                break;
            const char *p = buf.constData();
            ssize_t left = n;
            while (ok && left > 0) {
                const ssize_t w = ::write(out, p, size_t(left));
                if (w < 0 && errno == EINTR)
                    continue;
                if (w < 0) {
                    *why = QStringLiteral("cannot write %1: %2").arg(to, dec(strerror(errno)));
                    ok = false;
                    break;
                }
                p += w;
                left -= w;
            }
            if (!ok)
                break;
            done += n;
            if (step)
                step(n);
            else
                m_host.progress(what, done, st.st_size);
        }
        ::close(in);
        if (::close(out) != 0 && ok) {
            *why = QStringLiteral("cannot write %1: %2").arg(to, dec(strerror(errno)));
            ok = false;
        }
        if (ok && (::chmod(enc(tmp).constData(), mode) != 0 || ::rename(enc(tmp).constData(), enc(to).constData()) != 0)) {
            *why = QStringLiteral("cannot put %1 in place: %2").arg(to, dec(strerror(errno)));
            ok = false;
        }
        if (!ok)
            ::unlink(enc(tmp).constData());
        return ok;
    }

    QString shaOf(Pos pos, const QString &rel)
    {
        QString err;
        const QByteArray h = sha256File(abs(rel), &err, [&](qint64 done, qint64 total) {
            m_host.progress(QStringLiteral("hashing %1").arg(rel), done, total);
        });
        if (h.isEmpty())
            fatal(pos, err);
        return QStringLiteral("sha256:") + QString::fromLatin1(h);
    }

    // ---- files arriving -----------------------------------------------------

    // A file a repeat run already has. A later step may have moved it; then
    // it goes back to the root, so those steps can do the same thing again.
    std::optional<QString> reuse(Pos pos, const QString &resource)
    {
        for (auto it = m_files.cbegin(); it != m_files.cend(); ++it) {
            if (it->resource != resource || !isRegular(it.key()))
                continue;
            const QString at = it.key();
            const QString name = at.section(QLatin1Char('/'), -1);
            const FileRec rec = *it;
            if (at != name) {
                claimName(pos, name, resource);
                QString why;
                if (!copyInto(abs(at), abs(name), 0644, &why))
                    fatal(pos, why);
                m_files.insert(name, rec);
            }
            const QString sha = shaOf(pos, name);
            if (sha != rec.sha256)
                m_files.insert(name, FileRec{resource, sha, QStringLiteral("unverified")});
            say(QStringLiteral("Already have %1").arg(name));
            save(QStringLiteral("unfinished"));
            return name;
        }
        return std::nullopt;
    }

    void claimName(Pos pos, const QString &name, const QString &resource)
    {
        struct stat st;
        if (lstat(enc(abs(name)).constData(), &st) != 0)
            return;
        const auto it = m_files.constFind(name);
        if (it == m_files.cend() || it->resource != resource)
            fatal(pos, QStringLiteral("'%1' is already taken by a different file").arg(name));
    }

    void received(Pos pos, const QString &name, const QString &resource, const QString &state)
    {
        FileRec r{resource, QString(), state};
        r.sha256 = shaOf(pos, name);
        m_files.insert(name, r);
        save(QStringLiteral("unfinished"));
    }

    // Puts a file that came from outside in the root under `name`.
    bool fetchTo(const QString &url, const QString &dest, qint64 limit, const QString &what, QString *why)
    {
        return m_o.fetcher->get(url, dest, limit, [&](qint64 done, qint64 total) { m_host.progress(what, done, total); },
                                why);
    }

    Value fget(const Expr &c)
    {
        const QByteArray resource = constantOf(m_p.script, c.args.at(0));
        const QByteArray strategy = constantOf(m_p.script, c.args.at(1));
        const QString key = QString::fromUtf8(strategy) + QLatin1Char(':') + QString::fromUtf8(resource);
        if (const auto have = reuse(c.pos, key))
            return Value::of(have->toUtf8());
        QString name = *resourceName(resource, strategy, nullptr);
        const QString shown = cleanText(resource);

        // A pinned bundle is part of the projectile: what it has is not fetched.
        if (const QString in = bundledGet(m_p.bundle(), resource, strategy); !in.isEmpty()) {
            QString why;
            if (takeFromBundle(c.pos, m_p.bundle(), in, in, key, &why)) {
                say(QStringLiteral("Bundled file %1, instead of getting %2").arg(in, shown));
                return Value::of(in.toUtf8());
            }
            say(QStringLiteral("%1 could not be taken from the bundle (%2), getting it instead").arg(in, why));
        }

        if (strategy == "local") {
            for (const QString &d : m_o.fromDirs) {
                const QString from = QDir(d).filePath(name);
                if (!QFileInfo(from).isFile())
                    continue;
                claimName(c.pos, name, key);
                say(QStringLiteral("Copying %1 from %2").arg(name, d));
                QString why;
                if (!copyInto(from, abs(name), 0644, &why))
                    return soft(c.pos, why);
                received(c.pos, name, key, QStringLiteral("unverified"));
                return Value::of(name.toUtf8());
            }
            return soft(c.pos, m_o.fromDirs.isEmpty()
                                   ? QStringLiteral("%1: no folder to look in (--from DIR)").arg(name)
                                   : QStringLiteral("%1 is not in %2").arg(name, m_o.fromDirs.join(QStringLiteral(", "))));
        }
        if (!m_o.network || !m_o.fetcher)
            return soft(c.pos, QStringLiteral("not downloading %1: the network is off for this run").arg(shown));

        QString url;
        if (strategy == "url") {
            url = QString::fromUtf8(resource);
        } else if (strategy == "ia") {
            const QString r = QString::fromUtf8(resource);
            url = QStringLiteral("https://archive.org/download/")
                  + QString::fromLatin1(QUrl::toPercentEncoding(r, "/"));
        } else {
            QString why;
            if (!releaseAsset(resource, &name, &url, &why))
                return soft(c.pos, QStringLiteral("%1: %2").arg(shown, why));
            if (!checkPath(name.toUtf8(), PathUse::Write, &why) || name.contains(QLatin1Char('/')))
                return soft(c.pos, why.isEmpty() ? QStringLiteral("bad asset name '%1'").arg(name) : why);
        }
        claimName(c.pos, name, key);
        say(QStringLiteral("Downloading %1").arg(url));
        const QString tmp = newTemp("part");
        QString why;
        if (!fetchTo(url, tmp, kMaxFile, name, &why)) {
            QFile::remove(tmp);
            return soft(c.pos, QStringLiteral("%1: %2").arg(shown, why));
        }
        if (::chmod(enc(tmp).constData(), 0644) != 0 || ::rename(enc(tmp).constData(), enc(abs(name)).constData()) != 0)
            fatal(c.pos, QStringLiteral("cannot put %1 in place: %2").arg(name, dec(strerror(errno))));
        received(c.pos, name, key, QStringLiteral("unverified"));
        return Value::of(name.toUtf8());
    }

    bool releaseAsset(const QByteArray &resource, QString *name, QString *url, QString *why)
    {
        const auto ref = parseRelease(resource);
        if (!ref) {
            *why = QStringLiteral("not a release");
            return false;
        }
        const QString api = QStringLiteral("https://api.github.com/repos/%1/releases/%2")
                                .arg(ref->repo, ref->tag.isEmpty()
                                                    ? QStringLiteral("latest")
                                                    : QStringLiteral("tags/") + QString::fromLatin1(QUrl::toPercentEncoding(ref->tag)));
        say(QStringLiteral("Looking up %1").arg(api));
        const QString tmp = newTemp("part");
        const bool ok = fetchTo(api, tmp, kMaxApiReply, ref->repo, why);
        QByteArray body;
        QFile f(tmp);
        if (ok && f.open(QIODevice::ReadOnly))
            body = f.readAll();
        QFile::remove(tmp);
        if (!ok)
            return false;
        const QJsonObject doc = QJsonDocument::fromJson(body).object();
        QStringList matched, all;
        QString found;
        for (const QJsonValue &v : doc.value(QLatin1String("assets")).toArray()) {
            const QJsonObject a = v.toObject();
            const QString n = a.value(QLatin1String("name")).toString();
            all << n;
            if (globMatch(ref->glob, n)) {
                matched << n;
                found = a.value(QLatin1String("browser_download_url")).toString();
            }
        }
        if (matched.size() != 1) {
            *why = matched.isEmpty() ? QStringLiteral("no asset matches %1 (the release has: %2)")
                                           .arg(ref->glob, all.join(QStringLiteral(", ")))
                                     : QStringLiteral("%1 matches several assets: %2")
                                           .arg(ref->glob, matched.join(QStringLiteral(", ")));
            return false;
        }
        if (!found.startsWith(QLatin1String("https://"))) {
            *why = QStringLiteral("the asset's address is not https");
            return false;
        }
        *name = matched.first();
        *url = found;
        return true;
    }

    Value fask(const Expr &c)
    {
        const QByteArray bytes = constantOf(m_p.script, c.args.at(0));
        const QString text = cleanText(bytes);
        const QString key = QStringLiteral("fask:") + QString::fromUtf8(bytes);
        if (const auto have = reuse(c.pos, key))
            return Value::of(have->toUtf8());
        QString path = m_o.files.value(text);
        if (path.isEmpty()) {
            const auto a = m_host.askFile(text);
            if (!a) {
                m_r.needKind = QStringLiteral("file");
                m_r.needText = text;
                halt(Outcome::NeedsAnswer, QStringLiteral("this needs a file: %1").arg(text));
            }
            path = *a;
        }
        if (path.isEmpty())
            return soft(c.pos, QStringLiteral("no file given: %1").arg(text));
        path = expandTilde(path);
        struct stat st;
        if (stat(enc(path).constData(), &st) != 0)
            return soft(c.pos, QStringLiteral("%1: %2").arg(path, dec(strerror(errno))));
        if (!S_ISREG(st.st_mode))
            return soft(c.pos, QStringLiteral("%1 is not a file").arg(path));
        const QString name = QFileInfo(path).fileName();
        QString why;
        if (!checkPath(name.toUtf8(), PathUse::Write, &why))
            return soft(c.pos, why);
        // Carried in with an installer (carryInnoSlices), asked for by itself now.
        if (const auto it = m_files.find(name); it != m_files.end() && it->resource.endsWith(QLatin1String(" slice")))
            it->resource = key;
        claimName(c.pos, name, key);
        say(QStringLiteral("Copying %1").arg(path));
        if (!copyInto(path, abs(name), 0644, &why))
            return soft(c.pos, why);
        received(c.pos, name, key, QStringLiteral("unverified"));
        if (isPe(path))
            carryInnoSlices(c.pos, path, key);
        return Value::of(name.toUtf8());
    }

    // A large Inno Setup installer keeps its data in name-1.bin, name-2.bin...
    // beside the .exe; they are copied with it, so `unpack` finds them.
    void carryInnoSlices(Pos pos, const QString &exe, const QString &key)
    {
        static const QRegularExpression slice(QStringLiteral("^-[0-9]+\\.bin$"), QRegularExpression::CaseInsensitiveOption);
        const QFileInfo src(exe);
        const QString stem = src.completeBaseName();
        const QString resource = key + QStringLiteral(" slice");
        for (const QFileInfo &fi : QDir(src.absolutePath()).entryInfoList(QDir::Files, QDir::Name)) {
            const QString name = fi.fileName();
            if (!name.startsWith(stem, Qt::CaseInsensitive) || !slice.match(name.mid(stem.size())).hasMatch())
                continue;
            // Already brought in some other way (a fask of its own).
            struct stat st;
            if (lstat(enc(abs(name)).constData(), &st) == 0 && m_files.value(name).resource != resource)
                continue;
            QString why;
            if (!checkPath(name.toUtf8(), PathUse::Write, &why))
                fatal(pos, why);
            say(QStringLiteral("Copying %1").arg(fi.filePath()));
            if (!copyInto(fi.filePath(), abs(name), 0644, &why))
                fatal(pos, why);
            received(pos, name, resource, QStringLiteral("unverified"));
        }
    }

    // ---- folders from outside -------------------------------------------------

    // dask(): a folder the person points at is copied, whole, into `name`.
    // The copy is made beside the state and moved into place at the end, so
    // a run that is stopped halfway leaves nothing that looks finished.
    Value dask(const Expr &c)
    {
        const QByteArray bytes = constantOf(m_p.script, c.args.at(0));
        QString why;
        const auto checked = checkPath(bytes, PathUse::Write, &why);
        if (!checked || checked->isEmpty())
            fatal(c.pos, checked ? QStringLiteral("dask() takes a folder inside the working folder") : why);
        const QString name = onDisk(c.pos, *checked, PathUse::Write);
        if (m_folders.contains(name) && isFolder(name)) {
            say(QStringLiteral("Already have %1").arg(name));
            return Value::of(name.toUtf8());
        }
        const QString text = cleanText(bytes);
        QString path = m_o.files.value(text);
        if (path.isEmpty()) {
            const auto a = m_host.askFolder(QStringLiteral("The folder to copy into %1").arg(name));
            if (!a) {
                m_r.needKind = QStringLiteral("folder");
                m_r.needText = text;
                halt(Outcome::NeedsAnswer, QStringLiteral("this needs a folder to copy into %1").arg(name));
            }
            path = *a;
        }
        if (path.isEmpty())
            return soft(c.pos, QStringLiteral("no folder given for %1").arg(name));
        path = expandTilde(path);
        char real[PATH_MAX];
        if (!realpath(enc(path).constData(), real))
            return soft(c.pos, QStringLiteral("%1: %2").arg(path, dec(strerror(errno))));
        const QString from = dec(real);
        struct stat st;
        if (stat(real, &st) != 0 || !S_ISDIR(st.st_mode))
            return soft(c.pos, QStringLiteral("%1 is not a folder").arg(path));
        if (isInside(m_root, from))
            return soft(c.pos, QStringLiteral("%1 holds the working folder, so it cannot be copied into it").arg(path));
        if (isInside(from, m_root))
            return soft(c.pos, QStringLiteral("%1 is inside the working folder").arg(path));
        if (lstat(enc(abs(name)).constData(), &st) == 0)
            fatal(c.pos, QStringLiteral("dask(): '%1' is already there").arg(name));

        TreeCopy t;
        t.from = from;
        t.what = QStringLiteral("copying %1").arg(name);
        sizeTree(from, &t.total);
        say(QStringLiteral("Copying %1 into %2").arg(path, name));
        const QString tmp = newTemp("tmp");
        removeTree(tmp, m_state);
        if (::mkdir(enc(tmp).constData(), 0755) != 0)
            fatal(c.pos, QStringLiteral("cannot create %1: %2").arg(tmp, dec(strerror(errno))));
        try {
            copyTree(c.pos, from, tmp, name, &t);
            makeParent(c.pos, name);
            if (::rename(enc(tmp).constData(), enc(abs(name)).constData()) != 0)
                fatal(c.pos, QStringLiteral("cannot put %1 in place: %2").arg(name, dec(strerror(errno))));
        } catch (const Halt &) {
            removeTree(tmp, m_state);
            throw;
        }
        m_folders.insert(name, from);
        save(QStringLiteral("unfinished"));
        say(QStringLiteral("Copied %1 into %2 (%3 files)").arg(path, name).arg(t.files));
        if (t.left > 0)
            say(QStringLiteral("Left out of %1: %2 links that lead out of it, or entries that are neither files nor folders").arg(name).arg(t.left));
        return Value::of(name.toUtf8());
    }

    struct TreeCopy {
        QString from, what;
        qint64 total = 0, done = 0;
        int files = 0, left = 0;
    };

    // The bytes of the files under `dir`, for the progress.
    static void sizeTree(const QString &dir, qint64 *total)
    {
        DIR *d = opendir(enc(dir).constData());
        if (!d)
            return;
        while (const dirent *e = readdir(d)) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
                continue;
            const QString p = dir + QLatin1Char('/') + dec(e->d_name);
            struct stat st;
            if (lstat(enc(p).constData(), &st) != 0)
                continue;
            if (S_ISDIR(st.st_mode))
                sizeTree(p, total);
            else if (S_ISREG(st.st_mode))
                *total += st.st_size;
        }
        closedir(d);
    }

    // Everything in `src` (outside) into `dst` (the temporary copy), whose
    // paths are `rel` once in place. Each name is checked like a script's
    // path. A link goes as a link when it is relative and stays inside the
    // folder being copied; any other link, and anything that is neither a
    // file nor a folder, is left out.
    void copyTree(Pos pos, const QString &src, const QString &dst, const QString &rel, TreeCopy *t)
    {
        QStringList names;
        DIR *d = opendir(enc(src).constData());
        if (!d)
            fatal(pos, QStringLiteral("cannot read %1: %2").arg(src, dec(strerror(errno))));
        errno = 0;
        while (const dirent *e = readdir(d)) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
                continue;
            const QByteArray raw(e->d_name);
            if (QString::fromUtf8(raw).toUtf8() != raw) {
                closedir(d);
                fatal(pos, QStringLiteral("dask(): a name in %1 is not UTF-8: %2").arg(src, cleanText(raw)));
            }
            names << dec(e->d_name);
            errno = 0;
        }
        const int readError = errno;
        closedir(d);
        if (readError)
            fatal(pos, QStringLiteral("cannot read %1: %2").arg(src, dec(strerror(readError))));
        names.sort();
        for (const QString &n : std::as_const(names)) {
            const QString from = src + QLatin1Char('/') + n, to = dst + QLatin1Char('/') + n;
            const QString inside = rel + QLatin1Char('/') + n;
            QString why;
            if (!checkPath(inside.toUtf8(), PathUse::Write, &why))
                fatal(pos, QStringLiteral("dask(): %1 has a name a projectile cannot use: %2").arg(from, why));
            struct stat st;
            if (lstat(enc(from).constData(), &st) != 0)
                fatal(pos, QStringLiteral("cannot read %1: %2").arg(from, dec(strerror(errno))));
            if (S_ISDIR(st.st_mode)) {
                if (::mkdir(enc(to).constData(), (st.st_mode & 0777) | 0700) != 0)
                    fatal(pos, QStringLiteral("cannot create %1: %2").arg(inside, dec(strerror(errno))));
                copyTree(pos, from, to, inside, t);
            } else if (S_ISREG(st.st_mode)) {
                if (!copyInto(from, to, (st.st_mode & 0777) | 0600, &why, [&](qint64 bytes) {
                        t->done += bytes;
                        m_host.progress(t->what, t->done, t->total);
                    }))
                    fatal(pos, why);
                ++t->files;
            } else if (S_ISLNK(st.st_mode)) {
                char buf[PATH_MAX];
                const ssize_t len = readlink(enc(from).constData(), buf, sizeof(buf) - 1);
                buf[len > 0 ? len : 0] = 0;
                const QString target = dec(buf);
                if (target.isEmpty() || target.startsWith(QLatin1Char('/'))
                    || !isInside(QDir::cleanPath(src + QLatin1Char('/') + target), t->from, false)) {
                    ++t->left;
                    continue;
                }
                if (::symlink(buf, enc(to).constData()) != 0)
                    fatal(pos, QStringLiteral("cannot make the link %1: %2").arg(inside, dec(strerror(errno))));
            } else {
                ++t->left;
            }
        }
    }

    // ---- discs ----------------------------------------------------------------

    DriveAccess &drives() { return m_o.drives ? *m_o.drives : systemDrives(); }

    // A helper program that is optional: the runner if it is set and is a
    // program, else PATH; "" if neither.
    QString optionalTool(const QString &name)
    {
        if (const QString set = runner(name); !set.isEmpty()) {
            const QString found = findExecutable(set);
            if (found.isEmpty())
                say(QStringLiteral("The %1 runner is %2, which is not a program; going without it").arg(name, set));
            return found;
        }
        return findExecutable(name);
    }

    // How a drive would be ripped, for the prompt.
    DriveChoice driveChoice(const OpticalDrive &d)
    {
        DriveChoice c{d.device, d.name(), QString()};
        const auto offset = whipperReadOffset(d, whipperConfPath());
        if (offset && !optionalTool(QStringLiteral("whipper")).isEmpty())
            c.note = QStringLiteral("Audio tracks are read again by whipper (read offset %1%2), which looks the disc up "
                                    "on MusicBrainz and AccurateRip.")
                         .arg(*offset > 0 ? QStringLiteral("+") : QString())
                         .arg(*offset);
        else
            c.note = QStringLiteral("Audio tracks are read by cdrdao alone (no whipper set up for this drive), "
                                    "without read-offset correction.");
        return c;
    }

    // A name for a rip and the extensions it takes, free in the folder and
    // in the record: base, else base-2, base-3...
    QString freeBase(const QString &base, const QStringList &exts)
    {
        for (int k = 1;; ++k) {
            const QString b = k == 1 ? base : QStringLiteral("%1-%2").arg(base).arg(k);
            bool taken = false;
            for (const QString &e : exts) {
                struct stat st;
                const QString n = b + e;
                if (lstat(enc(abs(n)).constData(), &st) == 0 || m_files.contains(n))
                    taken = true;
            }
            if (!taken)
                return b;
        }
    }

    // Runs a helper program to the end, ticking about twice a second. The
    // exit code, -1 if it did not start or crashed; *out keeps the last of
    // what it said.
    // `line` gets its output line by line as it comes (OutputLines).
    int runHelper(const QString &program, const QStringList &args, const QString &dir,
                  const std::function<void()> &tick, QByteArray *out,
                  const std::function<void(const QString &)> &line = {})
    {
        QProcess p;
        OutputLines lines;
        const auto read = [&] {
            const QByteArray b = p.readAll();
            out->append(b);
            if (out->size() > 65536)
                *out = out->right(32768);
            if (line)
                for (const QString &l : lines.take(b))
                    line(l);
        };
        p.setProgram(program);
        p.setArguments(args);
        p.setWorkingDirectory(dir);
        p.setStandardInputFile(QProcess::nullDevice());
        p.setProcessChannelMode(QProcess::MergedChannels);
        p.start();
        if (!p.waitForStarted()) {
            *out = p.errorString().toUtf8();
            return -1;
        }
        while (!p.waitForFinished(500)) {
            if (p.state() == QProcess::NotRunning)
                break;
            read();
            if (tick)
                tick();
        }
        read();
        if (line)
            for (const QString &l : lines.finish())
                line(l);
        return p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
    }

    // The last few lines a helper said, for an error.
    static QString lastLines(const QByteArray &out)
    {
        OutputLines split;
        QStringList l = split.take(out) + split.finish();
        if (l.size() > 3)
            l = l.mid(l.size() - 3);
        return l.join(QStringLiteral(" / ")).simplified();
    }

    Value fdsc(const Expr &c)
    {
        const QByteArray bytes = constantOf(m_p.script, c.args.at(0));
        const QString text = cleanText(bytes);
        QSet<QString> formats;
        for (const QString &f : QString::fromUtf8(constantOf(m_p.script, c.args.at(1))).split(QLatin1Char(',')))
            formats.insert(f.trimmed());
        const QString key = QStringLiteral("fdsc:") + QString::fromUtf8(bytes);
        // The files a .cue or .mds names come back with it; if one is gone,
        // the disc is asked for again.
        const auto present = [&](const QString &r) {
            for (auto it = m_files.cbegin(); it != m_files.cend(); ++it)
                if (it->resource == r && isRegular(it.key()))
                    return true;
            return false;
        };
        QStringList with;
        for (auto it = m_files.cbegin(); it != m_files.cend(); ++it)
            if (it->resource.startsWith(key + QLatin1Char('\n')) && !with.contains(it->resource))
                with << it->resource;
        if (present(key) && std::all_of(with.cbegin(), with.cend(), present)) {
            const auto have = reuse(c.pos, key);
            for (const QString &r : std::as_const(with))
                reuse(c.pos, r);
            return Value::of(have->toUtf8());
        }
        const QList<OpticalDrive> list = drives().drives();
        QString path = m_o.files.value(text);
        if (path.isEmpty()) {
            QList<DriveChoice> choices;
            for (const OpticalDrive &d : list)
                choices << driveChoice(d);
            const auto a = m_host.askDisc(text, choices, QStringLiteral("disc"));
            if (!a) {
                m_r.needKind = QStringLiteral("disc");
                m_r.needText = text;
                m_r.needDrives = choices;
                halt(Outcome::NeedsAnswer, QStringLiteral("this needs a disc: %1").arg(text));
            }
            path = *a;
        }
        if (path.isEmpty())
            return soft(c.pos, QStringLiteral("no disc given: %1").arg(text));
        path = expandTilde(path);
        if (const auto d = driveFor(path, list))
            return ripDisc(c.pos, *d, formats, key);
        if (path.startsWith(QLatin1String("/dev/")))
            return soft(c.pos, QStringLiteral("%1 is not a CD drive here").arg(path));
        return discImage(c.pos, path, formats, key);
    }

    // An image the person has: copied in with the files it names, under
    // their own names.
    Value discImage(Pos pos, const QString &path, const QSet<QString> &formats, const QString &key)
    {
        struct stat st;
        if (stat(enc(path).constData(), &st) != 0)
            return soft(pos, QStringLiteral("%1: %2").arg(path, dec(strerror(errno))));
        if (!S_ISREG(st.st_mode))
            return soft(pos, QStringLiteral("%1 is not a file").arg(path));
        const QString ext = QFileInfo(path).suffix().toLower();
        if (!formats.contains(ext)) {
            QStringList want(formats.cbegin(), formats.cend());
            want.sort();
            for (QString &w : want)
                w.prepend(QLatin1Char('.'));
            return soft(pos, QStringLiteral("%1 is not an image this takes (%2)").arg(path, want.join(QStringLiteral(", "))));
        }
        const QString name = QFileInfo(path).fileName();
        QStringList others;
        QString why;
        if (ext != QLatin1String("iso")) {
            const auto names = discFileNames(path, &why);
            if (!names)
                return soft(pos, why);
            const QDir dir = QFileInfo(path).absoluteDir();
            const QStringList here = dir.entryList(QDir::Files);
            for (const QString &n : *names) {
                QString found = here.contains(n) ? n : QString();
                for (const QString &h : here)
                    if (found.isEmpty() && h.compare(n, Qt::CaseInsensitive) == 0)
                        found = h;
                if (found.isEmpty())
                    return soft(pos, QStringLiteral("%1 names %2, which is not beside it").arg(name, n));
                if (!others.contains(found) && found != name)
                    others << found;
            }
            if (others.isEmpty())
                return soft(pos, QStringLiteral("%1 names no data file").arg(name));
        }
        const QStringList all = QStringList(others) << name;
        for (const QString &n : all) {
            if (!checkPath(n.toUtf8(), PathUse::Write, &why))
                return soft(pos, why);
            claimName(pos, n, n == name ? key : key + QLatin1Char('\n') + n);
        }
        forgetCompanions(key, others);
        for (const QString &n : all) {
            const QString from = QFileInfo(path).absoluteDir().filePath(n);
            say(QStringLiteral("Copying %1").arg(from));
            if (!copyInto(from, abs(n), 0644, &why))
                return soft(pos, why);
            received(pos, n, n == name ? key : key + QLatin1Char('\n') + n, QStringLiteral("unverified"));
        }
        return Value::of(name.toUtf8());
    }

    // Rips the disc in a drive into the folder: .iso, or .cue with a .bin.
    Value ripDisc(Pos pos, const OpticalDrive &d, const QSet<QString> &formats, const QString &key)
    {
        QString why;
        const auto toc = drives().toc(d.device, &why);
        if (!toc)
            return soft(pos, why);
        if (toc->tracks.isEmpty())
            return soft(pos, QStringLiteral("the disc in %1 has no tracks").arg(d.device));
        const bool cue = formats.contains(QStringLiteral("cue"))
                         && (toc->hasAudio() || !formats.contains(QStringLiteral("iso")));
        if (!cue && !formats.contains(QStringLiteral("iso")))
            return soft(pos, QStringLiteral("this takes only .mds images, which are not ripped here; "
                                            "rip the disc with another program and give the image"));
        if (toc->multiSession)
            return soft(pos, QStringLiteral("the disc in %1 has more than one session, which is not ripped here; "
                                            "rip it with another program and give the image").arg(d.device));
        if (!cue && toc->tracks.first().audio)
            return soft(pos, QStringLiteral("the disc in %1 has no data track first, and this takes only .iso images")
                                 .arg(d.device));
        const QString tmp = newTemp("rip");
        QDir(tmp).removeRecursively();
        if (!QDir().mkpath(tmp))
            fatal(pos, QStringLiteral("cannot make %1").arg(tmp));
        const auto clean = qScopeGuard([&] { QDir(tmp).removeRecursively(); });
        const QString what = QStringLiteral("ripping the disc in %1").arg(d.device);
        say(QStringLiteral("Ripping the disc in %1").arg(d.name()));
        if (!cue) {
            if (toc->hasAudio())
                say(QStringLiteral("This takes .iso images only: the disc's audio tracks are left out"));
            const QString iso = tmp + QStringLiteral("/disc.iso");
            if (!drives().readIso(d.device, iso, [&](qint64 done, qint64 total) { m_host.progress(what, done, total); }, &why))
                return soft(pos, why);
            const auto vol = discVolume(iso, &why);
            const QString base = freeBase(ripBaseName(vol ? vol->label : QString()), {QStringLiteral(".iso")});
            const QString name = base + QStringLiteral(".iso");
            return placeRip(pos, {{iso, name}}, key);
        }
        return ripCue(pos, d, *toc, tmp, key);
    }

    // A disc given again may come with other files than before: the old
    // ones are no longer part of it (they stay in the folder).
    void forgetCompanions(const QString &key, const QStringList &keep)
    {
        for (auto it = m_files.begin(); it != m_files.end();) {
            if (it->resource.startsWith(key + QLatin1Char('\n')) && !keep.contains(it.key()))
                it = m_files.erase(it);
            else
                ++it;
        }
    }

    // Moves finished rip files into the folder; the last one is the image.
    Value placeRip(Pos pos, const QList<std::pair<QString, QString>> &files, const QString &key)
    {
        const QString image = files.last().second;
        QStringList others;
        for (const auto &f : files) {
            claimName(pos, f.second, f.second == image ? key : key + QLatin1Char('\n') + f.second);
            if (f.second != image)
                others << f.second;
        }
        forgetCompanions(key, others);
        for (const auto &f : files) {
            if (::chmod(enc(f.first).constData(), 0644) != 0
                || ::rename(enc(f.first).constData(), enc(abs(f.second)).constData()) != 0)
                fatal(pos, QStringLiteral("cannot put %1 in place: %2").arg(f.second, dec(strerror(errno))));
            received(pos, f.second, f.second == image ? key : key + QLatin1Char('\n') + f.second,
                     QStringLiteral("unverified"));
        }
        say(QStringLiteral("Ripped %1").arg(image));
        return Value::of(image.toUtf8());
    }

    // ---- floppies -------------------------------------------------------------

    FloppyAccess &floppies()
    {
        static SystemFloppies system;
        return m_o.floppies ? *m_o.floppies : system;
    }

    Value fflp(const Expr &c)
    {
        const QByteArray bytes = constantOf(m_p.script, c.args.at(0));
        const QString text = cleanText(bytes);
        QSet<QString> formats;
        for (const QString &f : QString::fromUtf8(constantOf(m_p.script, c.args.at(1))).split(QLatin1Char(',')))
            formats.insert(f.trimmed());
        const QString key = QStringLiteral("fflp:") + QString::fromUtf8(bytes);
        for (auto it = m_files.cbegin(); it != m_files.cend(); ++it)
            if (it->resource == key && isRegular(it.key())) {
                const auto have = reuse(c.pos, key);
                return Value::of(have->toUtf8());
            }
        const QList<FloppyDrive> list = floppies().drives();
        QString path = m_o.files.value(text);
        if (path.isEmpty()) {
            QList<DriveChoice> choices;
            for (const FloppyDrive &d : list)
                choices << DriveChoice{d.device, d.name,
                                       formats.contains(QStringLiteral("ima")) || formats.contains(QStringLiteral("img"))
                                           ? QStringLiteral("Read sector by sector; sectors that cannot be read are "
                                                            "left as zeros.")
                                           : QStringLiteral("This takes .imd images only, which are not ripped here.")};
            const auto a = m_host.askDisc(text, choices, QStringLiteral("floppy"));
            if (!a) {
                m_r.needKind = QStringLiteral("floppy");
                m_r.needText = text;
                m_r.needDrives = choices;
                halt(Outcome::NeedsAnswer, QStringLiteral("this needs a floppy disk: %1").arg(text));
            }
            path = *a;
        }
        if (path.isEmpty())
            return soft(c.pos, QStringLiteral("no floppy disk given: %1").arg(text));
        path = expandTilde(path);
        for (const FloppyDrive &d : list)
            if (d.device == path)
                return ripFloppy(c.pos, d, formats, key);
        if (path.startsWith(QLatin1String("/dev/")))
            return soft(c.pos, QStringLiteral("%1 is not a floppy drive here").arg(path));
        return floppyImage(c.pos, path, formats, key);
    }

    // An image the person has, copied in under its own name.
    Value floppyImage(Pos pos, const QString &path, const QSet<QString> &formats, const QString &key)
    {
        struct stat st;
        if (stat(enc(path).constData(), &st) != 0)
            return soft(pos, QStringLiteral("%1: %2").arg(path, dec(strerror(errno))));
        if (!S_ISREG(st.st_mode))
            return soft(pos, QStringLiteral("%1 is not a file").arg(path));
        const QString ext = QFileInfo(path).suffix().toLower();
        if (!formats.contains(ext)) {
            QStringList want(formats.cbegin(), formats.cend());
            want.sort();
            for (QString &w : want)
                w.prepend(QLatin1Char('.'));
            return soft(pos, QStringLiteral("%1 is not an image this takes (%2)").arg(path, want.join(QStringLiteral(", "))));
        }
        if (!isFloppyImage(path))
            return soft(pos, QStringLiteral("%1 is not a floppy image").arg(path));
        const QString name = QFileInfo(path).fileName();
        QString why;
        if (!checkPath(name.toUtf8(), PathUse::Write, &why))
            return soft(pos, why);
        claimName(pos, name, key);
        say(QStringLiteral("Copying %1").arg(path));
        if (!copyInto(path, abs(name), 0644, &why))
            return soft(pos, why);
        received(pos, name, key, QStringLiteral("unverified"));
        return Value::of(name.toUtf8());
    }

    // Reads the disk in a drive into an .ima (or an .img, if that is all
    // this takes), named after its volume label.
    Value ripFloppy(Pos pos, const FloppyDrive &d, const QSet<QString> &formats, const QString &key)
    {
        const QString ext = formats.contains(QStringLiteral("ima"))   ? QStringLiteral(".ima")
                            : formats.contains(QStringLiteral("img")) ? QStringLiteral(".img")
                                                                      : QString();
        if (ext.isEmpty())
            return soft(pos, QStringLiteral("this takes only .imd images, which are not ripped here; "
                                            "rip the disk with ImageDisk and give the image"));
        const QString tmp = newTemp("rip");
        const auto clean = qScopeGuard([&] { QFile::remove(tmp); });
        say(QStringLiteral("Reading the floppy disk in %1").arg(d.name));
        const QString what = QStringLiteral("reading the floppy disk in %1").arg(d.device);
        int bad = 0;
        QString why;
        if (!floppies().read(d.device, tmp, &bad, [&](qint64 done, qint64 total) { m_host.progress(what, done, total); },
                             &why))
            return soft(pos, why);
        if (bad)
            say(QStringLiteral("%1 sector(s) could not be read and are zeros in the image; the disk may be "
                               "damaged or copy-protected").arg(bad));
        QString label;
        QFile f(tmp);
        if (f.open(QIODevice::ReadOnly))
            if (const auto v = fatVolume(f.readAll(), nullptr))
                label = v->label;
        f.close();
        const QString base = freeBase(label.isEmpty() ? QStringLiteral("floppy") : ripBaseName(label), {ext});
        return placeRip(pos, {{tmp, base + ext}}, key);
    }

    // In `tmp`, which the caller made and removes.
    Value ripCue(Pos pos, const OpticalDrive &d, const DriveToc &toc, const QString &tmp, const QString &key)
    {
        if (!codeExecutionAllowed())
            return soft(pos, codeExecutionRefusal());
        const QString cdrdao = tool(pos, {QStringLiteral("cdrdao"), cdrdaoPrompt(),
                                          QStringLiteral("ripping the disc in %1 needs cdrdao").arg(d.device),
                                          {}, "Cdrdao version"});
        const QString bin = tmp + QStringLiteral("/disc.bin");
        const QString what = QStringLiteral("ripping the disc in %1").arg(d.device);
        const qint64 total = toc.leadout * 2352;
        QByteArray out;

        // The data track's files, to tell what read errors hit. A disc with
        // SafeDisc has unreadable sectors on purpose, outside its files: the
        // drive is told not to try them again and again, which takes hours,
        // and set back once cdrdao is done.
        QString why;
        std::optional<QList<IsoExtent>> files;
        if (!toc.tracks.first().audio)
            files = drives().files(d.device, &why);
        const bool safeDisc = files && hasSafeDisc(*files);
        std::optional<int> retries;
        const auto restoreRetries = [&] {
            if (!retries)
                return;
            QString w;
            if (!drives().setReadRetries(d.device, *retries, &w))
                say(QStringLiteral("The drive's read retries could not be set back to %1 (%2); they are again once it is "
                                   "unplugged or restarted").arg(*retries).arg(w));
            retries.reset();
        };
        const auto restore = qScopeGuard(restoreRetries);
        if (safeDisc) {
            say(QStringLiteral("This disc is protected with SafeDisc technology; trebucket cannot create a redump-exact "
                               "image of this disc, however the files on the disc image will be intact and playable"));
            QString w;
            const auto was = drives().readRetries(d.device, &w);
            if (was && *was != 0 && drives().setReadRetries(d.device, 0, &w)) {
                retries = was;
                say(QStringLiteral("The drive tries each unreadable sector once instead of %1 times until the disc is "
                                   "read").arg(*was));
            } else if (!was || *was != 0) {
                say(QStringLiteral("The drive cannot be told to try each unreadable sector only once (%1), so reading "
                                   "them takes long").arg(w));
            }
        }

        CdrdaoWatch watch(safeDisc);
        const int rc = runHelper(cdrdao,
                                 {QStringLiteral("read-cd"), QStringLiteral("--read-raw"), QStringLiteral("--device"),
                                  d.device, QStringLiteral("--datafile"), bin, tmp + QStringLiteral("/disc.toc")},
                                 tmp, [&] { m_host.progress(what, QFileInfo(bin).size(), total); }, &out,
                                 [&](const QString &l) {
                                     if (const QString t = watch.feed(l); !t.isEmpty())
                                         say(t);
                                 });
        restoreRetries();
        if (rc != 0 && watch.errors() > 0)
            say(watch.summary(files));
        if (rc != 0)
            return soft(pos, QStringLiteral("cdrdao could not rip the disc in %1: %2").arg(d.device, lastLines(out)));
        QFile tf(tmp + QStringLiteral("/disc.toc"));
        if (!tf.open(QIODevice::ReadOnly))
            return soft(pos, QStringLiteral("cdrdao wrote no table for the disc in %1").arg(d.device));
        const auto ct = parseCdrdaoToc(tf.read(1 << 20), &why);
        if (!ct)
            return soft(pos, why);
        if (QFileInfo(ct->dataFile).fileName() != QLatin1String("disc.bin"))
            return soft(pos, QStringLiteral("cdrdao's table names %1, not the file it was given").arg(cleanText(ct->dataFile.toUtf8())));
        if (!swapAudioBytes(bin, *ct, &why))
            return soft(pos, why);

        // Named from the disc's label, which needs a .cue to read.
        const QString cuePath = tmp + QStringLiteral("/disc.cue");
        const auto writeCue = [&](const QString &binName) {
            QFile f(cuePath);
            const QByteArray t = ripCueText(*ct, binName);
            return f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(t) == t.size() && f.flush();
        };
        if (!writeCue(QStringLiteral("disc.bin")))
            fatal(pos, QStringLiteral("cannot write %1").arg(cuePath));
        const auto image = discToc(cuePath, &why);
        if (!image)
            return soft(pos, QStringLiteral("cdrdao's rip cannot be read back: %1").arg(why));
        if (const QString m = tocMismatch(toc, *image); !m.isEmpty())
            return soft(pos, QStringLiteral("cdrdao's rip does not match the disc: %1").arg(m));
        if (watch.errors() > 0) {
            if (!files && !toc.tracks.first().audio)
                files = imageExtents(cuePath);
            say(watch.summary(files));
        }

        if (toc.hasAudio()) {
            const QString whipper = optionalTool(QStringLiteral("whipper"));
            const auto offset = whipperReadOffset(d, whipperConfPath());
            const QString flac = optionalTool(QStringLiteral("flac"));
            if (whipper.isEmpty() || !offset)
                say(QStringLiteral("whipper is not set up for this drive: the audio is cdrdao's, without read-offset correction"));
            else if (flac.isEmpty())
                say(QStringLiteral("whipper is set up, but flac is not installed to read its tracks: the audio is cdrdao's"));
            else
                whipperAudio(d, toc, *ct, whipper, *offset, flac, bin, tmp);
        }

        const auto vol = discVolume(cuePath, &why);
        const QString base = freeBase(ripBaseName(vol ? vol->label : QString()), {QStringLiteral(".bin"), QStringLiteral(".cue")});
        if (!writeCue(base + QStringLiteral(".bin")))
            fatal(pos, QStringLiteral("cannot write %1").arg(cuePath));
        return placeRip(pos, {{bin, base + QStringLiteral(".bin")}, {cuePath, base + QStringLiteral(".cue")}}, key);
    }

    // The file system in a ripped image, read from its data track.
    static std::optional<QList<IsoExtent>> imageExtents(const QString &cue)
    {
        QString why;
        const auto l = discLayout(cue, &why);
        if (!l)
            return std::nullopt;
        QFile f(l->data);
        if (!f.open(QIODevice::ReadOnly))
            return std::nullopt;
        return isoExtents([&](qint64 lba, QByteArray *b) {
            if (lba < 0 || lba >= l->sectors || !f.seek(l->start + lba * l->sectorSize + l->userOffset))
                return false;
            *b = f.read(2048);
            return b->size() == 2048;
        }, &why);
    }

    // whipper reads the audio again, offset-corrected; its tracks replace
    // cdrdao's where they are whole.
    void whipperAudio(const OpticalDrive &d, const DriveToc &toc, const CdrdaoToc &ct, const QString &whipper,
                      int offset, const QString &flac, const QString &bin, const QString &tmp)
    {
        const QString dir = tmp + QStringLiteral("/whipper");
        QDir().mkpath(dir);
        int audio = 0;
        for (const DriveToc::Track &t : toc.tracks)
            audio += t.audio;
        say(QStringLiteral("Reading the audio again with whipper (read offset %1); it looks the disc up on "
                           "MusicBrainz and AccurateRip").arg(offset));
        const QString what = QStringLiteral("reading the audio with whipper");
        QByteArray out;
        WhipperWatch watch(audio);
        const int rc = runHelper(whipper,
                                 {QStringLiteral("-e"), QStringLiteral("never"), QStringLiteral("cd"), QStringLiteral("-d"),
                                  d.device, QStringLiteral("rip"), QStringLiteral("-o"), QString::number(offset),
                                  QStringLiteral("-U"), QStringLiteral("--cdr"), QStringLiteral("-k"), QStringLiteral("-O"),
                                  dir, QStringLiteral("--track-template"), QStringLiteral("track%t"),
                                  QStringLiteral("--disc-template"), QStringLiteral("disc")},
                                 dir, [&] {
                                     // Whole tracks on disk, or further by what it says.
                                     const qint64 n = QDir(dir).entryList({QStringLiteral("*.flac")}, QDir::Files).size();
                                     m_host.progress(what, std::max(n * 1000, qint64(watch.fraction() * audio * 1000)),
                                                     qint64(audio) * 1000);
                                 }, &out,
                                 [&](const QString &l) {
                                     if (const QString t = watch.feed(l); !t.isEmpty())
                                         say(t);
                                 });
        if (rc != 0)
            say(QStringLiteral("whipper did not finish (%1); what it read whole is still used").arg(lastLines(out)));
        QStringList notes;
        QString why;
        if (!spliceWhipperAudio(bin, ct, toc, dir, flac, &notes, &why)) {
            say(why);
            return;
        }
        for (const QString &n : std::as_const(notes))
            say(n);
    }

    // Extracts `rel` from bundle `b` to `name` in the root.
    bool takeFromBundle(Pos pos, const Package::Bundle &b, const QString &rel, const QString &name, const QString &key,
                        QString *why)
    {
        claimName(pos, name, key);
        const QString tmp = newTemp("part");
        if (!extractEntry(b.path, QStringLiteral("UTF-8"), rel, tmp, why)) {
            QFile::remove(tmp);
            if (why->isEmpty())
                *why = QStringLiteral("'%1' is not in the bundle").arg(rel);
            return false;
        }
        if (::chmod(enc(tmp).constData(), 0644) != 0 || ::rename(enc(tmp).constData(), enc(abs(name)).constData()) != 0)
            fatal(pos, QStringLiteral("cannot put %1 in place: %2").arg(name, dec(strerror(errno))));
        received(pos, name, key, QStringLiteral("bundled"));
        return true;
    }

    // fbnd(): a soft failure when there is no pinned bundle or no such file,
    // since the bundle is optional.
    Value fbnd(const Expr &c)
    {
        QString why;
        const QString rel = *checkPath(constantOf(m_p.script, c.args.at(0)), PathUse::Read, &why);
        const QString name = rel.section(QLatin1Char('/'), -1);
        const QString bundleName = c.args.size() > 1 ? QString::fromUtf8(constantOf(m_p.script, c.args.at(1))) : QString();
        const Package::Bundle &b = m_p.bundle(bundleName);
        const QString which = bundleName.isEmpty() ? QStringLiteral("the bundle")
                                                   : QStringLiteral("the bundle \"%1\"").arg(bundleName);
        if (!b.trusted)
            return soft(c.pos, b.found ? QStringLiteral("not reading %1: %2 is left out").arg(rel, which)
                                       : QStringLiteral("not reading %1: there is no %2").arg(
                                             rel, bundleName.isEmpty() ? QStringLiteral("bundle") : which.mid(4)));
        if (!b.files.contains(rel))
            return soft(c.pos, QStringLiteral("'%1' is not in %2").arg(rel, which));
        const QString key = (bundleName.isEmpty() ? QStringLiteral("fbnd:") : QStringLiteral("fbnd:%1:").arg(bundleName)) + rel;
        if (!takeFromBundle(c.pos, b, rel, name, key, &why))
            return soft(c.pos, why);
        say(QStringLiteral("Bundled file %1").arg(name));
        return Value::of(name.toUtf8());
    }

    Value fint(const Expr &c)
    {
        QString why;
        const QString rel = *checkPath(constantOf(m_p.script, c.args.at(0)), PathUse::Read, &why);
        const QString name = rel.section(QLatin1Char('/'), -1);
        const QString key = QStringLiteral("fint:") + rel;
        claimName(c.pos, name, key);
        const QString tmp = newTemp("part");
        if (!extractEntry(m_p.path, QStringLiteral("UTF-8"), rel, tmp, &why))
            fatal(c.pos, why.isEmpty() ? QStringLiteral("'%1' is not in the projectile").arg(rel) : why);
        if (::chmod(enc(tmp).constData(), 0644) != 0 || ::rename(enc(tmp).constData(), enc(abs(name)).constData()) != 0)
            fatal(c.pos, QStringLiteral("cannot put %1 in place: %2").arg(name, dec(strerror(errno))));
        say(QStringLiteral("Bundled file %1").arg(name));
        received(c.pos, name, key, QStringLiteral("bundled"));
        return Value::of(name.toUtf8());
    }

    // ---- trust ----------------------------------------------------------------

    bool promptAccept(Prompt::Kind kind, const QString &rel, const QString &sha, const QStringList &known, const QString &text)
    {
        if (m_o.accept.contains(sha)) {
            say(QStringLiteral("Accepted ahead of time: %1").arg(rel));
            return true;
        }
        Prompt p;
        p.kind = kind;
        p.text = text;
        p.file = abs(rel);
        p.received = sha;
        p.known = known;
        const Answer a = m_host.ask(p);
        if (a == Answer::Nobody) {
            m_r.needKind = QStringLiteral("accept");
            m_r.needText = text;
            m_r.needFile = abs(rel);
            m_r.needHash = sha;
            m_r.needKnown = known;
            halt(Outcome::NeedsAnswer, QStringLiteral("%1 needs approval").arg(rel));
        }
        return a == Answer::Yes;
    }

    Value verify(const Expr &c, const std::vector<Value> &args)
    {
        if (args.front().isBool && !args.front().b)
            return Value::of(false);
        const QString rel = pathArg(args.front(), c.pos, "verify", PathUse::Read, c.flag);
        if (!isRegular(rel))
            fatal(c.pos, QStringLiteral("verify(): '%1' is not a file").arg(rel));
        QStringList known;
        for (size_t i = 1; i < args.size(); ++i)
            known << QString::fromUtf8(args.at(i).s);
        const bool byDisc = std::any_of(known.cbegin(), known.cend(),
                                        [](const QString &k) { return k.startsWith(QLatin1String("disc-")); });
        const bool byFile = std::any_of(known.cbegin(), known.cend(),
                                        [](const QString &k) { return k.startsWith(QLatin1String("sha256:")); });
        const bool byFloppy = std::any_of(known.cbegin(), known.cend(),
                                          [](const QString &k) { return k.startsWith(QLatin1String("floppy-")); });
        const bool silent = std::any_of(known.cbegin(), known.cend(), [](const QString &k) { return silentHash(k); });
        if (silent) {
            if (!std::all_of(known.cbegin(), known.cend(), [](const QString &k) { return silentHash(k); }))
                fatal(c.pos, QStringLiteral("verify() takes either hashes that ask or ones that do not, not both"));
            return verifySilently(rel, known);
        }
        FileRec r = m_files.value(rel);
        const QString was = r.state;
        const auto pass = [&](const QString &got) {
            r.sha256 = got;
            r.state = QStringLiteral("verified");
            m_files.insert(rel, r);
            save(QStringLiteral("unfinished"));
            say(QStringLiteral("Verified %1").arg(rel));
            return Value::of(true);
        };

        // The received hash shown when nothing matches: the disc's, if only
        // disc hashes are known.
        QString sha;
        if (byFile || (!byDisc && !byFloppy)) {
            sha = shaOf(c.pos, rel);
            if (known.contains(sha))
                return pass(sha);
        }
        QString unreadable;
        if (byDisc) {
            // A rip of the same disc in another format, or with other bytes
            // after the file system, has the same data hash.
            const auto l = discLayout(abs(rel), &unreadable);
            const auto dh = l ? discDataHash(abs(rel), &unreadable, [&](qint64 done, qint64 total) {
                m_host.progress(QStringLiteral("hashing the disc in %1").arg(rel), done, total);
            }) : std::nullopt;
            if (dh && known.contains(*dh)) {
                // The data file beside a .cue or .mds is what gets used.
                const QString data = relativeTo(l->data, m_root);
                if (data != rel && m_files.contains(data)) {
                    FileRec d = m_files.value(data);
                    d.sha256 = *dh;
                    d.state = QStringLiteral("verified");
                    m_files.insert(data, d);
                }
                return pass(*dh);
            }
            if (!byFile)
                sha = dh ? *dh : QStringLiteral("none (%1)").arg(unreadable);
        }
        if (byFloppy) {
            // The same sectors as an .img, .ima or .imd.
            QString why;
            int missing = 0;
            const auto fh = isFloppyImage(abs(rel)) ? floppyHash(abs(rel), &why, &missing) : std::nullopt;
            if (!fh && why.isEmpty())
                why = QStringLiteral("not a floppy image");
            if (fh && known.contains(*fh))
                return pass(*fh);
            if (!byFile && !byDisc) {
                sha = fh ? *fh : QStringLiteral("none (%1)").arg(why);
                if (fh && missing)
                    unreadable = QStringLiteral("%1 sector(s) of it have no data").arg(missing);
            }
        }
        r.sha256 = sha;
        if (was == QLatin1String("accepted") && m_files.value(rel).sha256 == sha) {
            say(QStringLiteral("%1 does not match, and was accepted earlier").arg(rel));
            return Value::of(true);
        }
        QString text = byDisc && !byFile
                           ? QStringLiteral("The file system on this disc image does not match the known one. It may be\n"
                                            "another pressing or release of the disc, a damaged rip, or a different disc.\n"
                                            "It is recommended to inspect %1 manually.\n")
                                 .arg(abs(rel))
                       : byFloppy && !byFile
                           ? QStringLiteral("The sectors of this floppy image do not match the known ones. It may be\n"
                                            "another release or copy of the disk, a damaged rip, or a different disk.\n"
                                            "It is recommended to inspect %1 manually.\n")
                                 .arg(abs(rel))
                           : QStringLiteral("The hash of the downloaded file does not match the known one. It may mean a\n"
                                            "new version of the component with untested compatibility, or compromised\n"
                                            "files. It is recommended to inspect %1 manually.\n")
                                 .arg(abs(rel));
        for (const QString &k : known)
            text += QStringLiteral("  known:    %1\n").arg(k);
        if (byFloppy && !byFile && !byDisc && !unreadable.isEmpty())
            text += QStringLiteral("  (%1)\n").arg(unreadable);
        text += QStringLiteral("  received: %1\nDo you wish to proceed at your own risk (Y/N)?").arg(sha);
        const bool yes = promptAccept(Prompt::Mismatch, rel, sha, known, text);
        r.state = yes ? QStringLiteral("accepted") : QStringLiteral("declined");
        m_files.insert(rel, r);
        save(QStringLiteral("unfinished"));
        return Value::of(yes);
    }

    // The file system of a disc image and its audio lengths, each computed
    // once per run when first asked for, unless the file changes.
    struct FsHashes {
        qint64 size = -1, mtime = 0;
        std::optional<QString> files;      // hex
        bool filesRead = false;
        QString why;                       // why there are no files
        std::optional<QList<double>> audio;
        bool audioRead = false;
        QString audioWhy;
    };
    QHash<QString, FsHashes> m_fsHashes;

    FsHashes &fsHashesOf(const QString &rel, bool withFiles, bool withAudio)
    {
        struct stat st {};
        stat(enc(abs(rel)).constData(), &st);
        FsHashes &h = m_fsHashes[rel];
        const qint64 mtime = qint64(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
        if (h.size != qint64(st.st_size) || h.mtime != mtime) {
            h = FsHashes{};
            h.size = qint64(st.st_size);
            h.mtime = mtime;
        }
        if (withFiles && !h.filesRead) {
            h.filesRead = true;
            if (isFloppyImage(abs(rel)) || isDiscImageName(rel)) {
                if (const auto m = imageFsManifest(abs(rel), &h.why, [&](qint64 done, qint64 total) {
                        m_host.progress(QStringLiteral("reading the files in %1").arg(rel), done, total);
                    }))
                    h.files = fsManifestHash(*m);
            } else {
                h.why = QStringLiteral("not a disc or floppy image");
            }
        }
        if (withAudio && !h.audioRead) {
            h.audioRead = true;
            if (isDiscImageName(rel) && !isFloppyImage(abs(rel)))
                h.audio = discAudioLengths(abs(rel), &h.audioWhy, [&](qint64 done, qint64 total) {
                    m_host.progress(QStringLiteral("measuring the audio in %1").arg(rel), done, total);
                });
            else
                h.audioWhy = QStringLiteral("not a disc image");
        }
        return h;
    }

    // The same number of audio tracks as `list` ("133.4,174.7") has lengths,
    // each within 0.5 s of its own.
    static bool sameAudio(const QString &list, const QList<double> &got)
    {
        const QStringList want = list.isEmpty() ? QStringList() : list.split(QLatin1Char(','));
        if (want.size() != got.size())
            return false;
        for (qsizetype i = 0; i < want.size(); ++i)
            if (qAbs(want.at(i).toDouble() - got.at(i)) > 0.5 + 1e-9)
                return false;
        return true;
    }

    // discfs-sha256, floppyfs-sha256 and redbook: true if any matches, and
    // then the image (and the data file of a .cue or .mds) counts as
    // verified; false with no prompt and nothing recorded if none does, so a
    // script can tell releases apart. A redbook: match says nothing of the
    // data track, so it vouches only for use of the audio: the image is
    // "audio-verified", which strip_data_track() with no keep list takes and
    // unpack() does not.
    Value verifySilently(const QString &rel, const QStringList &known)
    {
        bool told = false;
        for (const QString &k : known) {
            const bool redbook = k.startsWith(QLatin1String("redbook:"));
            const QString hex = k.mid(k.indexOf(QLatin1Char(':')) + 1, 64);
            const qsizetype plus = k.indexOf(QLatin1String("+audio:"));
            if (redbook) {
                const FsHashes &h = fsHashesOf(rel, false, true);
                if (!h.audio) {
                    if (!told)
                        say(QStringLiteral("%1 has no audio to compare: %2").arg(rel, h.audioWhy));
                    told = true;
                    continue;
                }
                if (!sameAudio(k.mid(8), *h.audio))
                    continue;
            } else {
                // A disc's hash says nothing about a floppy, nor the other way.
                if (k.startsWith(QLatin1String("floppyfs-")) != isFloppyImage(abs(rel)))
                    continue;
                const FsHashes &h = fsHashesOf(rel, true, plus >= 0);
                if (!h.files) {
                    if (!told)
                        say(QStringLiteral("%1 has no file system to compare: %2").arg(rel, h.why));
                    told = true;
                    continue;
                }
                if (*h.files != hex)
                    continue;
                if (plus >= 0 && (!h.audio || !sameAudio(k.mid(plus + 7), *h.audio)))
                    continue;
            }
            const auto mark = [&](const QString &file) {
                FileRec r = m_files.value(file);
                // an audio match never takes away more trust than it gives
                if (redbook && (r.state == QLatin1String("verified") || r.state == QLatin1String("accepted")
                                || r.state == QLatin1String("bundled")))
                    return;
                r.sha256 = k;
                r.state = redbook ? QStringLiteral("audio-verified") : QStringLiteral("verified");
                m_files.insert(file, r);
            };
            mark(rel);
            if (const auto l = discLayout(abs(rel), nullptr)) {
                const QString data = relativeTo(l->data, m_root);
                if (data != rel && m_files.contains(data))
                    mark(data);
            }
            // A .cue may name a file per track; the audio ones were part of
            // what matched, so they get the same mark.
            if (redbook || plus >= 0) {
                if (const auto toc = discToc(abs(rel), nullptr))
                    for (const DiscTrack &t : toc->tracks) {
                        const QString f = relativeTo(t.file, m_root);
                        if (t.audio && f != rel && m_files.contains(f))
                            mark(f);
                    }
            }
            save(QStringLiteral("unfinished"));
            say(redbook ? QStringLiteral("Verified the audio tracks of %1").arg(rel)
                        : QStringLiteral("Verified %1").arg(rel));
            return Value::of(true);
        }
        return Value::of(false);
    }

    // A file about to be used: one nobody vouched for gets the same prompt.
    // `audioOnly`: only the audio tracks (and the volume label) are taken,
    // which a redbook: match vouches for.
    void mustBeUsable(Pos pos, const QString &rel, bool audioOnly = false)
    {
        const auto it = m_files.constFind(rel);
        if (it == m_files.cend() || it->state == QLatin1String("verified") || it->state == QLatin1String("accepted")
            || it->state == QLatin1String("bundled") || (audioOnly && it->state == QLatin1String("audio-verified")))
            return;
        if (it->state == QLatin1String("declined") || !vouch(pos, rel))
            fatal(pos, QStringLiteral("'%1' was declined, so it cannot be used").arg(rel));
    }

    bool vouch(Pos pos, const QString &rel)
    {
        const QString sha = shaOf(pos, rel);
        const QString text = QStringLiteral("There is no known hash for this file, so it cannot be checked. It is\n"
                                            "recommended to inspect %1 manually.\n"
                                            "  no known hash\n"
                                            "  received: %2\n"
                                            "Do you wish to proceed at your own risk (Y/N)?")
                                 .arg(abs(rel), sha);
        const bool yes = promptAccept(Prompt::NoHash, rel, sha, {}, text);
        FileRec r = m_files.value(rel);
        r.sha256 = sha;
        r.state = yes ? QStringLiteral("accepted") : QStringLiteral("declined");
        m_files.insert(rel, r);
        save(QStringLiteral("unfinished"));
        return yes;
    }

    // ---- building the folder --------------------------------------------------

    Value fcpy(const Expr &c, const std::vector<Value> &a)
    {
        const QString from = pathArg(a.at(0), c.pos, "fcpy", PathUse::Read, c.flag);
        const QString to = pathArg(a.at(1), c.pos, "fcpy", PathUse::Write, c.flag);
        if (isFolder(from))
            return folderPair(c.pos, "fcpy", from, to, false, c.flag);
        needFilePair(c.pos, "fcpy", from, to);
        if (from == to)
            return Value::of(true);
        const QStringList before = trackFiles(from);
        copyFile(c.pos, from, to);
        carryTrackFiles(c.pos, "fcpy", from, to, before, false);
        return Value::of(true);
    }

    Value fmov(const Expr &c, const std::vector<Value> &a)
    {
        const QString from = pathArg(a.at(0), c.pos, "fmov", PathUse::Write, c.flag);
        const QString to = pathArg(a.at(1), c.pos, "fmov", PathUse::Write, c.flag);
        if (isFolder(from))
            return folderPair(c.pos, "fmov", from, to, true, c.flag);
        needFilePair(c.pos, "fmov", from, to);
        if (from == to)
            return Value::of(true);
        const QStringList before = trackFiles(from);
        moveFile(c.pos, from, to);
        carryTrackFiles(c.pos, "fmov", from, to, before, true);
        return Value::of(true);
    }

    void copyFile(Pos pos, const QString &from, const QString &to)
    {
        makeParent(pos, to);
        struct stat st {};
        if (lstat(enc(abs(from)).constData(), &st) != 0)
            fatal(pos, QStringLiteral("cannot read %1: %2").arg(from, dec(strerror(errno))));
        QString why;
        if (!copyInto(abs(from), abs(to), (st.st_mode & 0777) | 0600, &why))
            fatal(pos, why);
        moveRecord(from, to, false);
        say(QStringLiteral("Copied %1 to %2").arg(from, to));
    }

    void moveFile(Pos pos, const QString &from, const QString &to)
    {
        makeParent(pos, to);
        if (::rename(enc(abs(from)).constData(), enc(abs(to)).constData()) != 0)
            fatal(pos, QStringLiteral("cannot move %1 to %2: %3").arg(from, to, dec(strerror(errno))));
        moveRecord(from, to, true);
        say(QStringLiteral("Moved %1 to %2").arg(from, to));
    }

    // The files a .cue or .mds keeps its tracks in, as it names them; empty
    // for any other file, or one that cannot be read.
    QStringList trackFiles(const QString &rel)
    {
        const QString kind = QFileInfo(rel).suffix().toLower();
        if (kind != QLatin1String("cue") && kind != QLatin1String("mds"))
            return {};
        QString why;
        const auto names = discFileNames(abs(rel), &why);
        return names ? *names : QStringList();
    }

    // The track files that are beside `from` go beside `to`, under the names
    // `to` looks for: a .cue's own names, and for an .mds that says "*.mdf"
    // its new name. Those that are not there are left out.
    void carryTrackFiles(Pos pos, const char *fn, const QString &from, const QString &to, const QStringList &before,
                         bool move)
    {
        if (before.isEmpty())
            return;
        const QStringList after = trackFiles(to);
        if (after.size() != before.size())
            return;
        const auto dirOf = [](const QString &rel) {
            return rel.contains(QLatin1Char('/')) ? rel.section(QLatin1Char('/'), 0, -2) : QString();
        };
        const auto join = [](const QString &dir, const QString &name) {
            return dir.isEmpty() ? name : dir + QLatin1Char('/') + name;
        };
        const QString fromDir = dirOf(from), toDir = dirOf(to);
        for (int i = 0; i < before.size(); ++i) {
            const QString found = ciMatch(pos, fromDir, before.at(i));
            if (found.isEmpty())
                continue;
            QString why;
            const auto srcRel = checkPath(join(fromDir, found).toUtf8(), move ? PathUse::Write : PathUse::Read, &why);
            if (!srcRel)
                fatal(pos, why);
            const QString src = onDisk(pos, *srcRel, move ? PathUse::Write : PathUse::Read);
            if (!isRegular(src))
                continue;
            const QString name = after.at(i).compare(before.at(i), Qt::CaseInsensitive) == 0 ? found : after.at(i);
            const auto dstRel = checkPath(join(toDir, name).toUtf8(), PathUse::Write, &why);
            if (!dstRel)
                fatal(pos, why);
            const QString dst = onDisk(pos, *dstRel, PathUse::Write);
            if (dst == src)
                continue;
            if (dst.isEmpty() || QFileInfo(abs(dst)).isDir())
                fatal(pos, QStringLiteral("%1(): '%2' is a folder").arg(QLatin1String(fn), dst));
            if (move)
                moveFile(pos, src, dst);
            else
                copyFile(pos, src, dst);
        }
    }

    bool isFolder(const QString &rel) const
    {
        struct stat st;
        return lstat(enc(abs(rel)).constData(), &st) == 0 && S_ISDIR(st.st_mode);
    }

    // fcpy/fmov of a folder: everything in `from` goes into `to`, which is
    // made if it is not there and merged into if it is. A file of the same
    // name is replaced; a file where a folder goes, or the other way round,
    // stops the run. Links go as links. fmov removes `from` at the end.
    Value folderPair(Pos pos, const char *fn, const QString &from, const QString &to, bool move, bool ci)
    {
        const QString f = QLatin1String(fn);
        if (from.isEmpty())
            fatal(pos, QStringLiteral("%1(): that is the working folder").arg(f));
        if (from == to)
            return Value::of(true);
        if (isInside(abs(to), abs(from)))
            fatal(pos, QStringLiteral("%1(): '%2' is inside '%3'").arg(f, to, from));
        struct stat st;
        if (!to.isEmpty() && lstat(enc(abs(to)).constData(), &st) == 0 && !S_ISDIR(st.st_mode))
            fatal(pos, QStringLiteral("%1(): '%2' is a file; a folder cannot go there").arg(f, to));
        int files = 0;
        mergeFolder(pos, f, from, to, move, ci, &files);
        if (move && ::rmdir(enc(abs(from)).constData()) != 0)
            fatal(pos, QStringLiteral("cannot remove %1 after moving it: %2").arg(from, dec(strerror(errno))));
        save(QStringLiteral("unfinished"));
        say(QStringLiteral("%1 %2 to %3 (%4 files)")
                .arg(move ? QStringLiteral("Moved") : QStringLiteral("Copied"), from, to.isEmpty() ? QStringLiteral(".") : to)
                .arg(files));
        return Value::of(true);
    }

    void mergeFolder(Pos pos, const QString &fn, const QString &from, const QString &to, bool move, bool ci, int *files)
    {
        const auto join = [](const QString &dir, const QString &name) {
            return dir.isEmpty() ? name : dir + QLatin1Char('/') + name;
        };
        if (!to.isEmpty()) {
            QString err;
            if (!mkpath(abs(to), &err))
                fatal(pos, err);
        }
        QStringList names;
        DIR *d = opendir(enc(abs(from)).constData());
        if (!d)
            fatal(pos, QStringLiteral("cannot read %1: %2").arg(from, dec(strerror(errno))));
        errno = 0;
        while (const dirent *e = readdir(d)) {
            const QString n = dec(e->d_name);
            if (n != QLatin1String(".") && n != QLatin1String(".."))
                names << n;
            errno = 0;
        }
        const int readError = errno;
        closedir(d);
        if (readError)
            fatal(pos, QStringLiteral("cannot read %1: %2").arg(from, dec(strerror(readError))));
        names.sort();
        for (const QString &name : std::as_const(names)) {
            const QString src = join(from, name);
            const QString found = ci ? ciMatch(pos, to, name) : QString();
            QString why;
            const auto checked = checkPath(join(to, found.isEmpty() ? name : found).toUtf8(), PathUse::Write, &why);
            if (!checked)
                fatal(pos, QStringLiteral("%1(): %2").arg(fn, why));
            const QString dst = onDisk(pos, *checked, PathUse::Write);
            struct stat s, t;
            if (lstat(enc(abs(src)).constData(), &s) != 0)
                fatal(pos, QStringLiteral("cannot read %1: %2").arg(src, dec(strerror(errno))));
            // dst has been through onDisk: a link there is followed, so
            // stat() says what is really there.
            const bool there = stat(enc(abs(dst)).constData(), &t) == 0;
            const bool dstIsDir = there && S_ISDIR(t.st_mode);
            if (dst == src || isInside(abs(dst), abs(src)))
                fatal(pos, QStringLiteral("%1(): '%2' would go into itself").arg(fn, src));
            if (S_ISDIR(s.st_mode)) {
                if (there && !dstIsDir)
                    fatal(pos, QStringLiteral("%1(): '%2' is a file; the folder '%3' cannot go there").arg(fn, dst, src));
                mergeFolder(pos, fn, src, dst, move, ci, files);
                if (move && ::rmdir(enc(abs(src)).constData()) != 0)
                    fatal(pos, QStringLiteral("cannot remove %1 after moving it: %2").arg(src, dec(strerror(errno))));
            } else if (S_ISREG(s.st_mode) || S_ISLNK(s.st_mode)) {
                if (dstIsDir)
                    fatal(pos, QStringLiteral("%1(): '%2' is a folder; the file '%3' cannot go there").arg(fn, dst, src));
                if (S_ISLNK(s.st_mode))
                    placeLink(pos, fn, src, dst, move);
                else if (move) {
                    if (::rename(enc(abs(src)).constData(), enc(abs(dst)).constData()) != 0)
                        fatal(pos, QStringLiteral("cannot move %1 to %2: %3").arg(src, dst, dec(strerror(errno))));
                } else if (!copyInto(abs(src), abs(dst), (s.st_mode & 0777) | 0600, &why)) {
                    fatal(pos, why);
                }
                keepRecord(src, dst, move);
                ++*files;
            } else {
                fatal(pos, QStringLiteral("%1(): '%2' is not a file, folder or link").arg(fn, src));
            }
        }
    }

    // A link goes as it is, with the same target, as long as that target
    // still leads inside the working folder from where the link now is.
    void placeLink(Pos pos, const QString &fn, const QString &src, const QString &dst, bool move)
    {
        char buf[PATH_MAX];
        const ssize_t n = readlink(enc(abs(src)).constData(), buf, sizeof(buf) - 1);
        if (n < 0)
            fatal(pos, QStringLiteral("cannot read the link %1: %2").arg(src, dec(strerror(errno))));
        buf[n] = 0;
        const QByteArray tmp = enc(newTemp("link"));
        ::unlink(tmp.constData());
        if (::symlink(buf, tmp.constData()) != 0)
            fatal(pos, QStringLiteral("cannot make the link %1: %2").arg(dst, dec(strerror(errno))));
        if (::rename(tmp.constData(), enc(abs(dst)).constData()) != 0) {
            ::unlink(tmp.constData());
            fatal(pos, QStringLiteral("cannot make the link %1: %2").arg(dst, dec(strerror(errno))));
        }
        QString why;
        bool ok = resolvesInside(m_root, dst);
        if (ok) {
            // Inside, but not into the run's own state.
            char real[PATH_MAX];
            if (realpath(enc(abs(dst)).constData(), real)) {
                const QString rel = relativeTo(dec(real), m_root);
                ok = rel == QLatin1String(".") || checkPath(rel.toUtf8(), PathUse::Read, &why).has_value();
            }
        }
        if (!ok) {
            ::unlink(enc(abs(dst)).constData());
            fatal(pos, QStringLiteral("%1(): the link '%2' would lead outside the working folder from '%3'").arg(fn, src, dst));
        }
        if (move && ::unlink(enc(abs(src)).constData()) != 0)
            fatal(pos, QStringLiteral("cannot remove %1: %2").arg(src, dec(strerror(errno))));
    }

    // moveRecord() without the save: a folder saves once, at the end.
    void keepRecord(const QString &from, const QString &to, bool remove)
    {
        const auto it = m_files.constFind(from);
        if (it == m_files.cend()) {
            m_files.remove(to);
        } else {
            m_files.insert(to, *it);
            if (remove)
                m_files.remove(from);
        }
    }

    void needFilePair(Pos pos, const char *fn, const QString &from, const QString &to)
    {
        if (from.isEmpty() || !isRegular(from))
            fatal(pos, QStringLiteral("%1(): '%2' is not a file").arg(QLatin1String(fn), from));
        if (to.isEmpty() || QFileInfo(abs(to)).isDir())
            fatal(pos, QStringLiteral("%1(): '%2' is a folder; name the file").arg(QLatin1String(fn), to));
    }

    // A file's state stays with it wherever it goes.
    void moveRecord(const QString &from, const QString &to, bool remove)
    {
        keepRecord(from, to, remove);
        save(QStringLiteral("unfinished"));
    }

    Value fput(const Expr &c, const std::vector<Value> &a)
    {
        const QByteArray text = stringArg(a.at(0), c.pos, "fput");
        const QString to = pathArg(a.at(1), c.pos, "fput", PathUse::Write, c.flag);
        if (to.isEmpty() || QFileInfo(abs(to)).isDir())
            fatal(c.pos, QStringLiteral("fput(): '%1' is a folder; name the file").arg(to));
        makeParent(c.pos, to);
        QString err;
        if (!atomicWrite(abs(to), text, &err))
            fatal(c.pos, err);
        m_files.remove(to);
        save(QStringLiteral("unfinished"));
        say(QStringLiteral("Wrote %1").arg(to));
        return Value::of(true);
    }

    // Whether anything is at the path: a file, a folder or a link. It says
    // nothing; the path is checked as any other.
    Value fexs(const Expr &c, const std::vector<Value> &a)
    {
        const QString rel = pathArg(a.at(0), c.pos, "fexs", PathUse::Read, c.flag);
        struct stat st;
        return Value::of(rel.isEmpty() || lstat(enc(abs(rel)).constData(), &st) == 0);
    }

    Value frem(const Expr &c, const std::vector<Value> &a)
    {
        QString why;
        const auto p = checkPath(stringArg(a.at(0), c.pos, "frem"), PathUse::Write, &why);
        if (!p)
            fatal(c.pos, why);
        if (p->isEmpty())
            fatal(c.pos, QStringLiteral("frem(): that is the working folder"));
        // A link goes itself, so only the way to it is followed.
        const QString name = p->section(QLatin1Char('/'), -1);
        const QString dir = p->contains(QLatin1Char('/'))
                                ? resolve(c.pos, p->section(QLatin1Char('/'), 0, -2), PathUse::Write, c.flag)
                                : QString();
        const QString found = c.flag ? ciMatch(c.pos, dir, name) : QString();
        const QString rel = (dir.isEmpty() ? QString() : dir + QLatin1Char('/')) + (found.isEmpty() ? name : found);
        if (!checkPath(rel.toUtf8(), PathUse::Write, &why))
            fatal(c.pos, why);
        struct stat st;
        if (lstat(enc(abs(rel)).constData(), &st) != 0)
            return soft(c.pos, QStringLiteral("frem(): '%1' is not there").arg(rel));
        if (S_ISDIR(st.st_mode))
            fatal(c.pos, QStringLiteral("frem(): '%1' is a folder").arg(rel));
        if (::unlink(enc(abs(rel)).constData()) != 0)
            fatal(c.pos, QStringLiteral("cannot remove %1: %2").arg(rel, dec(strerror(errno))));
        // What was taken at the person's own risk stays in the report.
        if (m_files.value(rel).state != QLatin1String("accepted"))
            m_files.remove(rel);
        save(QStringLiteral("unfinished"));
        say(QStringLiteral("Removed %1").arg(rel));
        return Value::of(true);
    }

    Value frdr(const Expr &c, const std::vector<Value> &a)
    {
        QString why;
        const auto p = checkPath(stringArg(a.at(0), c.pos, "frdr"), PathUse::Write, &why);
        if (!p)
            fatal(c.pos, why);
        if (p->isEmpty())
            fatal(c.pos, QStringLiteral("frdr(): that is the working folder"));
        // As with frem, only the way to it is followed: a link is not a folder.
        const QString name = p->section(QLatin1Char('/'), -1);
        const QString dir = p->contains(QLatin1Char('/'))
                                ? resolve(c.pos, p->section(QLatin1Char('/'), 0, -2), PathUse::Write, c.flag)
                                : QString();
        const QString found = c.flag ? ciMatch(c.pos, dir, name) : QString();
        const QString rel = (dir.isEmpty() ? QString() : dir + QLatin1Char('/')) + (found.isEmpty() ? name : found);
        if (!checkPath(rel.toUtf8(), PathUse::Write, &why))
            fatal(c.pos, why);
        struct stat st;
        if (lstat(enc(abs(rel)).constData(), &st) != 0)
            return soft(c.pos, QStringLiteral("frdr(): '%1' is not there").arg(rel));
        if (!S_ISDIR(st.st_mode))
            fatal(c.pos, QStringLiteral("frdr(): '%1' is not a folder").arg(rel));
        if (!removeTree(abs(rel), m_root, &why))
            fatal(c.pos, QStringLiteral("cannot remove %1: %2").arg(rel, why));
        for (const QString &f : trackedUnder(rel))
            if (m_files.value(f).state != QLatin1String("accepted"))
                m_files.remove(f);
        save(QStringLiteral("unfinished"));
        say(QStringLiteral("Removed %1").arg(rel));
        return Value::of(true);
    }

    // Which library games take this library, and how, for the prompt.
    static QStringList libImpact(const LibStage &st)
    {
        QStringList out;
        Library lib;
        QString err;
        if (!lib.load(&err))
            return out;
        QString e;
        const auto newest = findLib(st.name, QString(), &e);
        const bool becomesNewest = !newest || compareLibVersions(st.version, newest->version) >= 0;
        for (const Game &g : lib.loadGames())
            for (const Version &v : g.versions())
                for (const Layer &l : v.layers) {
                    if (l.lib != st.name)
                        continue;
                    if (l.libVersion == st.version)
                        out << QStringLiteral("  %1:%2 takes %3 %4").arg(g.id(), v.id, st.name, st.version);
                    else if (l.libVersion.isEmpty() && becomesNewest)
                        out << QStringLiteral("  %1:%2 takes the newest %3, which this becomes").arg(g.id(), v.id, st.name);
                    break;
                }
        return out;
    }

    Value flib(const Expr &c, const std::vector<Value> &a)
    {
        const QString rel = pathArg(a.at(0), c.pos, "flib", PathUse::Read, c.flag);
        const QByteArray name = stringArg(a.at(1), c.pos, "flib");
        struct stat st;
        if (rel.isEmpty() || lstat(enc(abs(rel)).constData(), &st) != 0 || !S_ISDIR(st.st_mode))
            fatal(c.pos, QStringLiteral("flib(): '%1' is not a folder").arg(rel));
        for (const QString &f : trackedUnder(rel))
            if (m_files.value(f).state == QLatin1String("declined"))
                fatal(c.pos, QStringLiteral("'%1' was declined, so a library cannot take it").arg(f));
        QString err;
        say(QStringLiteral("Reading library %1 from %2").arg(QString::fromUtf8(name), rel));
        const auto stage = stageLib(abs(rel), QString::fromUtf8(name), &err);
        if (!stage)
            fatal(c.pos, QStringLiteral("flib(): %1").arg(err));
        const QString label = QStringLiteral("%1 %2").arg(stage->name, stage->version);

        // Already there, the same: nothing to ask.
        QString replaces;
        if (const auto there = findLib(stage->name, stage->version, &err)) {
            const auto key = installedLibKey(*there, &err);
            if (key && *key == stage->key) {
                say(QStringLiteral("Library %1 is already installed").arg(label));
                return Value::of(true);
            }
            if (there->builtin)
                return soft(c.pos, QStringLiteral("library %1 comes with trebucket and differs from this one; "
                                                  "it would never be used").arg(label));
            replaces = QStringLiteral("It REPLACES the installed %1, whose files differ.").arg(label);
        }

        QStringList text{QStringLiteral("This installs a shared library, which games can take as a layer:"),
                         libStageText(*stage)};
        if (!replaces.isEmpty())
            text << replaces;
        const QStringList impact = libImpact(*stage);
        if (!impact.isEmpty())
            text << QStringLiteral("Games that will use it:") << impact;
        text << QStringLiteral("Install it (Y/N)?");
        Prompt p;
        p.kind = Prompt::Library;
        p.text = text.join(QLatin1Char('\n'));
        p.received = stage->key;
        if (m_o.accept.contains(stage->key)) {
            say(QStringLiteral("Accepted ahead of time: library %1").arg(label));
        } else {
            const Answer ans = m_host.ask(p);
            if (ans == Answer::Nobody) {
                m_r.needKind = QStringLiteral("library");
                m_r.needText = p.text;
                m_r.needHash = stage->key;
                halt(Outcome::NeedsAnswer, QStringLiteral("library %1 needs approval").arg(label));
            }
            if (ans == Answer::No)
                return soft(c.pos, QStringLiteral("library %1 was not installed").arg(label));
        }
        const QJsonObject provenance{{QStringLiteral("projectile"), QString::fromUtf8(m_p.script.name)},
                                     {QStringLiteral("projectileVersion"), QString::fromUtf8(m_p.script.version)},
                                     {QStringLiteral("sha256"), m_p.sha256},
                                     {QStringLiteral("file"), QFileInfo(m_p.path).fileName()},
                                     {QStringLiteral("from"), rel},
                                     {QStringLiteral("installed"), nowIso()},
                                     {QStringLiteral("key"), stage->key},
                                     {QStringLiteral("contentHash"), stage->contentHash}};
        if (!installLib(*stage, provenance, &err))
            fatal(c.pos, err);
        say(QStringLiteral("Installed library %1").arg(label));
        return Value::of(true);
    }

    static bool isPe(const QString &path)
    {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) && f.read(2) == "MZ";
    }

    Value unpack(const Expr &c, const std::vector<Value> &a)
    {
        const QString file = pathArg(a.at(0), c.pos, "unpack", PathUse::Read, c.flag);
        const QString dir = pathArg(a.at(1), c.pos, "unpack", PathUse::Write, c.flag);
        if (file.isEmpty() || !isRegular(file))
            fatal(c.pos, QStringLiteral("unpack(): '%1' is not a file").arg(file));
        mustBeUsable(c.pos, file);
        if (!dir.isEmpty() && QFileInfo(abs(dir)).exists() && !QFileInfo(abs(dir)).isDir())
            fatal(c.pos, QStringLiteral("unpack(): '%1' is a file").arg(dir));
        QString err;
        if (!mkpath(abs(dir), &err))
            fatal(c.pos, err);

        ExtractOptions o;
        o.overlay = true;
        if (a.size() > 2)
            o.map.include = QString::fromUtf8(stringArg(a.at(2), c.pos, "unpack")).split(QLatin1Char(' '), Qt::SkipEmptyParts);
        for (const QString &g : std::as_const(o.map.include))
            if (const QString why = globError(g); !why.isEmpty())
                fatal(c.pos, why);
        // An archive in the root must not write what a script may not.
        if (dir.isEmpty())
            o.map.exclude = QStringList{QLatin1String(kGameFile), QLatin1String(kStateDir) + QStringLiteral("/**")};
        o.progress = [&](qint64 done, qint64 total) { m_host.progress(file, done, total); };
        o.placed = [&](const QString &, const QString &rel) {
            m_files.remove(dir.isEmpty() ? rel : dir + QLatin1Char('/') + rel);
        };

        // A .cue or .mds is a few lines; the disc is the file beside it.
        if (isDiscImageName(file))
            if (const auto l = discLayout(abs(file), nullptr)) {
                const QString data = relativeTo(l->data, m_root);
                if (data != file && m_files.contains(data))
                    mustBeUsable(c.pos, data);
            }

        // An InstallShield set (data1.hdr, data1.cab, data2.cab...) is read
        // whole, so every file of it needs the same trust.
        const bool isCab = isIsCab(abs(file));
        if (isCab)
            for (const QString &v : isCabSet(abs(file)))
                mustBeUsable(c.pos, relativeTo(v, m_root));

        const bool isBuka = !isCab && isBukaDat(abs(file));

        QList<ArchiveEntryInfo> list;
        QString listError;
        const bool readable = !isCab && !isBuka && listArchive(abs(file), QStringLiteral("CP437"), &list, &listError) && !list.isEmpty();
        say(QStringLiteral("Unpacking %1 into %2").arg(file, dir.isEmpty() ? QStringLiteral("the working folder") : dir));
        ExtractResult r;
        if (isCab) {
            r = unpackVia(c.pos, file, dir, o, extractIsCab);
        } else if (isBuka) {
            r = unpackVia(c.pos, file, dir, o, extractBukaDat);
        } else if (readable) {
            r = extractArchive(abs(file), abs(dir), o, nullptr);
        } else if (isPe(abs(file))) {
            r = unpackInno(c.pos, file, dir, o);
        } else {
            fatal(c.pos, QStringLiteral("cannot unpack %1: %2").arg(file, listError.isEmpty() ? QStringLiteral("no files in it") : listError));
        }
        if (!r.ok)
            fatal(c.pos, QStringLiteral("cannot unpack %1: %2").arg(file, r.error));
        for (const QString &w : std::as_const(r.warnings))
            say(QStringLiteral("%1: %2").arg(file, w));
        save(QStringLiteral("unfinished"));
        say(QStringLiteral("Unpacked %1 files").arg(r.files));
        return Value::of(true);
    }

    // A .cue made small: its data track rebuilt with only the files kept,
    // the audio tracks as they were, into a new .cue and .bin.
    Value stripDataTrack(const Expr &c, const std::vector<Value> &a)
    {
        const char *fn = "strip_data_track";
        const QString from = pathArg(a.at(0), c.pos, fn, PathUse::Read, c.flag);
        const QString to = pathArg(a.at(1), c.pos, fn, PathUse::Write, c.flag);
        if (from.isEmpty() || !isRegular(from))
            fatal(c.pos, QStringLiteral("strip_data_track(): '%1' is not a file").arg(from));
        if (QFileInfo(from).suffix().toLower() != QLatin1String("cue") || QFileInfo(to).suffix().toLower() != QLatin1String("cue"))
            fatal(c.pos, QStringLiteral("strip_data_track() takes a .cue and writes one"));
        if (to.isEmpty() || QFileInfo(abs(to)).isDir())
            fatal(c.pos, QStringLiteral("strip_data_track(): '%1' is a folder; name the .cue").arg(to));
        QStringList keep, stub;
        if (a.size() > 2)
            keep = QString::fromUtf8(stringArg(a.at(2), c.pos, fn)).split(QLatin1Char(' '), Qt::SkipEmptyParts);
        if (a.size() > 3)
            stub = QString::fromUtf8(stringArg(a.at(3), c.pos, fn)).split(QLatin1Char(' '), Qt::SkipEmptyParts);
        for (const QString &g : keep + stub)
            if (const QString why = globError(g); !why.isEmpty())
                fatal(c.pos, why);

        // The .cue and every file it names need the trust unpack() needs.
        QString why;
        const auto toc = discToc(abs(from), &why);
        if (!toc)
            fatal(c.pos, QStringLiteral("cannot read %1: %2").arg(from, why));
        mustBeUsable(c.pos, from, keep.isEmpty());
        QStringList sources{from};
        for (const DiscTrack &t : toc->tracks) {
            const QString rel = relativeTo(t.file, m_root);
            if (sources.contains(rel))
                continue;
            sources << rel;
            if (m_files.contains(rel))
                mustBeUsable(c.pos, rel, keep.isEmpty());
        }

        const QString dir = to.contains(QLatin1Char('/')) ? to.section(QLatin1Char('/'), 0, -2) : QString();
        const QString binName = QFileInfo(to).completeBaseName() + QStringLiteral(".bin");
        const auto binRel = checkPath((dir.isEmpty() ? binName : dir + QLatin1Char('/') + binName).toUtf8(), PathUse::Write, &why);
        if (!binRel)
            fatal(c.pos, why);
        const QString bin = onDisk(c.pos, *binRel, PathUse::Write);
        if (bin.isEmpty() || QFileInfo(abs(bin)).isDir())
            fatal(c.pos, QStringLiteral("strip_data_track(): '%1' is a folder").arg(bin));
        for (const QString &s : std::as_const(sources))
            if (s == to || s == bin)
                fatal(c.pos, QStringLiteral("strip_data_track() would write over %1, which it reads; name another .cue").arg(s));

        say(QStringLiteral("Rebuilding %1 into %2").arg(from, to));
        const QString tmpCue = newTemp("strip-cue"), tmpBin = newTemp("strip-bin");
        const auto r = tb::stripDataTrack(abs(from), tmpCue, tmpBin, QFileInfo(bin).fileName(), keep, stub,
                                          [&](qint64 done, qint64 total) { m_host.progress(from, done, total); }, &why);
        if (!r) {
            QFile::remove(tmpCue);
            QFile::remove(tmpBin);
            fatal(c.pos, QStringLiteral("cannot rebuild %1: %2").arg(from, why));
        }
        makeParent(c.pos, to);
        if (::rename(enc(tmpBin).constData(), enc(abs(bin)).constData()) != 0
            || ::rename(enc(tmpCue).constData(), enc(abs(to)).constData()) != 0) {
            const QString err = dec(strerror(errno));
            QFile::remove(tmpCue);
            QFile::remove(tmpBin);
            fatal(c.pos, QStringLiteral("cannot write %1: %2").arg(to, err));
        }
        m_files.remove(to);
        m_files.remove(bin);
        save(QStringLiteral("unfinished"));
        for (const QString &n : std::as_const(r->notes))
            say(QStringLiteral("%1: %2").arg(from, n));
        if (!r->stubbed.isEmpty())
            say(QStringLiteral("Empty stand-ins for: %1").arg(r->stubbed.join(QStringLiteral(", "))));
        say(QStringLiteral("Kept %1 file(s) and %2 audio track(s): %3 MiB down to %4 MiB")
                .arg(r->kept.size())
                .arg(r->audioTracks)
                .arg(QString::number(double(r->before) / (1 << 20), 'f', 1), QString::number(double(r->after) / (1 << 20), 'f', 1)));
        for (const QString &p : std::as_const(r->unmatched))
            soft(c.pos, QStringLiteral("strip_data_track(): '%1' matches no file on %2").arg(p, from));
        return Value::of(r->unmatched.isEmpty());
    }

    // fpch(target, patch[, to]): a .bps patches one file, in place or into
    // `to`; a unified/git patch or an RTPatch patches the folder `target`
    // in place. Files that are not the ones the patch was made against give
    // false and leave everything as it was; a broken patch is fatal.
    Value fpch(const Expr &c, const std::vector<Value> &a)
    {
        const char *fn = "fpch";
        const bool elsewhere = a.size() > 2;
        const QString target = pathArg(a.at(0), c.pos, fn, elsewhere ? PathUse::Read : PathUse::Write, c.flag);
        const QString patch = pathArg(a.at(1), c.pos, fn, PathUse::Read, c.flag);
        if (patch.isEmpty() || !isRegular(patch))
            fatal(c.pos, QStringLiteral("fpch(): the patch '%1' is not a file").arg(patch));
        const QString lower = patch.toLower();
        const bool bps = isBpsPath(patch);
        const bool rtp = isRtpPath(patch);
        if (!bps && !rtp && !lower.endsWith(QLatin1String(".patch")) && !lower.endsWith(QLatin1String(".diff")))
            fatal(c.pos, QStringLiteral("fpch() takes a .bps, .patch, .diff, .rtp or .exe patch, not %1").arg(patch));
        if (elsewhere && !bps)
            fatal(c.pos, QStringLiteral("fpch(): only a .bps patch writes elsewhere; %1 patches a folder in place").arg(patch));
        mustBeUsable(c.pos, patch);
        return bps ? fpchFile(c, target, patch, elsewhere ? pathArg(a.at(2), c.pos, fn, PathUse::Write, c.flag) : target)
                   : fpchFolder(c, target, patch, rtp);
    }

    Value fpchFile(const Expr &c, const QString &target, const QString &patch, const QString &to)
    {
        if (target.isEmpty() || !isRegular(target))
            fatal(c.pos, QStringLiteral("fpch(): '%1' is not a file; a .bps patch changes one file").arg(target));
        if (to.isEmpty() || QFileInfo(abs(to)).isDir())
            fatal(c.pos, QStringLiteral("fpch(): '%1' is a folder; name the file").arg(to));
        if (to == patch)
            fatal(c.pos, QStringLiteral("fpch() would write over the patch %1").arg(patch));
        mustBeUsable(c.pos, target);
        const QByteArray pb = readWhole(c.pos, patch);
        QString why;
        const auto info = bpsInfo(pb, &why);
        if (!info)
            fatal(c.pos, QStringLiteral("fpch(): %1 is not a usable .bps patch: %2").arg(patch, why));
        const QByteArray src = readWhole(c.pos, target);
        const quint32 crc = crc32(src);
        if (src.size() != info->sourceSize || crc != info->sourceCrc)
            return soft(c.pos, QStringLiteral("fpch(): %1 is not the file %2 was made from (that one has %3 bytes and "
                                              "CRC32 %4; this one %5 and %6), so nothing was written")
                                   .arg(target, patch)
                                   .arg(info->sourceSize)
                                   .arg(hex32(info->sourceCrc))
                                   .arg(src.size())
                                   .arg(hex32(crc)));
        const auto out = bpsApply(pb, src, &why);
        if (!out)
            fatal(c.pos, QStringLiteral("fpch(): %1 is damaged: %2").arg(patch, why));
        say(to == target ? QStringLiteral("Patching %1 with %2").arg(target, patch)
                         : QStringLiteral("Patching %1 with %2 into %3").arg(target, patch, to));
        const auto perms = QFile::permissions(abs(target));
        const QString tmp = newTemp("fpch");
        QFile f(tmp);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate) || f.write(*out) != out->size() || !f.flush()) {
            const QString err = f.errorString();
            f.close();
            QFile::remove(tmp);
            fatal(c.pos, QStringLiteral("cannot write %1: %2").arg(to, err));
        }
        f.close();
        QFile::setPermissions(tmp, perms);
        makeParent(c.pos, to);
        if (::rename(enc(tmp).constData(), enc(abs(to)).constData()) != 0) {
            const QString err = dec(strerror(errno));
            QFile::remove(tmp);
            fatal(c.pos, QStringLiteral("cannot write %1: %2").arg(to, err));
        }
        m_files.remove(to);  // made by the script now
        save(QStringLiteral("unfinished"));
        return Value::of(true);
    }

    Value fpchFolder(const Expr &c, const QString &target, const QString &patch, bool rtp)
    {
        const QString dir = abs(target);
        const QFileInfo fi(dir);
        if (fi.isSymLink() || !fi.isDir())
            fatal(c.pos, QStringLiteral("fpch(): '%1' is not a folder; a %2 patch changes a folder")
                             .arg(target, rtp ? QStringLiteral("RTPatch") : QStringLiteral("text")));
        const QString prefix = target.isEmpty() ? QString() : target + QLatin1Char('/');
        for (const QString &rel : m_files.keys())
            if (rel.startsWith(prefix) && rel != patch)
                mustBeUsable(c.pos, rel);
        say(QStringLiteral("Patching %1 with %2").arg(target.isEmpty() ? QStringLiteral(".") : target, patch));
        QStringList changed, notes;
        QString why;
        bool mismatch = false;
        bool ok;
        if (rtp) {
            ok = rtpApplyFile(abs(patch), dir, &changed, &notes, &why, {}, &mismatch);
        } else {
            QString e;
            if (!patchFiles(abs(patch), 1, &e))
                fatal(c.pos, QStringLiteral("fpch(): %1 is not a usable patch: %2").arg(patch, e));
            ok = applyPatch(abs(patch), 1, dir, &changed, &why, &mismatch);
        }
        if (!ok) {
            if (mismatch)
                return soft(c.pos, QStringLiteral("fpch(): %1 does not fit %2 (%3), so nothing was changed")
                                       .arg(patch, target.isEmpty() ? QStringLiteral(".") : target, why));
            fatal(c.pos, QStringLiteral("fpch(): cannot apply %1: %2").arg(patch, why));
        }
        for (const QString &n : std::as_const(notes))
            say(QStringLiteral("%1: %2").arg(patch, n));
        for (const QString &ch : std::as_const(changed))
            m_files.remove(prefix + ch);
        save(QStringLiteral("unfinished"));
        say(QStringLiteral("%1 changed %2 file(s)").arg(patch).arg(changed.size()));
        return Value::of(true);
    }

    QByteArray readWhole(Pos pos, const QString &rel)
    {
        QFile f(abs(rel));
        if (!f.open(QIODevice::ReadOnly))
            fatal(pos, QStringLiteral("cannot read %1: %2").arg(rel, f.errorString()));
        return f.readAll();
    }

    static QString hex32(quint32 v) { return QStringLiteral("%1").arg(v, 8, 16, QLatin1Char('0')); }

    struct ToolSpec {
        QString name;            // the runner's name and the program's
        QString prompt;          // asked when it is nowhere
        QString need;            // what fails without it, a sentence
        QStringList probe;       // arguments that make it say who it is...
        QByteArray answer;       // ...which its output starts with
    };

    // The runner, else PATH, else whatever the person points at, which then
    // becomes the runner.
    QString tool(Pos pos, const ToolSpec &t)
    {
        if (const QString set = runner(t.name); !set.isEmpty()) {
            const QString found = findExecutable(set);
            if (found.isEmpty())
                fatal(pos, QStringLiteral("the %1 runner is %2, which is not a program; "
                                          "fix it with: trebucket config runner %1 PATH").arg(t.name, set));
            return found;
        }
        if (const QString found = findExecutable(t.name); !found.isEmpty())
            return found;
        QString path = m_o.files.value(t.prompt);
        if (path.isEmpty()) {
            const auto a = m_host.askFile(t.prompt);
            if (!a) {
                m_r.needKind = QStringLiteral("runner");
                m_r.needText = t.prompt;
                m_r.needRunner = t.name;
                halt(Outcome::NeedsAnswer, t.need);
            }
            path = *a;
        }
        if (path.isEmpty())
            fatal(pos, t.need);
        path = expandTilde(path);
        if (QDir::isRelativePath(path))
            fatal(pos, QStringLiteral("the %1 runner needs an absolute path, not %2").arg(t.name, path));
        const QString found = findExecutable(QDir::cleanPath(path));
        if (found.isEmpty())
            fatal(pos, QStringLiteral("%1 is not a program").arg(path));
        // The person picked it, so it may run; asking who it is catches a
        // wrong pick before it is saved.
        QProcess p;
        p.setProgram(found);
        p.setArguments(t.probe);
        p.setStandardInputFile(QProcess::nullDevice());
        p.setProcessChannelMode(QProcess::MergedChannels);
        p.start();
        const bool ran = p.waitForStarted() && p.waitForFinished(30000);
        if (!ran) {
            p.kill();
            p.waitForFinished();
        }
        if (!ran || !p.readAll().trimmed().startsWith(t.answer))
            fatal(pos, QStringLiteral("%1 does not answer %2 as %3 does")
                           .arg(found, t.probe.isEmpty() ? QStringLiteral("without arguments") : t.probe.join(QLatin1Char(' ')), t.name));
        setRunner(t.name, found);
        say(QStringLiteral("Saved %1 as the %2 runner").arg(found, t.name));
        return found;
    }

    QString innoextract(Pos pos, const QString &file)
    {
        return tool(pos, {QStringLiteral("innoextract"), innoPrompt(),
                          QStringLiteral("%1 is an installer, and unpacking it needs innoextract").arg(file),
                          {QStringLiteral("--version")}, "innoextract"});
    }

    ExtractResult unpackInno(Pos pos, const QString &file, const QString &dir, const ExtractOptions &o)
    {
        if (!codeExecutionAllowed())
            fatal(pos, codeExecutionRefusal());
        // A large installer comes with its data in name-1.bin, name-2.bin...
        // beside it, which innoextract reads too; they need the same trust.
        const QString base = file.section(QLatin1Char('/'), -1);
        const QString folder = file.contains(QLatin1Char('/')) ? file.section(QLatin1Char('/'), 0, -2) + QLatin1Char('/') : QString();
        const QString stem = folder + QFileInfo(base).completeBaseName() + QLatin1Char('-');
        QStringList slices;
        for (auto it = m_files.cbegin(); it != m_files.cend(); ++it)
            if (it.key().startsWith(stem, Qt::CaseInsensitive) && it.key().endsWith(QLatin1String(".bin"), Qt::CaseInsensitive)
                && !it.key().mid(folder.size()).contains(QLatin1Char('/')))
                slices << it.key();
        for (const QString &s : std::as_const(slices))
            mustBeUsable(pos, s);
        const QString tool = innoextract(pos, file);
        const QString tmp = newTemp("tmp");
        QString err;
        if (!mkpath(tmp, &err))
            fatal(pos, err);
        QProcess p;
        p.setProgram(tool);
        p.setArguments({QStringLiteral("--silent"), QStringLiteral("--exclude-temp"), QStringLiteral("--output-dir"), tmp,
                        abs(file)});
        p.setStandardInputFile(QProcess::nullDevice());
        p.setProcessChannelMode(QProcess::MergedChannels);
        p.start();
        const bool ran = p.waitForStarted() && p.waitForFinished(-1);
        ExtractResult r;
        if (!ran || p.exitStatus() != QProcess::NormalExit || p.exitCode() != 0) {
            r.error = QStringLiteral("innoextract failed: %1")
                          .arg(QString::fromUtf8(p.readAll()).trimmed().left(400));
            if (!ran)
                r.error = QStringLiteral("cannot run innoextract: %1").arg(p.errorString());
        } else {
            // Taken as innoextract leaves it: the game's files at the top, the
            // installer's other folders (commonappdata, __redist...) beside
            // them for the script to frdr.
            r = copyFolder(tmp, abs(dir), o, nullptr);
        }
        removeTree(tmp, m_state);
        return r;
    }

    // Taken out to a scratch folder by `extract` (an InstallShield set, a
    // Buka .dat), then placed as any archive's files (include, overlay, the
    // root's exclusions).
    using Extractor = ExtractResult (*)(const QString &, const QString &, const ArchiveLimits &,
                                        const std::function<void(qint64, qint64)> &);
    ExtractResult unpackVia(Pos pos, const QString &file, const QString &dir, const ExtractOptions &o, Extractor extract)
    {
        const QString tmp = newTemp("tmp");
        QString err;
        if (!mkpath(tmp, &err))
            fatal(pos, err);
        ExtractResult r = extract(abs(file), tmp, o.limits, o.progress);
        if (r.ok)
            r = copyFolder(tmp, abs(dir), o, nullptr);
        removeTree(tmp, m_state);
        return r;
    }

    Value pack(const Expr &c, const std::vector<Value> &a)
    {
        const QString dir = pathArg(a.at(0), c.pos, "pack", PathUse::Write, c.flag);
        const QString archive = pathArg(a.at(1), c.pos, "pack", PathUse::Write, c.flag);
        if (dir.isEmpty())
            fatal(c.pos, QStringLiteral("pack(): the working folder itself cannot be packed"));
        if (!QFileInfo(abs(dir)).isDir())
            fatal(c.pos, QStringLiteral("pack(): '%1' is not a folder").arg(dir));
        if (archive.isEmpty() || isInside(abs(archive), abs(dir)))
            fatal(c.pos, QStringLiteral("pack(): the archive cannot go inside what it packs"));
        if (QFileInfo(abs(archive)).isDir())
            fatal(c.pos, QStringLiteral("pack(): '%1' is a folder").arg(archive));
        const QString lower = archive.toLower();
        if (!lower.endsWith(QLatin1String(".zip")) && !lower.endsWith(QLatin1String(".7z")))
            fatal(c.pos, QStringLiteral("pack() writes .zip and .7z archives"));
        if (QDir(abs(dir)).isEmpty(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden))
            fatal(c.pos, QStringLiteral("pack(): '%1' is empty").arg(dir));
        const QByteArray word = a.size() > 2 ? stringArg(a.at(2), c.pos, "pack") : QByteArray("normal");
        const PackLevel level = word == "store" ? PackLevel::Store
                                : word == "fast" ? PackLevel::Fast
                                : word == "max"  ? PackLevel::Max
                                                 : PackLevel::Normal;
        const QStringList inside = trackedUnder(dir);
        for (const QString &f : inside)
            mustBeUsable(c.pos, f);
        makeParent(c.pos, archive);
        say(QStringLiteral("Packing %1 into %2").arg(dir, archive));
        const ConvertResult r = packFolder({abs(dir), abs(archive), {}, level}, [&](qint64 done, qint64 total) {
            m_host.progress(archive, done, total);
        });
        if (!r.ok)
            fatal(c.pos, QStringLiteral("cannot pack %1: %2").arg(dir, r.error));
        for (const QString &w : r.warnings)
            say(QStringLiteral("%1: %2").arg(dir, w));
        // The folder stays as it was: removing it is frdr's job.
        m_files.remove(archive);
        save(QStringLiteral("unfinished"));
        say(QStringLiteral("Packed %1 files").arg(r.files));
        return Value::of(true);
    }

    QStringList trackedUnder(const QString &dir) const
    {
        QStringList out;
        const QString prefix = dir + QLatin1Char('/');
        for (auto it = m_files.cbegin(); it != m_files.cend(); ++it)
            if (it.key().startsWith(prefix))
                out << it.key();
        return out;
    }

    Value askUser(const Expr &c)
    {
        const QByteArray q = constantOf(m_p.script, c.args.at(0));
        const QString text = cleanText(q);
        const auto given = m_o.answers.constFind(text);
        if (given != m_o.answers.cend()) {
            say(QStringLiteral("%1 %2").arg(text, *given ? QStringLiteral("Y") : QStringLiteral("N")));
            return Value::of(*given);
        }
        Prompt p;
        p.text = text;
        const Answer a = m_host.ask(p);
        if (a == Answer::Nobody) {
            m_r.needKind = QStringLiteral("ask");
            m_r.needText = text;
            halt(Outcome::NeedsAnswer, QStringLiteral("this needs an answer: %1").arg(text));
        }
        return Value::of(a == Answer::Yes);
    }

    // ---- the game entry ---------------------------------------------------------

    void assign(const Stmt &st)
    {
        QJsonValue value;
        if (st.value.kind == Expr::Num) {
            value = jsonNumber(st.value.text);
        } else {
            const Value v = eval(st.value);
            if (v.isBool) {
                value = v.b;
            } else {
                if (const QString why = jsonTextError(v.s); !why.isEmpty())
                    fatal(st.pos, why);
                value = QString::fromUtf8(v.s);
            }
        }
        Issue why;
        const auto target = jsonTarget(st.keys, &why);
        if (!target)
            fatal(why.pos, why.message);
        if (const QString bad = jsonValueError(*target, value); !bad.isEmpty())
            fatal(st.pos, bad);
        JsonNode *n = &m_json;
        for (const JsonKey &k : st.keys) {
            const bool key = k.kind == JsonKey::Key;
            if (n->leaf || (key ? !n->items.empty() : !n->keys.empty()))
                fatal(k.pos, QStringLiteral("%1: this already holds something else").arg(target->label));
            n = key ? &n->keys[QString::fromUtf8(k.text)]
                    : &n->items[k.kind == JsonKey::Index ? qint64(k.index) : kAppended + qint64(n->items.size())];
            if (!n->pos.line)
                n->pos = st.pos;
        }
        if (!n->keys.empty() || !n->items.empty())
            fatal(st.pos, QStringLiteral("%1: this already holds something else").arg(target->label));
        n->leaf = value;
        n->pos = st.pos;
    }

    static QJsonValue assemble(const JsonNode &n)
    {
        if (n.leaf)
            return *n.leaf;
        if (!n.items.empty()) {
            QJsonArray a;
            for (const auto &[k, c] : n.items)
                a.append(assemble(c));
            return a;
        }
        QJsonObject o;
        for (const auto &[k, c] : n.keys)
            o.insert(k, assemble(c));
        return o;
    }

    // A missing field said where the object was started, in the script's own
    // numbers: the array's positions are not what the writer sees.
    void needRequired(const JsonNode &n, const QJsonObject &schema, const QString &label, Pos call)
    {
        if (n.leaf)
            return;
        const QJsonObject s = schemaResolve(schema);
        for (const QJsonValue &r : s.value(QLatin1String("required")).toArray()) {
            const QString key = r.toString();
            if (!n.keys.count(key) && !(&n == &m_json && key == QLatin1String("schema")))
                fatal(&n == &m_json ? call : n.pos, QStringLiteral("%1 has no '%2'").arg(label, key));
        }
        for (const auto &[k, c] : n.keys)
            if (const auto child = schemaChild(s, k))
                needRequired(c, *child, QStringLiteral("%1['%2']").arg(label, k), call);
        for (const auto &[k, c] : n.items)
            if (const auto item = schemaItem(s))
                needRequired(c, *item, k >= kAppended ? label + QStringLiteral("[]") : QStringLiteral("%1[%2]").arg(label).arg(k), call);
    }

    void checkEntry(Pos pos, const QJsonObject &doc)
    {
        const auto fail = [&](const Issues &all) {
            QStringList bad;
            for (const tb::Issue &i : all) {
                if (i.level == tb::Issue::Error)
                    bad << (i.path.isEmpty() ? i.message : QStringLiteral("%1: %2").arg(i.path, i.message));
                else
                    say(QStringLiteral("%1: %2").arg(i.path, i.message));
            }
            if (!bad.isEmpty())
                fatal(pos, bad.join(QLatin1Char('\n')));
        };
        fail(validateSchema(doc));
        ValidateOptions o;
        o.checkPrograms = false;
        fail(validateDocument(doc, m_root, o));
    }

    static void walkStrings(const QJsonValue &v, const std::function<void(const QString &)> &fn)
    {
        if (v.isString()) {
            fn(v.toString());
        } else if (v.isArray()) {
            for (const QJsonValue &x : v.toArray())
                walkStrings(x, fn);
        } else if (v.isObject()) {
            const QJsonObject o = v.toObject();
            for (auto it = o.begin(); it != o.end(); ++it)
                if (it.key() != QLatin1String("id") && it.key() != QLatin1String("label")
                    && it.key() != QLatin1String("title"))
                    walkStrings(it.value(), fn);
        }
    }

    // Whatever is still unvouched for gets its prompt now, since the game may
    // well run it; and nothing a person refused goes into the entry.
    void settleFiles(Pos pos, const QJsonObject &doc)
    {
        const QStringList files = m_files.keys();
        for (const QString &rel : files)
            if (m_files.value(rel).state == QLatin1String("unverified") && isRegular(rel))
                vouch(pos, rel);
        QStringList declined;
        for (auto it = m_files.cbegin(); it != m_files.cend(); ++it)
            if (it->state == QLatin1String("declined"))
                declined << it.key();
        if (declined.isEmpty())
            return;
        const auto named = [&](const QString &written) {
            QString v = written;
            for (const QLatin1String prefix : {QLatin1String("{gamedir}/"), QLatin1String("{root}/")})
                if (v.startsWith(prefix))
                    v = v.mid(prefix.size());
            v = QDir::cleanPath(v);
            if (v.isEmpty() || v == QLatin1String("."))
                return;
            for (const QString &d : std::as_const(declined))
                if (d == v || d.startsWith(v + QLatin1Char('/')))
                    fatal(pos, QStringLiteral("'%1' was declined, so the game cannot use it").arg(d));
        };
        walkStrings(doc.value(QLatin1String("versions")), named);
        walkStrings(doc.value(QLatin1String("links")), named);
    }

    // One line per value, so nothing in the entry can pose as a line of this
    // prompt.
    static QString commandLine(const QJsonArray &argv)
    {
        QStringList out;
        for (const QJsonValue &v : argv) {
            const QString s = cleanText(v.toString().toUtf8());
            out << (s.isEmpty() || s.contains(QLatin1Char(' ')) ? QStringLiteral("\"%1\"").arg(s) : s);
        }
        return out.join(QLatin1Char(' '));
    }

    static QString entryPrompt(const QJsonObject &doc)
    {
        const auto str = [](const QJsonObject &o, const char *k) { return cleanText(o.value(QLatin1String(k)).toString().toUtf8()); };
        QStringList out{QStringLiteral("This adds a game to the library, and what it runs:"),
                        QStringLiteral("  %1 (%2)").arg(str(doc, "title"), str(doc, "id"))};
        // "network" (core/gamenetwork.h): true asks for the network even
        // where games are blocked, so it is said out loud.
        const auto network = [&out](const QJsonObject &o, const char *indent) {
            if (const QJsonValue n = o.value(QLatin1String("network")); n.isBool())
                out << QStringLiteral("%1network: %2").arg(QLatin1String(indent),
                                                           n.toBool() ? QStringLiteral("wanted, even where games are kept off it")
                                                                      : QStringLiteral("none"));
        };
        network(doc, "  ");
        for (const QJsonValue &item : doc.value(QLatin1String("versions")).toArray()) {
            const QJsonObject v = item.toObject();
            QJsonArray argv{v.value(QLatin1String("executable"))};
            for (const QJsonValue &a : v.value(QLatin1String("arguments")).toArray())
                argv.append(a);
            const QString runner = v.contains(QLatin1String("runner")) ? str(v, "runner") : QStringLiteral("native");
            out << QStringLiteral("  %1 (%2): %3").arg(str(v, "id"), runner, commandLine(argv));
            const QString wine = str(v.value(QLatin1String("wine")).toObject(), "binary");
            if (!wine.isEmpty())
                out << QStringLiteral("    wine: %1").arg(wine);
            network(v, "    ");
            for (const QJsonValue &l : v.value(QLatin1String("source")).toObject().value(QLatin1String("layers")).toArray())
                if (const QString lib = str(l.toObject(), "lib"); !lib.isEmpty()) {
                    // As pinLayers() will pin it.
                    QString err;
                    const auto info = findLib(lib, l.toObject().value(QLatin1String("version")).toString(), &err);
                    out << (info ? QStringLiteral("    library: %1 %2").arg(lib, cleanText(info->version.toUtf8()))
                                 : QStringLiteral("    library: %1 (not installed)").arg(lib));
                }
            for (const QJsonValue &c : v.value(QLatin1String("pre")).toArray())
                out << QStringLiteral("    before: %1").arg(commandLine(c.toArray()));
            for (const QJsonValue &c : v.value(QLatin1String("post")).toArray())
                out << QStringLiteral("    after: %1").arg(commandLine(c.toArray()));
            const QJsonObject env = v.value(QLatin1String("env")).toObject();
            for (auto it = env.begin(); it != env.end(); ++it)
                out << QStringLiteral("    env: %1=%2").arg(cleanText(it.key().toUtf8()), cleanText(it.value().toString().toUtf8()));
        }
        out << QStringLiteral("Add it to the library (Y/N)?");
        return out.join(QLatin1Char('\n'));
    }

    void approveEntry(const QJsonObject &doc, const QString &sha)
    {
        if (m_o.accept.contains(sha)) {
            say(QStringLiteral("Accepted ahead of time: the game entry"));
            return;
        }
        Prompt p;
        p.kind = Prompt::Config;
        p.text = entryPrompt(doc);
        p.received = sha;
        const Answer a = m_host.ask(p);
        if (a == Answer::Nobody) {
            m_r.needKind = QStringLiteral("config");
            m_r.needText = p.text;
            m_r.needHash = sha;
            halt(Outcome::NeedsAnswer, QStringLiteral("the game entry needs approval"));
        }
        if (a == Answer::No)
            halt(Outcome::Stopped, QStringLiteral("The game was not added. Applying it again asks once more."));
    }

    // The entry pins what it was built from, so verify can tell later.
    void pinLayers(Pos pos, QJsonObject *doc)
    {
        Game g;
        g.folder = m_root;
        g.doc = *doc;
        QHash<QString, QString> shas, contents;
        QJsonArray versions = doc->value(QLatin1String("versions")).toArray();
        for (const Version &v : g.versions()) {
            const QList<LayerSource> sources = layerSources(g, v);
            int at = -1;
            for (int i = 0; i < versions.size() && at < 0; ++i)
                if (versions[i].toObject().value(QLatin1String("id")).toString() == v.id)
                    at = i;
            if (at < 0 || v.layers.isEmpty())
                continue;
            QJsonObject version = versions[at].toObject();
            QJsonObject source = version.value(QLatin1String("source")).toObject();
            QJsonArray layers = source.value(QLatin1String("layers")).toArray();
            for (int i = 0; i < v.layers.size(); ++i) {
                const LayerSource &s = sources.at(i);
                const QString name = QFileInfo(s.path).fileName();
                const QString key = layerKey(s);
                const QString file = key.section(QChar(2), 0, 0);
                QString err;
                if (s.archive && !shas.contains(file)) {
                    say(QStringLiteral("Hashing %1").arg(name));
                    const QByteArray h = sha256File(s.path, &err, [&](qint64 done, qint64 total) {
                        m_host.progress(QStringLiteral("hashing %1").arg(name), done, total);
                    });
                    if (h.isEmpty())
                        fatal(pos, err);
                    shas.insert(file, QString::fromLatin1(h));
                }
                if (!s.extractor.isEmpty()) {
                    // Its files are known only once the program has run.
                } else if (!contents.contains(key)) {
                    QString content;
                    if (s.archive) {
                        const ExtractResult r = testArchive(s.path, s.encoding, &s.map, &content);
                        if (!r.ok)
                            fatal(pos, QStringLiteral("%1: %2").arg(name, r.error));
                    } else {
                        const auto h = folderContentHash(s.path, s.map, &err);
                        if (!h)
                            fatal(pos, err);
                        content = *h;
                    }
                    contents.insert(key, content);
                }
                QJsonObject layer = v.isLayered() ? layers[i].toObject() : source;
                if (s.archive)
                    layer.insert(QStringLiteral("sha256"), shas.value(file));
                // A library is pinned to the version it was built with.
                if (const Layer &l = v.layers.at(i); l.isLib()) {
                    const auto info = findLib(l.lib, l.libVersion, &err);
                    if (!info)
                        fatal(pos, err);
                    layer.insert(QStringLiteral("version"), info->version);
                }
                if (s.extractor.isEmpty())
                    layer.insert(QStringLiteral("contentHash"), contents.value(key));
                if (v.isLayered())
                    layers[i] = layer;
                else
                    source = layer;
            }
            if (v.isLayered())
                source.insert(QStringLiteral("layers"), layers);
            version.insert(QStringLiteral("source"), source);
            versions[at] = version;
        }
        doc->insert(QStringLiteral("versions"), versions);
    }

    void buildConfig(Pos pos)
    {
        QJsonObject doc = assemble(m_json).toObject();
        doc.insert(QStringLiteral("schema"), kSchemaVersion);
        needRequired(m_json, trebucketSchema(), QStringLiteral("json"), pos);
        checkEntry(pos, doc);
        const QString sha = QStringLiteral("sha256:")
                            + QString::fromLatin1(QCryptographicHash::hash(toJson(doc), QCryptographicHash::Sha256).toHex());
        Library lib;
        QString err;
        if (!lib.load(&err))
            fatal(pos, err);
        const QString wanted = doc.value(QLatin1String("id")).toString();
        const QString id = lib.uniqueId(wanted, m_root);
        if (id != wanted) {
            say(QStringLiteral("The library already has %1; this one is %2").arg(wanted, id));
            doc.insert(QStringLiteral("id"), id);
        }
        settleFiles(pos, doc);
        approveEntry(doc, sha);
        pinLayers(pos, &doc);
        if (!atomicWrite(m_root + QLatin1Char('/') + QLatin1String(kGameFile), toJson(doc), &err))
            fatal(pos, err);
        const QString folder = canonicalFolder(m_root);
        const bool added = Library::modify(
            [&](QStringList &folders) {
                for (const QString &f : std::as_const(folders))
                    if (canonicalFolder(f) == folder)
                        return false;
                folders.append(folder);
                return true;
            },
            &err);
        if (!added && !err.isEmpty())
            fatal(pos, err);
        m_r.gameId = id;
        m_r.gameTitle = cleanText(doc.value(QLatin1String("title")).toString().toUtf8());
        say(QStringLiteral("Added %1 to the library as %2").arg(m_r.gameTitle, id));
    }

    // ---- the language -----------------------------------------------------------

    void exec(const std::vector<Stmt> &body)
    {
        for (const Stmt &st : body) {
            switch (st.kind) {
            case Stmt::Assign:
                m_vars.insert(st.name, eval(st.value));
                break;
            case Stmt::Append: {
                const QByteArray left = m_vars.value(st.name).text();
                m_vars.insert(st.name, Value::of(limited(st.pos, left + eval(st.value).text())));
                break;
            }
            case Stmt::Call:
                eval(st.value);
                break;
            case Stmt::Json:
                assign(st);
                break;
            case Stmt::If: {
                bool taken = false;
                for (const Arm &arm : st.arms) {
                    if (eval(arm.cond).truthy()) {
                        exec(arm.body);
                        taken = true;
                        break;
                    }
                }
                if (!taken)
                    exec(st.otherwise);
                break;
            }
            }
        }
    }

    QByteArray limited(Pos pos, const QByteArray &s)
    {
        if (s.size() > kMaxString)
            fatal(pos, QStringLiteral("string longer than %1 bytes").arg(kMaxString));
        return s;
    }

    Value eval(const Expr &e)
    {
        switch (e.kind) {
        case Expr::Str:
        case Expr::Num:
            return Value::of(e.text);
        case Expr::Bool:
            return Value::of(e.flag);
        case Expr::Var:
            return m_vars.value(e.text);
        case Expr::Not:
            return Value::of(eval(e.args.at(0)).truthy() != e.flag);
        case Expr::Join: {
            QByteArray out;
            for (const Expr &a : e.args)
                out = limited(e.pos, out + eval(a).text());
            return Value::of(out);
        }
        case Expr::Compare: {
            const Value a = eval(e.args.at(0));
            const Value b = eval(e.args.at(1));
            const bool strict = e.text.size() == 3;
            const bool same = strict                 ? a.isBool == b.isBool && a.truthy() == b.truthy() && a.s == b.s
                              : a.isBool || b.isBool ? a.truthy() == b.truthy()
                                                     : a.s == b.s;
            return Value::of(e.text.startsWith('=') ? same : !same);
        }
        case Expr::And:
            for (const Expr &a : e.args)
                if (!eval(a).truthy())
                    return Value::of(false);
            return Value::of(true);
        case Expr::Or:
            for (const Expr &a : e.args)
                if (eval(a).truthy())
                    return Value::of(true);
            return Value::of(false);
        case Expr::Elvis: {
            for (size_t i = 0; i + 1 < e.args.size(); ++i) {
                Value v = eval(e.args.at(i));
                if (v.truthy())
                    return v;
            }
            return eval(e.args.back());
        }
        case Expr::Call:
            return call(e);
        }
        return Value::of(false);
    }

    Value call(const Expr &c)
    {
        const QByteArray &fn = c.text;
        // These take constants and need no evaluation of their arguments.
        if (fn == "fget")
            return fget(c);
        if (fn == "fask")
            return fask(c);
        if (fn == "dask")
            return dask(c);
        if (fn == "fdsc")
            return fdsc(c);
        if (fn == "fflp")
            return fflp(c);
        if (fn == "fint")
            return fint(c);
        if (fn == "fbnd")
            return fbnd(c);
        if (fn == "ask")
            return askUser(c);
        std::vector<Value> a;
        a.reserve(c.args.size());
        for (const Expr &e : c.args)
            a.push_back(eval(e));
        if (fn == "verify")
            return verify(c, a);
        if (fn == "fcpy")
            return fcpy(c, a);
        if (fn == "fmov")
            return fmov(c, a);
        if (fn == "fput")
            return fput(c, a);
        if (fn == "fexs")
            return fexs(c, a);
        if (fn == "frem")
            return frem(c, a);
        if (fn == "frdr")
            return frdr(c, a);
        if (fn == "flib")
            return flib(c, a);
        if (fn == "unpack")
            return unpack(c, a);
        if (fn == "pack")
            return pack(c, a);
        if (fn == "strip_data_track")
            return stripDataTrack(c, a);
        if (fn == "fpch")
            return fpch(c, a);
        if (fn == "build_config") {
            buildConfig(c.pos);
            return Value::of(true);
        }
        if (fn == "echo") {
            scriptSay(stringArg(a.at(0), c.pos, "echo"));
            return Value::of(true);
        }
        if (fn == "stop") {
            const QByteArray t = stringArg(a.at(0), c.pos, "stop");
            scriptSay(t);
            halt(Outcome::Stopped, cleanText(t, true));
        }
        fatal(c.pos, QStringLiteral("unknown function"));
    }
};

} // namespace

QStringList runnerPrompts()
{
    return {innoPrompt(), cdrdaoPrompt()};
}

Report run(const Package &p, const RunOptions &opts, Host &host)
{
    return Runner(p, opts, host).run();
}

} // namespace tb::projectile
