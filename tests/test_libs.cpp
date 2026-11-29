// SPDX-License-Identifier: EUPL-1.2
// Shared libraries: names and versions, staging and installing, lookup,
// what a version takes from them, validation and the remote mirror.
#include "core/game.h"
#include "core/libs.h"
#include "core/padmap.h"
#include "core/remote.h"
#include "core/savestates.h"
#include "core/settings.h"
#include "core/util.h"
#include "core/validate.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTest>

using namespace tb;

namespace {

void put(const QString &path, const QByteArray &data)
{
    QDir().mkpath(QFileInfo(path).path());
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QCOMPARE(f.write(data), data.size());
}

const QByteArray kReg = "Windows Registry Editor Version 5.00\n\n[HKEY_CURRENT_USER\\Software\\Demo]\n\"x\"=\"1\"\n";

} // namespace

class TestLibs : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    int m_n = 0;

    // A folder flib() would take: lib.json, the .reg files it names, files.
    QString source(const QJsonObject &manifest, const QMap<QString, QByteArray> &files,
                   const QMap<QString, QByteArray> &reg = {})
    {
        const QString d = m_dir.filePath(QStringLiteral("src%1").arg(++m_n));
        put(d + QStringLiteral("/lib.json"), QJsonDocument(manifest).toJson());
        for (auto it = reg.cbegin(); it != reg.cend(); ++it)
            put(d + QLatin1Char('/') + it.key(), it.value());
        for (auto it = files.cbegin(); it != files.cend(); ++it)
            put(d + QLatin1Char('/') + it.key(), it.value());
        return d;
    }

    // Installs `name` `version` with these overrides (and a.reg if `reg`).
    void install(const QString &name, const QString &version, const QStringList &overrides = {}, bool reg = false,
                 const QByteArray &dll = "dll")
    {
        QJsonObject wine;
        if (!overrides.isEmpty())
            wine.insert(QStringLiteral("dllOverrides"), QJsonArray::fromStringList(overrides));
        if (reg)
            wine.insert(QStringLiteral("registry"), QJsonArray{QStringLiteral("a.reg")});
        QJsonObject m{{QStringLiteral("version"), version}};
        if (!wine.isEmpty())
            m.insert(QStringLiteral("wine"), wine);
        QMap<QString, QByteArray> r;
        if (reg)
            r.insert(QStringLiteral("a.reg"), kReg);
        const QString from = source(m, {{QStringLiteral("ddraw.dll"), dll}}, r);
        QString err;
        const auto s = stageLib(from, name, &err);
        QVERIFY2(s, qPrintable(err));
        QVERIFY2(installLib(*s, QJsonObject{{QStringLiteral("projectile"), QStringLiteral("t")}}, &err), qPrintable(err));
    }

    // A game folder with one wine version taking these layers.
    Game game(const QString &layers, const QString &wine = QStringLiteral("{}"), const QString &type = QStringLiteral("layers"))
    {
        const QString d = m_dir.filePath(QStringLiteral("game%1").arg(++m_n));
        QDir().mkpath(d + QStringLiteral("/base"));
        put(d + QStringLiteral("/base/game.exe"), "MZ");
        put(d + QStringLiteral("/trebucket.json"),
            QStringLiteral(R"({"schema":1,"id":"g%1","title":"G","versions":[{"id":"main","runner":"wine",)"
                           R"("executable":"game.exe","wine":%2,"source":{"type":"%3","layers":%4}}]})")
                .arg(m_n)
                .arg(wine, type, layers)
                .toUtf8());
        return Game::load(d);
    }

    static QStringList errorsOf(const Game &g)
    {
        ValidateOptions o;
        o.checkPrograms = false;
        QStringList out;
        for (const Issue &i : validateGame(g, o))
            if (i.level == Issue::Error)
                out << i.path + QStringLiteral(": ") + i.message;
        return out;
    }

