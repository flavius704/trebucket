// SPDX-License-Identifier: EUPL-1.2
// End-to-end tests of the command line: runs the built `trebucket` binary
// with private XDG dirs, so the user's library is never touched.

#include <QCryptographicHash>
#include <QDateTime>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QThread>
#include <QMessageAuthenticationCode>
#include <QProcess>
#include <QScopeGuard>
#include <QSettings>
#include <QSysInfo>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>

#include <unistd.h>
#include <QTimer>

#include <archive.h>
#include <archive_entry.h>
#include <csignal>
#include <atomic>
#include <functional>

namespace {

struct Run {
    int rc = -1;
    QByteArray out;
    QByteArray err;
    QJsonObject obj() const { return QJsonDocument::fromJson(out).object(); }
    QJsonArray arr() const { return QJsonDocument::fromJson(out).array(); }
    QJsonObject errObj() const { return QJsonDocument::fromJson(err).object(); }
};

bool writeFile(const QString &path, const QByteArray &data, bool exec = false)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly))
        return false;
    f.write(data);
    f.close();
    if (exec)
        f.setPermissions(f.permissions() | QFile::ExeOwner | QFile::ExeUser);
    return true;
}

QByteArray readFile(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

// A 7z (LZMA, solid) with regular files: {name, content, mode}.
struct Entry7z {
    const char *name;
    QByteArray data;
    int mode = 0644;
};
bool write7z(const QString &path, const QList<Entry7z> &entries)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    struct archive *a = archive_write_new();
    archive_write_set_format_7zip(a);
    if (archive_write_open_filename(a, QFile::encodeName(path).constData()) != ARCHIVE_OK) {
        archive_write_free(a);
        return false;
    }
    for (const Entry7z &x : entries) {
        struct archive_entry *e = archive_entry_new();
        archive_entry_set_pathname_utf8(e, x.name);
        archive_entry_set_filetype(e, AE_IFREG);
        archive_entry_set_perm(e, x.mode);
        archive_entry_set_size(e, x.data.size());
        archive_write_header(a, e);
        archive_write_data(a, x.data.constData(), size_t(x.data.size()));
        archive_entry_free(e);
    }
    const bool ok = archive_write_close(a) == ARCHIVE_OK;
    archive_write_free(a);
    return ok;
}

} // namespace


// A front end as frontcontrol.h has it, on a thread of its own (the test's
// HTTP calls block): the state to subscribers, every request echoed back and
// published to them as {"event": "asked", "request"}.
class FakeFront : public QThread {
public:
    explicit FakeFront(const QString &path) : m_path(path) {}
    ~FakeFront() override
    {
        quit();
        wait();
    }
    std::atomic<bool> listening{false};

protected:
    void run() override
    {
        QLocalServer server;
        QLocalServer::removeServer(m_path);
        if (!server.listen(m_path))
            return;
        QList<QLocalSocket *> subs;
        const auto line = [](QLocalSocket *s, const QJsonObject &o) {
            s->write(QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n');
            s->flush();
        };
        QObject::connect(&server, &QLocalServer::newConnection, [&] {
            while (QLocalSocket *s = server.nextPendingConnection()) {
                QObject::connect(s, &QLocalSocket::readyRead, s, [&, s] {
                    if (!s->canReadLine())
                        return;
                    const QJsonObject req = QJsonDocument::fromJson(s->readLine()).object();
                    if (req.value(QLatin1String("cmd")).toString() == QLatin1String("subscribe")) {
                        line(s, {{QStringLiteral("event"), QStringLiteral("state")},
                                 {QStringLiteral("state"), QJsonObject{{QStringLiteral("front"), QStringLiteral("kiosk")},
                                                                       {QStringLiteral("profile"), QStringLiteral("sam")}}}});
                        subs.append(s);
                        return;
                    }
                    if (req.value(QLatin1String("cmd")).toString() == QLatin1String("power")) {
                        line(s, {{QStringLiteral("error"), QStringLiteral("game_running")},
                                 {QStringLiteral("message"), QStringLiteral("a game is running")}});
                    } else {
                        line(s, {{QStringLiteral("ok"), true}, {QStringLiteral("request"), req}});
                        for (QLocalSocket *sub : std::as_const(subs))
                            line(sub, {{QStringLiteral("event"), QStringLiteral("asked")}, {QStringLiteral("request"), req}});
                    }
                    s->disconnectFromServer();
                });
            }
        });
        listening = true;
        exec();
    }

private:
    QString m_path;
};

class TestCli : public QObject {
    Q_OBJECT

    QTemporaryDir m_tmp;
    QString m_games;

    QProcessEnvironment testEnv(const QHash<QString, QString> &extra = {}) const
    {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.remove(QStringLiteral("TREBUCKET_CONFIG_DIR"));
        for (const char *v : {"XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_RUNTIME_DIR"})
            env.insert(QLatin1String(v), m_tmp.filePath(QLatin1String(v)));
        for (auto it = extra.cbegin(); it != extra.cend(); ++it)
            env.insert(it.key(), it.value());
        return env;
    }

    Run run(const QStringList &args, const QByteArray &stdinData = {}, int timeoutMs = 30000,
            const QHash<QString, QString> &extraEnv = {})
    {
        QProcess p;
        p.setProcessEnvironment(testEnv(extraEnv));
        p.start(QStringLiteral(TREBUCKET_BIN), args);
        if (!p.waitForStarted())
            return {};
        if (!stdinData.isEmpty())
            p.write(stdinData);
        p.closeWriteChannel();
        if (!p.waitForFinished(timeoutMs)) {
            p.kill();
            p.waitForFinished();
        }
        Run r;
        r.rc = p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
        r.out = p.readAllStandardOutput();
        r.err = p.readAllStandardError();
        return r;
    }

    QString game(const char *name) const { return m_games + QLatin1Char('/') + QLatin1String(name); }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_tmp.isValid());
        for (const char *v : {"XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_RUNTIME_DIR"}) {
            QDir().mkpath(m_tmp.filePath(QLatin1String(v)));
            QFile::setPermissions(m_tmp.filePath(QLatin1String(v)), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        }
        m_games = m_tmp.filePath(QStringLiteral("games"));
        // A folder-mode game whose script records its args and bumps a counter.
        QVERIFY(writeFile(game("alpha/start.sh"), "#!/bin/sh\n"
                                                  "echo \"$@\" > args.txt\n"
                                                  "n=$(cat counter 2>/dev/null || echo 0); echo $((n+1)) > counter\n"
                                                  "mkdir -p saves && echo slot > saves/s1.sav\n"
                                                  "echo junk > crash.log\n"
                                                  "rm -f remove-me.txt\n"
                                                  "exit 0\n",
                          true));
        QVERIFY(writeFile(game("alpha/remove-me.txt"), "x"));
        QVERIFY(writeFile(game("alpha/readme.txt"), "original"));
    }