private Q_SLOTS:
    void initTestCase() { qputenv("TREBUCKET_CONFIG_DIR", m_dir.filePath(QStringLiteral("config")).toUtf8()); }

    void init() { QDir(libsDir()).removeRecursively(); }

    void namesAndVersions()
    {
        QVERIFY(validLibName(QStringLiteral("cnc-ddraw")));
        QVERIFY(validLibName(QStringLiteral("dgvoodoo2")));
        QVERIFY(!validLibName(QStringLiteral("Cnc")));
        QVERIFY(!validLibName(QStringLiteral("../x")));
        QVERIFY(!validLibName(QStringLiteral(".x")));
        QVERIFY(!validLibName(QString()));
        QVERIFY(validLibVersion(QStringLiteral("7.1.0.0")));
        QVERIFY(!validLibVersion(QStringLiteral("1/2")));
        QVERIFY(compareLibVersions(QStringLiteral("1.10"), QStringLiteral("1.9")) > 0);
        QVERIFY(compareLibVersions(QStringLiteral("1.9"), QStringLiteral("1.9b")) > 0);
        QVERIFY(compareLibVersions(QStringLiteral("2"), QStringLiteral("10")) < 0);
        QCOMPARE(compareLibVersions(QStringLiteral("1.0"), QStringLiteral("1.0")), 0);
        QVERIFY(dllOverrideError(QStringLiteral("ddraw=n,b")).isEmpty());
        QVERIFY(dllOverrideError(QStringLiteral("d3d9,d3d11=n")).isEmpty());
        QVERIFY(dllOverrideError(QStringLiteral("ddraw=")).isEmpty());
        QVERIFY(!dllOverrideError(QStringLiteral("ddraw=x")).isEmpty());
        QVERIFY(!dllOverrideError(QStringLiteral("=n")).isEmpty());
        QVERIFY(!dllOverrideError(QStringLiteral("a;b=n")).isEmpty());
    }

    void stageAndInstall()
    {
        const QString from = source(QJsonObject{{QStringLiteral("version"), QStringLiteral("1.0")},
                                                {QStringLiteral("description"), QStringLiteral("demo")},
                                                {QStringLiteral("wine"), QJsonObject{{QStringLiteral("dllOverrides"), QJsonArray{QStringLiteral("ddraw=n,b")}},
                                                                                     {QStringLiteral("registry"), QJsonArray{QStringLiteral("a.reg")}}}}},
                                    {{QStringLiteral("ddraw.dll"), "dll"}, {QStringLiteral("sub/x.txt"), "x"}},
                                    {{QStringLiteral("a.reg"), kReg}});
        QString err;
        const auto s = stageLib(from, QStringLiteral("demo"), &err);
        QVERIFY2(s, qPrintable(err));
        QCOMPARE(s->version, QStringLiteral("1.0"));
        QCOMPARE(s->files.keys(), (QStringList{QStringLiteral("ddraw.dll"), QStringLiteral("sub/x.txt")}));
        QCOMPARE(s->manifest.value(QLatin1String("name")).toString(), QStringLiteral("demo"));
        QVERIFY(s->key.startsWith(QLatin1String("sha256:")));
        QCOMPARE(s->key.size(), 71);
        const QString text = libStageText(*s);
        QVERIFY2(text.contains(QLatin1String("DLL override: ddraw=n,b")), qPrintable(text));
        QVERIFY2(text.contains(QLatin1String("    | [HKEY_CURRENT_USER\\Software\\Demo]")), qPrintable(text));
        QVERIFY2(text.contains(QLatin1String("sub/x.txt  sha256:")), qPrintable(text));

        QVERIFY2(installLib(*s, QJsonObject{{QStringLiteral("key"), s->key}}, &err), qPrintable(err));
        const auto l = findLib(QStringLiteral("demo"), QString(), &err);
        QVERIFY2(l, qPrintable(err));
        QCOMPARE(l->dir, libsDir() + QStringLiteral("/demo/1.0"));
        QVERIFY(QFileInfo::exists(l->filesDir() + QStringLiteral("/sub/x.txt")));
        QVERIFY(!QFileInfo::exists(l->filesDir() + QStringLiteral("/lib.json")));
        QVERIFY(!QFileInfo::exists(l->filesDir() + QStringLiteral("/a.reg")));
        QCOMPARE(l->registry, QStringList{l->dir + QStringLiteral("/a.reg")});
        QCOMPARE(l->provenance.value(QLatin1String("key")).toString(), s->key);
        QCOMPARE(installedLibKey(*l, &err).value_or(QString()), s->key);
        QVERIFY(!l->builtin);
        const QJsonObject j = libJson(*l);
        QCOMPARE(j.value(QLatin1String("registry")).toArray().at(0).toString(), QStringLiteral("a.reg"));

        // Installing again replaces it whole.
        put(from + QStringLiteral("/sub/x.txt"), "changed");
        QFile::remove(from + QStringLiteral("/ddraw.dll"));
        const auto s2 = stageLib(from, QStringLiteral("demo"), &err);
        QVERIFY(s2 && s2->key != s->key);
        QVERIFY2(installLib(*s2, QJsonObject(), &err), qPrintable(err));
        QVERIFY(!QFileInfo::exists(l->filesDir() + QStringLiteral("/ddraw.dll")));
        QVERIFY(QDir(libsDir() + QStringLiteral("/demo")).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden)
                == QStringList{QStringLiteral("1.0")});

        QVERIFY(removeLib(QStringLiteral("demo"), QStringLiteral("1.0"), &err));
        QVERIFY(!QFileInfo::exists(libsDir() + QStringLiteral("/demo")));
        QVERIFY(!removeLib(QStringLiteral("demo"), QStringLiteral("1.0"), &err));
        QVERIFY(!removeLib(QStringLiteral(".."), QStringLiteral("1.0"), &err));
    }

    void stageRefuses()
    {
        QString err;
        const QJsonObject v{{QStringLiteral("version"), QStringLiteral("1")}};
        const QMap<QString, QByteArray> dll{{QStringLiteral("ddraw.dll"), "dll"}};
        // Another name in the manifest.
        QJsonObject named = v;
        named.insert(QStringLiteral("name"), QStringLiteral("other"));
        QVERIFY(!stageLib(source(named, dll), QStringLiteral("demo"), &err));
        // A registry file that is not there.
        QJsonObject reg = v;
        reg.insert(QStringLiteral("wine"), QJsonObject{{QStringLiteral("registry"), QJsonArray{QStringLiteral("b.reg")}}});
        QVERIFY(!stageLib(source(reg, dll), QStringLiteral("demo"), &err));
        QVERIFY2(err.contains(QLatin1String("b.reg")), qPrintable(err));
        // A bad override, an unknown key, no version.
        QJsonObject bad = v;
        bad.insert(QStringLiteral("wine"), QJsonObject{{QStringLiteral("dllOverrides"), QJsonArray{QStringLiteral("ddraw=x")}}});
        QVERIFY(!stageLib(source(bad, dll), QStringLiteral("demo"), &err));
        QJsonObject unknown = v;
        unknown.insert(QStringLiteral("run"), QStringLiteral("x"));
        QVERIFY(!stageLib(source(unknown, dll), QStringLiteral("demo"), &err));
        QVERIFY(!stageLib(source(QJsonObject(), dll), QStringLiteral("demo"), &err));
        // Nothing to take.
        QVERIFY(!stageLib(source(v, {}), QStringLiteral("demo"), &err));
        // A link.
        const QString linked = source(v, dll);
        QVERIFY(QFile::link(QStringLiteral("/etc/passwd"), linked + QStringLiteral("/passwd")));
        QVERIFY(!stageLib(linked, QStringLiteral("demo"), &err));
        // A bad name.
        QVERIFY(!stageLib(source(v, dll), QStringLiteral("Demo"), &err));
        QVERIFY(installedLibs().isEmpty());
    }

    void newestUnlessPinned()
    {
        install(QStringLiteral("demo"), QStringLiteral("1.9"));
        install(QStringLiteral("demo"), QStringLiteral("1.10"));
        install(QStringLiteral("aaa"), QStringLiteral("1"));
        QStringList seen;
        for (const LibInfo &l : installedLibs())
            seen << l.name + QLatin1Char(' ') + l.version;
        QCOMPARE(seen, (QStringList{QStringLiteral("aaa 1"), QStringLiteral("demo 1.10"), QStringLiteral("demo 1.9")}));
        QString err;
        QCOMPARE(findLib(QStringLiteral("demo"), QString(), &err)->version, QStringLiteral("1.10"));
        QCOMPARE(findLib(QStringLiteral("demo"), QStringLiteral("1.9"), &err)->version, QStringLiteral("1.9"));
        QVERIFY(!findLib(QStringLiteral("demo"), QStringLiteral("2"), &err));
        QVERIFY(!findLib(QStringLiteral("nope"), QString(), &err));

        // A broken version is skipped and reported.
        put(libsDir() + QStringLiteral("/demo/3/lib.json"), "{");
        QStringList warnings;
        QCOMPARE(installedLibs(&warnings).size(), 3);
        QCOMPARE(warnings.size(), 1);
        QCOMPARE(findLib(QStringLiteral("demo"), QString(), &err)->version, QStringLiteral("1.10"));

        const Game g = game(QStringLiteral(R"([{"path":"base"},{"lib":"demo"}])"));
        const Game pinned = game(QStringLiteral(R"([{"path":"base"},{"lib":"demo","version":"1.9"}])"));
        QCOMPARE(g.layerPath(g.versions().at(0).layers.at(1)), libsDir() + QStringLiteral("/demo/1.10/files"));
        QCOMPARE(pinned.layerPath(pinned.versions().at(0).layers.at(1)), libsDir() + QStringLiteral("/demo/1.9/files"));
        const QList<Game> games{g, pinned};
        QCOMPARE(libUsers(games, QStringLiteral("demo"), QStringLiteral("1.10")), QStringList{g.id() + QStringLiteral(":main")});
        QCOMPARE(libUsers(games, QStringLiteral("demo"), QStringLiteral("1.9")), QStringList{pinned.id() + QStringLiteral(":main")});
        QVERIFY(libUsers(games, QStringLiteral("aaa"), QStringLiteral("1")).isEmpty());
    }

    void overridesAndRegistry()
    {
        install(QStringLiteral("one"), QStringLiteral("1"), {QStringLiteral("ddraw,dinput=n,b")}, true);
        install(QStringLiteral("two"), QStringLiteral("1"), {QStringLiteral("ddraw=b"), QStringLiteral("d3d9=n")});
        const Game g = game(QStringLiteral(R"([{"path":"base"},{"lib":"one"},{"lib":"two"}])"),
                            QStringLiteral(R"({"dllOverrides":["d3d9=b"]})"));
        const Version v = g.versions().at(0);
        // two is the later layer: its ddraw wins; the version's own d3d9 wins.
        QCOMPARE(mergedDllOverrides(v),
                 (QStringList{QStringLiteral("dinput=n,b"), QStringLiteral("ddraw=b"), QStringLiteral("d3d9=b")}));
        QCOMPARE(libRegistryFiles(v), QStringList{libsDir() + QStringLiteral("/one/1/a.reg")});
        QCOMPARE(versionLibs(v).size(), 2);
        QVERIFY2(errorsOf(g).isEmpty(), qPrintable(errorsOf(g).join('\n')));
    }

    void validation()
    {
        install(QStringLiteral("demo"), QStringLiteral("1"));
        const auto has = [](const QStringList &errs, const QString &what) {
            for (const QString &e : errs)
                if (e.contains(what))
                    return true;
            qWarning("%s", qPrintable(errs.join('\n')));
            return false;
        };
        QVERIFY(has(errorsOf(game(QStringLiteral(R"([{"lib":"demo","path":"x"}])"))), QStringLiteral(".path: not used with lib")));
        QVERIFY(has(errorsOf(game(QStringLiteral(R"([{"path":"base","version":"1"}])"))), QStringLiteral("only used with lib")));
        QVERIFY(has(errorsOf(game(QStringLiteral(R"([{"lib":"nope"}])"))), QStringLiteral(".lib:")));
        QVERIFY(has(errorsOf(game(QStringLiteral(R"([{"lib":"demo","version":"2"}])"))), QStringLiteral(".lib:")));
        QVERIFY(has(errorsOf(game(QStringLiteral(R"([{"lib":"Bad"}])"))), QStringLiteral(".lib")));
        QVERIFY(has(errorsOf(game(QStringLiteral(R"([{"into":"x"}])"))), QStringLiteral("a layer needs path or lib")));
        QVERIFY(errorsOf(game(QStringLiteral(R"([{"path":"base"},{"lib":"demo","version":"1"}])"))).isEmpty());
    }

    void remoteMirror()
    {
        install(QStringLiteral("demo"), QStringLiteral("1"), {QStringLiteral("ddraw=n,b")}, true);
        const Game g = game(QStringLiteral(R"([{"path":"base"},{"lib":"demo"}])"));
        const QJsonObject doc = remoteMirrorDocument(g);
        const QJsonObject v = doc.value(QLatin1String("versions")).toArray().at(0).toObject();
        const QJsonObject layer = v.value(QLatin1String("source")).toObject().value(QLatin1String("layers")).toArray().at(1).toObject();
        QVERIFY2(!layer.contains(QLatin1String("lib")), QJsonDocument(layer).toJson().constData());
        QCOMPARE(layer.value(QLatin1String("type")).toString(), QStringLiteral("folder"));
        const QString files = libsDir() + QStringLiteral("/demo/1/files");
        QCOMPARE(layer.value(QLatin1String("path")).toString(), remoteMirrorPath(g.folder, files));
        const QJsonObject wine = v.value(QLatin1String("wine")).toObject();
        QCOMPARE(wine.value(QLatin1String("dllOverrides")).toArray().at(0).toString(), QStringLiteral("ddraw=n,b"));
        QCOMPARE(wine.value(QLatin1String("registry")).toArray().at(0).toString(),
                 remoteMirrorPath(g.folder, libsDir() + QStringLiteral("/demo/1/a.reg")));

        QString err;
        bool sawDll = false, sawReg = false;
        for (const RemoteFile &f : remoteVersionFiles(g, g.versions().at(0), &err)) {
            sawDll = sawDll || f.path == remoteMirrorPath(g.folder, files + QStringLiteral("/ddraw.dll"));
            sawReg = sawReg || f.path == remoteMirrorPath(g.folder, libsDir() + QStringLiteral("/demo/1/a.reg"));
        }
        QVERIFY2(sawDll && sawReg, qPrintable(err));
    }

    // A library's gamepad map, save states and pause keys (lib.json): under
    // the game's and version's own, and the map opts the version in.
    void gamepadAndStates()
    {
        const QJsonObject manifest = QJsonDocument::fromJson("{\"version\": \"1\","
            "\"gamepad\": {\"buttons\": {\"south\": \"enter\", \"east\": \"esc\"}},"
            "\"saveStates\": {\"slots\": 10, \"save\": [\"shift+f{n}\"], \"load\": [\"f{n}\"], \"files\": \"s/*.{n:02}.st\"},"
            "\"pauseKeys\": [\"pause\"]}").object();
        QString err;
        auto s = stageLib(source(manifest, {{QStringLiteral("x.dll"), "x"}}), QStringLiteral("emu"), &err);
        QVERIFY2(s, qPrintable(err));
        // What will be typed into the games is shown before installing, and by lib show.
        QVERIFY(libStageText(*s).contains(QStringLiteral("  pauseKeys: [\"pause\"]")));
        QVERIFY(libStageText(*s).contains(QStringLiteral("  saveStates: {")));
        QVERIFY2(installLib(*s, QJsonObject{{QStringLiteral("projectile"), QStringLiteral("t")}}, &err), qPrintable(err));
        const auto lib = findLib(QStringLiteral("emu"), QString(), &err);
        QVERIFY2(lib, qPrintable(err));
        QVERIFY(libShowText(*lib, {}, {}).contains(QStringLiteral("  gamepad: {\"buttons\":")));

        const auto made = [this](const QString &versionExtra, const QString &gameExtra = QString()) {
            const QString d = m_dir.filePath(QStringLiteral("game%1").arg(++m_n));
            put(d + QStringLiteral("/base/game.exe"), "MZ");
            put(d + QStringLiteral("/trebucket.json"),
                QStringLiteral("{\"schema\":1,\"id\":\"g%1\",\"title\":\"G\",%2\"versions\":[{\"id\":\"main\",\"runner\":\"wine\","
                               "\"executable\":\"game.exe\",%3\"source\":{\"type\":\"layers\",\"layers\":[{\"path\":\"base\"},{\"lib\":\"emu\"}]}}]}")
                    .arg(m_n)
                    .arg(gameExtra, versionExtra)
                    .toUtf8());
            return Game::load(d);
        };

        // Nothing of its own: the library's map, which opts it in.
        const Game plain = made(QString());
        const Version pv = plain.versions().at(0);
        const auto map = pad::resolve(plain.doc, pv, QJsonObject());
        QVERIFY(map);
        QCOMPARE(map->value(QLatin1String("buttons")).toObject().value(QLatin1String("south")).toString(), QStringLiteral("enter"));
        bool fromLibs = false;
        pad::versionDefault(QJsonObject(), pv, &fromLibs);
        QVERIFY(fromLibs);
        // The game's own buttons go over it; the version's false opts out.
        const Game over = made(QString(), QStringLiteral("\"gamepad\":{\"buttons\":{\"east\":\"backspace\"}},"));
        const auto merged = pad::resolve(over.doc, over.versions().at(0), QJsonObject());
        QVERIFY(merged);
        QCOMPARE(merged->value(QLatin1String("buttons")).toObject().value(QLatin1String("south")).toString(), QStringLiteral("enter"));
        QCOMPARE(merged->value(QLatin1String("buttons")).toObject().value(QLatin1String("east")).toString(), QStringLiteral("backspace"));
        const Game out = made(QStringLiteral("\"gamepad\":false,"));
        QVERIFY(!pad::resolve(out.doc, out.versions().at(0), QJsonObject()));

        // The save states merge per field, the version's winning.
        StateControls c = parseStateControls(stateControls(pv));
        QCOMPARE(c.slots, 10);
        QCOMPARE(c.pauseKeys, QStringList{QStringLiteral("pause")});
        QCOMPARE(stateKeys(c, true, 3, nullptr), QStringList{QStringLiteral("shift+f3")});
        const Game mine = made(QStringLiteral("\"saveStates\":{\"slots\":4,\"whilePaused\":true},\"pause\":\"focus\","));
        c = parseStateControls(stateControls(mine.versions().at(0)));
        QCOMPARE(c.slots, 4);
        QVERIFY(c.whilePaused);
        QCOMPARE(c.files, QStringLiteral("s/*.{n:02}.st"));
        QVERIFY(!c.pauses());
        const Game none = made(QStringLiteral("\"saveStates\":false,\"pauseKeys\":[],"));
        c = parseStateControls(stateControls(none.versions().at(0)));
        QVERIFY(!c.hasStates());
        QVERIFY(!c.pauses());
        QVERIFY2(errorsOf(plain).isEmpty(), qPrintable(errorsOf(plain).join('\n')));
        QVERIFY2(errorsOf(mine).isEmpty(), qPrintable(errorsOf(mine).join('\n')));

        // A broken map or save states keep a library from being installed.
        for (const char *bad : {"{\"version\":\"2\",\"gamepad\":{\"buttons\":{\"south\":\"nokey\"}}}",
                                "{\"version\":\"2\",\"gamepad\":true}",
                                "{\"version\":\"2\",\"saveStates\":{\"slots\":3,\"save\":[\"f{n}\"]}}",
                                "{\"version\":\"2\",\"saveStates\":{\"slots\":2,\"save\":[\"f{x}\"],\"load\":[\"f{n}\"]}}",
                                "{\"version\":\"2\",\"pauseKeys\":[\"nokey\"]}"}) {
            QVERIFY2(!stageLib(source(QJsonDocument::fromJson(bad).object(), {{QStringLiteral("x.dll"), "x"}}),
                               QStringLiteral("emu"), &err),
                     bad);
            QVERIFY(!err.isEmpty());
        }
    }
};

QTEST_GUILESS_MAIN(TestLibs)
#include "test_libs.moc"