    void emptyLibrary()
    {
        const Run r = run({QStringLiteral("list"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QVERIFY(r.arr().isEmpty());
    }

    void usageErrors()
    {
        QCOMPARE(run({QStringLiteral("help"), QStringLiteral("kiosk")}).rc, 0);
#ifdef TREBUCKET_HAVE_KIOSK
        QCOMPARE(run({QStringLiteral("kiosk"), QStringLiteral("--no-such-option")}).rc, 2);
#else
        QCOMPARE(run({QStringLiteral("kiosk"), QStringLiteral("--json")}).errObj().value(QLatin1String("error")).toString(),
                 QStringLiteral("not_built"));
#endif
        QCOMPARE(run({QStringLiteral("frobnicate")}).rc, 2);
        QCOMPARE(run({QStringLiteral("list"), QStringLiteral("--no-such-option")}).rc, 2);
        const Run r = run({QStringLiteral("show"), QStringLiteral("nope"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 3);
        QCOMPARE(r.errObj().value(QLatin1String("error")).toString(), QStringLiteral("not_found"));
    }

    void newAndShow()
    {
        Run r = run({QStringLiteral("new"), game("alpha"), QStringLiteral("--title"), QStringLiteral("Alpha Centauri"),
                     QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QCOMPARE(r.obj().value(QLatin1String("id")).toString(), QStringLiteral("alpha-centauri"));
        QVERIFY(QFile::exists(game("alpha/trebucket.json")));

        // Creating it twice fails and does not overwrite.
        r = run({QStringLiteral("new"), game("alpha"), QStringLiteral("--title"), QStringLiteral("Other")});
        QVERIFY(r.rc != 0);

        r = run({QStringLiteral("show"), QStringLiteral("alpha-centauri"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QCOMPARE(r.obj().value(QLatin1String("title")).toString(), QStringLiteral("Alpha Centauri"));

        r = run({QStringLiteral("get"), QStringLiteral("alpha-centauri"), QStringLiteral("versions.main.runner")});
        QCOMPARE(r.rc, 0);
        QCOMPARE(r.out.trimmed(), QByteArray("native"));
    }

    void setValidates()
    {
        const QByteArray before = readFile(game("alpha/trebucket.json"));
        Run r = run({QStringLiteral("set"), QStringLiteral("alpha-centauri"), QStringLiteral("year"), QStringLiteral("\"soon\""),
                     QStringLiteral("--json")});
        QCOMPARE(r.rc, 5);
        QCOMPARE(readFile(game("alpha/trebucket.json")), before);

        r = run({QStringLiteral("set"), QStringLiteral("alpha-centauri"), QStringLiteral("year"), QStringLiteral("1999"),
                 QStringLiteral("--dry-run"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QCOMPARE(r.obj().value(QLatin1String("diff")).toArray().size(), 1);
        QCOMPARE(readFile(game("alpha/trebucket.json")), before);

        r = run({QStringLiteral("set"), QStringLiteral("alpha-centauri"), QStringLiteral("year"), QStringLiteral("1999")});
        QCOMPARE(r.rc, 0);
        r = run({QStringLiteral("get"), QStringLiteral("alpha-centauri"), QStringLiteral("year")});
        QCOMPARE(r.out.trimmed(), QByteArray("1999"));

        r = run({QStringLiteral("set"), QStringLiteral("alpha-centauri"), QStringLiteral("versions.main.arguments"),
                 QStringLiteral("[\"-x\", \"{version}\"]")});
        QCOMPARE(r.rc, 0);
    }

    void editPatch()
    {
        Run r = run({QStringLiteral("edit"), QStringLiteral("alpha-centauri"), QStringLiteral("--patch"), QStringLiteral("-"),
                     QStringLiteral("--json")},
                    R"({"genre":"Strategy","custom":{"region":"EU"}})");
        QCOMPARE(r.rc, 0);
        r = run({QStringLiteral("get"), QStringLiteral("alpha-centauri"), QStringLiteral("custom.region")});
        QCOMPARE(r.out.trimmed(), QByteArray("EU"));
        r = run({QStringLiteral("list"), QStringLiteral("--filter"), QStringLiteral("genre=strategy"), QStringLiteral("--json")});
        QCOMPARE(r.arr().size(), 1);
        r = run({QStringLiteral("list"), QStringLiteral("--filter"), QStringLiteral("genre=racing"), QStringLiteral("--json")});
        QCOMPARE(r.arr().size(), 0);
    }

    void validate()
    {
        Run r = run({QStringLiteral("validate"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QVERIFY(r.obj().value(QLatin1String("ok")).toBool());
        r = run({QStringLiteral("schema")});
        QCOMPARE(r.rc, 0);
        QVERIFY(QJsonDocument::fromJson(r.out).isObject());
    }

    // Schema upgrades: validate points at migrate, migrate rewrites, a newer
    // file is refused.
    void migrate()
    {
        const QString file = game("alpha/trebucket.json");
        const QByteArray orig = readFile(file);
        QJsonObject doc = QJsonDocument::fromJson(orig).object();
        doc.remove(QStringLiteral("schema"));
        QVERIFY(writeFile(file, QJsonDocument(doc).toJson()));

        Run r = run({QStringLiteral("validate"), QStringLiteral("alpha-centauri")});
        QCOMPARE(r.rc, 0);
        QVERIFY2(r.out.contains("trebucket migrate"), r.out.constData());

        r = run({QStringLiteral("migrate"), QStringLiteral("alpha-centauri"), QStringLiteral("--dry-run"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QCOMPARE(r.obj().value(QLatin1String("migrated")).toInt(), 1);
        QVERIFY(!readFile(file).contains("\"schema\""));

        r = run({QStringLiteral("migrate"), QStringLiteral("--all"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QCOMPARE(r.obj().value(QLatin1String("migrated")).toInt(), 1);
        QCOMPARE(QJsonDocument::fromJson(readFile(file)).object().value(QLatin1String("schema")).toInt(), 1);
        r = run({QStringLiteral("migrate"), QStringLiteral("alpha-centauri")});
        QCOMPARE(r.rc, 0);
        QVERIFY2(r.out.contains("up to date"), r.out.constData());

        doc.insert(QStringLiteral("schema"), 99);
        QVERIFY(writeFile(file, QJsonDocument(doc).toJson()));
        r = run({QStringLiteral("migrate"), game("alpha"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 5);
        r = run({QStringLiteral("validate"), game("alpha")});
        QCOMPARE(r.rc, 5);
        QVERIFY2((r.out + r.err).contains("newer"), (r.out + r.err).constData());
        r = run({QStringLiteral("set"), game("alpha"), QStringLiteral("title"), QStringLiteral("X")});
        QVERIFY(r.rc != 0);
        QVERIFY(QJsonDocument::fromJson(readFile(file)).object().value(QLatin1String("schema")).toInt() == 99);
        QVERIFY(writeFile(file, orig));
    }

    void launchFolderMode()
    {
        Run r = run({QStringLiteral("launch"), QStringLiteral("alpha-centauri"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        const QJsonObject ended = r.obj();
        QVERIFY(ended.value(QLatin1String("ok")).toBool());
        QCOMPARE(ended.value(QLatin1String("exitCode")).toInt(), 0);
        QCOMPARE(readFile(game("alpha/args.txt")).trimmed(), QByteArray("-x main"));
        QCOMPARE(readFile(game("alpha/counter")).trimmed(), QByteArray("1"));
        const QJsonObject stats = QJsonDocument::fromJson(readFile(game("alpha/stats.json"))).object();
        QCOMPARE(stats.value(QLatin1String("versions")).toObject().value(QLatin1String("main")).toObject()
                     .value(QLatin1String("launches")).toInt(), 1);
        QVERIFY(QFile::exists(ended.value(QLatin1String("log")).toString()));

        r = run({QStringLiteral("logs"), QStringLiteral("alpha-centauri"), QStringLiteral("--json")});
        QCOMPARE(r.arr().size(), 1);
    }

    void convertAndArchiveMode()
    {
        // Restore the files the first run changed, so the archive holds the originals.
        QFile::remove(game("alpha/counter"));
        QFile::remove(game("alpha/crash.log"));
        QFile::remove(game("alpha/args.txt"));
        QDir(game("alpha/saves")).removeRecursively();
        QVERIFY(writeFile(game("alpha/remove-me.txt"), "x"));

        Run r = run({QStringLiteral("convert"), QStringLiteral("alpha-centauri"), QStringLiteral("--json")}, {}, 60000);
        QCOMPARE(r.rc, 0);
        const QJsonObject c = r.obj();
        QVERIFY(c.value(QLatin1String("converted")).toBool());
        const QString zip = c.value(QLatin1String("archive")).toString();
        QVERIFY(QFile::exists(zip));
        const QStringList excluded = c.value(QLatin1String("excluded")).toVariant().toStringList();
        QVERIFY(excluded.contains(game("alpha/trebucket.json")));
        QVERIFY(excluded.contains(game("alpha/stats.json")));

        r = run({QStringLiteral("verify"), QStringLiteral("alpha-centauri"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QVERIFY(r.obj().value(QLatin1String("match")).toBool());

        r = run({QStringLiteral("set"), QStringLiteral("alpha-centauri"), QStringLiteral("versions.main.exclude"),
                 QStringLiteral("[\"*.log\"]")});
        QCOMPARE(r.rc, 0);

        // Archive mode: the game runs in a work dir; only its changes are kept.
        const QByteArray zipBefore = readFile(zip);
        r = run({QStringLiteral("launch"), QStringLiteral("alpha-centauri"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        const QJsonObject saved = r.obj().value(QLatin1String("saved")).toObject();
        QCOMPARE(saved.value(QLatin1String("deleted")).toInt(), 1);   // remove-me.txt
        QVERIFY(saved.value(QLatin1String("new")).toInt() >= 3);      // counter, args.txt, saves/, saves/s1.sav
        QCOMPARE(readFile(zip), zipBefore);
        QVERIFY(!QFile::exists(game("alpha/args.txt")));              // nothing written into the game folder

        r = run({QStringLiteral("data"), QStringLiteral("alpha-centauri"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QStringList paths;
        for (const QJsonValue &i : r.obj().value(QLatin1String("items")).toArray())
            paths << i.toObject().value(QLatin1String("path")).toString();
        QVERIFY(paths.contains(QStringLiteral("counter")));
        QVERIFY(paths.contains(QStringLiteral("saves/s1.sav")));
        QVERIFY(paths.contains(QStringLiteral("remove-me.txt")));
        QVERIFY(!paths.contains(QStringLiteral("crash.log")));       // excluded

        // The second session sees the first one's save.
        r = run({QStringLiteral("launch"), QStringLiteral("alpha-centauri"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        r = run({QStringLiteral("data"), QStringLiteral("alpha-centauri"), QStringLiteral("--diff"), QStringLiteral("--json")});
        bool found = false;
        for (const QJsonValue &i : r.obj().value(QLatin1String("items")).toArray())
            if (i.toObject().value(QLatin1String("path")) == QLatin1String("counter"))
                found = true;
        QVERIFY(found);
        const QString dataDir = r.obj().value(QLatin1String("dirs")).toArray().at(0).toObject().value(QLatin1String("path")).toString();
        QVERIFY(!dataDir.isEmpty());

        // Reset needs --yes, then moves the data dir aside.
        r = run({QStringLiteral("data"), QStringLiteral("alpha-centauri"), QStringLiteral("--reset")});
        QCOMPARE(r.rc, 2);
        r = run({QStringLiteral("data"), QStringLiteral("alpha-centauri"), QStringLiteral("--reset"), QStringLiteral("--yes"),
                 QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QCOMPARE(r.obj().value(QLatin1String("moved")).toArray().size(), 1);
        r = run({QStringLiteral("data"), QStringLiteral("alpha-centauri"), QStringLiteral("--json")});
        QVERIFY(r.obj().value(QLatin1String("items")).toArray().isEmpty());
    }

    void runningLockAndStop()
    {
        QVERIFY(writeFile(game("beta/wait.sh"), "#!/bin/sh\nsleep 30\n", true));
        Run r = run({QStringLiteral("new"), game("beta"), QStringLiteral("--title"), QStringLiteral("Beta"),
                     QStringLiteral("--executable"), QStringLiteral("./wait.sh")});
        QCOMPARE(r.rc, 0);
        r = run({QStringLiteral("launch"), QStringLiteral("beta"), QStringLiteral("--detach"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QVERIFY(r.obj().value(QLatin1String("supervisor")).toInteger() > 0);

        r = run({QStringLiteral("running"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QCOMPARE(r.arr().size(), 1);

        r = run({QStringLiteral("launch"), QStringLiteral("beta"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 4);
        r = run({QStringLiteral("remove"), QStringLiteral("beta"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 4);

        r = run({QStringLiteral("stop"), QStringLiteral("beta"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        r = run({QStringLiteral("running"), QStringLiteral("--json")});
        QVERIFY(r.arr().isEmpty());
        r = run({QStringLiteral("stop"), QStringLiteral("beta"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 3);
    }

    // processes.quitKeys: typed before SIGTERM, which follows quitSeconds
    // later when the game is still there (the keys here go nowhere useful:
    // Scroll Lock twice, so a desktop that has the focus is left as it was).
    void quitKeysBeforeSigterm()
    {
        QVERIFY(writeFile(game("quitter/quit.sh"), "#!/bin/sh\ntrap 'echo term > term.txt; exit 0' TERM\nsleep 30 &\nwait\n", true));
        Run r = run({QStringLiteral("new"), game("quitter"), QStringLiteral("--title"), QStringLiteral("Quitter"),
                     QStringLiteral("--executable"), QStringLiteral("./quit.sh")});
        QCOMPARE(r.rc, 0);
        const auto setProcesses = [&](const char *json) {
            return run({QStringLiteral("set"), QStringLiteral("quitter"), QStringLiteral("versions.main.processes"),
                        QString::fromLatin1(json)});
        };
        r = setProcesses(R"({"quitKeys":["mouse_left"]})");
        QVERIFY2(r.rc != 0 && (r.out + r.err).contains("only keyboard keys"), (r.out + r.err).constData());
        r = setProcesses(R"({"quitKeys":["ctrl+nokey"]})");
        QVERIFY2(r.rc != 0 && (r.out + r.err).contains("unknown key 'nokey'"), (r.out + r.err).constData());
        r = setProcesses(R"({"quitKeys":["esc"],"quitSeconds":0})");
        QVERIFY2(r.rc != 0 && (r.out + r.err).contains("quitSeconds: must be"), (r.out + r.err).constData());
        r = setProcesses(R"({"quitSeconds":3})");
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("validate"), QStringLiteral("quitter"), QStringLiteral("--json")});
        QVERIFY2(r.out.contains("only used with quitKeys"), r.out.constData());
        r = setProcesses(R"({"quitKeys":["scrolllock","scrolllock"],"quitSeconds":1})");
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());

        r = run({QStringLiteral("launch"), QStringLiteral("quitter"), QStringLiteral("--detach"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        const QString logPath = r.obj().value(QLatin1String("log")).toString();
        QElapsedTimer t;
        t.start();
        r = run({QStringLiteral("stop"), QStringLiteral("quitter"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QVERIFY(QFile::exists(game("quitter/term.txt")));
        const QByteArray log = readFile(logPath);
        if (::access("/dev/uinput", W_OK) == 0) {
            QVERIFY2(log.contains("typing scrolllock, scrolllock (processes.quitKeys), SIGTERM in 1 s"), log.constData());
            QVERIFY2(log.contains("still running 1 s after the quit keys: SIGTERM"), log.constData());
            QVERIFY2(t.elapsed() >= 1000, QByteArray::number(t.elapsed()).constData());
        } else {
            QVERIFY2(log.contains("processes.quitKeys: ") && log.contains("the game is stopped with SIGTERM"), log.constData());
        }
        QVERIFY2(log.contains("stop requested"), log.constData());
        QCOMPARE(run({QStringLiteral("remove"), QStringLiteral("quitter"), QStringLiteral("--json")}).rc, 0);
    }

    // A stop is for the game: a post command that takes longer than the
    // 5 s a stopped game gets still runs to its end.
    void stopSparesPostCommands()
    {
        QVERIFY(writeFile(game("poster/play.sh"), "#!/bin/sh\ntrap 'exit 0' TERM\nsleep 30 &\nwait\n", true));
        QVERIFY(writeFile(game("poster/after.sh"), "#!/bin/sh\nsleep 6\necho done > after.txt\n", true));
        Run r = run({QStringLiteral("new"), game("poster"), QStringLiteral("--title"), QStringLiteral("Poster"),
                     QStringLiteral("--executable"), QStringLiteral("./play.sh")});
        QCOMPARE(r.rc, 0);
        r = run({QStringLiteral("set"), QStringLiteral("poster"), QStringLiteral("versions.main.post"),
                 QStringLiteral(R"([["./after.sh"]])")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("launch"), QStringLiteral("poster"), QStringLiteral("--detach"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        const QString logPath = r.obj().value(QLatin1String("log")).toString();
        r = run({QStringLiteral("stop"), QStringLiteral("poster"), QStringLiteral("--json")});
        QTRY_VERIFY_WITH_TIMEOUT(readFile(logPath).contains("game ended after"), 15000);
        QTRY_VERIFY2_WITH_TIMEOUT(QFile::exists(game("poster/after.txt")), readFile(logPath).constData(), 15000);
        QVERIFY2(!readFile(logPath).contains("did not exit after SIGTERM"), readFile(logPath).constData());
        QCOMPARE(run({QStringLiteral("remove"), QStringLiteral("poster"), QStringLiteral("--json")}).rc, 0);
    }

    // Another machine sharing the library holds the game: its heartbeat
    // counts until it is kStaleSeconds old.
    void remoteLock()
    {
        const auto fake = [&](qint64 beat) {
            return writeFile(game("beta/.trebucket.lock"),
                             QStringLiteral(R"({"version":"main","pid":4242,"started":"2026-11-02T10:00:00","host":"otherbox",)"
                                            R"("machine":"feedface","token":"t","beat":%1})").arg(beat).toUtf8());
        };
        QVERIFY(fake(QDateTime::currentSecsSinceEpoch() - 5));
        Run r = run({QStringLiteral("launch"), QStringLiteral("beta"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 4);
        QVERIFY2((r.out + r.err).contains("running on otherbox"), (r.out + r.err).constData());
        r = run({QStringLiteral("stop"), QStringLiteral("beta"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 4);
        QVERIFY2((r.out + r.err).contains("stop it there"), (r.out + r.err).constData());
        QCOMPARE(run({QStringLiteral("remove"), QStringLiteral("beta"), QStringLiteral("--json")}).rc, 4);
        r = run({QStringLiteral("running"), QStringLiteral("--json")});
        QVERIFY(r.arr().isEmpty());  // only this machine's sessions

        // Stale: the game is free, and the lock is ours while it runs.
        QVERIFY(fake(QDateTime::currentSecsSinceEpoch() - 120 - 5));
        r = run({QStringLiteral("launch"), QStringLiteral("beta"), QStringLiteral("--detach"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QTRY_VERIFY_WITH_TIMEOUT(readFile(game("beta/.trebucket.lock")).contains("\"beat\":"), 5000);
        const QJsonObject held = QJsonDocument::fromJson(readFile(game("beta/.trebucket.lock"))).object();
        QCOMPARE(held.value(QLatin1String("host")).toString(), QSysInfo::machineHostName());
        QVERIFY(!held.value(QLatin1String("token")).toString().isEmpty());
        QVERIFY(!held.value(QLatin1String("machine")).toString().isEmpty());
        QCOMPARE(run({QStringLiteral("stop"), QStringLiteral("beta"), QStringLiteral("--json")}).rc, 0);
        QVERIFY(readFile(game("beta/.trebucket.lock")).isEmpty());
    }

    void remove()
    {
        Run r = run({QStringLiteral("remove"), QStringLiteral("beta"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QVERIFY(QFile::exists(game("beta/trebucket.json")));  // never deletes files
        r = run({QStringLiteral("list"), QStringLiteral("--json")});
        QCOMPARE(r.arr().size(), 1);
        r = run({QStringLiteral("add"), game("beta"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QVERIFY(r.obj().value(QLatin1String("added")).toBool());
        r = run({QStringLiteral("add"), game("beta"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QVERIFY(!r.obj().value(QLatin1String("added")).toBool());
    }

    void sevenZipArchiveMode()
    {
        QVERIFY(write7z(game("gamma/gamma.7z"), {{"run.sh", "#!/bin/sh\n"
                                                           "mkdir -p SAVE && echo \"$(cat SAVE/n 2>/dev/null)x\" > SAVE/n\n"
                                                           "cat data/level.dat > seen.txt\n",
                                                  0755},
                                                 {"data/level.dat", "level-one"}}));
        Run r = run({QStringLiteral("new"), game("gamma"), QStringLiteral("--title"), QStringLiteral("Gamma"),
                     QStringLiteral("--source"), QStringLiteral("gamma.7z"), QStringLiteral("--executable"),
                     QStringLiteral("run.sh"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, r.err.constData());
        r = run({QStringLiteral("get"), QStringLiteral("gamma"), QStringLiteral("versions.main.source.type")});
        QCOMPARE(r.out.trimmed(), QByteArray("archive"));
        r = run({QStringLiteral("validate"), QStringLiteral("gamma"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, r.out.constData());

        // A 7z source with `encoding` gets a warning; validation still passes.
        r = run({QStringLiteral("set"), QStringLiteral("gamma"), QStringLiteral("versions.main.source.encoding"),
                 QStringLiteral("CP850")});
        QCOMPARE(r.rc, 0);
        r = run({QStringLiteral("validate"), QStringLiteral("gamma"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QVERIFY(r.out.contains("not used for 7z"));

        for (int i = 0; i < 2; ++i) {
            r = run({QStringLiteral("launch"), QStringLiteral("gamma"), QStringLiteral("--json")});
            QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        }
        r = run({QStringLiteral("data"), QStringLiteral("gamma"), QStringLiteral("--json")});
        QStringList paths;
        for (const QJsonValue &i : r.obj().value(QLatin1String("items")).toArray())
            paths << i.toObject().value(QLatin1String("path")).toString();
        QVERIFY(paths.contains(QStringLiteral("SAVE/n")));
        QVERIFY(paths.contains(QStringLiteral("seen.txt")));
        const QString dataDir = r.obj().value(QLatin1String("dirs")).toArray().at(0).toObject().value(QLatin1String("path")).toString();
        QCOMPARE(readFile(dataDir + QStringLiteral("/files/SAVE/n")).trimmed(), QByteArray("xx"));  // second run saw the first's save
        QCOMPARE(readFile(dataDir + QStringLiteral("/files/seen.txt")).trimmed(), QByteArray("level-one"));

        r = run({QStringLiteral("verify"), QStringLiteral("gamma"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
    }

    void homeRedirect()
    {
        // HOME stands in for the real one, so homeLinks has something to link.
        const QString realHome = m_tmp.filePath(QStringLiteral("realhome"));
        QVERIFY(QDir().mkpath(realHome));
        QVERIFY(writeFile(realHome + QStringLiteral("/.linked"), "from-real-home"));
        const QHash<QString, QString> env{{QStringLiteral("HOME"), realHome}};
        QVERIFY(write7z(game("homey/homey.7z"),
                        {{"run.sh", "#!/bin/sh\n"
                                    "c=\"$XDG_CONFIG_HOME/homey/n\"; mkdir -p \"$(dirname \"$c\")\"\n"
                                    "echo \"$(cat \"$c\" 2>/dev/null)x\" > \"$c\"\n"
                                    "echo \"$HOME\" > home.txt\n"
                                    "echo \"$XDG_CACHE_HOME\" > cache.txt\n"
                                    "cat \"$HOME/.linked\" > linked.txt 2>/dev/null || true\n"
                                    "echo hi > \"$HOME/.homeyrc\"\n",
                          0755}}));
        Run r = run({QStringLiteral("new"), game("homey"), QStringLiteral("--title"), QStringLiteral("Homey"),
                     QStringLiteral("--source"), QStringLiteral("homey.7z"), QStringLiteral("--executable"),
                     QStringLiteral("run.sh"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, r.err.constData());
        QCOMPARE(run({QStringLiteral("set"), QStringLiteral("homey"), QStringLiteral("versions.main.home"), QStringLiteral("xdg")}).rc, 0);
        auto dataPaths = [&](QString *dir) {
            const Run d = run({QStringLiteral("data"), QStringLiteral("homey"), QStringLiteral("--json")}, {}, 30000, env);
            QStringList paths;
            for (const QJsonValue &i : d.obj().value(QLatin1String("items")).toArray())
                paths << i.toObject().value(QLatin1String("path")).toString();
            *dir = d.obj().value(QLatin1String("dirs")).toArray().at(0).toObject().value(QLatin1String("path")).toString();
            return paths;
        };

        // xdg: the config goes with the game, HOME stays the real one.
        for (int i = 0; i < 2; ++i) {
            r = run({QStringLiteral("launch"), QStringLiteral("homey"), QStringLiteral("--json")}, {}, 30000, env);
            QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        }
        QString dataDir;
        QStringList paths = dataPaths(&dataDir);
        QVERIFY2(paths.contains(QStringLiteral(".trebucket-home/.config/homey/n")), qPrintable(paths.join(u' ')));
        QVERIFY(!paths.contains(QStringLiteral(".trebucket-home/.local/state")));  // made by trebucket, not saved
        QCOMPARE(readFile(dataDir + QStringLiteral("/files/.trebucket-home/.config/homey/n")).trimmed(), QByteArray("xx"));
        QCOMPARE(readFile(dataDir + QStringLiteral("/files/home.txt")).trimmed(), realHome.toUtf8());
        QVERIFY(QFile::remove(realHome + QStringLiteral("/.homeyrc")));

        // full: HOME too, with the links into the real one; the cache stays.
        QCOMPARE(run({QStringLiteral("set"), QStringLiteral("homey"), QStringLiteral("versions.main.home"), QStringLiteral("full")}).rc, 0);
        QCOMPARE(run({QStringLiteral("set"), QStringLiteral("homey"), QStringLiteral("versions.main.homeLinks"),
                      QStringLiteral("[\".linked\"]")}).rc,
                 0);
        r = run({QStringLiteral("validate"), QStringLiteral("homey"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, r.out.constData());
        r = run({QStringLiteral("launch"), QStringLiteral("homey"), QStringLiteral("--json")}, {}, 30000, env);
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        paths = dataPaths(&dataDir);
        QVERIFY(paths.contains(QStringLiteral(".trebucket-home/.homeyrc")));
        QVERIFY(!paths.contains(QStringLiteral(".trebucket-home/.linked")));
        QVERIFY(!QFileInfo::exists(realHome + QStringLiteral("/.homeyrc")));
        QVERIFY(readFile(dataDir + QStringLiteral("/files/home.txt")).trimmed().endsWith("/.trebucket-home"));
        QCOMPARE(readFile(dataDir + QStringLiteral("/files/linked.txt")).trimmed(), QByteArray("from-real-home"));
        QCOMPARE(readFile(dataDir + QStringLiteral("/files/cache.txt")).trimmed(),
                 m_tmp.filePath(QStringLiteral("XDG_CACHE_HOME")).toUtf8());
        QCOMPARE(readFile(dataDir + QStringLiteral("/files/.trebucket-home/.config/homey/n")).trimmed(), QByteArray("xxx"));

        // Folder mode has no work dir to put it in.
        r = run({QStringLiteral("set"), QStringLiteral("homey"), QStringLiteral("versions.main.source.type"), QStringLiteral("folder")});
        r = run({QStringLiteral("validate"), QStringLiteral("homey"), QStringLiteral("--json")});
        QVERIFY(r.out.contains("only used in archive mode"));
    }

    // processes.waitFor: the game script asks a "service" started before the
    // launch (so outside the session's tree) to start the real game, then
    // exits. processes.ignore: a helper left behind doesn't hold the session.
    void processesOutsideTheTree()
    {
        const QString dir = game("handoff");
        QVERIFY(writeFile(dir + QStringLiteral("/start.sh"), "#!/bin/sh\n"
                                                             "case \"$1\" in\n"
                                                             "linger) ./lingerer.sh & ;;\n"
                                                             "*) touch go ;;\n"
                                                             "esac\n",
                          true));
        QVERIFY(writeFile(dir + QStringLiteral("/fakegame.sh"), "#!/bin/sh\nsleep 2\necho done > done.txt\n", true));
        QVERIFY(writeFile(dir + QStringLiteral("/lingerer.sh"), "#!/bin/sh\necho $$ > lingerer.pid\nexec sleep 60\n", true));
        Run r = run({QStringLiteral("new"), dir, QStringLiteral("--title"), QStringLiteral("Handoff"),
                     QStringLiteral("--executable"), QStringLiteral("start.sh"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, r.err.constData());
        QCOMPARE(run({QStringLiteral("set"), QStringLiteral("handoff"), QStringLiteral("versions.main.processes"),
                      QStringLiteral("{\"waitFor\":[\"fakegame.sh\"],\"waitForSeconds\":5}")})
                     .rc,
                 0);
        r = run({QStringLiteral("validate"), QStringLiteral("handoff"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, r.out.constData());

        auto service = [&](QProcess &p) {
            p.setWorkingDirectory(dir);
            p.start(QStringLiteral("/bin/sh"),
                    {QStringLiteral("-c"), QStringLiteral("while [ ! -e go ]; do sleep 0.05; done; rm -f go; ./fakegame.sh & wait")});
            return p.waitForStarted();
        };
        QProcess svc;
        QVERIFY(service(svc));
        QElapsedTimer t;
        t.start();
        r = run({QStringLiteral("launch"), QStringLiteral("handoff"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY2(t.elapsed() >= 2000, QByteArray::number(t.elapsed()).constData());
        QVERIFY(QFile::exists(dir + QStringLiteral("/done.txt")));
        QByteArray log = readFile(r.obj().value(QLatin1String("log")).toString());
        QVERIFY2(log.contains("waiting for fakegame.sh"), log.constData());
        QVERIFY(log.contains("processes.waitFor processes have exited"));
        svc.waitForFinished();
        QFile::remove(dir + QStringLiteral("/done.txt"));

        // Nothing handed over: the session gives up after waitForSeconds.
        QCOMPARE(run({QStringLiteral("set"), QStringLiteral("handoff"), QStringLiteral("versions.main.processes.waitForSeconds"),
                      QStringLiteral("1")})
                     .rc,
                 0);
        t.restart();
        r = run({QStringLiteral("launch"), QStringLiteral("handoff"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY(t.elapsed() < 5000);
        log = readFile(r.obj().value(QLatin1String("log")).toString());
        QVERIFY2(log.contains("no process matching processes.waitFor appeared"), log.constData());
        QFile::remove(dir + QStringLiteral("/go"));

        // A helper left running is stopped once only it is left.
        QCOMPARE(run({QStringLiteral("set"), QStringLiteral("handoff"), QStringLiteral("versions.main.processes"),
                      QStringLiteral("{\"ignore\":[\"lingerer.sh\", \"sleep\"]}")})
                     .rc,
                 0);
        QCOMPARE(run({QStringLiteral("set"), QStringLiteral("handoff"), QStringLiteral("versions.main.arguments"),
                      QStringLiteral("[\"linger\"]")})
                     .rc,
                 0);
        t.restart();
        r = run({QStringLiteral("launch"), QStringLiteral("handoff"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY2(t.elapsed() < 10000, QByteArray::number(t.elapsed()).constData());
        log = readFile(r.obj().value(QLatin1String("log")).toString());
        QVERIFY2(log.contains("only ignored processes left"), log.constData());
        const pid_t lingerer = pid_t(readFile(dir + QStringLiteral("/lingerer.pid")).trimmed().toInt());
        QVERIFY(lingerer > 0);
        QVERIFY(::kill(lingerer, 0) != 0);
    }

    // Images handed to a runner that reads them (DOSBox-X): a packed one
    // is taken out first, and goes on exit with keepDataTrackCache false.
    void discsForImageReaders()
    {
        const QByteArray script = "#!/bin/sh\nout=$1; shift\nprintf '%s\\n' \"$@\" > \"$out\"\n"
                                  "test -f \"$1\" && echo present >> \"$out\"\n";
        QVERIFY(writeFile(game("discs/run.sh"), script, true));
        QVERIFY(write7z(game("discs/base.7z"), {{"run.sh", script, 0755}}));
        QVERIFY(write7z(game("discs/discs.7z"), {{"cd/Game.iso", "not really an iso"}, {"cd/cd2.iso", "two"}}));
        const QString keepOut = m_tmp.filePath(QStringLiteral("keep-args.txt"));
        const QString dropOut = m_tmp.filePath(QStringLiteral("drop-args.txt"));
        QVERIFY(writeFile(game("discs/trebucket.json"), QStringLiteral(R"({"schema":1,"id":"discs","title":"Discs",
            "versions":[
              {"id":"keep","runner":"native","executable":"./run.sh","arguments":["%1","{disc}","{discs}"],
               "source":{"type":"folder","path":"."},
               "discs":[{"archive":"discs.7z","image":"cd/Game.iso"},{"archive":"discs.7z","image":"cd/cd2.iso"}]},
              {"id":"drop","runner":"native","executable":"./run.sh","arguments":["%2","{disc}"],
               "source":{"type":"layers","layers":[{"path":"base.7z"}]},"keepDataTrackCache":false,
               "discs":[{"archive":"discs.7z","image":"cd/Game.iso"}]}]})")
                                                              .arg(keepOut, dropOut)
                                                              .toUtf8()));
        Run r = run({QStringLiteral("add"), game("discs"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("validate"), QStringLiteral("discs"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0 && !r.out.contains("warning"), r.out.constData());

        r = run({QStringLiteral("launch"), QStringLiteral("discs:keep"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        const QString cache = game("discs/disc-cache/keep");
        const QString one = cache + QStringLiteral("/Game.iso/image/Game.iso");
        const QString two = cache + QStringLiteral("/cd2.iso/image/cd2.iso");
        QCOMPARE(readFile(keepOut), (one + QLatin1Char('\n') + QStringLiteral("\"%1\" \"%2\"").arg(one, two)
                                     + QStringLiteral("\npresent\n"))
                                        .toUtf8());
        QCOMPARE(readFile(one), QByteArray("not really an iso"));

        r = run({QStringLiteral("launch"), QStringLiteral("discs:drop"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        const QStringList seen = QString::fromUtf8(readFile(dropOut)).split(QLatin1Char('\n'));
        QCOMPARE(seen.size(), 3);
        QVERIFY2(seen.at(0).endsWith(QLatin1String("/discs@drop.discs/Game.iso/image/Game.iso")), qPrintable(seen.at(0)));
        QCOMPARE(seen.at(1), QStringLiteral("present"));
        QVERIFY(!QFileInfo::exists(seen.at(0).section(QLatin1Char('/'), 0, -4)));
        QVERIFY(QFileInfo(one).isFile());   // another version's cache is left alone
        const QByteArray log = readFile(r.obj().value(QLatin1String("log")).toString());
        QVERIFY2(log.contains("disc cache deleted"), log.constData());
    }

    // `trebucket disc` finds the session; a runner that reads the images
    // itself lists them but changes nothing.
    void discCommand()
    {
        QVERIFY(writeFile(game("discrun/wait.sh"), "#!/bin/sh\nsleep 30\n", true));
        QVERIFY(writeFile(game("discrun/one.iso"), "one"));
        QVERIFY(writeFile(game("discrun/two.iso"), "two"));
        QVERIFY(writeFile(game("discrun/trebucket.json"), R"({"schema":1,"id":"discrun","title":"Disc run",
            "versions":[{"id":"main","runner":"native","executable":"./wait.sh","source":{"type":"folder","path":"."},
              "discs":[{"image":"one.iso","label":"Install"},{"image":"two.iso","inserted":true}]}]})"));
        Run r = run({QStringLiteral("add"), game("discrun"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("disc"), QStringLiteral("discrun"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 3);
        QCOMPARE(r.errObj().value(QLatin1String("error")).toString(), QStringLiteral("not_running"));

        r = run({QStringLiteral("launch"), QStringLiteral("discrun"), QStringLiteral("--detach"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QTRY_VERIFY_WITH_TIMEOUT(run({QStringLiteral("running"), QStringLiteral("--json")}).out.contains("\"running\""), 10000);

        r = run({QStringLiteral("disc"), QStringLiteral("discrun"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QCOMPARE(r.obj().value(QLatin1String("changeable")).toBool(), false);
        QCOMPARE(r.obj().value(QLatin1String("runner")).toString(), QStringLiteral("native"));
        const QJsonArray drives = r.obj().value(QLatin1String("drives")).toArray();
        QCOMPARE(drives.size(), 1);
        QCOMPARE(drives.at(0)[QLatin1String("letter")].toString(), QStringLiteral("d"));
        QCOMPARE(drives.at(0)[QLatin1String("inserted")].toInt(), 2);
        QCOMPARE(drives.at(0)[QLatin1String("discs")].toArray().at(0)[QLatin1String("name")].toString(), QStringLiteral("Install"));
        QCOMPARE(drives.at(0)[QLatin1String("discs")].toArray().at(1)[QLatin1String("name")].toString(), QStringLiteral("two"));
        r = run({QStringLiteral("disc"), QStringLiteral("discrun")});
        QCOMPARE(r.rc, 0);
        QVERIFY2(r.out.contains("drive D:\n    1  Install\n  * 2  two\n"), r.out.constData());
        QVERIFY2(r.err.contains("native reads the disc images itself"), r.err.constData());

        r = run({QStringLiteral("disc"), QStringLiteral("discrun"), QStringLiteral("next"), QStringLiteral("--dry-run"),
                 QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QCOMPARE(r.obj().value(QLatin1String("target")).toString(), QStringLiteral("next"));
        r = run({QStringLiteral("disc"), QStringLiteral("discrun"), QStringLiteral("next"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 1);
        QCOMPARE(r.errObj().value(QLatin1String("error")).toString(), QStringLiteral("disc_change_failed"));
        r = run({QStringLiteral("disc"), QStringLiteral("discrun"), QStringLiteral("--drive"), QStringLiteral("e:")});
        QCOMPARE(r.rc, 3);
        r = run({QStringLiteral("disc"), QStringLiteral("discrun"), QStringLiteral("--drive"), QStringLiteral("ee")});
        QCOMPARE(r.rc, 2);
        r = run({QStringLiteral("disc"), QStringLiteral("alpha-centauri"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 3);

        QCOMPARE(run({QStringLiteral("stop"), QStringLiteral("discrun"), QStringLiteral("--json")}).rc, 0);
        QCOMPARE(run({QStringLiteral("remove"), QStringLiteral("discrun"), QStringLiteral("--json")}).rc, 0);
    }

    void layersMode()
    {
        // base.7z, a patch zip with a top folder and other case, and a folder
        // layer of which only one file is used.
        QVERIFY(write7z(game("layered/base.7z"), {{"run.sh", "#!/bin/sh\n"
                                                           "cat DATA/level.dat > seen.txt\n"
                                                           "sh Engine/tool.sh >> seen.txt\n"
                                                           "ls > list.txt\n"
                                                           "echo saved > DATA/save.dat\n",
                                                  0755},
                                                 {"DATA/level.dat", "base"},
                                                 {"Readme.txt", "orig"}}));
        QVERIFY(write7z(game("layered/patch.7z"), {{"app/data/LEVEL.DAT", "patched"},
                                                  {"app/README.TXT", "patch readme"},
                                                  {"app/Docs/Patch ReadMe.txt", "notes"}}));
        QVERIFY(writeFile(game("layered/Engine/tool.sh"), "echo tool\n"));
        QVERIFY(writeFile(game("layered/Engine/data/user.ini"), "not copied\n"));
        QVERIFY(writeFile(game("layered/trebucket.json"), R"({"schema":1,"id":"layered","title":"Layered",
            "links":[{"title":"Patch notes","url":"app/Docs/Patch ReadMe.txt","archive":"patch.7z"}],
            "versions":[{"id":"main","runner":"native","executable":"./run.sh",
              "source":{"type":"layers","layers":[
                {"path":"base.7z"},
                {"path":"patch.7z","strip":1,"exclude":["Readme.txt"]},
                {"path":"Engine","into":"Engine","include":["tool.sh"]}]}}]})"));
        Run r = run({QStringLiteral("add"), game("layered"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("validate"), QStringLiteral("layered"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0 && !r.out.contains("warning"), r.out.constData());

        r = run({QStringLiteral("launch"), QStringLiteral("layered"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("data"), QStringLiteral("layered"), QStringLiteral("--diff"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QMap<QString, QString> status;
        for (const QJsonValue &i : r.obj().value(QLatin1String("items")).toArray())
            status.insert(i.toObject().value(QLatin1String("path")).toString(), i.toObject().value(QLatin1String("status")).toString());
        QCOMPARE(status.value(QStringLiteral("DATA/save.dat")), QStringLiteral("new"));
        QCOMPARE(status.value(QStringLiteral("seen.txt")), QStringLiteral("new"));
        QVERIFY(!status.contains(QStringLiteral("DATA/level.dat")));  // unchanged by the game
        const QString dataDir = r.obj().value(QLatin1String("dirs")).toArray().at(0).toObject().value(QLatin1String("path")).toString();
        QCOMPARE(readFile(dataDir + QStringLiteral("/files/seen.txt")), QByteArray("patchedtool\n"));
        QCOMPARE(readFile(dataDir + QStringLiteral("/files/list.txt")),
                 QByteArray("DATA\nDocs\nEngine\nReadme.txt\nlist.txt\nrun.sh\nseen.txt\n"));

        // verify checks and stores per layer: sha256 for archives, a content
        // hash for every layer (the folder one only over what it uses).
        r = run({QStringLiteral("verify"), QStringLiteral("layered"), QStringLiteral("--store"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QCOMPARE(r.obj().value(QLatin1String("layers")).toArray().size(), 3);
        r = run({QStringLiteral("get"), QStringLiteral("layered"), QStringLiteral("versions.main.source.layers.1.sha256")});
        QCOMPARE(r.out.trimmed().size(), 64);
        const QByteArray sha1 = r.out.trimmed();
        for (const char *k : {"versions.main.source.layers.0.contentHash", "versions.main.source.layers.1.contentHash",
                              "versions.main.source.layers.2.contentHash"}) {
            r = run({QStringLiteral("get"), QStringLiteral("layered"), QLatin1String(k)});
            QVERIFY2(r.out.trimmed().size() == 64, k);
        }
        r = run({QStringLiteral("get"), QStringLiteral("layered"), QStringLiteral("versions.main.source.layers.2.sha256")});
        QVERIFY(r.rc != 0 || r.out.trimmed().isEmpty() || r.out.trimmed() == "null");
        r = run({QStringLiteral("get"), QStringLiteral("layered"), QStringLiteral("versions.main.source.sha256")});
        QVERIFY(r.rc != 0 || r.out.trimmed().isEmpty() || r.out.trimmed() == "null");

        // The same files packed in another order: new bytes, same content.
        const QList<Entry7z> patchFiles = {{"app/Docs/Patch ReadMe.txt", "notes"},
                                          {"app/README.TXT", "patch readme"},
                                          {"app/data/LEVEL.DAT", "patched"}};
        QVERIFY(write7z(game("layered/patch.7z"), patchFiles));
        r = run({QStringLiteral("verify"), QStringLiteral("layered"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QJsonObject l1 = r.obj().value(QLatin1String("layers")).toArray().at(1).toObject();
        QCOMPARE(l1.value(QLatin1String("match")).toBool(true), false);
        QCOMPARE(l1.value(QLatin1String("contentMatch")).toBool(), true);
        QCOMPARE(l1.value(QLatin1String("repacked")).toBool(), true);
        // --store takes the new sha256 of a repack without --force.
        r = run({QStringLiteral("verify"), QStringLiteral("layered"), QStringLiteral("--store"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("get"), QStringLiteral("layered"), QStringLiteral("versions.main.source.layers.1.sha256")});
        QVERIFY(r.out.trimmed().size() == 64 && r.out.trimmed() != sha1);

        // Changed content fails, in an archive and in the used part of a folder.
        QVERIFY(writeFile(game("layered/Engine/data/user.ini"), "not used, not hashed\n"));
        r = run({QStringLiteral("verify"), QStringLiteral("layered"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY(writeFile(game("layered/Engine/tool.sh"), "echo changed\n"));
        r = run({QStringLiteral("verify"), QStringLiteral("layered"), QStringLiteral("--json")});
        QVERIFY(r.rc != 0);
        QCOMPARE(r.obj().value(QLatin1String("layers")).toArray().at(2).toObject().value(QLatin1String("contentMatch")).toBool(true), false);
        QVERIFY(writeFile(game("layered/Engine/tool.sh"), "echo tool\n"));
        QVERIFY(write7z(game("layered/patch.7z"), {{"app/data/LEVEL.DAT", "other"}, {"app/README.TXT", "patch readme"}}));
        r = run({QStringLiteral("verify"), QStringLiteral("layered"), QStringLiteral("--json")});
        QVERIFY(r.rc != 0);
        l1 = r.obj().value(QLatin1String("layers")).toArray().at(1).toObject();
        QCOMPARE(l1.value(QLatin1String("match")).toBool(true), false);
        QCOMPARE(l1.value(QLatin1String("contentMatch")).toBool(true), false);
        QCOMPARE(l1.value(QLatin1String("repacked")).toBool(true), false);
        QVERIFY(write7z(game("layered/patch.7z"), patchFiles));
    }

    // A shared config folder that goes away: the library and kept builds
    // work from the local copy, and the saves made meanwhile go back after.
    void localCopyOffline()
    {
        const QString base = m_tmp.filePath(QStringLiteral("lc"));
        const QString nas = base + QStringLiteral("/nas");
        const QString folder = nas + QStringLiteral("/games/save");
        const QHash<QString, QString> env{{QStringLiteral("XDG_CONFIG_HOME"), base + QStringLiteral("/config")},
                                          {QStringLiteral("XDG_CACHE_HOME"), base + QStringLiteral("/cache")}};
        const auto lc = [&](const QStringList &args) { return run(args, {}, 30000, env); };
        const auto title = [&] {
            return QJsonDocument::fromJson(readFile(folder + QStringLiteral("/trebucket.json"))).object().value(QLatin1String("title")).toString();
        };
        QVERIFY(write7z(folder + QStringLiteral("/base.7z"),
                        {{"run.sh", "#!/bin/sh\nmkdir -p saves\nn=$(cat saves/n 2>/dev/null || echo 0); echo $((n+1)) > saves/n\n", 0755}}));
        QVERIFY(writeFile(folder + QStringLiteral("/trebucket.json"), R"({"schema":1,"id":"save","title":"Save",
            "versions":[{"id":"main","runner":"native","executable":"./run.sh","keepBuild":true,
              "source":{"type":"layers","layers":[{"path":"base.7z"}]}}]})"));
        Run r = lc({QStringLiteral("sync"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 2);
        QCOMPARE(r.errObj().value(QLatin1String("error")).toString(), QStringLiteral("no_local_copy"));
        r = lc({QStringLiteral("config"), QStringLiteral("dir"), nas, QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = lc({QStringLiteral("add"), folder, QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = lc({QStringLiteral("launch"), QStringLiteral("save"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        const QString saved = folder + QStringLiteral("/data/main/files/saves/n");
        QCOMPARE(readFile(saved), QByteArray("1\n"));
        QVERIFY(writeFile(nas + QStringLiteral("/kiosk.ada.json"), R"({"columns":7})"));   // a profile's kiosk prefs
        r = lc({QStringLiteral("sync"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0 && r.obj().value(QLatin1String("errors")).toArray().isEmpty(), (r.out + r.err).constData());
        const QString copy = base + QStringLiteral("/config/trebucket/local_copy");
        QVERIFY(QFileInfo::exists(copy + QStringLiteral("/config/library.json")));
        QCOMPARE(readFile(copy + QStringLiteral("/config/kiosk.ada.json")), QByteArray(R"({"columns":7})"));
        const QStringList mirrors = QDir(copy + QStringLiteral("/games")).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        QCOMPARE(mirrors.size(), 1);
        const QString mirror = copy + QStringLiteral("/games/") + mirrors.first() + QStringLiteral("/game");
        QCOMPARE(readFile(mirror + QStringLiteral("/data/main/files/saves/n")), QByteArray("1\n"));

        // The NAS goes away.
        QVERIFY(QFile::rename(nas, nas + QStringLiteral(".away")));
        r = lc({QStringLiteral("config"), QStringLiteral("--json")});
        QCOMPARE(r.obj().value(QLatin1String("localCopy")).toObject().value(QLatin1String("offline")).toBool(), true);
        QCOMPARE(r.obj().value(QLatin1String("dir")).toString(), copy + QStringLiteral("/config"));
        r = lc({QStringLiteral("list"), QStringLiteral("--json")});
        QCOMPARE(r.arr().size(), 1);
        QCOMPARE(r.arr().at(0).toObject().value(QLatin1String("offline")).toBool(), true);
        QCOMPARE(r.arr().at(0).toObject().value(QLatin1String("title")).toString(), QStringLiteral("Save"));
        r = lc({QStringLiteral("list")});
        QVERIFY2(r.out.contains("[offline]") && r.err.contains("cannot be reached"), (r.out + r.err).constData());
        r = lc({QStringLiteral("launch"), QStringLiteral("save"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY2(QJsonDocument(r.obj().value(QLatin1String("warnings")).toArray()).toJson().contains("is offline"), r.out.constData());
        QCOMPARE(readFile(mirror + QStringLiteral("/data/main/files/saves/n")), QByteArray("2\n"));
        // The config folder cannot be switched meanwhile.
        r = lc({QStringLiteral("config"), QStringLiteral("dir"), base + QStringLiteral("/elsewhere")});
        QVERIFY(r.rc != 0);
        QVERIFY(!QFileInfo::exists(base + QStringLiteral("/elsewhere")));
        // The same file changed offline and on the NAS.
        r = lc({QStringLiteral("set"), QStringLiteral("save"), QStringLiteral("title"), QStringLiteral("Offline")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        {
            const QString f = nas + QStringLiteral(".away/games/save/trebucket.json");
            QVERIFY(writeFile(f, readFile(f).replace("\"title\":\"Save\"", "\"title\":\"Shared\"")));
        }

        // Back: the saves and play time go to the NAS, the title conflicts.
        QVERIFY(QFile::rename(nas + QStringLiteral(".away"), nas));
        r = lc({QStringLiteral("sync"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QCOMPARE(readFile(saved), QByteArray("2\n"));
        const QJsonObject stats = QJsonDocument::fromJson(readFile(folder + QStringLiteral("/stats.json"))).object();
        QCOMPARE(stats.value(QLatin1String("versions")).toObject().value(QLatin1String("main")).toObject()
                     .value(QLatin1String("launches")).toInt(), 2);
        QCOMPARE(QDir(folder + QStringLiteral("/logs")).entryList(QDir::Files).size() >= 2, true);
        QVERIFY(!QFileInfo::exists(mirror + QStringLiteral("/logs")));
        const QJsonArray cs = r.obj().value(QLatin1String("conflicts")).toArray();
        QCOMPARE(cs.size(), 1);
        QCOMPARE(cs.at(0).toObject().value(QLatin1String("file")).toString(), folder + QStringLiteral("/trebucket.json"));
        QCOMPARE(title(), QStringLiteral("Shared"));
        r = lc({QStringLiteral("sync"), QStringLiteral("status"), QStringLiteral("--json")});
        QCOMPARE(r.obj().value(QLatin1String("configOnline")).toBool(), true);
        QCOMPARE(r.obj().value(QLatin1String("conflicts")).toArray().size(), 1);
        r = lc({QStringLiteral("sync"), QStringLiteral("resolve"), QStringLiteral("1")});
        QCOMPARE(r.rc, 2);  // --use-local or --keep
        r = lc({QStringLiteral("sync"), QStringLiteral("resolve"), QStringLiteral("1"), QStringLiteral("--use-local"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QCOMPARE(title(), QStringLiteral("Offline"));
        QVERIFY(!QFileInfo::exists(cs.at(0).toObject().value(QLatin1String("copy")).toString()));
        r = lc({QStringLiteral("sync"), QStringLiteral("status"), QStringLiteral("--json")});
        QCOMPARE(r.obj().value(QLatin1String("conflicts")).toArray().size(), 0);

        // Online again: the next session starts from the NAS's saves.
        r = lc({QStringLiteral("launch"), QStringLiteral("save"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QCOMPARE(readFile(saved), QByteArray("3\n"));
        QCOMPARE(readFile(mirror + QStringLiteral("/data/main/files/saves/n")), QByteArray("3\n"));
    }

    // keepBuild: the work dir stays, is reused, and is rebuilt only when a
    // source changes; `build` lists, rebuilds and removes it.
    void keptBuild()
    {
        QVERIFY(write7z(game("kept/base.7z"), {{"run.sh", "#!/bin/sh\n"
                                                         "n=$(cat count 2>/dev/null || echo 0); echo $((n+1)) > count\n"
                                                         "sh Tools/tool.sh > seen.txt\n",
                                                0755}}));
        QVERIFY(writeFile(game("kept/Tools/tool.sh"), "echo one\n"));
        QVERIFY(writeFile(game("kept/Tools/user.log"), "log\n"));
        QVERIFY(writeFile(game("kept/trebucket.json"), R"({"schema":1,"id":"kept","title":"Kept",
            "versions":[{"id":"main","runner":"native","executable":"./run.sh","keepBuild":true,
              "source":{"type":"layers","layers":[{"path":"base.7z"},{"path":"Tools","into":"Tools","track":["tool.sh"]}]}}]})"));
        Run r = run({QStringLiteral("add"), game("kept"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("validate"), QStringLiteral("kept"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0 && !r.out.contains("warning"), r.out.constData());

        const QString dir = m_tmp.filePath(QStringLiteral("XDG_CACHE_HOME/trebucket/run/kept@main"));
        // How the last launch got its work dir, from its log.
        const auto launch = [&]() -> QString {
            const Run l = run({QStringLiteral("launch"), QStringLiteral("kept"), QStringLiteral("--json")});
            if (l.rc != 0)
                return QStringLiteral("rc %1: %2").arg(l.rc).arg(QString::fromUtf8(l.out + l.err));
            // Launches in the same second share a log: read the last one.
            QByteArray log = readFile(l.obj().value(QLatin1String("log")).toString());
            log = log.mid(log.lastIndexOf(": Kept (kept), version main"));
            if (log.contains("using the kept build"))
                return QStringLiteral("reused");
            if (log.contains("building ") && log.contains(": "))
                return QStringLiteral("built");
            return QString::fromUtf8(log);
        };
        QCOMPARE(launch(), QStringLiteral("built"));
        QVERIFY(QFileInfo(dir).isDir());
        QVERIFY(QFileInfo::exists(dir + QStringLiteral(".build.json")));
        QVERIFY(!QFileInfo::exists(dir + QStringLiteral(".session.json")));
        QCOMPARE(launch(), QStringLiteral("reused"));
        // The game's own files stay in the build, its saves in the data dir.
        QCOMPARE(readFile(dir + QStringLiteral("/count")), QByteArray("2\n"));

        // Untracked files of a folder layer do not count; tracked ones do.
        QVERIFY(writeFile(game("kept/Tools/user.log"), "more log\n"));
        QCOMPARE(launch(), QStringLiteral("reused"));
        QVERIFY(writeFile(game("kept/Tools/tool.sh"), "echo two\n"));
        QCOMPARE(launch(), QStringLiteral("built"));
        QCOMPARE(readFile(dir + QStringLiteral("/seen.txt")), QByteArray("two\n"));
        // The saves came back from the data dir after the rebuild.
        QCOMPARE(readFile(dir + QStringLiteral("/count")), QByteArray("4\n"));

        // A missing source: a warning, and the old build is launched.
        QVERIFY(QFile::rename(game("kept/base.7z"), game("kept/base.7z.away")));
        r = run({QStringLiteral("launch"), QStringLiteral("kept"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY2(r.obj().value(QLatin1String("warnings")).toArray().first().toString().contains(
                     QLatin1String("launching the kept build")),
                 r.out.constData());
        QVERIFY(QFile::rename(game("kept/base.7z.away"), game("kept/base.7z")));
        QCOMPARE(launch(), QStringLiteral("reused"));

        r = run({QStringLiteral("build"), QStringLiteral("list"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        // Earlier tests may have left builds of their own.
        QJsonObject b;
        for (const QJsonValue &x : r.obj().value(QLatin1String("builds")).toArray())
            if (x.toObject().value(QLatin1String("game")).toString() == QLatin1String("kept"))
                b = x.toObject();
        QCOMPARE(b.value(QLatin1String("status")).toString(), QStringLiteral("current"));
        QCOMPARE(b.value(QLatin1String("dir")).toString(), dir);

        r = run({QStringLiteral("build"), QStringLiteral("rebuild"), QStringLiteral("kept"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QCOMPARE(r.obj().value(QLatin1String("built")).toBool(), true);
        QCOMPARE(readFile(dir + QStringLiteral("/count")), QByteArray("6\n"));  // six launches; a rebuild does not start it
        r = run({QStringLiteral("build"), QStringLiteral("rebuild"), QStringLiteral("alpha"), QStringLiteral("--json")});
        QVERIFY(r.rc != 0);

        // Prune by the last launch; remove.
        for (const char *bad : {"7x", "-1", "99999d", "w"})
            QVERIFY(run({QStringLiteral("config"), QStringLiteral("build-expiry"), QLatin1String(bad)}).rc != 0);
        // An older config's months are read as days.
        const QString conf = run({QStringLiteral("config"), QStringLiteral("--json")}).obj().value(QLatin1String("settings")).toString();
        QVERIFY(!conf.isEmpty());
        QSettings(conf, QSettings::IniFormat).setValue(QStringLiteral("archive/buildExpiryMonths"), 3);
        r = run({QStringLiteral("config"), QStringLiteral("--json")});
        QCOMPARE(r.obj().value(QLatin1String("buildExpiryDays")).toInt(), 91);
        r = run({QStringLiteral("config"), QStringLiteral("build-expiry"), QStringLiteral("2w"), QStringLiteral("--json")});
        QCOMPARE(r.obj().value(QLatin1String("buildExpiryDays")).toInt(), 14);
        {
            const QSettings cs(conf, QSettings::IniFormat);
            QVERIFY(!cs.contains(QStringLiteral("archive/buildExpiryMonths")));
            QCOMPARE(cs.value(QStringLiteral("archive/buildExpiryDays")).toInt(), 14);
        }
        r = run({QStringLiteral("build"), QStringLiteral("prune"), QStringLiteral("--json")});
        QCOMPARE(r.obj().value(QLatin1String("days")).toInt(), 14);
        QVERIFY(r.obj().value(QLatin1String("removed")).toArray().isEmpty());
        r = run({QStringLiteral("config"), QStringLiteral("build-expiry"), QStringLiteral("30d")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY2(r.out.contains("1 month"), r.out.constData());
        r = run({QStringLiteral("build"), QStringLiteral("prune"), QStringLiteral("--json")});
        QVERIFY(r.obj().value(QLatin1String("removed")).toArray().isEmpty());
        {
            QJsonObject rec = QJsonDocument::fromJson(readFile(dir + QStringLiteral(".build.json"))).object();
            rec.insert(QStringLiteral("lastLaunch"), QDateTime::currentDateTime().addDays(-31).toString(Qt::ISODate));
            QVERIFY(writeFile(dir + QStringLiteral(".build.json"), QJsonDocument(rec).toJson()));
        }
        r = run({QStringLiteral("build"), QStringLiteral("prune"), QStringLiteral("--dry-run"), QStringLiteral("--json")});
        QCOMPARE(r.obj().value(QLatin1String("removed")).toArray(), QJsonArray{dir});
        QVERIFY(QFileInfo(dir).isDir());
        r = run({QStringLiteral("build"), QStringLiteral("prune"), QStringLiteral("--json")});
        QCOMPARE(r.obj().value(QLatin1String("removed")).toArray(), QJsonArray{dir});
        QVERIFY(!QFileInfo::exists(dir));
        r = run({QStringLiteral("config"), QStringLiteral("build-expiry"), QStringLiteral("0")});
        QVERIFY(r.rc == 0);

        QCOMPARE(launch(), QStringLiteral("built"));
        r = run({QStringLiteral("build"), QStringLiteral("remove"), QStringLiteral("--all")});
        QCOMPARE(r.rc, 2);
        QVERIFY(QFileInfo(dir).isDir());
        r = run({QStringLiteral("build"), QStringLiteral("remove"), QStringLiteral("kept"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QCOMPARE(r.obj().value(QLatin1String("removed")).toArray().size(), 1);
        QVERIFY(!QFileInfo::exists(dir));
        QVERIFY(!QFileInfo::exists(dir + QStringLiteral(".build.json")));
        r = run({QStringLiteral("build"), QStringLiteral("remove"), QStringLiteral("kept"), QStringLiteral("--json")});
        QVERIFY(r.rc != 0);
        QCOMPARE(launch(), QStringLiteral("built"));
        r = run({QStringLiteral("build"), QStringLiteral("remove"), QStringLiteral("--all"), QStringLiteral("--yes"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY(!QFileInfo::exists(dir));

        // New archive versions keep their build unless told not to.
        QVERIFY(QDir().mkpath(game("kept2")));
        QVERIFY(QFile::copy(game("kept/base.7z"), game("kept2/base.7z")));
        r = run({QStringLiteral("new"), game("kept2"), QStringLiteral("--title"), QStringLiteral("Kept 2"),
                 QStringLiteral("--source"), QStringLiteral("base.7z"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("get"), QStringLiteral("kept-2"), QStringLiteral("versions.main.keepBuild")});
        QCOMPARE(r.out.trimmed(), QByteArray("true"));
        r = run({QStringLiteral("version"), QStringLiteral("add"), QStringLiteral("kept-2:b"), QStringLiteral("--no-keep-build"),
                 QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("get"), QStringLiteral("kept-2"), QStringLiteral("versions.b.keepBuild")});
        QCOMPARE(r.out.trimmed(), QByteArray("false"));
        r = run({QStringLiteral("set"), QStringLiteral("kept-2"), QStringLiteral("versions.main.keepBuild"), QStringLiteral("--delete")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("version"), QStringLiteral("add"), QStringLiteral("kept-2:c"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("get"), QStringLiteral("kept-2"), QStringLiteral("versions.c.keepBuild")});
        QCOMPARE(r.out.trimmed(), QByteArray("true"));
        QVERIFY(QDir().mkpath(game("plain")));
        r = run({QStringLiteral("new"), game("plain"), QStringLiteral("--title"), QStringLiteral("Plain"),
                 QStringLiteral("--source"), QStringLiteral("x.zip"), QStringLiteral("--no-keep-build"), QStringLiteral("--force"),
                 QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("get"), QStringLiteral("plain"), QStringLiteral("versions.main.keepBuild")});
        QCOMPARE(r.out.trimmed(), QByteArray("false"));

        // Out of the way of the tests after this one (verify --all).
        for (const char *id : {"kept", "kept-2", "plain"})
            QCOMPARE(run({QStringLiteral("remove"), QString::fromLatin1(id), QStringLiteral("--json")}).rc, 0);
    }

    // A layer unpacked by an outside program: its own `extractor`, or the
    // one set for its extension; the output is laid in like a folder layer.
    void extractorLayer()
    {
        // The "archive" is a script that writes the files; sh is the extractor.
        const QByteArray pack = "mkdir -p \"$1/top/sub\"\n"
                                "printf '#!/bin/sh\\nn=$(cat count 2>/dev/null || echo 0); echo $((n+1)) > count\\n' > \"$1/top/run.sh\"\n"
                                "chmod 755 \"$1/top/run.sh\"\n"
                                "echo data > \"$1/top/sub/a.txt\"\n";
        QVERIFY(writeFile(game("unpacked/pack.xyz"), pack));
        QVERIFY(writeFile(game("unpacked/pack.xyzz"), pack));
        QVERIFY(writeFile(game("unpacked/trebucket.json"), R"({"schema":1,"id":"unpacked","title":"Unpacked",
            "versions":[{"id":"main","runner":"native","executable":"./run.sh","keepBuild":true,
              "source":{"type":"layers","layers":[{"path":"pack.xyz","extractor":["sh","{in}","{out}"],"strip":1}]}},
              {"id":"temp","runner":"native","executable":"./top/run.sh","keepBuild":false,
              "source":{"type":"archive","path":"pack.xyz","extractor":["sh","{in}","{out}"]}},
              {"id":"bad","runner":"native","executable":"./run.sh","keepBuild":false,
              "source":{"type":"layers","layers":[{"path":"pack.xyz","extractor":["sh","-c","exit 3","sh","{in}","{out}"]}]}},
              {"id":"conf","runner":"native","executable":"./run.sh","keepBuild":false,
              "source":{"type":"layers","layers":[{"path":"pack.xyzz","strip":1}]}}]})"));
        // Without the config the last layer is a folder that is not there.
        Run r = run({QStringLiteral("add"), game("unpacked"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("validate"), QStringLiteral("unpacked"), QStringLiteral("--json")});
        QVERIFY2(r.out.contains("folder") && r.out.contains("pack.xyzz"), r.out.constData());

        r = run({QStringLiteral("config"), QStringLiteral("extractor"), QStringLiteral(".xyzz"), QStringLiteral("--"),
                 QStringLiteral("sh"), QStringLiteral("{in}")});
        QVERIFY(r.rc != 0);   // no {out}
        r = run({QStringLiteral("config"), QStringLiteral("extractor"), QStringLiteral(".XYZZ"), QStringLiteral("--"),
                 QStringLiteral("sh"), QStringLiteral("{in}"), QStringLiteral("{out}")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("config"), QStringLiteral("extractor"), QStringLiteral("--json")});
        QCOMPARE(r.obj().value(QLatin1String("xyzz")).toArray(),
                 (QJsonArray{QStringLiteral("sh"), QStringLiteral("{in}"), QStringLiteral("{out}")}));
        r = run({QStringLiteral("validate"), QStringLiteral("unpacked"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0 && !r.out.contains("warning"), r.out.constData());

        const QString dir = m_tmp.filePath(QStringLiteral("XDG_CACHE_HOME/trebucket/run/unpacked@main"));
        const auto launch = [&](const char *version) -> QString {
            const Run l = run({QStringLiteral("launch"), QStringLiteral("unpacked:") + QLatin1String(version), QStringLiteral("--json")});
            if (l.rc != 0)
                return QStringLiteral("rc %1: %2").arg(l.rc).arg(QString::fromUtf8(l.out + l.err));
            QByteArray log = readFile(l.obj().value(QLatin1String("log")).toString());
            log = log.mid(log.lastIndexOf(": Unpacked (unpacked), version "));
            if (log.contains("using the kept build"))
                return QStringLiteral("reused");
            if (log.contains("] unpacked "))
                return QStringLiteral("unpacked");
            return QString::fromUtf8(log);
        };
        QCOMPARE(launch("main"), QStringLiteral("unpacked"));
        QCOMPARE(readFile(dir + QStringLiteral("/sub/a.txt")), QByteArray("data\n"));
        QCOMPARE(readFile(dir + QStringLiteral("/count")), QByteArray("1\n"));
        QCOMPARE(launch("main"), QStringLiteral("reused"));
        QCOMPARE(readFile(dir + QStringLiteral("/count")), QByteArray("2\n"));
        // Another command is another build.
        r = run({QStringLiteral("set"), QStringLiteral("unpacked"), QStringLiteral("versions.main.source.layers.0.extractor"),
                 QStringLiteral(R"(["sh","-e","{in}","{out}"])")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QCOMPARE(launch("main"), QStringLiteral("unpacked"));
        // A changed file too.
        QVERIFY(writeFile(game("unpacked/pack.xyz"), pack + "echo more > \"$1/top/b.txt\"\n"));
        QCOMPARE(launch("main"), QStringLiteral("unpacked"));
        QCOMPARE(readFile(dir + QStringLiteral("/b.txt")), QByteArray("more\n"));

        // Archive source, temporary work dir; the extension's command.
        QCOMPARE(launch("temp"), QStringLiteral("unpacked"));
        QCOMPARE(launch("conf"), QStringLiteral("unpacked"));
        const QString bad = launch("bad");
        QVERIFY2(bad.contains("could not unpack pack.xyz"), qPrintable(bad));
        // Nothing left behind in the work root.
        const QStringList left = QDir(QFileInfo(dir).absolutePath()).entryList({QStringLiteral(".tb-unpack-*")},
                                                                                QDir::AllEntries | QDir::Hidden);
        QVERIFY2(left.isEmpty(), qPrintable(left.join(QLatin1Char(' '))));

        // verify: the sha256 only.
        r = run({QStringLiteral("verify"), QStringLiteral("unpacked:main"), QStringLiteral("--store"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        const QJsonObject l0 = r.obj().value(QLatin1String("layers")).toArray().at(0).toObject();
        QVERIFY(l0.value(QLatin1String("test")).isNull());
        QCOMPARE(l0.value(QLatin1String("extractor")).toArray().size(), 4);
        r = run({QStringLiteral("get"), QStringLiteral("unpacked"), QStringLiteral("versions.main.source.layers.0.sha256")});
        QCOMPARE(r.out.trimmed().size(), 64);
        r = run({QStringLiteral("get"), QStringLiteral("unpacked"), QStringLiteral("versions.main.source.layers.0.contentHash")});
        QVERIFY(r.rc != 0);
        QVERIFY(writeFile(game("unpacked/pack.xyz"), pack));
        r = run({QStringLiteral("verify"), QStringLiteral("unpacked:main"), QStringLiteral("--json")});
        QVERIFY2(r.rc != 0 && !r.obj().value(QLatin1String("ok")).toBool(true), r.out.constData());

        r = run({QStringLiteral("config"), QStringLiteral("extractor"), QStringLiteral(".xyzz"), QStringLiteral("--delete")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY(run({QStringLiteral("config"), QStringLiteral("extractor"), QStringLiteral(".xyzz")}).rc != 0);
        QCOMPARE(run({QStringLiteral("remove"), QStringLiteral("unpacked"), QStringLiteral("--json")}).rc, 0);
    }

    // Profiles: the first gets the shared data, each has its own data dirs,
    // stats and run lock, and switching on one machine reuses the kept
    // build (the other profile's changes restored from the sources).
    void profiles()
    {
        QVERIFY(write7z(game("prof/base.7z"), {{"run.sh", "#!/bin/sh\n"
                                                         "mkdir -p SAVE && echo \"$(cat SAVE/n 2>/dev/null)x\" > SAVE/n\n"
                                                         "echo \"$1 $TREBUCKET_PROFILE\" > who.txt\n"
                                                         "echo changed > data.dat\n",
                                                0755},
                                               {"data.dat", "original"}}));
        QVERIFY(writeFile(game("prof/trebucket.json"), R"({"schema":1,"id":"prof","title":"Prof",
            "versions":[{"id":"main","runner":"native","executable":"./run.sh","arguments":["{profile}"],"keepBuild":true,
              "source":{"type":"archive","path":"base.7z"}}]})"));
        Run r = run({QStringLiteral("add"), game("prof"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        const auto launch = [&](const QString &profile = QString()) -> QString {
            QStringList args{QStringLiteral("launch"), QStringLiteral("prof"), QStringLiteral("--json")};
            if (!profile.isEmpty())
                args << QStringLiteral("--profile") << profile;
            const Run l = run(args);
            if (l.rc != 0)
                return QStringLiteral("rc %1: %2").arg(l.rc).arg(QString::fromUtf8(l.out + l.err));
            QByteArray log = readFile(l.obj().value(QLatin1String("log")).toString());
            log = log.mid(log.lastIndexOf(": Prof (prof), version main"));
            return log.contains("using the kept build") ? QStringLiteral("reused") : QStringLiteral("built");
        };
        const QString data = game("prof/data/main");
        const QString build = m_tmp.filePath(QStringLiteral("XDG_CACHE_HOME/trebucket/run/prof@main"));

        r = run({QStringLiteral("profile"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QVERIFY(r.obj().value(QLatin1String("profiles")).toArray().isEmpty());
        QCOMPARE(launch(), QStringLiteral("built"));
        QCOMPARE(readFile(data + QStringLiteral("/files/SAVE/n")), QByteArray("x\n"));
        QCOMPARE(readFile(build + QStringLiteral("/who.txt")), QByteArray(" \n"));
        QVERIFY(QFileInfo::exists(game("prof/stats.json")));

        // The first profile takes the shared data.
        r = run({QStringLiteral("profile"), QStringLiteral("add"), QStringLiteral("Ada"), QStringLiteral("--dry-run"),
                 QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY(!r.obj().value(QLatin1String("moved")).toArray().isEmpty());
        QVERIFY(!QFileInfo::exists(m_tmp.filePath(QStringLiteral("XDG_CONFIG_HOME/trebucket/profiles.json"))));
        r = run({QStringLiteral("profile"), QStringLiteral("add"), QStringLiteral("Ada"), QStringLiteral("--password-stdin"),
                 QStringLiteral("--json")},
                "secret\n");
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QCOMPARE(r.obj().value(QLatin1String("id")).toString(), QStringLiteral("ada"));
        QVERIFY(r.obj().value(QLatin1String("admin")).toBool());
        QVERIFY(r.obj().value(QLatin1String("password")).toBool());
        QCOMPARE(readFile(data + QStringLiteral("/ada/files/SAVE/n")), QByteArray("x\n"));
        QVERIFY(!QFileInfo::exists(data + QStringLiteral("/files")));
        QVERIFY(QFileInfo::exists(game("prof/stats.ada.json")));
        QVERIFY(!QFileInfo::exists(game("prof/stats.json")));
        const QByteArray stored = readFile(m_tmp.filePath(QStringLiteral("XDG_CONFIG_HOME/trebucket/profiles.json")));
        QVERIFY(stored.contains("pbkdf2-sha256$"));
        QVERIFY(!stored.contains("secret"));
        QCOMPARE(run({QStringLiteral("profile"), QStringLiteral("add"), QStringLiteral("ada")}).rc, 5);  // taken

        // One profile is used without asking.
        r = run({QStringLiteral("profile"), QStringLiteral("--json")});
        QCOMPARE(r.obj().value(QLatin1String("current")).toString(), QStringLiteral("ada"));
        QCOMPARE(r.obj().value(QLatin1String("source")).toString(), QStringLiteral("only"));
        QCOMPARE(launch(), QStringLiteral("reused"));
        QCOMPARE(readFile(data + QStringLiteral("/ada/files/SAVE/n")), QByteArray("xx\n"));
        QCOMPARE(readFile(build + QStringLiteral("/who.txt")), QByteArray("ada ada\n"));

        // Two: nothing launches until one is picked.
        r = run({QStringLiteral("profile"), QStringLiteral("add"), QStringLiteral("Grace"), QStringLiteral("--id"),
                 QStringLiteral("bo"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY(r.obj().value(QLatin1String("moved")).toArray().isEmpty());
        QVERIFY(!r.obj().value(QLatin1String("admin")).toBool());
        r = run({QStringLiteral("launch"), QStringLiteral("prof"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 2);
        QCOMPARE(r.errObj().value(QLatin1String("error")).toString(), QStringLiteral("no_profile"));
        QCOMPARE(run({QStringLiteral("data"), QStringLiteral("prof")}).rc, 2);
        QCOMPARE(run({QStringLiteral("launch"), QStringLiteral("prof"), QStringLiteral("--profile"), QStringLiteral("nobody")}).rc, 2);

        // Another profile on the same machine: the kept build is reused, the
        // other profile's changes are undone from the sources.
        QCOMPARE(launch(QStringLiteral("Grace")), QStringLiteral("reused"));
        QCOMPARE(readFile(data + QStringLiteral("/bo/files/SAVE/n")), QByteArray("x\n"));
        QCOMPARE(readFile(data + QStringLiteral("/ada/files/SAVE/n")), QByteArray("xx\n"));
        QCOMPARE(readFile(build + QStringLiteral("/who.txt")), QByteArray("bo bo\n"));
        QVERIFY(QFileInfo::exists(game("prof/stats.bo.json")));

        r = run({QStringLiteral("profile"), QStringLiteral("use"), QStringLiteral("ada"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY(readFile(m_tmp.filePath(QStringLiteral("XDG_CONFIG_HOME/trebucket/trebucket.conf"))).contains("profile=ada"));
        QCOMPARE(launch(), QStringLiteral("reused"));
        QCOMPARE(readFile(data + QStringLiteral("/ada/files/SAVE/n")), QByteArray("xxx\n"));
        QCOMPARE(readFile(build + QStringLiteral("/data.dat")), QByteArray("changed\n"));

        // Bo plays on another machine: Ada can still play here; Bo cannot.
        QVERIFY(writeFile(game("prof/.trebucket.bo.lock"),
                          QStringLiteral(R"({"version":"main","profile":"bo","pid":4242,"started":"2026-11-02T10:00:00",)"
                                         R"("host":"otherbox","machine":"feedface","token":"t","beat":%1})")
                              .arg(QDateTime::currentSecsSinceEpoch() - 5)
                              .toUtf8()));
        r = run({QStringLiteral("launch"), QStringLiteral("prof"), QStringLiteral("--profile"), QStringLiteral("bo"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 4);
        QVERIFY2((r.out + r.err).contains("for bo on otherbox"), (r.out + r.err).constData());
        QCOMPARE(launch(), QStringLiteral("reused"));
        QCOMPARE(run({QStringLiteral("profile"), QStringLiteral("remove"), QStringLiteral("bo"), QStringLiteral("--yes")}).rc, 4);
        QCOMPARE(run({QStringLiteral("remove"), QStringLiteral("prof")}).rc, 4);
        QVERIFY(QFile::remove(game("prof/.trebucket.bo.lock")));

        // Rename, admin, passwords.
        r = run({QStringLiteral("profile"), QStringLiteral("rename"), QStringLiteral("bo"), QStringLiteral("Bobby"), QStringLiteral("--json")});
        QCOMPARE(r.obj().value(QLatin1String("name")).toString(), QStringLiteral("Bobby"));
        QCOMPARE(run({QStringLiteral("profile"), QStringLiteral("admin"), QStringLiteral("ada"), QStringLiteral("--off")}).rc, 5);
        QCOMPARE(run({QStringLiteral("profile"), QStringLiteral("remove"), QStringLiteral("ada"), QStringLiteral("--yes")}).rc, 5);
        QCOMPARE(run({QStringLiteral("profile"), QStringLiteral("passwd"), QStringLiteral("bobby")}, "pw\n").rc, 0);
        r = run({QStringLiteral("profile"), QStringLiteral("--json")});
        for (const QJsonValue &p : r.obj().value(QLatin1String("profiles")).toArray())
            QVERIFY(p.toObject().value(QLatin1String("password")).toBool());

        // The other profile's data stays; the last one's becomes everyone's.
        QCOMPARE(run({QStringLiteral("profile"), QStringLiteral("remove"), QStringLiteral("bobby")}).rc, 2);
        r = run({QStringLiteral("profile"), QStringLiteral("remove"), QStringLiteral("bobby"), QStringLiteral("--yes"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY(!r.obj().value(QLatin1String("notes")).toArray().isEmpty());
        QVERIFY(QFileInfo::exists(data + QStringLiteral("/bo/files/SAVE/n")));
        r = run({QStringLiteral("profile"), QStringLiteral("remove"), QStringLiteral("ada"), QStringLiteral("--yes"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QCOMPARE(readFile(data + QStringLiteral("/files/SAVE/n")), QByteArray("xxxx\n"));
        QVERIFY(!QFileInfo::exists(data + QStringLiteral("/ada")));
        QVERIFY(QFileInfo::exists(game("prof/stats.json")));
        QVERIFY(!readFile(m_tmp.filePath(QStringLiteral("XDG_CONFIG_HOME/trebucket/trebucket.conf"))).contains("profile=ada"));
        QCOMPARE(launch(), QStringLiteral("reused"));
        QCOMPARE(readFile(data + QStringLiteral("/files/SAVE/n")), QByteArray("xxxxx\n"));

        QCOMPARE(run({QStringLiteral("build"), QStringLiteral("remove"), QStringLiteral("prof")}).rc, 0);
        QCOMPARE(run({QStringLiteral("remove"), QStringLiteral("prof")}).rc, 0);
    }

    void verifySharedArchive()
    {
        // One archive used by four versions: a plain archive version, a
        // layer with the same mapping, a layer that takes only part of it,
        // and a version that pins another sha256 on purpose.
        QVERIFY(write7z(game("shared/game.7z"), {{"a.txt", "a"}, {"b.txt", "b"}}));
        QVERIFY(writeFile(game("shared/trebucket.json"), R"({"schema":1,"id":"shared","title":"Shared",
            "versions":[
              {"id":"one","runner":"native","executable":"./x","source":{"type":"archive","path":"game.7z"}},
              {"id":"two","runner":"native","executable":"./x","source":{"type":"layers","layers":[{"path":"game.7z"}]}},
              {"id":"part","runner":"native","executable":"./x","source":{"type":"layers","layers":[{"path":"game.7z","include":["a.txt"]}]}},
              {"id":"pinned","runner":"native","executable":"./x","source":{"type":"archive","path":"game.7z",
                 "sha256":"0000000000000000000000000000000000000000000000000000000000000000"}}]})"));
        QCOMPARE(run({QStringLiteral("add"), game("shared")}).rc, 0);
        Run r = run({QStringLiteral("verify"), QStringLiteral("shared:one"), QStringLiteral("--store"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        const QStringList also = [&] {
            QStringList l;
            for (const QJsonValue &x : r.obj().value(QLatin1String("alsoStoredFor")).toArray())
                l << x.toString();
            return l;
        }();
        QCOMPARE(also, (QStringList{QStringLiteral("two"), QStringLiteral("part"), QStringLiteral("pinned")}));
        const auto get = [&](const char *path) {
            return run({QStringLiteral("get"), QStringLiteral("shared"), QLatin1String(path)}).out.trimmed();
        };
        const QByteArray sha = get("versions.one.source.sha256"), content = get("versions.one.source.contentHash");
        QCOMPARE(sha.size(), 64);
        QCOMPARE(get("versions.two.source.layers.0.sha256"), sha);
        QCOMPARE(get("versions.two.source.layers.0.contentHash"), content);
        QCOMPARE(get("versions.part.source.layers.0.sha256"), sha);
        QVERIFY(get("versions.part.source.layers.0.contentHash").size() != 64);   // other mapping
        QVERIFY(get("versions.pinned.source.sha256").startsWith("0000"));
        QVERIFY(get("versions.pinned.source.contentHash").size() == 64);           // was empty
        QCOMPARE(run({QStringLiteral("verify"), QStringLiteral("shared:two")}).rc, 0);

        // --all: every archive version in the library. "pinned" kept its
        // own sha256 but holds the same files (a repack: passes); with a
        // wrong content hash too it fails, alone.
        r = run({QStringLiteral("verify"), QStringLiteral("--all"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QCOMPARE(run({QStringLiteral("set"), QStringLiteral("shared"), QStringLiteral("versions.pinned.source.contentHash"),
                      QString(64, QLatin1Char('f'))}).rc, 0);
        r = run({QStringLiteral("verify"), QStringLiteral("--all"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 5);
        QJsonObject all = r.obj();
        QCOMPARE(all.value(QLatin1String("failed")).toInt(), 1);
        QHash<QString, QJsonObject> byName;
        for (const QJsonValue &x : all.value(QLatin1String("versions")).toArray())
            byName.insert(x[QLatin1String("game")].toString() + QLatin1Char(':') + x[QLatin1String("version")].toString(), x.toObject());
        QVERIFY(byName.value(QStringLiteral("shared:one")).value(QLatin1String("ok")).toBool());
        QVERIFY(byName.value(QStringLiteral("shared:one")).value(QLatin1String("pinned")).toBool());
        QVERIFY(!byName.value(QStringLiteral("shared:pinned")).value(QLatin1String("ok")).toBool());
        QVERIFY(byName.value(QStringLiteral("shared:pinned")).value(QLatin1String("problems")).toArray().at(0).toString().contains(QLatin1String("content mismatch")));
        QCOMPARE(all.value(QLatin1String("checked")).toInt(), byName.size());
        r = run({QStringLiteral("verify"), QStringLiteral("--all")});
        QVERIFY2(r.out.contains("shared:pinned: FAILED"), r.out.constData());
        QCOMPARE(run({QStringLiteral("verify"), QStringLiteral("--all"), QStringLiteral("--store")}).rc, 2);
        QCOMPARE(run({QStringLiteral("verify"), QStringLiteral("shared"), QStringLiteral("--all")}).rc, 2);
        QCOMPARE(run({QStringLiteral("remove"), QStringLiteral("shared")}).rc, 0);
    }

    void verifyDottedIds()
    {
        // Version ids with dots or only digits: --store goes to the version
        // with that id, not into another one through a dotted path.
        QVERIFY(write7z(game("dotted/game.7z"), {{"x", "#!/bin/sh\n", 0755}, {"a.txt", "a"}}));
        QVERIFY(write7z(game("dotted/demo.7z"), {{"x", "#!/bin/sh\n", 0755}, {"d.txt", "d"}}));
        QVERIFY(writeFile(game("dotted/trebucket.json"), R"({"schema":1,"id":"dotted","title":"Dotted",
            "versions":[
              {"id":"1.0","runner":"native","executable":"./x","source":{"type":"archive","path":"demo.7z"}},
              {"id":"1.1","runner":"native","executable":"./x","source":{"type":"layers","layers":[{"path":"demo.7z"}]}},
              {"id":"1","runner":"native","executable":"./x","source":{"type":"archive","path":"demo.7z"}},
              {"id":"1.3","runner":"native","executable":"./x","source":{"type":"layers","layers":[{"path":"game.7z"}]}}]})"));
        QCOMPARE(run({QStringLiteral("add"), game("dotted")}).rc, 0);
        Run r = run({QStringLiteral("verify"), QStringLiteral("dotted:1.3"), QStringLiteral("--store"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("validate"), QStringLiteral("dotted")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        const QJsonArray vs = QJsonDocument::fromJson(readFile(game("dotted/trebucket.json"))).object().value(QLatin1String("versions")).toArray();
        const auto src = [&](int i) { return vs.at(i).toObject().value(QLatin1String("source")).toObject(); };
        QCOMPARE(src(3).value(QLatin1String("layers")).toArray().at(0).toObject().value(QLatin1String("sha256")).toString().size(), 64);
        for (int i = 0; i < 3; ++i)
            QVERIFY2(!src(i).contains(QLatin1String("sha256")) && !src(i).value(QLatin1String("layers")).toArray().at(0).toObject().contains(QLatin1String("sha256")),
                     qPrintable(QString::number(i)));

        // The versions sharing demo.7z all get its hashes from one run.
        r = run({QStringLiteral("verify"), QStringLiteral("dotted:1"), QStringLiteral("--store"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QCOMPARE(r.obj().value(QLatin1String("alsoStoredFor")).toArray(), (QJsonArray{QStringLiteral("1.0"), QStringLiteral("1.1")}));
        QCOMPARE(run({QStringLiteral("validate"), QStringLiteral("dotted")}).rc, 0);
        QCOMPARE(run({QStringLiteral("get"), QStringLiteral("dotted"), QStringLiteral("versions.1.source.sha256")}).out.trimmed(),
                 run({QStringLiteral("get"), QStringLiteral("dotted"), QStringLiteral("versions.1.1.source.layers.0.sha256")}).out.trimmed());
        QCOMPARE(run({QStringLiteral("remove"), QStringLiteral("dotted")}).rc, 0);
    }

    void patchesMode()
    {
        // A text patch that changes one file and adds one, and a git binary
        // patch made with `git diff --no-index` (paths orig/ and mod/: strip 2).
        const QByteArray blob("\x00\x01\x02\xff\xfe" "binary\x00" "data", 16);
        const QByteArray blob2("\x00\x01\x02\xff\xfe" "patched\x00" "data!", 18);
        QVERIFY(write7z(game("patched/base.7z"), {{"run.sh", "#!/bin/sh\ncat Game.ini added.txt blob.bin > seen.txt\n", 0755},
                                                 {"Game.ini", "speed=1\nsound=on\n"},
                                                 {"blob.bin", blob}}));
        QVERIFY(writeFile(game("patched/patches/speed.patch"),
                          "--- a/Game.ini\n+++ b/Game.ini\n@@ -1,2 +1,2 @@\n-speed=1\n+speed=2\n sound=on\n"
                          "diff --git a/added.txt b/added.txt\nnew file mode 100644\n--- /dev/null\n+++ b/added.txt\n"
                          "@@ -0,0 +1 @@\n+hello\n"));
        QTemporaryDir src;
        QVERIFY(writeFile(src.filePath(QStringLiteral("orig/blob.bin")), blob));
        QVERIFY(writeFile(src.filePath(QStringLiteral("mod/blob.bin")), blob2));
        QProcess git;
        git.setWorkingDirectory(src.path());
        git.start(QStringLiteral("git"), {QStringLiteral("diff"), QStringLiteral("--no-index"), QStringLiteral("--binary"),
                                          QStringLiteral("orig/blob.bin"), QStringLiteral("mod/blob.bin")});
        QVERIFY(git.waitForFinished());
        const QByteArray binPatch = git.readAllStandardOutput();
        QVERIFY2(binPatch.contains("GIT binary patch"), binPatch.constData());
        QVERIFY(writeFile(game("patched/patches/blob.patch"), binPatch));
        // Paths match regardless of case; a file that is not there, or
        // context that does not match, fails.
        QVERIFY(writeFile(game("patched/patches/wrong-case.patch"),
                          "--- a/game.ini\n+++ b/game.ini\n@@ -1 +1 @@\n-speed=1\n+speed=3\n"));
        QVERIFY(writeFile(game("patched/patches/missing.patch"),
                          "--- a/nope.ini\n+++ b/nope.ini\n@@ -1 +1 @@\n-speed=1\n+speed=3\n"));
        QVERIFY(writeFile(game("patched/patches/stale.patch"),
                          "--- a/Game.ini\n+++ b/Game.ini\n@@ -1 +1 @@\n-speed=9\n+speed=3\n"));
        QVERIFY(writeFile(game("patched/trebucket.json"), R"({"schema":1,"id":"patched","title":"Patched",
            "versions":[{"id":"main","runner":"native","executable":"./run.sh",
              "source":{"type":"archive","path":"base.7z"},
              "patches":["patches/speed.patch",{"path":"patches/blob.patch","strip":2}]},
             {"id":"folded","runner":"native","executable":"./run.sh",
              "source":{"type":"archive","path":"base.7z"},
              "patches":["patches/wrong-case.patch"]},
             {"id":"broken","runner":"native","executable":"./run.sh",
              "source":{"type":"archive","path":"base.7z"},
              "patches":["patches/missing.patch"]},
             {"id":"stale","runner":"native","executable":"./run.sh",
              "source":{"type":"archive","path":"base.7z"},
              "patches":["patches/stale.patch"]}]})"));
        Run r = run({QStringLiteral("add"), game("patched"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("validate"), QStringLiteral("patched"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, r.out.constData());
        QVERIFY2(!r.out.contains("versions.main") && !r.out.contains("versions.folded"), r.out.constData());
        QVERIFY2(r.out.contains("versions.broken.patches.0") && r.out.contains("nope.ini is not in the archive"), r.out.constData());

        r = run({QStringLiteral("show"), QStringLiteral("patched"), QStringLiteral("--json")});
        const QJsonArray ps = r.obj().value(QLatin1String("versions")).toArray().at(0).toObject().value(QLatin1String("patches")).toArray();
        QCOMPARE(ps.size(), 2);
        QCOMPARE(ps.at(1).toObject().value(QLatin1String("strip")).toInt(), 2);

        r = run({QStringLiteral("launch"), QStringLiteral("patched"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("data"), QStringLiteral("patched"), QStringLiteral("--json")});
        QStringList paths;
        for (const QJsonValue &i : r.obj().value(QLatin1String("items")).toArray())
            paths << i.toObject().value(QLatin1String("path")).toString();
        QCOMPARE(paths, QStringList{QStringLiteral("seen.txt")});  // patched files are not saves
        const QString dataDir = r.obj().value(QLatin1String("dirs")).toArray().at(0).toObject().value(QLatin1String("path")).toString();
        QCOMPARE(readFile(dataDir + QStringLiteral("/files/seen.txt")), QByteArray("speed=2\nsound=on\nhello\n") + blob2);

        r = run({QStringLiteral("launch"), QStringLiteral("patched:folded"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("data"), QStringLiteral("patched:folded"), QStringLiteral("--json")});
        const QString foldedDir = r.obj().value(QLatin1String("dirs")).toArray().at(0).toObject().value(QLatin1String("path")).toString();
        QVERIFY(readFile(foldedDir + QStringLiteral("/files/seen.txt")).startsWith("speed=3\nsound=on\n"));

        // A patch that does not apply stops the launch before the game runs.
        for (const char *v : {"patched:broken", "patched:stale"}) {
            r = run({QStringLiteral("launch"), QLatin1String(v), QStringLiteral("--json")});
            QVERIFY(r.rc != 0);
            QVERIFY2((r.out + r.err).contains("does not apply"), (r.out + r.err).constData());
            r = run({QStringLiteral("data"), QLatin1String(v), QStringLiteral("--json")});
            QVERIFY(r.obj().value(QLatin1String("items")).toArray().isEmpty());
        }

        // Cover and screenshot folders: default, relative, absolute.
        r = run({QStringLiteral("show"), QStringLiteral("patched"), QStringLiteral("--json")});
        QCOMPARE(r.obj().value(QLatin1String("paths")).toObject().value(QLatin1String("screenshots")).toString(),
                 game("patched/Screenshots"));
        QCOMPARE(run({QStringLiteral("set"), QStringLiteral("patched"), QStringLiteral("screenshotsDir"),
                      QStringLiteral("data/main/files/shots")}).rc, 0);
        QCOMPARE(run({QStringLiteral("set"), QStringLiteral("patched"), QStringLiteral("coverDir"), m_tmp.filePath(QStringLiteral("covers"))}).rc, 0);
        r = run({QStringLiteral("show"), QStringLiteral("patched"), QStringLiteral("--json")});
        const QJsonObject dirs = r.obj().value(QLatin1String("paths")).toObject();
        QCOMPARE(dirs.value(QLatin1String("screenshots")).toString(), game("patched/data/main/files/shots"));
        QCOMPARE(dirs.value(QLatin1String("cover")).toString(), m_tmp.filePath(QStringLiteral("covers")));
    }

    void bpsPatches()
    {
        QByteArray orig(4000, Qt::Uninitialized);
        for (int i = 0; i < orig.size(); ++i)
            orig[i] = char((i * 7919) >> 3);
        QByteArray mod = orig;
        mod.replace(100, 5, "PATCHED");
        mod[3000] = 'X';
        QByteArray other = orig;   // same size, other bytes
        other[10] = char(other[10] ^ 1);
        QVERIFY(write7z(game("bps/base.7z"), {{"run.sh", "#!/bin/sh\ncat GAME.BIN Data/new.dat > seen.txt\n", 0755},
                                             {"GAME.BIN", orig}}));
        QTemporaryDir src;
        const auto f = [&](const char *n) { return src.filePath(QLatin1String(n)); };
        QVERIFY(writeFile(f("orig.bin"), orig));
        QVERIFY(writeFile(f("mod.bin"), mod));
        QVERIFY(writeFile(f("other.bin"), other));
        QVERIFY(writeFile(f("empty"), QByteArray()));
        QVERIFY(writeFile(f("new.dat"), "fresh\n"));

        // patch make --bps: the output is checked and written.
        QCOMPARE(run({QStringLiteral("patch"), QStringLiteral("make"), f("orig.bin"), f("mod.bin"), QStringLiteral("--bps"),
                      QStringLiteral("--as"), QStringLiteral("x")}).rc, 2);
        Run r = run({QStringLiteral("patch"), QStringLiteral("make"), f("orig.bin"), f("mod.bin"), QStringLiteral("--bps"),
                     QStringLiteral("--output"), game("bps/patches/game.bps"), QStringLiteral("--dry-run"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QCOMPARE(r.obj().value(QLatin1String("written")).toBool(), false);
        QVERIFY(!QFile::exists(game("bps/patches/game.bps")));
        QVERIFY(QDir().mkpath(game("bps/patches")));
        r = run({QStringLiteral("patch"), QStringLiteral("make"), f("orig.bin"), f("mod.bin"), QStringLiteral("--bps"),
                 QStringLiteral("--output"), game("bps/patches/game.bps"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QCOMPARE(r.obj().value(QLatin1String("modifiedSize")).toInt(), mod.size());
        QVERIFY(r.obj().value(QLatin1String("patchSize")).toInt() < 100);
        QCOMPARE(run({QStringLiteral("patch"), QStringLiteral("make"), f("orig.bin"), f("mod.bin"), QStringLiteral("--bps"),
                      QStringLiteral("--output"), game("bps/patches/game.bps")}).rc, 1);  // exists
        for (const auto &[a, b, out] : {std::tuple{"empty", "new.dat", "bps/patches/new.bps"},
                                        std::tuple{"other.bin", "mod.bin", "bps/patches/other.bps"},
                                        std::tuple{"new.dat", "mod.bin", "bps/patches/small.bps"}})
            QCOMPARE(run({QStringLiteral("patch"), QStringLiteral("make"), f(a), f(b), QStringLiteral("--bps"),
                          QStringLiteral("--output"), game(out)}).rc, 0);
        // Without --bps: a git binary patch of the same change.
        r = run({QStringLiteral("patch"), QStringLiteral("make"), f("orig.bin"), f("mod.bin"), QStringLiteral("--as"),
                 QStringLiteral("game.bin"), QStringLiteral("--output"), game("bps/patches/game.patch"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QCOMPARE(r.obj().value(QLatin1String("format")).toString(), QStringLiteral("git"));
        QCOMPARE(r.obj().value(QLatin1String("files")).toInt(), 1);
        QVERIFY(readFile(game("bps/patches/game.patch")).startsWith("diff --git a/game.bin b/game.bin\n"));
        QCOMPARE(run({QStringLiteral("patch"), QStringLiteral("make"), f("orig.bin"), f("orig.bin"), QStringLiteral("--dry-run")}).rc, 1);
        QCOMPARE(run({QStringLiteral("patch"), QStringLiteral("make"), f("orig.bin"), src.path(), QStringLiteral("--dry-run")}).rc, 2);
        QCOMPARE(run({QStringLiteral("patch"), QStringLiteral("make"), f("orig.bin"), f("mod.bin"), QStringLiteral("--as"),
                      QStringLiteral("../x"), QStringLiteral("--dry-run")}).rc, 2);
        QByteArray damaged = readFile(game("bps/patches/game.bps"));
        damaged[damaged.size() / 2] = char(damaged[damaged.size() / 2] ^ 1);
        QVERIFY(writeFile(game("bps/patches/damaged.bps"), damaged));

        // The file is matched regardless of case; a patch from an empty file creates one.
        QVERIFY(writeFile(game("bps/trebucket.json"), R"({"schema":1,"id":"bps","title":"BPS",
            "versions":[{"id":"main","runner":"native","executable":"./run.sh",
              "source":{"type":"archive","path":"base.7z"},
              "patches":[{"path":"patches/game.bps","file":"game.bin"},{"path":"patches/new.bps","file":"Data/new.dat"}]},
             {"id":"git","runner":"native","executable":"./run.sh",
              "source":{"type":"archive","path":"base.7z"},
              "patches":["patches/game.patch",{"path":"patches/new.bps","file":"Data/new.dat"}]},
             {"id":"wrongsrc","runner":"native","executable":"./run.sh",
              "source":{"type":"archive","path":"base.7z"},
              "patches":[{"path":"patches/other.bps","file":"GAME.BIN"}]}]})"));
        r = run({QStringLiteral("add"), game("bps"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("validate"), QStringLiteral("bps"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, r.out.constData());   // a same-size wrong source shows only at launch
        r = run({QStringLiteral("show"), QStringLiteral("bps"), QStringLiteral("--json")});
        const QJsonObject p0 = r.obj().value(QLatin1String("versions")).toArray().at(0).toObject()
                                   .value(QLatin1String("patches")).toArray().at(0).toObject();
        QCOMPARE(p0.value(QLatin1String("file")).toString(), QStringLiteral("game.bin"));
        QVERIFY(!p0.contains(QLatin1String("strip")));

        r = run({QStringLiteral("launch"), QStringLiteral("bps"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("data"), QStringLiteral("bps"), QStringLiteral("--json")});
        QStringList paths;
        for (const QJsonValue &i : r.obj().value(QLatin1String("items")).toArray())
            paths << i.toObject().value(QLatin1String("path")).toString();
        QCOMPARE(paths, QStringList{QStringLiteral("seen.txt")});  // patched and created files are not saves
        const QString dataDir = r.obj().value(QLatin1String("dirs")).toArray().at(0).toObject().value(QLatin1String("path")).toString();
        QCOMPARE(readFile(dataDir + QStringLiteral("/files/seen.txt")), mod + "fresh\n");

        r = run({QStringLiteral("launch"), QStringLiteral("bps:git"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("data"), QStringLiteral("bps:git"), QStringLiteral("--json")});
        const QString gitDir = r.obj().value(QLatin1String("dirs")).toArray().at(0).toObject().value(QLatin1String("path")).toString();
        QCOMPARE(readFile(gitDir + QStringLiteral("/files/seen.txt")), mod + "fresh\n");

        r = run({QStringLiteral("launch"), QStringLiteral("bps:wrongsrc"), QStringLiteral("--json")});
        QVERIFY(r.rc != 0);
        QVERIFY2((r.out + r.err).contains("not the one the patch was made for"), (r.out + r.err).constData());

        // What validate catches: no file, a wrong size, a damaged patch, a missing file.
        QVERIFY(writeFile(game("bps/trebucket.json"), R"({"schema":1,"id":"bps","title":"BPS",
            "versions":[{"id":"main","runner":"native","executable":"./run.sh",
              "source":{"type":"archive","path":"base.7z"},
              "patches":["patches/game.bps",{"path":"patches/small.bps","file":"game.bin"},
                         {"path":"patches/damaged.bps","file":"game.bin"},{"path":"patches/game.bps","file":"nope.bin"}]}]})"));
        r = run({QStringLiteral("validate"), QStringLiteral("bps"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 5);
        for (const char *want : {"patches.0.file", "needs \\\"file\\\"", "patches.1", "4000 bytes", "patches.2", "damaged",
                                 "patches.3.file", "nope.bin is not in the archive"})
            QVERIFY2(r.out.contains(want), (QByteArray(want) + " not in " + r.out).constData());
        QCOMPARE(run({QStringLiteral("remove"), QStringLiteral("bps")}).rc, 0);
    }

    void runners()
    {
        // A program name without '/' goes through this machine's runners.
        QVERIFY(writeFile(m_tmp.filePath(QStringLiteral("bin/fake-tool")), "#!/bin/sh\necho \"ran $*\" > ran.txt\n", true));
        QVERIFY(writeFile(game("runnerish/readme.txt"), "x"));
        QVERIFY(writeFile(game("runnerish/trebucket.json"), R"({"schema":1,"id":"runnerish","title":"Runnerish",
            "versions":[{"id":"main","runner":"native","executable":"mytool","arguments":["a"],
              "source":{"type":"folder"}}]})"));
        Run r = run({QStringLiteral("add"), game("runnerish"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("validate"), QStringLiteral("runnerish"), QStringLiteral("--json")});
        QVERIFY(r.rc != 0);
        QVERIFY2(r.out.contains("set it as a runner"), r.out.constData());
        // A missing runner: show says so, launch refuses before doing anything.
        auto problem = [this] {
            const Run s = run({QStringLiteral("show"), QStringLiteral("runnerish"), QStringLiteral("--json")});
            return s.obj().value(QLatin1String("versions")).toArray().at(0).toObject().value(QLatin1String("runnerProblem"));
        };
        QVERIFY(problem().toString().contains(QLatin1String("'mytool' not found")));
        r = run({QStringLiteral("launch"), QStringLiteral("runnerish")});
        QCOMPARE(r.rc, 1);
        QVERIFY2(r.err.contains("cannot start here"), r.err.constData());
        QVERIFY(!QFile::exists(game("runnerish/ran.txt")));
        // A runner that points at something not executable.
        QVERIFY(writeFile(m_tmp.filePath(QStringLiteral("bin/not-exec")), "x"));
        QCOMPARE(run({QStringLiteral("config"), QStringLiteral("runner"), QStringLiteral("mytool"),
                      m_tmp.filePath(QStringLiteral("bin/not-exec"))}).rc, 0);
        QVERIFY(problem().toString().contains(QLatin1String("not an executable file")));

        QCOMPARE(run({QStringLiteral("config"), QStringLiteral("runner"), QStringLiteral("bad/name"), QStringLiteral("/x")}).rc, 2);
        r = run({QStringLiteral("config"), QStringLiteral("runner"), QStringLiteral("mytool"),
                 m_tmp.filePath(QStringLiteral("bin/fake-tool")), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("config"), QStringLiteral("--json")});
        QCOMPARE(r.obj().value(QLatin1String("runners")).toObject().value(QLatin1String("mytool")).toString(),
                 m_tmp.filePath(QStringLiteral("bin/fake-tool")));
        r = run({QStringLiteral("validate"), QStringLiteral("runnerish"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, r.out.constData());
        QVERIFY(problem().isNull());
        r = run({QStringLiteral("launch"), QStringLiteral("runnerish"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QCOMPARE(readFile(game("runnerish/ran.txt")), QByteArray("ran a\n"));

        QCOMPARE(run({QStringLiteral("config"), QStringLiteral("runner"), QStringLiteral("mytool"), QStringLiteral("--delete")}).rc, 0);
        r = run({QStringLiteral("config"), QStringLiteral("--json")});
        QVERIFY(r.obj().value(QLatin1String("runners")).toObject().isEmpty());
        QCOMPARE(run({QStringLiteral("remove"), QStringLiteral("runnerish")}).rc, 0);
    }

    // network/blockGames: the game in a namespace of its own, pre and post
    // programs (and trebucket) not.
    void gameNetwork()
    {
        Run r = run({QStringLiteral("config"), QStringLiteral("game-network"), QStringLiteral("--json")});
        QCOMPARE(r.obj().value(QLatin1String("gameNetwork")).toString(), QStringLiteral("allow"));
        QCOMPARE(run({QStringLiteral("config"), QStringLiteral("game-network"), QStringLiteral("sometimes")}).rc, 2);
        QVERIFY(writeFile(game("netgame/run.sh"), "#!/bin/sh\nreadlink /proc/self/ns/net > game.ns\n", true));
        QVERIFY(writeFile(game("netgame/pre.sh"), "#!/bin/sh\nreadlink /proc/self/ns/net > pre.ns\n", true));
        QVERIFY(writeFile(game("netgame/trebucket.json"), R"({"schema":1,"id":"netgame","title":"Net Game",
            "versions":[{"id":"main","runner":"native","executable":"./run.sh","pre":[["./pre.sh"]],
              "source":{"type":"folder"}}]})"));
        QVERIFY2(run({QStringLiteral("add"), game("netgame")}).rc == 0, "add");
        const auto cleanup = qScopeGuard([this] {
            run({QStringLiteral("config"), QStringLiteral("game-network"), QStringLiteral("allow")});
            run({QStringLiteral("config"), QStringLiteral("game-network-override"), QStringLiteral("off")});
            run({QStringLiteral("remove"), QStringLiteral("netgame")});
        });
        char buf[64];
        const ssize_t n = ::readlink("/proc/self/ns/net", buf, sizeof(buf));
        const QByteArray mine(buf, int(n));

        r = run({QStringLiteral("launch"), QStringLiteral("netgame"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QCOMPARE(readFile(game("netgame/game.ns")).trimmed(), mine);

        r = run({QStringLiteral("config"), QStringLiteral("game-network"), QStringLiteral("block"), QStringLiteral("--json")});
        QCOMPARE(r.obj().value(QLatin1String("gameNetwork")).toString(), QStringLiteral("block"));
        r = run({QStringLiteral("config"), QStringLiteral("--json")});
        QCOMPARE(r.obj().value(QLatin1String("gameNetwork")).toString(), QStringLiteral("block"));
        r = run({QStringLiteral("launch"), QStringLiteral("netgame"), QStringLiteral("--json")});
        if (r.rc != 0 && r.err.contains("namespace failed"))
            QSKIP("no unprivileged user namespaces here");
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        const QByteArray cut = readFile(game("netgame/game.ns")).trimmed();
        QVERIFY(!cut.isEmpty() && cut != mine);
        QCOMPARE(readFile(game("netgame/pre.ns")).trimmed(), mine);
        QVERIFY(readFile(r.obj().value(QLatin1String("log")).toString()).contains("network: none for the game"));

        // What a launch would get, by the rules of core/gamenetwork.h.
        const auto wouldReach = [this](const QString &target, const QStringList &extra = {}) {
            Run d = run(QStringList{QStringLiteral("launch"), target, QStringLiteral("--dry-run"), QStringLiteral("--json")} + extra);
            if (d.rc != 0)
                qWarning() << d.out << d.err;
            return std::pair(d.obj().value(QLatin1String("network")).toBool(), d.obj().value(QLatin1String("networkWhy")).toString());
        };
        const auto launchedNs = [this](const QString &target, const QStringList &extra = {}) {
            QFile::remove(game("netgame/game.ns"));
            Run l = run(QStringList{QStringLiteral("launch"), target, QStringLiteral("--json")} + extra);
            return l.rc == 0 ? readFile(game("netgame/game.ns")).trimmed() : QByteArray("failed: ") + l.err;
        };
        QCOMPARE(run({QStringLiteral("launch"), QStringLiteral("netgame"), QStringLiteral("--network=sometimes")}).rc, 2);
        // Blocked, --network=on does not lift it on its own…
        QCOMPARE(wouldReach(QStringLiteral("netgame"), {QStringLiteral("--network=on")}).first, false);
        QVERIFY(launchedNs(QStringLiteral("netgame"), {QStringLiteral("--network=on")}) != mine);
        // …with the override it does.
        r = run({QStringLiteral("config"), QStringLiteral("game-network-override"), QStringLiteral("on"), QStringLiteral("--json")});
        QCOMPARE(r.obj().value(QLatin1String("gameNetworkOverride")).toBool(), true);
        QCOMPARE(run({QStringLiteral("config"), QStringLiteral("game-network-override"), QStringLiteral("maybe")}).rc, 2);
        r = run({QStringLiteral("config"), QStringLiteral("--json")});
        QCOMPARE(r.obj().value(QLatin1String("gameNetworkOverride")).toBool(), true);
        QCOMPARE(launchedNs(QStringLiteral("netgame"), {QStringLiteral("--network=on")}), mine);
        QCOMPARE(wouldReach(QStringLiteral("netgame")).first, false);

        // The game says false, a version true; a version's over its game's.
        QVERIFY(writeFile(game("netgame/trebucket.json"), R"({"schema":1,"id":"netgame","title":"Net Game","network":false,
            "versions":[{"id":"main","runner":"native","executable":"./run.sh","source":{"type":"folder"}},
                        {"id":"online","runner":"native","executable":"./run.sh","source":{"type":"folder"},"network":true}]})"));
        QCOMPARE(run({QStringLiteral("validate"), QStringLiteral("netgame")}).rc, 0);
        QCOMPARE(wouldReach(QStringLiteral("netgame:online")).first, true);   // blocked, but the override is on
        run({QStringLiteral("config"), QStringLiteral("game-network-override"), QStringLiteral("off")});
        QCOMPARE(wouldReach(QStringLiteral("netgame:online")).first, false);
        run({QStringLiteral("config"), QStringLiteral("game-network"), QStringLiteral("allow")});
        QCOMPARE(wouldReach(QStringLiteral("netgame:online")).first, true);
        // false applies with the setting off too, and the log says why.
        const auto [reaches, why] = wouldReach(QStringLiteral("netgame:main"));
        QCOMPARE(reaches, false);
        QCOMPARE(why, QStringLiteral("the game's \"network\": false"));
        QVERIFY(launchedNs(QStringLiteral("netgame:main")) != mine);
        QCOMPARE(launchedNs(QStringLiteral("netgame:online")), mine);
        // One launch goes over trebucket.json, both ways.
        QCOMPARE(launchedNs(QStringLiteral("netgame:main"), {QStringLiteral("--network=on")}), mine);
        r = run({QStringLiteral("launch"), QStringLiteral("netgame:online"), QStringLiteral("--network=off"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY(readFile(game("netgame/game.ns")).trimmed() != mine);
        QVERIFY(readFile(r.obj().value(QLatin1String("log")).toString()).contains("network: none for the game (--network=off)"));
    }

    void configFolder()
    {
        const QString def = m_tmp.filePath(QStringLiteral("XDG_CONFIG_HOME/trebucket"));
        const QString portable = m_tmp.filePath(QStringLiteral("portable"));
        Run r = run({QStringLiteral("config"), QStringLiteral("--json")});
        QCOMPARE(r.obj().value(QLatin1String("dir")).toString(), def);
        QCOMPARE(r.obj().value(QLatin1String("source")).toString(), QStringLiteral("default"));
        const int games = run({QStringLiteral("list"), QStringLiteral("--json")}).arr().size();
        QVERIFY(games > 0);
        QCOMPARE(run({QStringLiteral("config"), QStringLiteral("runner"), QStringLiteral("wine"), QStringLiteral("/opt/w/bin/wine")}).rc, 0);

        // Copy to a new folder: the library and every setting come along; the
        // default dir's file is cut down to the pointer.
        r = run({QStringLiteral("config"), QStringLiteral("dir"), portable, QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("config"), QStringLiteral("--json")});
        QCOMPARE(r.obj().value(QLatin1String("dir")).toString(), portable);
        QCOMPARE(r.obj().value(QLatin1String("source")).toString(), QStringLiteral("pointer"));
        QCOMPARE(r.obj().value(QLatin1String("runners")).toObject().value(QLatin1String("wine")).toString(),
                 QStringLiteral("/opt/w/bin/wine"));
        QVERIFY(QFile::exists(portable + QStringLiteral("/library.json")));
        QVERIFY(readFile(portable + QStringLiteral("/trebucket.conf")).contains("wine=/opt/w/bin/wine"));
        QCOMPARE(readFile(def + QStringLiteral("/trebucket.conf")).trimmed(),
                 QByteArray("[config]\ndir=") + portable.toUtf8());
        // A runner set now goes to the config folder too.
        QCOMPARE(run({QStringLiteral("config"), QStringLiteral("runner"), QStringLiteral("dosbox-x"), QStringLiteral("/opt/d/dosbox-x")}).rc, 0);
        QVERIFY(readFile(portable + QStringLiteral("/trebucket.conf")).contains("dosbox-x=/opt/d/dosbox-x"));
        QVERIFY(!readFile(def + QStringLiteral("/trebucket.conf")).contains("runners"));
        QCOMPARE(run({QStringLiteral("list"), QStringLiteral("--json")}).arr().size(), games);

        // The work root: set, shown, reset.
        {
            const QString wr = m_tmp.filePath(QStringLiteral("builds/here"));
            r = run({QStringLiteral("config"), QStringLiteral("work-root"), wr, QStringLiteral("--json")});
            QVERIFY2(r.rc == 0, (r.out + r.err).constData());
            QCOMPARE(r.obj().value(QLatin1String("workRoot")).toString(), wr);
            QVERIFY(QFileInfo(wr).isDir());
            QVERIFY(readFile(portable + QStringLiteral("/trebucket.conf")).contains("workRoot=" + wr.toUtf8()));
            QCOMPARE(run({QStringLiteral("config"), QStringLiteral("--json")}).obj().value(QLatin1String("workRoot")).toString(), wr);
            QVERIFY(run({QStringLiteral("config"), QStringLiteral("work-root"), wr, QStringLiteral("--reset")}).rc != 0);
            r = run({QStringLiteral("config"), QStringLiteral("work-root"), QStringLiteral("--reset"), QStringLiteral("--json")});
            QVERIFY2(r.rc == 0, (r.out + r.err).constData());
            QCOMPARE(r.obj().value(QLatin1String("workRoot")).toString(), r.obj().value(QLatin1String("default")).toString());
            QCOMPARE(r.obj().value(QLatin1String("previous")).toString(), wr);
            QVERIFY(!readFile(portable + QStringLiteral("/trebucket.conf")).contains("workRoot"));
        }

        // Relative game paths survive moving the config folder with the games.
        QCOMPARE(run({QStringLiteral("config"), QStringLiteral("relative-paths"), QStringLiteral("on")}).rc, 0);
        QVERIFY2(readFile(portable + QStringLiteral("/library.json")).contains("\"../games/"),
                 readFile(portable + QStringLiteral("/library.json")).constData());
        QCOMPARE(run({QStringLiteral("list"), QStringLiteral("--json")}).arr().size(), games);

        // A folder that already has a library needs a choice.
        const QString other = m_tmp.filePath(QStringLiteral("other"));
        QVERIFY(writeFile(other + QStringLiteral("/library.json"), R"({"folders":[]})"));
        r = run({QStringLiteral("config"), QStringLiteral("dir"), other, QStringLiteral("--json")});
        QCOMPARE(r.rc, 2);
        QCOMPARE(r.errObj().value(QLatin1String("error")).toString(), QStringLiteral("has_config"));
        QCOMPARE(run({QStringLiteral("config"), QStringLiteral("dir"), other, QStringLiteral("--use-existing")}).rc, 0);
        QCOMPARE(run({QStringLiteral("list"), QStringLiteral("--json")}).arr().size(), 0);
        r = run({QStringLiteral("config"), QStringLiteral("--json")});
        QVERIFY(r.obj().value(QLatin1String("runners")).toObject().isEmpty());   // other's settings: none
        QCOMPARE(run({QStringLiteral("config"), QStringLiteral("dir"), portable, QStringLiteral("--use-existing")}).rc, 0);
        QCOMPARE(run({QStringLiteral("list"), QStringLiteral("--json")}).arr().size(), games);
        r = run({QStringLiteral("config"), QStringLiteral("--json")});
        QCOMPARE(r.obj().value(QLatin1String("runners")).toObject().size(), 2);

        // The environment and --config-dir override the pointer for one run.
        r = run({QStringLiteral("config"), QStringLiteral("--json")}, {}, 30000,
                {{QStringLiteral("TREBUCKET_CONFIG_DIR"), other}});
        QCOMPARE(r.obj().value(QLatin1String("dir")).toString(), other);
        QCOMPARE(r.obj().value(QLatin1String("source")).toString(), QStringLiteral("env"));
        r = run({QStringLiteral("--config-dir"), other, QStringLiteral("list"), QStringLiteral("--json")});
        QCOMPARE(r.arr().size(), 0);
        r = run({QStringLiteral("config"), QStringLiteral("dir"), def}, {}, 30000, {{QStringLiteral("TREBUCKET_CONFIG_DIR"), other}});
        QVERIFY(r.rc != 0);

        // Back to the default: relative paths there are relative to it.
        r = run({QStringLiteral("config"), QStringLiteral("dir"), QStringLiteral("--reset"), QStringLiteral("--replace"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = run({QStringLiteral("config"), QStringLiteral("--json")});
        QCOMPARE(r.obj().value(QLatin1String("source")).toString(), QStringLiteral("default"));
        QCOMPARE(run({QStringLiteral("list"), QStringLiteral("--json")}).arr().size(), games);
        r = run({QStringLiteral("config"), QStringLiteral("--json")});
        QCOMPARE(r.obj().value(QLatin1String("runners")).toObject().size(), 2);   // copied back
        QVERIFY(!readFile(def + QStringLiteral("/trebucket.conf")).contains("[config]"));
        QCOMPARE(run({QStringLiteral("config"), QStringLiteral("runner"), QStringLiteral("dosbox-x"), QStringLiteral("--delete")}).rc, 0);
        QCOMPARE(run({QStringLiteral("config"), QStringLiteral("relative-paths"), QStringLiteral("off")}).rc, 0);
        QVERIFY(readFile(def + QStringLiteral("/library.json")).contains(m_games.toUtf8()));
        QCOMPARE(run({QStringLiteral("config"), QStringLiteral("runner"), QStringLiteral("wine"), QStringLiteral("--delete")}).rc, 0);
    }

    // Who else may play, and whose the pads are. Goes on a library of its
    // own: the other tests want the one profile.
    void players()
    {
        const QHash<QString, QString> env{{QStringLiteral("TREBUCKET_CONFIG_DIR"), game("playercfg")}};
        const auto cmd = [&](QStringList args) {
            args << QStringLiteral("--json");
            return run(args, {}, 30000, env);
        };
        QVERIFY(QDir().mkpath(game("playercfg")));
        QVERIFY(QDir().mkpath(game("split")));
        QVERIFY(writeFile(game("split/trebucket.json"), R"({"schema":1,"id":"split","title":"Split",
            "isMultiplayer":"split","maxPlayers":2,
            "versions":[{"id":"main","runner":"native","executable":"/bin/true"}]})"));
        Run r = cmd({QStringLiteral("add"), game("split")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());

        // The first profile cannot be a guest: somebody has to be able to
        // look after the library.
        r = cmd({QStringLiteral("profile"), QStringLiteral("add"), QStringLiteral("Sam"), QStringLiteral("--local")});
        QVERIFY2(r.rc != 0, r.out.constData());
        r = cmd({QStringLiteral("profile"), QStringLiteral("add"), QStringLiteral("Ada")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = cmd({QStringLiteral("profile"), QStringLiteral("add"), QStringLiteral("Bo")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = cmd({QStringLiteral("profile"), QStringLiteral("add"), QStringLiteral("Sam"), QStringLiteral("--local")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY(QJsonDocument::fromJson(r.out).object().value(QLatin1String("local")).toBool());
        r = cmd({QStringLiteral("profile"), QStringLiteral("add"), QStringLiteral("Max"), QStringLiteral("--local"),
                 QStringLiteral("--admin")});
        QVERIFY2(r.rc != 0, r.out.constData());
        r = cmd({QStringLiteral("profile"), QStringLiteral("use"), QStringLiteral("ada")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());

        // A Local profile reaches nothing remote.
        QHash<QString, QString> asSam = env;
        asSam.insert(QStringLiteral("TREBUCKET_PROFILE"), QStringLiteral("sam"));
        r = run({QStringLiteral("remote"), QStringLiteral("url"), QStringLiteral("http://127.0.0.1:1"), QStringLiteral("--json")}, {}, 30000, asSam);
        QVERIFY2(r.rc != 0, r.out.constData());
        QVERIFY2((r.out + r.err).contains("local_profile"), (r.out + r.err).constData());

        // --players is checked before anything starts.
        for (const char *bad : {"nobody", "ada,ada", "ada,bo,sam"}) {
            r = cmd({QStringLiteral("launch"), QStringLiteral("split"), QStringLiteral("--players"), QLatin1String(bad)});
            QVERIFY2(r.rc != 0, bad);
        }
        r = cmd({QStringLiteral("launch"), QStringLiteral("split"), QStringLiteral("--players"), QStringLiteral("ada,sam")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());

        // A pad has one owner, and can be anybody's without being connected.
        r = cmd({QStringLiteral("pad"), QStringLiteral("assign"), QStringLiteral("serial:1"), QStringLiteral("bo")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        r = cmd({QStringLiteral("pad"), QStringLiteral("assign"), QStringLiteral("serial:1"), QStringLiteral("sam")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        // (A pad really connected shows up in the list too.)
        const auto ownerOf = [&cmd](const char *key) -> QJsonValue {
            const Run l = cmd({QStringLiteral("pad"), QStringLiteral("list")});
            for (const QJsonValue &p : QJsonDocument::fromJson(l.out).object().value(QLatin1String("pads")).toArray())
                if (p.toObject().value(QLatin1String("key")).toString() == QLatin1String(key))
                    return p.toObject().value(QLatin1String("profile"));
            return QJsonValue(QJsonValue::Undefined);
        };
        QCOMPARE(ownerOf("serial:1").toString(), QStringLiteral("sam"));
        r = cmd({QStringLiteral("pad"), QStringLiteral("assign"), QStringLiteral("serial:1"), QStringLiteral("nobody")});
        QVERIFY2(r.rc != 0, r.out.constData());
        r = cmd({QStringLiteral("pad"), QStringLiteral("unassign"), QStringLiteral("serial:1")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY(ownerOf("serial:1").isUndefined());

#ifdef TREBUCKET_HAVE_MCP
        // Neither MCP nor anything else acts for a Local profile.
        const QJsonObject msg{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")}, {QStringLiteral("id"), 7},
                              {QStringLiteral("method"), QStringLiteral("tools/call")},
                              {QStringLiteral("params"), QJsonObject{{QStringLiteral("name"), QStringLiteral("list")},
                                                                     {QStringLiteral("arguments"), QJsonObject{}}}}};
        r = run({QStringLiteral("mcp")}, QJsonDocument(msg).toJson(QJsonDocument::Compact) + '\n', 60000, asSam);
        const QJsonObject res = QJsonDocument::fromJson(r.out.trimmed()).object().value(QLatin1String("result")).toObject();
        QVERIFY2(res.value(QLatin1String("isError")).toBool(), r.out.constData());
#endif
    }

    // A zip with the given files at its root.
    static QString makeProjectile(const QString &path, const QByteArray &script,
                                  const QList<QPair<QString, QByteArray>> &files = {})
    {
        struct archive *a = archive_write_new();
        archive_write_set_format_zip(a);
        archive_write_open_filename(a, QFile::encodeName(path).constData());
        QList<QPair<QString, QByteArray>> all{{QStringLiteral("projectile.txt"), script}};
        all += files;
        for (const auto &f : std::as_const(all)) {
            struct archive_entry *e = archive_entry_new();
            archive_entry_set_pathname_utf8(e, f.first.toUtf8().constData());
            archive_entry_set_filetype(e, AE_IFREG);
            archive_entry_set_perm(e, 0644);
            archive_entry_set_size(e, f.second.size());
            archive_write_header(a, e);
            archive_write_data(a, f.second.constData(), size_t(f.second.size()));
            archive_entry_free(e);
        }
        archive_write_close(a);
        archive_write_free(a);
        return path;
    }

    void projectileCommands()
    {
        QTemporaryDir d;
        const QByteArray head = "projectile(1, \"cli\", \"1.0\");\nworkdir(\"built\");\n";
        const QString file = makeProjectile(
            d.filePath(QStringLiteral("a.projectile")),
            head + "if (ask(\"Apply = fan patch?\")) { fint(\"note.txt\"); }\nf = fask(\"Where is the game?\");\n"
                   "if (f === false) { stop(\"no game\"); }\nverify(f, \"sha256:" + QByteArray(64, 'a') + "\");\n",
            {{QStringLiteral("note.txt"), "note"}});
        const QString games = d.filePath(QStringLiteral("games"));

        Run r = run({QStringLiteral("projectile"), QStringLiteral("inspect"), file, QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QCOMPARE(r.obj().value(QLatin1String("workdir")).toString(), QStringLiteral("built"));
        QCOMPARE(r.obj().value(QLatin1String("questions")).toArray().at(0).toString(), QStringLiteral("Apply = fan patch?"));

        // No folder of games.
        r = run({QStringLiteral("projectile"), QStringLiteral("apply"), file});
        QCOMPARE(r.rc, 2);
        // Dry run touches nothing.
        r = run({QStringLiteral("projectile"), QStringLiteral("apply"), file, QStringLiteral("--into"), games,
                 QStringLiteral("--dry-run"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QVERIFY(!QFileInfo::exists(games));

        // A mistyped answer is not silently ignored.
        r = run({QStringLiteral("projectile"), QStringLiteral("apply"), file, QStringLiteral("--into"), games,
                 QStringLiteral("--answer"), QStringLiteral("Typo?=Y")});
        QCOMPARE(r.rc, 2);

        r = run({QStringLiteral("projectile"), QStringLiteral("apply"), file, QStringLiteral("--into"), games,
                 QStringLiteral("--json")});
        QCOMPARE(r.rc, 6);
        QCOMPARE(r.obj().value(QLatin1String("outcome")).toString(), QStringLiteral("needs_answer"));
        QCOMPARE(r.obj().value(QLatin1String("need")).toObject().value(QLatin1String("kind")).toString(), QStringLiteral("ask"));

        const QString game = d.filePath(QStringLiteral("elsewhere/setup.bin"));
        QVERIFY(writeFile(game, "game"));
        r = run({QStringLiteral("projectile"), QStringLiteral("apply"), file, QStringLiteral("--into"), games,
                 QStringLiteral("--answer"), QStringLiteral("Apply = fan patch?=y"), QStringLiteral("--file"),
                 QStringLiteral("Where is the game?=") + game, QStringLiteral("--json")});
        QCOMPARE(r.rc, 6);
        const QJsonObject need = r.obj().value(QLatin1String("need")).toObject();
        QCOMPARE(need.value(QLatin1String("kind")).toString(), QStringLiteral("accept"));
        r = run({QStringLiteral("projectile"), QStringLiteral("apply"), file, QStringLiteral("--into"), games,
                 QStringLiteral("--answer"), QStringLiteral("Apply = fan patch?=Y"), QStringLiteral("--file"),
                 QStringLiteral("Where is the game?=") + game, QStringLiteral("--accept"),
                 need.value(QLatin1String("sha256")).toString(), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QCOMPARE(r.obj().value(QLatin1String("outcome")).toString(), QStringLiteral("done"));
        QCOMPARE(readFile(games + QStringLiteral("/built/note.txt")), QByteArray("note"));
        QCOMPARE(readFile(games + QStringLiteral("/built/setup.bin")), QByteArray("game"));

        // Finished: not again.
        r = run({QStringLiteral("projectile"), QStringLiteral("apply"), file, QStringLiteral("--into"), games, QStringLiteral("--json")});
        QCOMPARE(r.rc, 1);

        // The script's errors, with their line.
        const QString broken = makeProjectile(d.filePath(QStringLiteral("b.projectile")), head + "fgte(\"x\");\n");
        r = run({QStringLiteral("projectile"), QStringLiteral("inspect"), broken});
        QCOMPARE(r.rc, 5);
        QVERIFY2(r.err.contains("projectile.txt:3:"), r.err.constData());
        // A stop() is a failure, and it says so.
        const QString stops = makeProjectile(d.filePath(QStringLiteral("c.projectile")),
                                             "projectile(1, \"s\", \"1\");\nworkdir(\"stops\");\nstop(\"Enough.\");\n");
        r = run({QStringLiteral("projectile"), QStringLiteral("apply"), stops, QStringLiteral("--into"), games});
        QCOMPARE(r.rc, 1);
        QVERIFY(r.out.contains("Enough."));
    }

    void projectileEvents()
    {
        QTemporaryDir d;
        const QString file = makeProjectile(d.filePath(QStringLiteral("a.projectile")),
                                            "projectile(1, \"e\", \"1\");\nworkdir(\"built\");\n"
                                            "echo(\"hi\");\nif (ask(\"Sure?\")) { echo(\"yes\"); }\n"
                                            "f = fask(\"Which?\");\nif (f === false) { echo(\"cancelled\"); }\n");
        const Run r = run({QStringLiteral("projectile"), QStringLiteral("apply"), file, QStringLiteral("--into"),
                           d.filePath(QStringLiteral("games")), QStringLiteral("--events")},
                          "{\"answer\":true}\n{\"path\":\"\"}\n");
        QCOMPARE(r.rc, 0);
        QStringList kinds;
        QStringList script;
        QJsonObject report;
        for (const QByteArray &l : r.out.split('\n')) {
            const QJsonObject o = QJsonDocument::fromJson(l).object();
            if (o.isEmpty())
                continue;
            const QString ev = o.value(QLatin1String("event")).toString();
            kinds << ev;
            if (o.value(QLatin1String("script")).toBool())
                script << o.value(QLatin1String("text")).toString();
            if (ev == QLatin1String("end"))
                report = o.value(QLatin1String("report")).toObject();
        }
        QVERIFY(kinds.contains(QStringLiteral("ask")));
        QVERIFY(kinds.contains(QStringLiteral("file")));
        QCOMPARE(kinds.last(), QStringLiteral("end"));
        QCOMPARE(script, (QStringList{QStringLiteral("hi"), QStringLiteral("yes"), QStringLiteral("cancelled")}));
        QCOMPARE(report.value(QLatin1String("outcome")).toString(), QStringLiteral("done"));
    }

    // A disc is answered like a file: an image path (or a drive); the
    // runner prompts are answers --file takes too.
    void projectileDiscs()
    {
        QTemporaryDir d;
        const QString file = makeProjectile(d.filePath(QStringLiteral("a.projectile")),
                                            "projectile(1, \"d\", \"1\");\nworkdir(\"discs\");\n"
                                            "c = fdsc(\"Insert CD 1\", \"iso,cue\");\nif (c === false) { echo(\"none\"); } else { echo(c); }\n");
        const QString games = d.filePath(QStringLiteral("games"));
        Run r = run({QStringLiteral("projectile"), QStringLiteral("inspect"), file, QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QCOMPARE(r.obj().value(QLatin1String("discs")).toArray().at(0).toString(), QStringLiteral("Insert CD 1"));
        r = run({QStringLiteral("projectile"), QStringLiteral("inspect"), file});
        QVERIFY2(r.out.contains("asks for discs"), r.out.constData());

        r = run({QStringLiteral("projectile"), QStringLiteral("apply"), file, QStringLiteral("--into"), games,
                 QStringLiteral("--json")});
        QCOMPARE(r.rc, 6);
        const QJsonObject need = r.obj().value(QLatin1String("need")).toObject();
        QCOMPARE(need.value(QLatin1String("kind")).toString(), QStringLiteral("disc"));
        QVERIFY(need.value(QLatin1String("drives")).isArray());
        r = run({QStringLiteral("projectile"), QStringLiteral("apply"), file, QStringLiteral("--into"), games});
        QCOMPARE(r.rc, 6);
        QVERIFY2(r.err.contains("--file \"Insert CD 1=IMAGE\""), r.err.constData());

        const QString cdrdao = QStringLiteral("Ripping a disc with audio tracks needs cdrdao, and it is not on PATH. "
                                              "Path to cdrdao (it is saved as the cdrdao runner)");
        r = run({QStringLiteral("projectile"), QStringLiteral("apply"), file, QStringLiteral("--into"), games,
                 QStringLiteral("--file"), cdrdao + QStringLiteral("=/nonexistent"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 6);   // taken, and not needed yet

        const QString image = d.filePath(QStringLiteral("mine/Game Disc.iso"));
        QVERIFY(writeFile(image, QByteArray(40 * 2048, '\0')));
        r = run({QStringLiteral("projectile"), QStringLiteral("apply"), file, QStringLiteral("--into"), games,
                 QStringLiteral("--file"), QStringLiteral("Insert CD 1=") + image, QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QCOMPARE(readFile(games + QStringLiteral("/discs/Game Disc.iso")).size(), 40 * 2048);

        // --events: a disc event with the drives; an empty path cancels.
        const QString other = makeProjectile(d.filePath(QStringLiteral("b.projectile")),
                                             "projectile(1, \"e\", \"1\");\nworkdir(\"events\");\n"
                                             "c = fdsc(\"Insert CD 2\", \"cue\");\nif (c === false) { echo(\"none\"); }\n");
        r = run({QStringLiteral("projectile"), QStringLiteral("apply"), other, QStringLiteral("--into"), games,
                 QStringLiteral("--events")},
                "{\"path\":\"\"}\n");
        QCOMPARE(r.rc, 0);
        bool asked = false;
        for (const QByteArray &l : r.out.split('\n')) {
            const QJsonObject o = QJsonDocument::fromJson(l).object();
            if (o.value(QLatin1String("event")).toString() == QLatin1String("disc")) {
                asked = true;
                QCOMPARE(o.value(QLatin1String("text")).toString(), QStringLiteral("Insert CD 2"));
                QVERIFY(o.value(QLatin1String("drives")).isArray());
            }
        }
        QVERIFY2(asked, r.out.constData());
        QVERIFY(r.out.contains("\"none\""));
    }

    void projectileAddsAGame()
    {
        QTemporaryDir d;
        const QByteArray script = "projectile(1, \"e\", \"1\");\nworkdir(\"added\");\n"
                                  "fput(\"#!/bin/sh\\n\", \"run.sh\");\n"
                                  "json['id'] = \"added\";\n"
                                  "json['title'] = \"Added Game\";\n"
                                  "json['versions'][1] {\n"
                                  "    ['id'] = \"main\";\n"
                                  "    ['executable'] = \"./run.sh\";\n"
                                  "}\n"
                                  "build_config();\n";
        const QString file = makeProjectile(d.filePath(QStringLiteral("a.projectile")), script);
        const QString games = d.filePath(QStringLiteral("games"));

        Run r = run({QStringLiteral("projectile"), QStringLiteral("inspect"), file});
        QCOMPARE(r.rc, 0);
        QVERIFY2(r.out.contains("main: executable: ./run.sh"), r.out.constData());

        r = run({QStringLiteral("projectile"), QStringLiteral("apply"), file, QStringLiteral("--into"), games});
        QCOMPARE(r.rc, 6);
        QVERIFY2(r.err.contains("main (native): ./run.sh"), r.err.constData());
        QVERIFY2(r.err.contains("--accept sha256:"), r.err.constData());
        QVERIFY(!QFileInfo::exists(games + QStringLiteral("/added/trebucket.json")));

        r = run({QStringLiteral("projectile"), QStringLiteral("apply"), file, QStringLiteral("--into"), games,
                 QStringLiteral("--json")});
        QCOMPARE(r.rc, 6);
        const QJsonObject need = r.obj().value(QLatin1String("need")).toObject();
        QCOMPARE(need.value(QLatin1String("kind")).toString(), QStringLiteral("config"));
        r = run({QStringLiteral("projectile"), QStringLiteral("apply"), file, QStringLiteral("--into"), games,
                 QStringLiteral("--accept"), need.value(QLatin1String("sha256")).toString(), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QCOMPARE(r.obj().value(QLatin1String("game")).toObject().value(QLatin1String("id")).toString(), QStringLiteral("added"));
        r = run({QStringLiteral("show"), QStringLiteral("added"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);

        // The same over events: it is asked, and the id stays unique.
        const QString second = makeProjectile(d.filePath(QStringLiteral("b.projectile")),
                                              QByteArray(script).replace("workdir(\"added\")", "workdir(\"again\")"));
        r = run({QStringLiteral("projectile"), QStringLiteral("apply"), second, QStringLiteral("--into"), games,
                 QStringLiteral("--events")},
                "{\"answer\":true}\n");
        QCOMPARE(r.rc, 0);
        QJsonObject asked, report;
        for (const QByteArray &l : r.out.split('\n')) {
            const QJsonObject o = QJsonDocument::fromJson(l).object();
            if (o.value(QLatin1String("event")).toString() == QLatin1String("ask"))
                asked = o;
            else if (o.value(QLatin1String("event")).toString() == QLatin1String("end"))
                report = o.value(QLatin1String("report")).toObject();
        }
        QCOMPARE(asked.value(QLatin1String("kind")).toString(), QStringLiteral("config"));
        QVERIFY(asked.value(QLatin1String("received")).toString().startsWith(QLatin1String("sha256:")));
        QVERIFY(!asked.contains(QLatin1String("file")));
        const QString id = report.value(QLatin1String("game")).toObject().value(QLatin1String("id")).toString();
        QVERIFY(!id.isEmpty() && id != QLatin1String("added"));

        QCOMPARE(run({QStringLiteral("remove"), QStringLiteral("added"), QStringLiteral("--json")}).rc, 0);
        QCOMPARE(run({QStringLiteral("remove"), id, QStringLiteral("--json")}).rc, 0);
    }

    void projectileDownloads()
    {
        // A small server in this process; the binary runs asynchronously so it can answer.
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QByteArray> seen;
        QObject::connect(&server, &QTcpServer::newConnection, &server, [&] {
            while (QTcpSocket *s = server.nextPendingConnection()) {
                QObject::connect(s, &QTcpSocket::readyRead, s, [s, &seen, &server] {
                    const QByteArray req = s->readAll();
                    const QByteArray path = req.split(' ').value(1);
                    seen << path;
                    if (path == "/ok.bin") {
                        s->write("HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: close\r\n\r\nhello");
                    } else if (path == "/moved.bin") {
                        s->write("HTTP/1.1 302 Found\r\nLocation: /ok.bin\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                    } else if (path == "/short.bin") {
                        s->write("HTTP/1.1 200 OK\r\nContent-Length: 50\r\nConnection: close\r\n\r\nhello");
                    } else {
                        s->write("HTTP/1.1 404 Not Found\r\nContent-Length: 4\r\nConnection: close\r\n\r\nnope");
                    }
                    s->disconnectFromHost();
                });
                QObject::connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
            }
        });
        QTemporaryDir d;
        const QByteArray base = "http://127.0.0.1:" + QByteArray::number(server.serverPort());
        const QString file = makeProjectile(
            d.filePath(QStringLiteral("n.projectile")),
            "projectile(1, \"n\", \"1\");\nworkdir(\"built\");\n"
            "a = fget(\"" + base + "/ok.bin\", \"url\");\n"
            "b = fget(\"" + base + "/missing.bin\", \"url\");\n"
            "c = fget(\"" + base + "/short.bin\", \"url\");\n"
            "e = fget(\"http://127.0.0.1:1/refused.bin\", \"url\");\n"
            "m = fget(\"" + base + "/moved.bin\", \"url\");\n");
        QProcess p;
        p.setProgram(QStringLiteral(TREBUCKET_BIN));
        p.setProcessEnvironment(testEnv());
        p.setArguments({QStringLiteral("projectile"), QStringLiteral("apply"), file, QStringLiteral("--into"),
                        d.filePath(QStringLiteral("games")), QStringLiteral("--fetch"), QStringLiteral("--json")});
        p.setStandardInputFile(QProcess::nullDevice());
        QEventLoop loop;
        QObject::connect(&p, &QProcess::finished, &loop, &QEventLoop::quit);
        p.start();
        QTimer::singleShot(30000, &loop, &QEventLoop::quit);
        loop.exec();
        QCOMPARE(p.state(), QProcess::NotRunning);
        const QJsonObject o = QJsonDocument::fromJson(p.readAllStandardOutput()).object();
        QCOMPARE(o.value(QLatin1String("outcome")).toString(), QStringLiteral("done"));
        const QJsonArray soft = o.value(QLatin1String("softFailures")).toArray();
        QCOMPARE(soft.size(), 3);
        QVERIFY2(soft.at(0).toString().contains(QLatin1String("404")), qPrintable(soft.at(0).toString()));
        // Qt ends a cut-off body with an error of its own, before our count of it.
        QVERIFY2(soft.at(1).toString().contains(QLatin1String("closed the connection"))
                     || soft.at(1).toString().contains(QLatin1String("early")),
                 qPrintable(soft.at(1).toString()));
        QVERIFY2(soft.at(2).toString().contains(QLatin1String("refused")), qPrintable(soft.at(2).toString()));
        const QString built = d.filePath(QStringLiteral("games/built"));
        QCOMPARE(readFile(built + QStringLiteral("/ok.bin")), QByteArray("hello"));
        QCOMPARE(readFile(built + QStringLiteral("/moved.bin")), QByteArray("hello"));
        QVERIFY(!QFileInfo::exists(built + QStringLiteral("/short.bin")));
        QVERIFY(!QFileInfo::exists(built + QStringLiteral("/missing.bin")));
    }

#ifdef TREBUCKET_HAVE_MCP
    void projectileOverMcp()
    {
        QTemporaryDir d;
        const QString file = makeProjectile(d.filePath(QStringLiteral("m.projectile")),
                                            "projectile(1, \"m\", \"1\");\nworkdir(\"built\");\nask(\"Sure?\");\n");
        const auto call = [&](const char *tool, const QJsonObject &args) {
            const QByteArray line = QJsonDocument(QJsonObject{
                {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                {QStringLiteral("id"), 1},
                {QStringLiteral("method"), QStringLiteral("tools/call")},
                {QStringLiteral("params"), QJsonObject{{QStringLiteral("name"), QLatin1String(tool)},
                                                        {QStringLiteral("arguments"), args}}}}).toJson(QJsonDocument::Compact);
            const Run r = run({QStringLiteral("mcp")}, line + '\n', 60000);
            return QJsonDocument::fromJson(r.out).object().value(QLatin1String("result")).toObject();
        };
        QJsonObject res = call("projectile_inspect", {{QStringLiteral("file"), file}});
        QVERIFY(!res.value(QLatin1String("isError")).toBool());
        const QString games = d.filePath(QStringLiteral("games"));
        res = call("projectile_apply", {{QStringLiteral("file"), file}, {QStringLiteral("into"), games}});
        const auto text = [](const QJsonObject &o) {
            return o.value(QLatin1String("content")).toArray().at(0).toObject().value(QLatin1String("text")).toString();
        };
        QVERIFY2(text(res).contains(QLatin1String("needs_answer")), qPrintable(text(res)));
        res = call("projectile_apply", {{QStringLiteral("file"), file},
                                        {QStringLiteral("into"), games},
                                        {QStringLiteral("answers"), QJsonObject{{QStringLiteral("Sure?"), true}}}});
        QVERIFY2(text(res).contains(QLatin1String("\"done\"")), qPrintable(text(res)));

        // A game entry waits for the user too.
        const QString entry = makeProjectile(d.filePath(QStringLiteral("n.projectile")),
                                             "projectile(1, \"n\", \"1\");\nworkdir(\"entry\");\n"
                                             "fput(\"x\", \"run.sh\");\n"
                                             "json['id'] = \"mcp-game\";\njson['title'] = \"Mcp\";\n"
                                             "json['versions'][1]['id'] = \"a\";\n"
                                             "json['versions'][1]['executable'] = \"./run.sh\";\n"
                                             "build_config();\n");
        res = call("projectile_apply", {{QStringLiteral("file"), entry}, {QStringLiteral("into"), games}});
        const QJsonObject need = QJsonDocument::fromJson(text(res).toUtf8()).object().value(QLatin1String("need")).toObject();
        QCOMPARE(need.value(QLatin1String("kind")).toString(), QStringLiteral("config"));
        res = call("projectile_apply", {{QStringLiteral("file"), entry},
                                        {QStringLiteral("into"), games},
                                        {QStringLiteral("accept"), QJsonArray{need.value(QLatin1String("sha256"))}}});
        QVERIFY2(text(res).contains(QLatin1String("mcp-game")), qPrintable(text(res)));
        QCOMPARE(run({QStringLiteral("remove"), QStringLiteral("mcp-game"), QStringLiteral("--json")}).rc, 0);
    }
#endif

    void libraries()
    {
        QTemporaryDir d;
        // Nothing yet.
        Run r = run({QStringLiteral("lib"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QVERIFY(r.obj().value(QLatin1String("libraries")).toArray().isEmpty());
        QVERIFY(run({QStringLiteral("lib")}).out.contains("no libraries installed"));

        // A projectile without workdir() that installs one.
        const QString file = makeProjectile(
            d.filePath(QStringLiteral("lib.projectile")),
            "projectile(1, \"demo-lib\", \"1.0\");\n"
            "fput(\"[HKEY_CURRENT_USER\\\\Software\\\\Demo]\\n\", \"d/a.reg\");\n"
            "fput(\"dll\", \"d/ddraw.dll\");\n"
            "M = fint(\"lib.json\");\nfmov(M, \"d/lib.json\");\n"
            "flib(\"d/\", \"demo\");\n",
            {{QStringLiteral("lib.json"),
              R"({"version":"1.2","description":"A demo","licence":"MIT","wine":{"dllOverrides":["ddraw=n,b"],"registry":["a.reg"]}})"}});
        r = run({QStringLiteral("projectile"), QStringLiteral("inspect"), file, QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QCOMPARE(r.obj().value(QLatin1String("workdir")).toString(), QString());
        QCOMPARE(r.obj().value(QLatin1String("libs")).toArray().at(0).toString(), QStringLiteral("demo"));
        r = run({QStringLiteral("projectile"), QStringLiteral("apply"), file, QStringLiteral("--json")});
        QCOMPARE(r.rc, 6);
        const QJsonObject need = r.obj().value(QLatin1String("need")).toObject();
        QCOMPARE(need.value(QLatin1String("kind")).toString(), QStringLiteral("library"));
        r = run({QStringLiteral("projectile"), QStringLiteral("apply"), file, QStringLiteral("--accept"),
                 need.value(QLatin1String("sha256")).toString(), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, r.err.constData());

        // A game that takes it.
        QVERIFY(writeFile(game("libgame/base/game.exe"), "MZ"));
        QVERIFY(writeFile(game("libgame/trebucket.json"),
                          R"({"schema":1,"id":"libgame","title":"Lib Game","versions":[{"id":"main","runner":"wine",)"
                          R"("executable":"game.exe","source":{"type":"layers","layers":[{"path":"base"},{"lib":"demo"}]}}]})"));
        QCOMPARE(run({QStringLiteral("add"), game("libgame")}).rc, 0);

        r = run({QStringLiteral("lib"), QStringLiteral("list"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        const QJsonObject l = r.obj().value(QLatin1String("libraries")).toArray().at(0).toObject();
        QCOMPARE(l.value(QLatin1String("name")).toString(), QStringLiteral("demo"));
        QCOMPARE(l.value(QLatin1String("version")).toString(), QStringLiteral("1.2"));
        QCOMPARE(l.value(QLatin1String("users")).toArray().at(0).toString(), QStringLiteral("libgame:main"));
        QCOMPARE(l.value(QLatin1String("provenance")).toObject().value(QLatin1String("projectile")).toString(),
                 QStringLiteral("demo-lib"));

        r = run({QStringLiteral("lib"), QStringLiteral("show"), QStringLiteral("demo")});
        QCOMPARE(r.rc, 0);
        QVERIFY2(r.out.contains("DLL override: ddraw=n,b"), r.out.constData());
        QVERIFY2(r.out.contains("    | [HKEY_CURRENT_USER\\Software\\Demo]"), r.out.constData());
        QVERIFY2(r.out.contains("libgame:main"), r.out.constData());
        r = run({QStringLiteral("lib"), QStringLiteral("show"), QStringLiteral("demo"), QStringLiteral("1.2"), QStringLiteral("--json")});
        QCOMPARE(r.obj().value(QLatin1String("registryText")).toObject().value(QLatin1String("a.reg")).toArray().size(), 1);
        QCOMPARE(run({QStringLiteral("lib"), QStringLiteral("show"), QStringLiteral("nope")}).rc, 3);

        // The game runs with its overrides.
        r = run({QStringLiteral("cmdline"), QStringLiteral("libgame")});
        QVERIFY2(r.out.contains("ddraw=n,b"), r.out.constData());

        // In use: refused without --force; then --yes is still needed.
        r = run({QStringLiteral("lib"), QStringLiteral("remove"), QStringLiteral("demo"), QStringLiteral("1.2"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 4);
        QCOMPARE(r.errObj().value(QLatin1String("error")).toString(), QStringLiteral("in_use"));
        r = run({QStringLiteral("lib"), QStringLiteral("remove"), QStringLiteral("demo"), QStringLiteral("1.2"), QStringLiteral("--force"),
                 QStringLiteral("--json")});
        QCOMPARE(r.rc, 2);
        QCOMPARE(r.errObj().value(QLatin1String("error")).toString(), QStringLiteral("confirmation_required"));
        r = run({QStringLiteral("lib"), QStringLiteral("remove"), QStringLiteral("demo"), QStringLiteral("1.2"), QStringLiteral("--force"),
                 QStringLiteral("--dry-run"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QVERIFY(r.obj().value(QLatin1String("dryRun")).toBool());
        QVERIFY(QFileInfo::exists(r.obj().value(QLatin1String("dir")).toString()));
        r = run({QStringLiteral("lib"), QStringLiteral("remove"), QStringLiteral("demo"), QStringLiteral("1.2"), QStringLiteral("--force"),
                 QStringLiteral("--yes"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        QVERIFY(!QFileInfo::exists(r.obj().value(QLatin1String("dir")).toString()));
        QCOMPARE(r.obj().value(QLatin1String("users")).toArray().size(), 1);
        // The game now fails validation.
        QVERIFY(run({QStringLiteral("validate"), QStringLiteral("libgame")}).rc != 0);
        QCOMPARE(run({QStringLiteral("remove"), QStringLiteral("libgame")}).rc, 0);

        // A bundled projectile by name.
        r = run({QStringLiteral("projectile"), QStringLiteral("inspect"), QStringLiteral("cnc-ddraw"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, r.err.constData());
        QCOMPARE(r.obj().value(QLatin1String("libs")).toArray().at(0).toString(), QStringLiteral("cnc-ddraw"));
    }

    void mcpStdio()
    {
#ifndef TREBUCKET_HAVE_MCP
        QSKIP("built without MCP");
#endif
        const QByteArray in =
            R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"t","version":"1"}}})" "\n"
            R"({"jsonrpc":"2.0","method":"notifications/initialized"})" "\n"
            R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})" "\n"
            R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"list","arguments":{}}})" "\n"
            R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"show","arguments":{"game":"no-such-game"}}})" "\n"
            R"({"jsonrpc":"2.0","id":5,"method":"no/such"})" "\n";
        const Run r = run({QStringLiteral("mcp")}, in, 60000);
        QVERIFY2(r.rc == 0, r.err.constData());
        QHash<int, QJsonObject> byId;
        for (const QByteArray &line : r.out.split('\n'))
            if (!line.trimmed().isEmpty()) {
                const QJsonObject o = QJsonDocument::fromJson(line).object();
                byId.insert(o.value(QLatin1String("id")).toInt(), o);
            }
        QCOMPARE(byId.size(), 5);   // no answer to the notification
        QCOMPARE(byId[1].value(QLatin1String("result")).toObject().value(QLatin1String("protocolVersion")).toString(),
                 QStringLiteral("2025-06-18"));
        QStringList tools;
        for (const QJsonValue &t : byId[2].value(QLatin1String("result")).toObject().value(QLatin1String("tools")).toArray())
            tools << t.toObject().value(QLatin1String("name")).toString();
        for (const char *t : {"list", "show", "validate", "verify", "launch", "running", "stop", "lib_list"})
            QVERIFY2(tools.contains(QLatin1String(t)), t);
        const QJsonObject call = byId[3].value(QLatin1String("result")).toObject();
        QCOMPARE(call.value(QLatin1String("isError")).toBool(true), false);
        const QString text = call.value(QLatin1String("content")).toArray().at(0).toObject().value(QLatin1String("text")).toString();
        QVERIFY(QJsonDocument::fromJson(text.toUtf8()).isArray());
        QCOMPARE(byId[4].value(QLatin1String("result")).toObject().value(QLatin1String("isError")).toBool(), true);
        QCOMPARE(byId[5].value(QLatin1String("error")).toObject().value(QLatin1String("code")).toInt(), -32601);
    }

    void mcpWrite()
    {
#ifndef TREBUCKET_HAVE_MCP
        QSKIP("built without MCP");
#endif
        // One server per call: calls in one session run concurrently.
        const auto call = [this](const char *tool, const QJsonObject &args) {
            const QJsonObject msg{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")}, {QStringLiteral("id"), 7},
                                  {QStringLiteral("method"), QStringLiteral("tools/call")},
                                  {QStringLiteral("params"), QJsonObject{{QStringLiteral("name"), QLatin1String(tool)},
                                                                         {QStringLiteral("arguments"), args}}}};
            const Run r = run({QStringLiteral("mcp")}, QJsonDocument(msg).toJson(QJsonDocument::Compact) + '\n', 60000);
            return QJsonDocument::fromJson(r.out.trimmed()).object().value(QLatin1String("result")).toObject();
        };
        const auto text = [](const QJsonObject &res) {
            return res.value(QLatin1String("content")).toArray().at(0).toObject().value(QLatin1String("text")).toString();
        };
        const auto doc = [this] { return QJsonDocument::fromJson(readFile(game("mcpw/trebucket.json"))).object(); };
        QVERIFY(QDir().mkpath(game("mcpw")));

        QJsonObject res = call("new", {{QStringLiteral("folder"), game("mcpw")}, {QStringLiteral("title"), QStringLiteral("MCP Write")},
                                       {QStringLiteral("executable"), QStringLiteral("/bin/true")}, {QStringLiteral("id"), QStringLiteral("mcpw")}});
        QVERIFY2(!res.value(QLatin1String("isError")).toBool(true), qPrintable(text(res)));
        // A value never reads as an option of the command it goes to.
        for (const char *tool : {"remove", "show"}) {
            res = call(tool, {{QStringLiteral("game"), QStringLiteral("--all")}, {QStringLiteral("yes"), true}});
            QVERIFY(res.value(QLatin1String("isError")).toBool());
            QVERIFY2(text(res).contains(QLatin1String("cannot start with")), qPrintable(text(res)));
        }
        res = call("profile_use", {{QStringLiteral("profile"), QStringLiteral("--clear")}});
        QVERIFY(res.value(QLatin1String("isError")).toBool());
        // Except where the value belongs to an option.
        QVERIFY(QDir().mkpath(game("mcpd")));
        res = call("new", {{QStringLiteral("folder"), game("mcpd")}, {QStringLiteral("title"), QStringLiteral("--Dashing")},
                           {QStringLiteral("executable"), QStringLiteral("/bin/true")}, {QStringLiteral("id"), QStringLiteral("mcpd")}});
        QVERIFY2(!res.value(QLatin1String("isError")).toBool(true), qPrintable(text(res)));
        // A string that looks like JSON stays a string; numbers stay numbers.
        QVERIFY(!call("set", {{QStringLiteral("game"), QStringLiteral("mcpw")}, {QStringLiteral("path"), QStringLiteral("status")},
                              {QStringLiteral("value"), QStringLiteral("true")}}).value(QLatin1String("isError")).toBool(true));
        QVERIFY(!call("set", {{QStringLiteral("game"), QStringLiteral("mcpw")}, {QStringLiteral("path"), QStringLiteral("year")},
                              {QStringLiteral("value"), 1999}}).value(QLatin1String("isError")).toBool(true));
        QCOMPARE(doc().value(QLatin1String("status")), QJsonValue(QStringLiteral("true")));
        QCOMPARE(doc().value(QLatin1String("year")), QJsonValue(1999));
        // An invalid value is refused and nothing is written.
        res = call("set", {{QStringLiteral("game"), QStringLiteral("mcpw")}, {QStringLiteral("path"), QStringLiteral("year")},
                           {QStringLiteral("value"), QStringLiteral("soon")}});
        QVERIFY(res.value(QLatin1String("isError")).toBool());
        QCOMPARE(doc().value(QLatin1String("year")), QJsonValue(1999));
        // edit: merge patch over stdin; null deletes.
        res = call("edit", {{QStringLiteral("game"), QStringLiteral("mcpw")},
                            {QStringLiteral("patch"), QJsonObject{{QStringLiteral("genre"), QStringLiteral("rpg")},
                                                                  {QStringLiteral("year"), QJsonValue::Null}}}});
        QVERIFY2(!res.value(QLatin1String("isError")).toBool(true), qPrintable(text(res)));
        QCOMPARE(doc().value(QLatin1String("genre")).toString(), QStringLiteral("rpg"));
        QVERIFY(!doc().contains(QLatin1String("year")));
        // dryRun writes nothing.
        call("set", {{QStringLiteral("game"), QStringLiteral("mcpw")}, {QStringLiteral("path"), QStringLiteral("genre")},
                     {QStringLiteral("value"), QStringLiteral("x")}, {QStringLiteral("dryRun"), true}});
        QCOMPARE(doc().value(QLatin1String("genre")).toString(), QStringLiteral("rpg"));
        // version add with a patch, then default.
        res = call("version", {{QStringLiteral("action"), QStringLiteral("add")}, {QStringLiteral("target"), QStringLiteral("mcpw:alt")},
                               {QStringLiteral("patch"), QJsonObject{{QStringLiteral("arguments"), QJsonArray{QStringLiteral("-x")}}}}});
        QVERIFY2(!res.value(QLatin1String("isError")).toBool(true), qPrintable(text(res)));
        QVERIFY(!call("version", {{QStringLiteral("action"), QStringLiteral("default")}, {QStringLiteral("target"), QStringLiteral("mcpw:alt")}})
                     .value(QLatin1String("isError")).toBool(true));
        QCOMPARE(doc().value(QLatin1String("defaultVersion")).toString(), QStringLiteral("alt"));
        QCOMPARE(doc().value(QLatin1String("versions")).toArray().at(1).toObject().value(QLatin1String("arguments")).toArray().at(0).toString(),
                 QStringLiteral("-x"));

        // Destructive tools refuse without yes: true, and are annotated as such.
        res = call("remove", {{QStringLiteral("game"), QStringLiteral("mcpw")}});
        QVERIFY(res.value(QLatin1String("isError")).toBool());
        QVERIFY(text(res).contains(QLatin1String("yes: true")));
        QVERIFY(run({QStringLiteral("show"), QStringLiteral("mcpw")}).rc == 0);
        res = call("remove", {{QStringLiteral("game"), QStringLiteral("mcpw")}, {QStringLiteral("yes"), true}});
        QVERIFY2(!res.value(QLatin1String("isError")).toBool(true), qPrintable(text(res)));
        QCOMPARE(run({QStringLiteral("show"), QStringLiteral("mcpw")}).rc, 3);
        QVERIFY(QFile::exists(game("mcpw/trebucket.json")));
        QVERIFY(!call("add", {{QStringLiteral("folder"), game("mcpw")}}).value(QLatin1String("isError")).toBool(true));
        QCOMPARE(run({QStringLiteral("show"), QStringLiteral("mcpw")}).rc, 0);

        const Run r = run({QStringLiteral("mcp")}, QByteArray(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})") + '\n', 60000);
        QHash<QString, QJsonObject> ann;
        for (const QJsonValue &t : QJsonDocument::fromJson(r.out.trimmed()).object().value(QLatin1String("result")).toObject()
                                       .value(QLatin1String("tools")).toArray())
            ann.insert(t.toObject().value(QLatin1String("name")).toString(), t.toObject().value(QLatin1String("annotations")).toObject());
        for (const char *t : {"remove", "data_reset", "prefix_reset", "profile_remove", "remote_remove"})
            QVERIFY2(ann.value(QLatin1String(t)).value(QLatin1String("destructiveHint")).toBool(), t);
        for (const char *t : {"remote_status", "remote_list"})
            QVERIFY2(ann.value(QLatin1String(t)).value(QLatin1String("readOnlyHint")).toBool(), t);
        // Remote: no server set is no error for the status; deleting asks first.
        res = call("remote_status", {});
        QVERIFY2(!res.value(QLatin1String("isError")).toBool(true), qPrintable(text(res)));
        QVERIFY(QJsonDocument::fromJson(text(res).toUtf8()).object().contains(QLatin1String("games")));
        res = call("remote_remove", {{QStringLiteral("game"), QStringLiteral("x")}, {QStringLiteral("delete"), true}});
        QVERIFY(res.value(QLatin1String("isError")).toBool());
        QVERIFY(text(res).contains(QLatin1String("Ask the user")));
        res = call("remote_remove", {{QStringLiteral("game"), QStringLiteral("x")}, {QStringLiteral("delete"), true},
                                     {QStringLiteral("dryRun"), true}});
        QVERIFY2(!res.value(QLatin1String("isError")).toBool(true), qPrintable(text(res)));
        QVERIFY(QJsonDocument::fromJson(text(res).toUtf8()).object().value(QLatin1String("dryRun")).toBool());
        for (const char *t : {"new", "add", "set", "edit", "version"}) {
            QVERIFY2(ann.contains(QLatin1String(t)), t);
            QVERIFY2(!ann.value(QLatin1String(t)).value(QLatin1String("readOnlyHint")).toBool(true), t);
            QVERIFY2(!ann.value(QLatin1String(t)).value(QLatin1String("destructiveHint")).toBool(true), t);
        }
        // Profiles: the password goes over stdin, never into argv.
        res = call("profile_add", {{QStringLiteral("name"), QStringLiteral("Ana")}, {QStringLiteral("password"), QStringLiteral("pw1")}});
        QVERIFY2(!res.value(QLatin1String("isError")).toBool(true), qPrintable(text(res)));
        QVERIFY(QJsonDocument::fromJson(text(res).toUtf8()).object().value(QLatin1String("password")).toBool());
        res = call("profile_list", {});
        QCOMPARE(QJsonDocument::fromJson(text(res).toUtf8()).object().value(QLatin1String("current")).toString(), QStringLiteral("ana"));
        res = call("profile_password", {{QStringLiteral("profile"), QStringLiteral("ana")}, {QStringLiteral("clear"), true}});
        QVERIFY(!QJsonDocument::fromJson(text(res).toUtf8()).object().value(QLatin1String("password")).toBool(true));
        res = call("show", {{QStringLiteral("game"), QStringLiteral("mcpw")}, {QStringLiteral("profile"), QStringLiteral("nobody")}});
        QVERIFY(res.value(QLatin1String("isError")).toBool());
        QVERIFY(call("profile_remove", {{QStringLiteral("profile"), QStringLiteral("ana")}}).value(QLatin1String("isError")).toBool());
        res = call("profile_remove", {{QStringLiteral("profile"), QStringLiteral("ana")}, {QStringLiteral("yes"), true}});
        QVERIFY2(!res.value(QLatin1String("isError")).toBool(true), qPrintable(text(res)));
        QCOMPARE(run({QStringLiteral("remove"), QStringLiteral("mcpw")}).rc, 0);
    }

    // serve announces itself over mDNS (avahi-publish-service, here a fake
    // one first on PATH) while it listens beyond this machine, and the
    // announcement goes with it.
    void serveAnnounce()
    {
        const QString bin = m_tmp.filePath(QStringLiteral("announce-bin"));
        const QString log = m_tmp.filePath(QStringLiteral("announce.log"));
        QDir().mkpath(bin);
        {
            QFile f(bin + QStringLiteral("/avahi-publish-service"));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("#!/bin/sh\n"
                    "echo \"$*\" >> \"$ANNOUNCE_LOG\"\n"
                    "trap 'echo bye >> \"$ANNOUNCE_LOG\"; exit 0' TERM\n"
                    "while :; do sleep 0.1; done\n");
            f.close();
            f.setPermissions(f.permissions() | QFile::ExeOwner);
        }
        quint16 port = 0;
        {
            QTcpServer probe;
            QVERIFY(probe.listen(QHostAddress::AnyIPv4, 0));
            port = probe.serverPort();
        }
        const QHash<QString, QString> env{
            {QStringLiteral("PATH"), bin + QLatin1Char(':') + qEnvironmentVariable("PATH")},
            {QStringLiteral("ANNOUNCE_LOG"), log}};
        QProcess server;
        server.setProcessEnvironment(testEnv(env));
        server.start(QStringLiteral(TREBUCKET_BIN), {QStringLiteral("serve"), QStringLiteral("--listen"),
                                                      QStringLiteral("0.0.0.0:%1").arg(port), QStringLiteral("--quiet"),
                                                      QStringLiteral("--no-sessions")});
        QVERIFY(server.waitForStarted());
        QTRY_VERIFY_WITH_TIMEOUT(readFile(log).contains("_trebucket._tcp"), 10000);
        const QByteArray line = readFile(log);
        QVERIFY2(line.contains(" _trebucket._tcp " + QByteArray::number(port) + " version="), line.constData());
        QVERIFY(line.contains("path=/api/v1"));
        QTRY_VERIFY(run({QStringLiteral("serve"), QStringLiteral("status"), QStringLiteral("--json")}, {}, 30000, env)
                        .obj().value(QLatin1String("announced")).toBool());
        QCOMPARE(run({QStringLiteral("serve"), QStringLiteral("stop")}, {}, 30000, env).rc, 0);
        QVERIFY(server.waitForFinished(10000));
        QTRY_VERIFY_WITH_TIMEOUT(readFile(log).contains("bye"), 5000);
    }

    void serve()
    {
        // MCP over HTTP moved to `serve`.
        Run r = run({QStringLiteral("mcp"), QStringLiteral("--http")});
        QCOMPARE(r.rc, 2);
        QVERIFY(r.err.contains("serve"));
        QCOMPARE(run({QStringLiteral("serve"), QStringLiteral("key")}).rc, 3);
        r = run({QStringLiteral("mcp"), QStringLiteral("key"), QStringLiteral("--new"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QByteArray key = r.obj().value(QLatin1String("key")).toString().toLatin1();
        QVERIFY(key.startsWith("tbk_"));
        QCOMPARE(run({QStringLiteral("serve"), QStringLiteral("key"), QStringLiteral("--new")}).rc, 2);   // needs --yes
        const QString conf = m_tmp.filePath(QStringLiteral("XDG_CONFIG_HOME/trebucket/trebucket.conf"));
        QCOMPARE(QFileInfo(conf).permissions() & (QFile::ReadGroup | QFile::ReadOther), QFile::Permissions());
        QVERIFY(readFile(conf).contains("serve"));
        QCOMPARE(run({QStringLiteral("serve"), QStringLiteral("set"), QStringLiteral("trusted-proxies"), QStringLiteral("nope")}).rc, 2);
        QCOMPARE(run({QStringLiteral("serve"), QStringLiteral("set"), QStringLiteral("listen"), QStringLiteral("nohost:1")}).rc, 2);
        QCOMPARE(run({QStringLiteral("serve"), QStringLiteral("--listen"), QStringLiteral("1.2.3.4:99999")}).rc, 2);
        r = run({QStringLiteral("serve"), QStringLiteral("set"), QStringLiteral("trusted-proxies"), QStringLiteral("127.0.0.1, 10.0.0.0/8"),
                 QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QCOMPARE(r.obj().value(QLatin1String("trustedProxies")).toArray().size(), 2);
        QCOMPARE(r.obj().value(QLatin1String("running")).toBool(true), false);

        // A game with a cover, a profile with a password.
        QVERIFY(writeFile(game("srv/go.sh"), "#!/bin/sh\n", true));
        const QByteArray png = QByteArray("\x89PNG\r\n\x1a\n", 8) + "not really";
        QVERIFY(writeFile(game("srv/Cover/front.png"), png));
        QVERIFY(writeFile(game("srv/trebucket.json"), R"({"schema":1,"id":"srv","title":"Served",
            "versions":[{"id":"main","runner":"native","executable":"./go.sh"}]})"));
        QCOMPARE(run({QStringLiteral("add"), game("srv")}).rc, 0);
        QCOMPARE(run({QStringLiteral("profile"), QStringLiteral("add"), QStringLiteral("sam")}).rc, 0);
        QCOMPARE(run({QStringLiteral("profile"), QStringLiteral("add"), QStringLiteral("kit")}).rc, 0);
        QCOMPARE(run({QStringLiteral("profile"), QStringLiteral("passwd"), QStringLiteral("sam")}, "s3cret\n").rc, 0);
        QCOMPARE(run({QStringLiteral("profile"), QStringLiteral("passwd"), QStringLiteral("kit")}, "k1t\n").rc, 0);
        QCOMPARE(run({QStringLiteral("profile"), QStringLiteral("admin"), QStringLiteral("kit"), QStringLiteral("--off")}).rc, 0);

        QProcess server;
        server.setProcessEnvironment(testEnv());
        server.start(QStringLiteral(TREBUCKET_BIN), {QStringLiteral("serve"), QStringLiteral("--listen"), QStringLiteral("127.0.0.1:0"),
                                                      QStringLiteral("--quiet")});
        QVERIFY(server.waitForStarted());
        const auto status = [this] {
            return run({QStringLiteral("serve"), QStringLiteral("status"), QStringLiteral("--json")}).obj();
        };
        QString url;
        for (int i = 0; i < 100 && url.isEmpty(); ++i) {
            url = status().value(QLatin1String("url")).toString();
            if (url.isEmpty())
                QTest::qWait(100);
        }
        QVERIFY2(!url.isEmpty(), server.readAllStandardError().constData());
        const quint16 port = quint16(url.section(QLatin1Char(':'), -1).toUInt());
        QVERIFY(port > 0);
        QCOMPARE(run({QStringLiteral("serve")}).rc, 1);   // one per user and machine
        QCOMPARE(run({QStringLiteral("serve"), QStringLiteral("start")}).rc, 4);

        struct Resp {
            int status = 0;
            QByteArray head, body;
            QByteArray header(const QByteArray &n) const
            {
                for (const QByteArray &l : head.split('\n'))
                    if (l.toLower().startsWith(n.toLower() + ':'))
                        return l.mid(n.size() + 1).trimmed();
                return {};
            }
            QJsonObject obj() const { return QJsonDocument::fromJson(body).object(); }
        };
        const auto http = [port](const QByteArray &method, const QByteArray &path, const QList<QByteArray> &headers = {},
                                 const QByteArray &body = {}) {
            QTcpSocket s;
            s.connectToHost(QStringLiteral("127.0.0.1"), port);
            Resp out;
            if (!s.waitForConnected(5000))
                return out;
            QByteArray req = method + ' ' + path + " HTTP/1.1\r\nHost: localhost\r\n";
            for (const QByteArray &h : headers)
                req += h + "\r\n";
            if (!body.isEmpty() || method == "POST")
                req += "Content-Type: application/json\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n";
            req += "\r\n" + body;
            s.write(req);
            QByteArray resp;
            while (s.waitForReadyRead(30000))
                resp += s.readAll();
            const int split = resp.indexOf("\r\n\r\n");
            out.head = resp.left(split);
            out.body = split < 0 ? QByteArray() : resp.mid(split + 4);
            out.status = resp.mid(9, 3).toInt();
            return out;
        };
        const auto bearer = [](const QByteArray &k) { return QByteArray("Authorization: Bearer ") + k; };
        const auto basic = [](const QByteArray &user, const QByteArray &pw) {
            return QByteArray("Authorization: Basic ") + (user + ':' + pw).toBase64();
        };

        Resp res = http("GET", "/api/v1/status");
        QCOMPARE(res.status, 200);
        QCOMPARE(res.obj().value(QLatin1String("api")).toInt(), 1);
        res = http("GET", "/api/v1/library");
        QCOMPARE(res.status, 401);
        QVERIFY(res.head.contains("WWW-Authenticate: Basic"));
        QCOMPARE(http("GET", "/api/v1/library", {bearer("tbk_wrong")}).status, 401);
        res = http("GET", "/api/v1/library", {bearer(key)});
        QVERIFY2(res.status == 200, res.body.constData());
        QVERIFY(res.body.contains("\"srv\""));
        const QByteArray etag = res.header("ETag");
        QVERIFY(!etag.isEmpty());
        QCOMPARE(http("GET", "/api/v1/library", {bearer(key), "If-None-Match: " + etag}).status, 304);
        QCOMPARE(http("GET", "/nothing", {bearer(key)}).status, 404);
        QCOMPARE(http("GET", "/api/v1/games/srv", {bearer(key)}).obj().value(QLatin1String("title")).toString(), QStringLiteral("Served"));
        QCOMPARE(http("GET", "/api/v1/games/nope", {bearer(key)}).status, 404);
        QVERIFY(http("GET", "/api/v1/games/..%2Fx", {bearer(key)}).status >= 400);
        res = http("GET", "/api/v1/games/srv/cover", {bearer(key)});
        QCOMPARE(res.status, 200);
        QCOMPARE(res.header("Content-Type"), QByteArray("image/png"));
        QCOMPARE(res.body, png);

        // Profiles sign in with their password; MCP is for admins.
        res = http("GET", "/api/v1/me", {basic("sam", "s3cret")});
        QCOMPARE(res.status, 200);
        QCOMPARE(res.obj().value(QLatin1String("profile")).toString(), QStringLiteral("sam"));
        QCOMPARE(res.obj().value(QLatin1String("via")).toString(), QStringLiteral("password"));
        QCOMPARE(http("GET", "/api/v1/me", {basic("sam", "wrong")}).status, 401);
        QCOMPARE(http("GET", "/api/v1/sessions", {basic("kit", "k1t")}).status, 200);
        const QByteArray init = R"({"jsonrpc":"2.0","id":7,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"t","version":"1"}}})";
#ifdef TREBUCKET_HAVE_MCP
        QCOMPARE(http("POST", "/mcp", {basic("kit", "k1t")}, init).status, 403);
        res = http("POST", "/mcp", {bearer(key)}, init);
        QVERIFY2(res.status == 200, res.body.constData());
        QCOMPARE(res.obj().value(QLatin1String("id")).toInt(), 7);
        QCOMPARE(http("POST", "/mcp", {bearer(key)}, R"({"jsonrpc":"2.0","method":"notifications/initialized"})").status, 202);
        res = http("POST", "/mcp", {bearer(key)},
                   R"({"jsonrpc":"2.0","id":8,"method":"tools/call","params":{"name":"list","arguments":{}}})");
        QCOMPARE(res.obj().value(QLatin1String("result")).toObject().value(QLatin1String("isError")).toBool(true), false);
#else
        QCOMPARE(http("POST", "/mcp", {bearer(key)}, init).status, 501);
#endif

        // What a web page may send is refused, whatever credentials go with it.
        QCOMPARE(http("POST", "/mcp", {bearer(key), "Origin: http://evil.example"}, init).status, 403);
        QCOMPARE(http("POST", "/api/v1/games/srv/launch", {bearer(key), "Origin: null"}, "{}").status, 403);
        // Replies do not render as a page, nor take their type from the content.
        res = http("GET", "/api/v1/games/srv/cover", {bearer(key)});
        QCOMPARE(res.header("X-Content-Type-Options"), QByteArray("nosniff"));
        QVERIFY(res.header("Content-Security-Policy").contains("sandbox"));
        const QByteArray cover = res.body;
        QVERIFY(cover.size() > 1);
        QCOMPARE(http("GET", "/api/v1/games/srv/cover", {bearer(key), "If-None-Match: " + res.header("ETag")}).status, 304);
        res = http("GET", "/api/v1/games/srv/cover", {bearer(key), "Range: bytes=-1"});
        QCOMPARE(res.status, 206);
        QCOMPARE(res.body, cover.right(1));
        // A suffix length that cannot be negated.
        res = http("GET", "/api/v1/games/srv/cover", {bearer(key), "Range: bytes=--9223372036854775808"});
        QVERIFY2(res.status == 200 || res.status == 416, res.head.constData());
        res = http("GET", "/api/v1/games/srv/cover", {bearer(key), "Range: bytes=-99999999999"});
        QVERIFY2(res.status == 200 || res.body == cover, res.head.constData());
        // Ids may be folder names, but never an option or a path.
        QCOMPARE(http("GET", "/api/v1/games/-x/cover", {bearer(key)}).status, 404);

        // Behind a trusted proxy the client is the X-Forwarded-For hop: one
        // client throttled after 10 failures, another not. A refused
        // credential counts once, however often it is tried.
        for (int i = 0; i < 5; ++i)
            QCOMPARE(http("GET", "/api/v1/me", {basic("sam", "again"), "X-Forwarded-For: 203.0.113.9"}).status, 401);
        for (int i = 0; i < 8; ++i)
            QCOMPARE(http("GET", "/api/v1/me", {basic("sam", "no" + QByteArray::number(i)), "X-Forwarded-For: 203.0.113.9"}).status, 401);
        QCOMPARE(http("GET", "/api/v1/me", {basic("sam", "no8"), "X-Forwarded-For: 203.0.113.9"}).status, 401);
        QCOMPARE(http("GET", "/api/v1/me", {basic("sam", "no9"), "X-Forwarded-For: 203.0.113.9"}).status, 429);
        // A sign-in not proven yet is held back, one proven already is not:
        // whoever guesses behind the same address cannot lock it out.
        QCOMPARE(http("GET", "/api/v1/me", {basic("kit", "k1t2"), "X-Forwarded-For: 203.0.113.9"}).status, 429);
        QCOMPARE(http("GET", "/api/v1/me", {basic("sam", "s3cret"), "X-Forwarded-For: 203.0.113.9"}).status, 200);
        QCOMPARE(http("GET", "/api/v1/me", {basic("sam", "s3cret"), "X-Forwarded-For: 203.0.113.10"}).status, 200);
        // A spoofed hop left of an untrusted one counts for nothing.
        QCOMPARE(http("GET", "/api/v1/me", {basic("sam", "s3cret"), "X-Forwarded-For: 203.0.113.9, 198.51.100.1"}).status, 200);

        // Password checks are limited in all, from however many addresses;
        // the key is not held back by them.
        int busy = 0;
        for (int i = 0; i < 30; ++i) {
            res = http("GET", "/api/v1/me", {basic("sam", "w" + QByteArray::number(i)), "X-Forwarded-For: 198.51.100." + QByteArray::number(i + 1)});
            if (res.status == 429) {
                ++busy;
                QVERIFY(!res.header("Retry-After").isEmpty());
            } else {
                QCOMPARE(res.status, 401);
            }
        }
        QVERIFY(busy >= 5);
        QCOMPARE(http("GET", "/api/v1/me", {bearer(key)}).status, 200);

        // Settings apply while it runs: no proxy trusted, so the header is
        // ignored and the client is 127.0.0.1 again; a new key.
        QCOMPARE(run({QStringLiteral("serve"), QStringLiteral("set"), QStringLiteral("trusted-proxies"), QStringLiteral("--delete")}).rc, 0);
        const auto waitFor = [&](const std::function<bool()> &f) {
            for (int i = 0; i < 200; ++i) {
                if (f())
                    return true;
                QTest::qWait(100);
            }
            return false;
        };
        QVERIFY(waitFor([&] {
            return http("GET", "/api/v1/me", {basic("sam", "s3cret"), "X-Forwarded-For: 203.0.113.9"}).status == 200;
        }));
        r = run({QStringLiteral("serve"), QStringLiteral("key"), QStringLiteral("--new"), QStringLiteral("--yes"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        const QByteArray old = key;
        key = r.obj().value(QLatin1String("key")).toString().toLatin1();
        QVERIFY(key != old);
        QVERIFY(waitFor([&] { return http("GET", "/api/v1/me", {bearer(key)}).status == 200; }));
        QCOMPARE(http("GET", "/api/v1/me", {bearer(old)}).status, 401);

        // The Home Assistant key: the library, the sessions and control.
        r = run({QStringLiteral("serve"), QStringLiteral("key"), QStringLiteral("--ha"), QStringLiteral("--new"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        const QByteArray haKey = r.obj().value(QLatin1String("key")).toString().toLatin1();
        QVERIFY(haKey.startsWith("tbh_"));
        QVERIFY(haKey != key);
        QCOMPARE(run({QStringLiteral("serve"), QStringLiteral("key"), QStringLiteral("--ha"), QStringLiteral("--new")}).rc, 2);
        QCOMPARE(run({QStringLiteral("serve"), QStringLiteral("status"), QStringLiteral("--ha")}).rc, 2);
        QVERIFY(waitFor([&] { return http("GET", "/api/v1/me", {bearer(haKey)}).status == 200; }));
        QCOMPARE(http("GET", "/api/v1/me", {bearer(haKey)}).obj().value(QLatin1String("via")).toString(), QStringLiteral("ha"));
        res = http("GET", "/api/v1/library", {bearer(haKey)});
        QCOMPARE(res.status, 200);
        QVERIFY(!res.obj().value(QLatin1String("games")).toArray().isEmpty());
        QCOMPARE(http("GET", "/api/v1/games/srv", {bearer(haKey)}).status, 200);
        QCOMPARE(http("GET", "/api/v1/games/srv/cover", {bearer(haKey)}).status, 200);
        // This machine's own remote games: Home Assistant sees them and their
        // covers; another trebucket does not.
        QVERIFY(writeFile(game("mir/Cover/a.png"), png));
        QVERIFY(writeFile(game("mir/.trebucket-remote/mirror.json"), "{}"));
        QVERIFY(writeFile(game("mir/trebucket.json"), R"({"schema":1,"id":"mir","title":"Mirrored",
            "versions":[{"id":"main","runner":"native","executable":"./go.sh"}]})"));
        const QString remoteConf = m_tmp.filePath(QStringLiteral("XDG_CONFIG_HOME/trebucket/remote.json"));
        QVERIFY(!QFileInfo::exists(remoteConf));
        QVERIFY(writeFile(remoteConf, QJsonDocument(QJsonObject{{QStringLiteral("games"), QJsonArray{QJsonObject{
            {QStringLiteral("id"), QStringLiteral("mir")}, {QStringLiteral("folder"), game("mir")}}}}}).toJson()));
        res = http("GET", "/api/v1/library", {bearer(haKey)});
        QVERIFY(res.body.contains("\"mirror\":true"));
        res = http("GET", "/api/v1/games/mir/cover", {bearer(haKey)});
        QCOMPARE(res.status, 200);
        QCOMPARE(res.body, png);
        QCOMPARE(http("GET", "/api/v1/games/mir/cover", {bearer(key)}).status, 404);
        QCOMPARE(http("GET", "/api/v1/games/srv/cover", {bearer(key)}).status, 200);
        QVERIFY(QFile::remove(remoteConf));
        QCOMPARE(http("POST", "/api/v1/games/srv/launch", {bearer(haKey)}).status, 403);
        QCOMPARE(http("POST", "/mcp", {bearer(haKey)}, "{}").status, 403);
        QCOMPARE(http("GET", "/api/v1/games/srv/files", {bearer(haKey)}).status, 403);
        // No front end: the state says so, requests are refused.
        res = http("GET", "/api/v1/control/state", {bearer(haKey)});
        QCOMPARE(res.status, 200);
        QVERIFY(res.obj().value(QLatin1String("frontend")).isNull());
        QVERIFY(res.obj().value(QLatin1String("sessions")).isArray());
        res = http("POST", "/api/v1/control/stop", {bearer(haKey)}, "{}");
        QCOMPARE(res.status, 409);
        QCOMPARE(res.obj().value(QLatin1String("error")).toObject().value(QLatin1String("code")).toString(), QStringLiteral("no_frontend"));
        QCOMPARE(http("POST", "/api/v1/control/launch", {bearer(haKey)}, "{}").status, 400);
        QCOMPARE(http("POST", "/api/v1/control/launch", {bearer(haKey)}, R"({"game":"nope"})").status, 404);
        QCOMPARE(http("POST", "/api/v1/control/explode", {bearer(haKey)}, "{}").status, 404);
        QCOMPARE(http("GET", "/api/v1/control/launch", {bearer(haKey)}).status, 405);
        res = http("GET", "/api/v1/control/events", {bearer(haKey)});
        QCOMPARE(res.obj().value(QLatin1String("reset")).toBool(), true);
        const qint64 seq0 = res.obj().value(QLatin1String("seq")).toInteger();
        res = http("GET", "/api/v1/control/stats", {bearer(haKey)});
        QCOMPARE(res.status, 200);
        QVERIFY(res.obj().contains(QLatin1String("playSeconds")));
        QCOMPARE(http("GET", "/api/v1/control/stats?profile=nobody", {bearer(haKey)}).status, 404);
        {
            // A front end: serve subscribes within a few seconds.
            FakeFront front(m_tmp.filePath(QStringLiteral("XDG_RUNTIME_DIR/trebucket/front.sock")));
            front.start();
            QVERIFY(waitFor([&] { return front.listening.load(); }));
            QVERIFY(waitFor([&] {
                return http("GET", "/api/v1/control/state", {bearer(haKey)}).obj().value(QLatin1String("frontend")).toObject()
                           .value(QLatin1String("front")).toString() == QLatin1String("kiosk");
            }));
            res = http("POST", "/api/v1/control/launch", {bearer(haKey)}, R"({"game":"srv","profile":"sam","folder":"/etc"})");
            QVERIFY2(res.status == 200, res.body.constData());
            const QJsonObject asked = res.obj().value(QLatin1String("request")).toObject();
            QCOMPARE(asked.value(QLatin1String("cmd")).toString(), QStringLiteral("launch"));
            QCOMPARE(asked.value(QLatin1String("folder")).toString(), game("srv"));   // the game's, not the body's
            QCOMPARE(asked.value(QLatin1String("profile")).toString(), QStringLiteral("sam"));
            res = http("POST", "/api/v1/control/power", {bearer(key)}, R"({"action":"reboot"})");
            QCOMPARE(res.status, 409);
            QCOMPARE(res.obj().value(QLatin1String("error")).toObject().value(QLatin1String("code")).toString(), QStringLiteral("game_running"));
            // The events since seq0: the front end's state, what it was asked.
            res = http("GET", "/api/v1/control/events?wait=5&after=" + QByteArray::number(seq0), {bearer(haKey)});
            QCOMPARE(res.status, 200);
            QStringList kinds;
            for (const QJsonValue &e : res.obj().value(QLatin1String("events")).toArray())
                kinds << e.toObject().value(QLatin1String("event")).toObject().value(QLatin1String("event")).toString();
            QVERIFY2(kinds.contains(QLatin1String("state")) && kinds.contains(QLatin1String("asked")), qPrintable(kinds.join(',')));
            // Nothing new: the poll waits, then answers empty.
            const qint64 seq1 = res.obj().value(QLatin1String("seq")).toInteger();
            QElapsedTimer t;
            t.start();
            res = http("GET", "/api/v1/control/events?wait=1&after=" + QByteArray::number(seq1), {bearer(haKey)});
            QVERIFY(t.elapsed() >= 900);
            QVERIFY(res.obj().value(QLatin1String("events")).toArray().isEmpty());
        }
        // The front end gone: serve says so.
        QVERIFY(waitFor([&] {
            return http("GET", "/api/v1/control/state", {bearer(haKey)}).obj().value(QLatin1String("frontend")).isNull();
        }));
        r = run({QStringLiteral("serve"), QStringLiteral("key"), QStringLiteral("--ha"), QStringLiteral("--delete")});
        QCOMPARE(r.rc, 0);
        QVERIFY(waitFor([&] { return http("GET", "/api/v1/me", {bearer(haKey)}).status == 401; }));

        QJsonObject st = status();
        QCOMPARE(st.value(QLatin1String("running")).toBool(), true);
        QCOMPARE(st.value(QLatin1String("daemon")).toObject().value(QLatin1String("http")).toObject()
                     .value(QLatin1String("listening")).toBool(), true);
        r = run({QStringLiteral("serve"), QStringLiteral("stop"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY(server.waitForFinished(5000));
        QCOMPARE(server.exitCode(), 0);
        QCOMPARE(status().value(QLatin1String("running")).toBool(true), false);
        QCOMPARE(run({QStringLiteral("serve"), QStringLiteral("stop")}).rc, 3);

        // XDG autostart entry.
        const QString autostart = m_tmp.filePath(QStringLiteral("XDG_CONFIG_HOME/autostart/trebucket-serve.desktop"));
        QCOMPARE(run({QStringLiteral("serve"), QStringLiteral("autostart"), QStringLiteral("on")}).rc, 0);
        QVERIFY(readFile(autostart).contains(" serve"));
        QVERIFY(run({QStringLiteral("serve"), QStringLiteral("autostart"), QStringLiteral("--json")}).obj()
                    .value(QLatin1String("autostart")).toBool());
        QCOMPARE(run({QStringLiteral("serve"), QStringLiteral("autostart"), QStringLiteral("off")}).rc, 0);
        QVERIFY(!QFile::exists(autostart));

        QCOMPARE(run({QStringLiteral("profile"), QStringLiteral("remove"), QStringLiteral("kit"), QStringLiteral("--yes")}).rc, 0);
        QCOMPARE(run({QStringLiteral("profile"), QStringLiteral("remove"), QStringLiteral("sam"), QStringLiteral("--yes")}).rc, 0);
        QCOMPARE(run({QStringLiteral("remove"), QStringLiteral("srv")}).rc, 0);
    }

    void remote()
    {
        // A server with an archive game, a folder game and a profile; two
        // client machines (their own XDG dirs) play from it.
        const QByteArray runSh = "#!/bin/sh\n"
                                 "mkdir -p SAVE && echo \"$(cat SAVE/n 2>/dev/null)x\" > SAVE/n\n"
                                 "cat data.dat > SAVE/seen\n";
        QVERIFY(write7z(game("rg/base.7z"), {{"run.sh", runSh, 0755}, {"data.dat", "one\n"}}));
        QVERIFY(writeFile(game("rg/trebucket.json"), R"({"schema":1,"id":"rg","title":"Remote Game",
            "versions":[{"id":"main","runner":"native","executable":"./run.sh","keepBuild":true,
                         "source":{"type":"archive","path":"base.7z"}}]})"));
        QVERIFY(writeFile(game("rf/bin/go.sh"), "#!/bin/sh\necho ran > ran.txt\n", true));
        QVERIFY(writeFile(game("rf/asset.dat"), "asset"));
        QVERIFY(writeFile(game("rf/trebucket.json"), R"({"schema":1,"id":"rf","title":"Remote Folder",
            "versions":[{"id":"main","runner":"native","executable":"./bin/go.sh"}]})"));
        QCOMPARE(run({QStringLiteral("add"), game("rg")}).rc, 0);
        QCOMPARE(run({QStringLiteral("add"), game("rf")}).rc, 0);
        QCOMPARE(run({QStringLiteral("profile"), QStringLiteral("add"), QStringLiteral("sam")}).rc, 0);
        QCOMPARE(run({QStringLiteral("profile"), QStringLiteral("passwd"), QStringLiteral("sam")}, "s3cret\n").rc, 0);

        quint16 port = 0;
        {
            QTcpServer probe;
            QVERIFY(probe.listen(QHostAddress::LocalHost, 0));
            port = probe.serverPort();
        }
        const QString url = QStringLiteral("http://127.0.0.1:%1").arg(port);
        QProcess server;
        const auto startServer = [&] {
            server.setProcessEnvironment(testEnv());
            server.start(QStringLiteral(TREBUCKET_BIN), {QStringLiteral("serve"), QStringLiteral("--listen"),
                                                          QStringLiteral("127.0.0.1:%1").arg(port), QStringLiteral("--quiet")});
            if (!server.waitForStarted())
                return false;
            for (int i = 0; i < 100; ++i) {
                QTcpSocket s;
                s.connectToHost(QStringLiteral("127.0.0.1"), port);
                if (s.waitForConnected(200))
                    return true;
                QTest::qWait(100);
            }
            return false;
        };
        const auto stopServer = [&] {
            const bool ok = run({QStringLiteral("serve"), QStringLiteral("stop")}).rc == 0;
            return server.waitForFinished(5000) && ok;
        };
        QVERIFY2(startServer(), server.readAllStandardError().constData());

        const auto clientEnv = [this](const char *name) {
            QHash<QString, QString> env;
            for (const char *v : {"XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_RUNTIME_DIR"}) {
                const QString dir = m_tmp.filePath(QLatin1String(name) + QLatin1Char('/') + QLatin1String(v));
                QDir().mkpath(dir);
                QFile::setPermissions(dir, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
                env.insert(QLatin1String(v), dir);
            }
            return env;
        };
        const QHash<QString, QString> env1 = clientEnv("c1"), env2 = clientEnv("c2");
        const auto c1 = [&](const QStringList &args, const QByteArray &in = {}) { return run(args, in, 60000, env1); };
        const auto c2 = [&](const QStringList &args, const QByteArray &in = {}) { return run(args, in, 60000, env2); };
        const auto launch = [](const std::function<Run(const QStringList &, const QByteArray &)> &c, const char *id,
                               bool update = false) {
            QStringList args{QStringLiteral("launch"), QLatin1String(id), QStringLiteral("--foreground")};
            if (update)
                args << QStringLiteral("--update");
            return c(args, {});
        };
        const QString serverSave = game("rg/data/main/sam/files/SAVE");

        // An upload without a length cannot replace a save with nothing.
        {
            QTcpSocket s;
            s.connectToHost(QStringLiteral("127.0.0.1"), port);
            QVERIFY(s.waitForConnected(5000));
            s.write("PUT /api/v1/games/rg/data/file?version=main&dir=0&path=SAVE/n HTTP/1.1\r\nHost: x\r\nAuthorization: Basic "
                    + QByteArray("sam:s3cret").toBase64() + "\r\n\r\n");
            QByteArray resp;
            while (s.waitForReadyRead(30000))
                resp += s.readAll();
            QVERIFY2(resp.startsWith("HTTP/1.1 411"), resp.constData());
        }

        // Sign in, see the library, add.
        Run r = c1({QStringLiteral("remote"), QStringLiteral("login"), QStringLiteral("sam")}, "s3cret\n");
        QCOMPARE(r.rc, 2);   // no server set
        QCOMPARE(c1({QStringLiteral("remote"), QStringLiteral("url"), QStringLiteral("ftp://x")}).rc, 2);
        QCOMPARE(c1({QStringLiteral("remote"), QStringLiteral("url"), url}).rc, 0);
        QCOMPARE(c1({QStringLiteral("remote"), QStringLiteral("login"), QStringLiteral("sam")}, "wrong\n").rc, 5);
        r = c1({QStringLiteral("remote"), QStringLiteral("login"), QStringLiteral("sam"), QStringLiteral("--json")}, "s3cret\n");
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY(!r.out.contains("s3cret"));
        const QString remoteJson = m_tmp.filePath(QStringLiteral("c1/XDG_CONFIG_HOME/trebucket/remote.json"));
        QCOMPARE(QFileInfo(remoteJson).permissions() & (QFile::ReadGroup | QFile::ReadOther), QFile::Permissions());
        r = c1({QStringLiteral("remote"), QStringLiteral("list"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QStringList ids;
        for (const QJsonValue &v : r.arr())
            ids << v.toObject().value(QLatin1String("id")).toString();
        QVERIFY(ids.contains(QStringLiteral("rg")) && ids.contains(QStringLiteral("rf")));
        QCOMPARE(c1({QStringLiteral("remote"), QStringLiteral("add"), QStringLiteral("nope")}).rc, 3);
        r = c1({QStringLiteral("remote"), QStringLiteral("add"), QStringLiteral("rg"), QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        const QString m1 = r.obj().value(QLatin1String("folder")).toString();
        QVERIFY(QFile::exists(m1 + QStringLiteral("/trebucket.json")));
        QVERIFY(!QFile::exists(m1 + QStringLiteral("/base.7z")));   // sources come with the first launch
        const QString save1 = m1 + QStringLiteral("/data/main/files/SAVE");

        // First launch downloads, builds, plays; the saves and play time go
        // to the server's profile.
        r = launch(c1, "rg");
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY(QFile::exists(m1 + QStringLiteral("/base.7z")));
        QCOMPARE(readFile(save1 + QStringLiteral("/n")), QByteArray("x\n"));
        QCOMPARE(readFile(serverSave + QStringLiteral("/n")), QByteArray("x\n"));
        QVERIFY(readFile(game("rg/stats.sam.json")).contains("\"launches\": 1"));

        // A second machine picks the saves up and hands them back.
        QCOMPARE(c2({QStringLiteral("remote"), QStringLiteral("url"), url}).rc, 0);
        QCOMPARE(c2({QStringLiteral("remote"), QStringLiteral("login"), QStringLiteral("sam")}, "s3cret\n").rc, 0);
        r = c2({QStringLiteral("remote"), QStringLiteral("add"), QStringLiteral("rg"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        const QString m2 = r.obj().value(QLatin1String("folder")).toString();
        QVERIFY2(launch(c2, "rg").rc == 0, "second machine");
        QCOMPARE(readFile(m2 + QStringLiteral("/data/main/files/SAVE/n")), QByteArray("xx\n"));
        QCOMPARE(readFile(serverSave + QStringLiteral("/n")), QByteArray("xx\n"));
        QVERIFY2(launch(c1, "rg").rc == 0, "back on the first");
        QCOMPARE(readFile(save1 + QStringLiteral("/n")), QByteArray("xxx\n"));

        // Upstream changes: a check reports it, a plain launch plays what is
        // here, --update rebuilds.
        QVERIFY(write7z(game("rg/base.7z"), {{"run.sh", runSh, 0755}, {"data.dat", "second\n"}}));
        r = c1({QStringLiteral("remote"), QStringLiteral("update"), QStringLiteral("rg"), QStringLiteral("--check"),
                QStringLiteral("--json")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY(r.obj().value(QLatin1String("updateAvailable")).toBool());
        r = launch(c1, "rg");
        QCOMPARE(r.rc, 0);
        QVERIFY2((r.out + r.err).contains("update is available"), (r.out + r.err).constData());
        QCOMPARE(readFile(save1 + QStringLiteral("/seen")), QByteArray("one\n"));
        r = launch(c1, "rg", true);
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QCOMPARE(readFile(save1 + QStringLiteral("/seen")), QByteArray("second\n"));
        r = c1({QStringLiteral("remote"), QStringLiteral("update"), QStringLiteral("rg"), QStringLiteral("--check"),
                QStringLiteral("--json")});
        QVERIFY(!r.obj().value(QLatin1String("updateAvailable")).toBool(true));

        // Folder mode: a plain copy, the executable bit kept.
        r = c1({QStringLiteral("remote"), QStringLiteral("add"), QStringLiteral("rf"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        const QString mf = r.obj().value(QLatin1String("folder")).toString();
        r = launch(c1, "rf");
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY(QFileInfo(mf + QStringLiteral("/bin/go.sh")).isExecutable());
        QCOMPARE(readFile(mf + QStringLiteral("/asset.dat")), QByteArray("asset"));
        QCOMPARE(readFile(mf + QStringLiteral("/ran.txt")), QByteArray("ran\n"));

        // The server away: the game still plays, saves and play time wait
        // for `remote sync`.
        const QByteArray before = readFile(serverSave + QStringLiteral("/n"));
        QVERIFY(stopServer());
        r = launch(c1, "rg");
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY(c1({QStringLiteral("remote"), QStringLiteral("--json")}).obj().value(QLatin1String("pending")).toBool());
        QCOMPARE(c1({QStringLiteral("remote"), QStringLiteral("sync")}).rc, 1);
        QVERIFY2(startServer(), server.readAllStandardError().constData());
        QCOMPARE(readFile(serverSave + QStringLiteral("/n")), before);
        r = c1({QStringLiteral("remote"), QStringLiteral("sync")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY(!c1({QStringLiteral("remote"), QStringLiteral("--json")}).obj().value(QLatin1String("pending")).toBool(true));
        QCOMPARE(readFile(serverSave + QStringLiteral("/n")), readFile(save1 + QStringLiteral("/n")));

        // Changed on both sides: the server's copy wins, this machine's is
        // kept under conflicts/.
        QVERIFY(writeFile(save1 + QStringLiteral("/n"), "local\n"));
        QVERIFY(writeFile(serverSave + QStringLiteral("/n"), "server!\n"));
        r = launch(c1, "rg");
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY((r.out + r.err).contains("changed both here and on the server"));
        QCOMPARE(readFile(save1 + QStringLiteral("/n")), QByteArray("server!x\n"));
        QCOMPARE(readFile(serverSave + QStringLiteral("/n")), QByteArray("server!x\n"));
        bool kept = false;
        QDirIterator it(m1 + QStringLiteral("/.trebucket-remote/conflicts"), QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext())
            kept |= readFile(it.next()) == "local\n";
        QVERIFY(kept);

        // keepSources off: the sources go once built; the build stays.
        QCOMPARE(c1({QStringLiteral("remote"), QStringLiteral("set"), QStringLiteral("keep-sources"), QStringLiteral("off")}).rc, 0);
        r = launch(c1, "rg", true);
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY(!QFile::exists(m1 + QStringLiteral("/base.7z")));
        r = launch(c1, "rg", true);   // nothing new: nothing downloaded
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QVERIFY(!QFile::exists(m1 + QStringLiteral("/base.7z")));
        QCOMPARE(c1({QStringLiteral("remote"), QStringLiteral("set"), QStringLiteral("keep-sources"), QStringLiteral("on")}).rc, 0);

        // Forget the games; the server stays as it was. --delete takes the
        // kept build along.
        const QJsonArray builds = c1({QStringLiteral("build"), QStringLiteral("list"), QStringLiteral("--json")})
                                   .obj()
                                   .value(QStringLiteral("builds"))
                                   .toArray();
        QCOMPARE(builds.size(), 1);
        const QString keptDir = builds.at(0).toObject().value(QStringLiteral("dir")).toString();
        QVERIFY(QFileInfo(keptDir).isDir());
        QCOMPARE(c1({QStringLiteral("remote"), QStringLiteral("remove"), QStringLiteral("rg"), QStringLiteral("--delete")}).rc, 2);
        QCOMPARE(c1({QStringLiteral("remote"), QStringLiteral("remove"), QStringLiteral("rg"), QStringLiteral("--delete"),
                     QStringLiteral("--yes")}).rc, 0);
        QVERIFY(!QFile::exists(m1));
        QVERIFY(!QFile::exists(keptDir));
        QVERIFY(!QFile::exists(keptDir + QStringLiteral(".build.json")));
        QCOMPARE(c1({QStringLiteral("remote"), QStringLiteral("remove"), QStringLiteral("rf")}).rc, 0);
        QVERIFY(QFile::exists(mf));
        QCOMPARE(c1({QStringLiteral("list"), QStringLiteral("--json")}).arr().size(), 0);
        QCOMPARE(c1({QStringLiteral("remote"), QStringLiteral("logout")}).rc, 0);
        QCOMPARE(c1({QStringLiteral("remote"), QStringLiteral("list")}).rc, 5);
        QVERIFY(QFile::exists(game("rg/base.7z")));

        QVERIFY(stopServer());
        QCOMPARE(run({QStringLiteral("profile"), QStringLiteral("remove"), QStringLiteral("sam"), QStringLiteral("--yes")}).rc, 0);
        QCOMPARE(run({QStringLiteral("remove"), QStringLiteral("rg")}).rc, 0);
        QCOMPARE(run({QStringLiteral("remove"), QStringLiteral("rf")}).rc, 0);
    }

    void codeExecution()
    {
        const QString conf = m_tmp.filePath(QStringLiteral("XDG_CONFIG_HOME/trebucket/trebucket.conf"));
        const QString configFolder = QFileInfo(conf).absolutePath();
        const auto state = [this] {
            return run({QStringLiteral("config"), QStringLiteral("code-execution"), QStringLiteral("--json")})
                .obj().value(QLatin1String("codeExecution")).toString();
        };
        QCOMPARE(state(), QStringLiteral("allow"));
        QCOMPARE(run({QStringLiteral("config"), QStringLiteral("code-execution"), QStringLiteral("allow")}).rc, 0);
        QCOMPARE(run({QStringLiteral("config"), QStringLiteral("code-execution"), QStringLiteral("maybe")}).rc, 2);
        QCOMPARE(run({QStringLiteral("config"), QStringLiteral("code-execution"), QStringLiteral("forbid")}).rc, 1);   // needs --yes
        QCOMPARE(run({QStringLiteral("config"), QStringLiteral("code-execution"), QStringLiteral("forbid"), QStringLiteral("--dry-run")}).rc, 0);
        QCOMPARE(state(), QStringLiteral("allow"));
        QVERIFY(run({QStringLiteral("serve"), QStringLiteral("set"), QStringLiteral("token-days"), QStringLiteral("4000")}).rc == 2);
        QVERIFY(run({QStringLiteral("serve"), QStringLiteral("set"), QStringLiteral("token-days"), QStringLiteral("week")}).rc == 2);
        QCOMPARE(run({QStringLiteral("serve"), QStringLiteral("set"), QStringLiteral("token-days"), QStringLiteral("7"), QStringLiteral("--json")})
                     .obj().value(QLatin1String("tokenDays")).toInt(), 7);

        QCOMPARE(run({QStringLiteral("profile"), QStringLiteral("add"), QStringLiteral("sam")}).rc, 0);
        QCOMPARE(run({QStringLiteral("profile"), QStringLiteral("passwd"), QStringLiteral("sam")}, "s3cret\n").rc, 0);

        // A game that leaves a mark when it runs, one with saves, and one
        // whose data dir is, through a mistake, inside the config folder.
        const QString mark = game("ce/ran.txt");
        QVERIFY(writeFile(game("ce/go.sh"), "#!/bin/sh\ntouch ran.txt\n", true));
        QVERIFY(writeFile(game("ce/trebucket.json"),
                          R"({"schema":1,"id":"ce","title":"Exec","versions":[{"id":"main","runner":"native","executable":"./go.sh"}]})"));
        QVERIFY(write7z(game("cs/base.7z"), {{"run.sh", "#!/bin/sh\n", 0755}}));
        const QByteArray archived = R"("versions":[{"id":"main","runner":"native","executable":"./run.sh","source":{"type":"archive","path":"base.7z"})";
        QVERIFY(writeFile(game("cs/trebucket.json"), R"({"schema":1,"id":"cs","title":"Saves",)" + archived + "}]}"));
        QVERIFY(write7z(game("cc/base.7z"), {{"run.sh", "#!/bin/sh\n", 0755}}));
        QVERIFY(writeFile(game("cc/trebucket.json"),
                          R"({"schema":1,"id":"cc","title":"Config",)" + archived + R"(,"data":")" + configFolder.toUtf8() + R"(/{profile}"}]})"));
        for (const char *g : {"ce", "cs", "cc"})
            QCOMPARE(run({QStringLiteral("add"), game(g)}).rc, 0);
        const QByteArray key = run({QStringLiteral("serve"), QStringLiteral("key"), QStringLiteral("--new"), QStringLiteral("--yes"),
                                    QStringLiteral("--json")}).obj().value(QLatin1String("key")).toString().toLatin1();
        QVERIFY(!key.isEmpty());

        quint16 port = 0;
        {
            QTcpServer probe;
            QVERIFY(probe.listen(QHostAddress::LocalHost, 0));
            port = probe.serverPort();
        }
        QProcess server;
        server.setProcessEnvironment(testEnv());
        server.start(QStringLiteral(TREBUCKET_BIN), {QStringLiteral("serve"), QStringLiteral("--listen"),
                                                      QStringLiteral("127.0.0.1:%1").arg(port), QStringLiteral("--quiet")});
        QVERIFY(server.waitForStarted());
        struct Resp {
            int status = 0;
            QByteArray body;
            QJsonObject obj() const { return QJsonDocument::fromJson(body).object(); }
        };
        const auto http = [port](const QByteArray &method, const QByteArray &path, const QByteArray &auth = {}, const QByteArray &body = {}) {
            Resp out;
            QTcpSocket s;
            s.connectToHost(QStringLiteral("127.0.0.1"), port);
            if (!s.waitForConnected(1000))
                return out;
            QByteArray req = method + ' ' + path + " HTTP/1.1\r\nHost: localhost\r\n";
            if (!auth.isEmpty())
                req += "Authorization: " + auth + "\r\n";
            if (method != "GET")
                req += "Content-Type: application/json\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n";
            s.write(req + "\r\n" + body);
            QByteArray resp;
            while (s.waitForReadyRead(30000))
                resp += s.readAll();
            out.status = resp.mid(9, 3).toInt();
            out.body = resp.mid(resp.indexOf("\r\n\r\n") + 4);
            return out;
        };
        const auto until = [](const std::function<bool()> &f) {
            for (int i = 0; i < 60; ++i) {
                if (f())
                    return true;
                QTest::qWait(100);
            }
            return false;
        };
        QVERIFY(until([&] { return http("GET", "/api/v1/status").status == 200; }));
        const QByteArray keyAuth = "Bearer " + key;
        const QByteArray samAuth = "Basic " + QByteArray("sam:s3cret").toBase64();
        const auto status = [&] { return http("GET", "/api/v1/status").obj(); };
        QCOMPARE(status().value(QLatin1String("codeExecution")).toString(), QStringLiteral("allow"));
        QVERIFY(status().value(QLatin1String("sessions")).toBool());
        // Never, whatever is allowed.
        QCOMPARE(http("PUT", "/api/v1/games/cs/data/file?version=main&dir=0&path=trebucket.json", samAuth, "{}").status, 403);
        QCOMPARE(http("DELETE", "/api/v1/games/cs/data/file?version=main&dir=0&path=sub/trebucket.json", samAuth).status, 403);

#ifdef TREBUCKET_HAVE_MCP
        const auto mcp = [&](const char *method, const QJsonObject &params) {
            return http("POST", "/mcp", keyAuth,
                        QJsonDocument(QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")}, {QStringLiteral("id"), 1},
                                                  {QStringLiteral("method"), QLatin1String(method)}, {QStringLiteral("params"), params}})
                            .toJson(QJsonDocument::Compact)).obj().value(QLatin1String("result")).toObject();
        };
        const auto call = [&](const char *tool, const QJsonObject &args = {}) {
            return mcp("tools/call", QJsonObject{{QStringLiteral("name"), QLatin1String(tool)}, {QStringLiteral("arguments"), args}});
        };
        const auto refused = [](const QJsonObject &r) { return r.value(QLatin1String("isError")).toBool(); };
        QVERIFY(refused(call("forbid_code_execution")));
        QCOMPARE(state(), QStringLiteral("allow"));
        QVERIFY(!refused(call("forbid_code_execution", {{QStringLiteral("dryRun"), true}})));
        QCOMPARE(state(), QStringLiteral("allow"));
        QVERIFY(!refused(call("forbid_code_execution", {{QStringLiteral("yes"), true}})));
        QCOMPARE(state(), QStringLiteral("forbid"));

        // Only what reads is left, and only by id.
        QStringList tools;
        for (const QJsonValue &t : mcp("tools/list", {}).value(QLatin1String("tools")).toArray())
            tools << t.toObject().value(QLatin1String("name")).toString();
        QVERIFY(tools.contains(QStringLiteral("show")));
        QVERIFY(tools.contains(QStringLiteral("forbid_code_execution")));
        QVERIFY(tools.contains(QStringLiteral("projectile_inspect")));
        for (const char *t : {"launch", "set", "edit", "version", "new", "add", "remove", "prefix_reset", "data_reset",
                              "cmdline", "profile_passwd", "stop", "projectile_apply"})
            QVERIFY2(!tools.contains(QLatin1String(t)), t);
        QVERIFY(refused(call("projectile_apply", {{QStringLiteral("file"), QStringLiteral("x.projectile")}})));
        QVERIFY(refused(call("launch", {{QStringLiteral("target"), QStringLiteral("ce")}})));
        QVERIFY(refused(call("cmdline", {{QStringLiteral("target"), QStringLiteral("ce")}})));
        QVERIFY(refused(call("set", {{QStringLiteral("target"), QStringLiteral("ce")}, {QStringLiteral("path"), QStringLiteral("title")},
                                     {QStringLiteral("value"), QStringLiteral("x")}})));
        QVERIFY(refused(call("verify", {{QStringLiteral("target"), QStringLiteral("cs")}, {QStringLiteral("store"), true}})));
        QVERIFY(refused(call("show", {{QStringLiteral("game"), game("ce")}})));
        QVERIFY(refused(call("show", {{QStringLiteral("game"), QStringLiteral("..")}})));
        QVERIFY(!refused(call("show", {{QStringLiteral("game"), QStringLiteral("ce")}})));
        QVERIFY(!refused(call("verify", {{QStringLiteral("target"), QStringLiteral("cs")}})));
        QVERIFY(readFile(game("ce/trebucket.json")).contains("\"Exec\""));
#endif
        QCOMPARE(run({QStringLiteral("config"), QStringLiteral("code-execution"), QStringLiteral("forbid"), QStringLiteral("--yes")}).rc, 0);
        QCOMPARE(state(), QStringLiteral("forbid"));

        // Nothing starts, by any road.
        QCOMPARE(status().value(QLatin1String("codeExecution")).toString(), QStringLiteral("forbid"));
        QVERIFY(until([&] { return !status().value(QLatin1String("sessions")).toBool(true); }));
        Resp res = http("POST", "/api/v1/games/ce/launch", samAuth, "{}");
        QCOMPARE(res.status, 403);
        QVERIFY2(res.body.contains("code_execution_forbidden"), res.body.constData());
        Run r = run({QStringLiteral("launch"), QStringLiteral("ce"), QStringLiteral("--foreground"), QStringLiteral("--json")});
        QCOMPARE(r.rc, 1);
        QVERIFY2((r.out + r.err).contains("code_execution_forbidden"), (r.out + r.err).constData());
        QVERIFY((r.out + r.err).contains(conf.toUtf8()));
        QCOMPARE(run({QStringLiteral("launch"), QStringLiteral("ce"), QStringLiteral("--dry-run")}).rc, 0);
        QVERIFY(run({QStringLiteral("__supervise"), game("ce"), QStringLiteral("main")}).rc != 0);
        QVERIFY(!QFile::exists(mark));
        // Applying one may start innoextract; reading one starts nothing.
        const QString pj = makeProjectile(m_tmp.filePath(QStringLiteral("f.projectile")),
                                          "projectile(1, \"f\", \"1\");\nworkdir(\"f\");\nfput(\"x\", \"x.txt\");\n", {});
        const QString pjInto = m_tmp.filePath(QStringLiteral("pjgames"));
        QCOMPARE(run({QStringLiteral("projectile"), QStringLiteral("inspect"), pj, QStringLiteral("--json")}).rc, 0);
        r = run({QStringLiteral("projectile"), QStringLiteral("apply"), pj, QStringLiteral("--into"), pjInto, QStringLiteral("--json")});
        QCOMPARE(r.rc, 1);
        QVERIFY2((r.out + r.err).contains("code_execution_forbidden"), (r.out + r.err).constData());
        QVERIFY(!QFile::exists(pjInto));

        // No way back from here.
        r = run({QStringLiteral("config"), QStringLiteral("code-execution"), QStringLiteral("allow")});
        QCOMPARE(r.rc, 1);
        QVERIFY(r.err.contains(conf.toUtf8()));
        QCOMPARE(state(), QStringLiteral("forbid"));
        QCOMPARE(http("PUT", "/api/v1/games/cc/data/file?version=main&dir=0&path=n", samAuth, "1").status, 403);
        QVERIFY(!QFile::exists(configFolder + QStringLiteral("/sam/n")));
        QCOMPARE(http("PUT", "/api/v1/games/cc/data/file?version=main&dir=0&path=../trebucket.conf", samAuth, "x").status, 400);
        QVERIFY(QDir().mkpath(game("cs/data/main/sam")));
        QVERIFY(QFile::link(configFolder, game("cs/data/main/sam/out")));
        QCOMPARE(http("PUT", "/api/v1/games/cs/data/file?version=main&dir=0&path=out/trebucket.conf", samAuth, "x").status, 400);
        QVERIFY(QFile::remove(game("cs/data/main/sam/out")));
        // A data dir that is itself a link.
        QVERIFY(QFile::rename(game("cs/data/main/sam"), game("cs/data/main/kept")));
        QVERIFY(QFile::link(configFolder, game("cs/data/main/sam")));
        QCOMPARE(http("PUT", "/api/v1/games/cs/data/file?version=main&dir=0&path=trebucket.conf", samAuth,
                      "[security]\ncodeExecution=allow\n").status, 403);
        QCOMPARE(http("DELETE", "/api/v1/games/cs/data/file?version=main&dir=0&path=trebucket.conf", samAuth).status, 403);
        QCOMPARE(state(), QStringLiteral("forbid"));
        QVERIFY(QFile::remove(game("cs/data/main/sam")));
        QVERIFY(QFile::rename(game("cs/data/main/kept"), game("cs/data/main/sam")));

        // The server still serves, saves included.
        QCOMPARE(http("GET", "/api/v1/library", samAuth).status, 200);
        QCOMPARE(http("PUT", "/api/v1/games/cs/data/file?version=main&dir=0&path=SAVE/n", samAuth, "1").status, 201);

        // Sign-ins that age, by a token from long ago: the server's own
        // recipe (serve.h).
        const auto tokenOf = [&](qint64 age) {
            const QByteArray payload =
                QJsonDocument(QJsonObject{{QStringLiteral("p"), QStringLiteral("sam")},
                                          {QStringLiteral("t"), double(QDateTime::currentSecsSinceEpoch() - age)}})
                    .toJson(QJsonDocument::Compact)
                    .toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals);
            const QJsonDocument ps = QJsonDocument::fromJson(readFile(configFolder + QStringLiteral("/profiles.json")));
            QByteArray hash;
            for (const QJsonValue &p : ps.object().value(QLatin1String("profiles")).toArray())
                if (p.toObject().value(QLatin1String("id")).toString() == QLatin1String("sam"))
                    hash = p.toObject().value(QLatin1String("password")).toString().toUtf8();
            const QByteArray secret = QSettings(conf, QSettings::IniFormat).value(QStringLiteral("serve/tokenSecret")).toByteArray();
            return "Bearer tbt_" + payload + '.'
                + QMessageAuthenticationCode::hash(payload + '\n' + hash, secret, QCryptographicHash::Sha256)
                      .toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals);
        };
        res = http("POST", "/api/v1/login", samAuth);
        QCOMPARE(res.status, 200);
        const QByteArray token = "Bearer " + res.obj().value(QLatin1String("token")).toString().toLatin1();
        QVERIFY(!res.obj().value(QLatin1String("expires")).toString().isEmpty());
        QCOMPARE(http("GET", "/api/v1/library", token).status, 200);
        // A token does not buy a newer token.
        QCOMPARE("Bearer " + http("POST", "/api/v1/login", token).obj().value(QLatin1String("token")).toString().toLatin1(), token);
        const QByteArray recent = tokenOf(3 * 86400), old = tokenOf(8 * 86400);
        QCOMPARE(http("GET", "/api/v1/library", recent).status, 200);
        // An old sign-in polling away is not someone guessing.
        for (int i = 0; i < 30; ++i) {
            res = http("GET", "/api/v1/library", old);
            QCOMPARE(res.status, 401);
        }
        QVERIFY2(res.body.contains("expired"), res.body.constData());
        QCOMPARE(http("POST", "/api/v1/login", old).status, 401);
        QCOMPARE(http("POST", "/api/v1/login", samAuth).status, 200);
        // A change applies to tokens already out, cached or not.
        QCOMPARE(run({QStringLiteral("serve"), QStringLiteral("set"), QStringLiteral("token-days"), QStringLiteral("1")}).rc, 0);
        QVERIFY(until([&] { return http("GET", "/api/v1/library", recent).status == 401; }));
        QCOMPARE(http("GET", "/api/v1/library", token).status, 200);
        QCOMPARE(run({QStringLiteral("serve"), QStringLiteral("set"), QStringLiteral("token-days"), QStringLiteral("--delete")}).rc, 0);
        QVERIFY(until([&] { return http("GET", "/api/v1/library", old).status == 200; }));

        // Only a hand on the file lifts it; a slip keeps it forbidden.
        const auto handEdit = [&](const QByteArray &value) {
            QByteArray c = readFile(conf);
            const qsizetype at = c.indexOf("codeExecution=");
            const qsizetype end = c.indexOf('\n', at);
            return at >= 0 && writeFile(conf, c.left(at) + "codeExecution=" + value + c.mid(end));
        };
        for (const QByteArray &v : {QByteArray("alow"), QByteArray("forbid, please"), QByteArray()}) {
            QVERIFY(handEdit(v));
            QCOMPARE(state(), QStringLiteral("forbid"));
        }
        QVERIFY(QFile::setPermissions(conf, QFileDevice::Permissions()));
        if (!QFile(conf).open(QIODevice::ReadOnly))   // (not as root)
            QCOMPARE(state(), QStringLiteral("forbid"));
        QVERIFY(QFile::setPermissions(conf, QFile::ReadOwner | QFile::WriteOwner));
        QVERIFY(handEdit("Allow"));
        QCOMPARE(state(), QStringLiteral("allow"));
        QVERIFY(until([&] { return status().value(QLatin1String("sessions")).toBool(); }));
        QCOMPARE(http("POST", "/api/v1/games/ce/launch", samAuth, "{}").status, 202);
        QVERIFY(until([&] { return QFile::exists(mark); }));
        QVERIFY(until([&] { return http("GET", "/api/v1/sessions", samAuth).obj().value(QLatin1String("sessions")).toArray().isEmpty(); }));
        QVERIFY(run({QStringLiteral("serve"), QStringLiteral("stop")}).rc == 0);
        QVERIFY(server.waitForFinished(5000));

        // A config folder that moves leaves the setting where it is.
        QCOMPARE(run({QStringLiteral("config"), QStringLiteral("code-execution"), QStringLiteral("forbid"), QStringLiteral("--yes")}).rc, 0);
        const QString moved = m_tmp.filePath(QStringLiteral("ce-config"));
        r = run({QStringLiteral("config"), QStringLiteral("dir"), moved});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QCOMPARE(state(), QStringLiteral("forbid"));
        QVERIFY(readFile(conf).contains("codeExecution=forbid"));
        QVERIFY(!readFile(moved + QStringLiteral("/trebucket.conf")).contains("codeExecution"));
        r = run({QStringLiteral("config"), QStringLiteral("dir"), QStringLiteral("--reset"), QStringLiteral("--replace")});
        QVERIFY2(r.rc == 0, (r.out + r.err).constData());
        QCOMPARE(state(), QStringLiteral("forbid"));

        QVERIFY(handEdit("allow"));
        QCOMPARE(run({QStringLiteral("profile"), QStringLiteral("remove"), QStringLiteral("sam"), QStringLiteral("--yes")}).rc, 0);
        for (const char *g : {"ce", "cs", "cc"})
            QCOMPARE(run({QStringLiteral("remove"), QLatin1String(g)}).rc, 0);
    }

    void convertRefuses7zOutput()
    {
        QVERIFY(writeFile(game("delta/go.sh"), "#!/bin/sh\n", true));
        Run r = run({QStringLiteral("new"), game("delta"), QStringLiteral("--title"), QStringLiteral("Delta"),
                     QStringLiteral("--json")});
        QCOMPARE(r.rc, 0);
        r = run({QStringLiteral("convert"), QStringLiteral("delta"), QStringLiteral("--output"), QStringLiteral("delta.7z"),
                 QStringLiteral("--json")});
        QCOMPARE(r.rc, 1);
        QVERIFY(r.err.contains(".zip"));
        QVERIFY(!QFile::exists(game("delta/delta.7z")));
    }
};

QTEST_GUILESS_MAIN(TestCli)
#include "test_cli.moc"
