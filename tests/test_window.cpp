// SPDX-License-Identifier: EUPL-1.2
// The main window and the settings dialog on the offscreen platform, with
// private XDG dirs.

#include "core/convert.h"
#include "core/library.h"
#include "core/localcopy.h"
#include "core/padmap.h"
#include "core/profiles.h"
#include "core/settings.h"
#include "core/util.h"
#include "gui/editdialog.h"
#include "gui/mainwindow.h"
#include "gui/padleveleditor.h"
#include "gui/projectiledialog.h"
#include "gui/whoplaysdialog.h"
#include "shared/projectilejob.h"
#include "gui/settingsdialog.h"

#include <QApplication>
#include <QAbstractItemView>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QDir>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPlainTextEdit>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QSignalSpy>
#include <QScopeGuard>
#include <QSettings>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>

#include <functional>

using namespace tb;

namespace {

QComboBox *profilePicker(QWidget *w)
{
    for (QComboBox *c : w->findChildren<QComboBox *>())
        if (c->toolTip().startsWith(QLatin1String("Who is playing")))
            return c;
    return nullptr;
}

QStringList items(const QComboBox *c)
{
    QStringList r;
    for (int i = 0; i < c->count(); ++i)
        r << c->itemText(i);
    return r;
}

void put(const QString &path, const QByteArray &data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    f.write(data);
}

QComboBox *comboWith(QWidget *w, const QString &item)
{
    for (QComboBox *c : w->findChildren<QComboBox *>())
        if (c->findText(item) >= 0)
            return c;
    return nullptr;
}

QPlainTextEdit *padJson(PadLevelEditor *e)
{
    for (QPlainTextEdit *t : e->findChildren<QPlainTextEdit *>())
        if (t->placeholderText() == QLatin1String("{ }"))
            return t;
    return nullptr;
}

QJsonObject readJson(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return QJsonDocument::fromJson(f.readAll()).object();
}

QLabel *offlineLabel(QWidget *w)
{
    for (QLabel *l : w->findChildren<QLabel *>())
        if (l->text().contains(QLatin1String("offline"), Qt::CaseInsensitive))
            return l;
    return nullptr;
}

QToolButton *conflictsButton(QWidget *w)
{
    for (QToolButton *b : w->findChildren<QToolButton *>())
        if (b->text().contains(QLatin1String("sync conflict")))
            return b;
    return nullptr;
}

} // namespace

class TestWindow : public QObject {
    Q_OBJECT
    QTemporaryDir m_home;

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_home.isValid());
        for (const char *v : {"XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME", "XDG_RUNTIME_DIR"}) {
            const QString d = m_home.filePath(QLatin1String(v));
            QVERIFY(QDir().mkpath(d));
            qputenv(v, d.toUtf8());
        }
        qunsetenv("TREBUCKET_CONFIG_DIR");
        qunsetenv("TREBUCKET_PROFILE");
    }

    void profilePickerFollowsTheFiles()
    {
        MainWindow w;
        w.show();
        QComboBox *pick = profilePicker(&w);
        QVERIFY(pick);
        QVERIFY(!pick->isVisibleTo(&w));   // no profiles.json

        // One profile: picked without asking.
        QVERIFY(addProfile(QStringLiteral("Ada")).ok);
        QTRY_VERIFY(pick->isVisibleTo(&w));
        QTRY_COMPARE(items(pick), QStringList{QStringLiteral("Ada")});
        QCOMPARE(currentProfile(), QStringLiteral("ada"));

        // Two: nobody until one is picked.
        QVERIFY(addProfile(QStringLiteral("Bo")).ok);
        QTRY_COMPARE(items(pick), (QStringList{QStringLiteral("Who is playing?"), QStringLiteral("Ada"), QStringLiteral("Bo")}));
        QVERIFY(profileState().needsPick());

        // Picking in the window stores the choice here.
        pick->setCurrentIndex(2);
        Q_EMIT pick->activated(2);
        QCOMPARE(currentProfile(), QStringLiteral("bo"));
        QCOMPARE(items(pick), (QStringList{QStringLiteral("Ada"), QStringLiteral("Bo")}));
        QCOMPARE(pick->currentData().toString(), QStringLiteral("bo"));

        // A choice made elsewhere (`trebucket profile use ada`) shows up.
        setLocalProfile(QStringLiteral("ada"));
        QTRY_COMPARE(pick->currentData().toString(), QStringLiteral("ada"));

        // Renaming keeps the id.
        QVERIFY(renameProfile(QStringLiteral("bo"), QStringLiteral("Grace")).ok);
        QTRY_COMPARE(items(pick), (QStringList{QStringLiteral("Ada"), QStringLiteral("Grace")}));
    }

    void settingsListsProfiles()
    {
        SettingsDialog d({}, {});
        QTableWidget *t = nullptr;
        for (QTableWidget *c : d.findChildren<QTableWidget *>())
            if (c->columnCount() == 4)
                t = c;
        QVERIFY(t);
        QCOMPARE(t->rowCount(), 2);
        QCOMPARE(t->item(0, 1)->text(), QStringLiteral("ada"));
        QCOMPARE(t->item(0, 2)->text(), QStringLiteral("yes"));   // the first is an admin
        QCOMPARE(t->item(1, 0)->text(), QStringLiteral("Grace"));
        QVERIFY(t->item(0, 0)->font().bold());                    // plays here
    }

    // One level of a gamepad mapping: the form writes the JSON as short as
    // it can, and the JSON box writes the form.
    // The window's "who is playing": rows of a profile and a pad. (Runs with
    // no pad connected, as a test machine does.)
    void whoPlays()
    {
        const Multiplayer m{PlayMode::Split, 2};
        const auto answer = [&](const std::function<void(QDialog *)> &act) {
            QTimer::singleShot(0, this, [&act] {
                auto *d = qobject_cast<QDialog *>(QApplication::activeModalWidget());
                QVERIFY(d);
                act(d);
            });
            return askWhoPlays(nullptr, QStringLiteral("Game"), m);
        };
        const auto button = [](QDialog *d, const char *text) {
            for (QPushButton *b : d->findChildren<QPushButton *>())
                if (b->text() == QLatin1String(text))
                    return b;
            return static_cast<QPushButton *>(nullptr);
        };
        const auto rows = [](QDialog *d) {
            QList<QComboBox *> out;
            for (QComboBox *c : d->findChildren<QComboBox *>())
                if (c->findData(QStringLiteral("+new")) >= 0)
                    out << c;
            return out;
        };

        QVERIFY(!answer([](QDialog *d) { d->reject(); }));
        QCOMPARE(answer([&](QDialog *d) { button(d, "I'm playing alone")->click(); }).value_or(QStringList{QStringLiteral("?")}),
                 QStringList());
        // Row one starts on the profile in use; the second is picked, not repeated.
        QCOMPARE(answer([&](QDialog *d) {
                     QCOMPARE(rows(d).size(), 2);
                     QCOMPARE(rows(d)[0]->currentData().toString(), currentProfile());
                     rows(d)[1]->setCurrentIndex(rows(d)[1]->findData(QStringLiteral("bo")));
                     button(d, "Start")->click();
                 }).value_or(QStringList()),
                 (QStringList{currentProfile(), QStringLiteral("bo")}));
    }

    // The whole run through the window: the preview, the terminal box, a
    // dialog for the question and for the file, then Stop turning into Close.
    void projectileDialog()
    {
        QTemporaryDir d;
        const QString src = d.filePath(QStringLiteral("src"));
        QDir().mkpath(src);
        QFile script(src + QStringLiteral("/projectile.txt"));
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write("projectile(1, \"w\", \"1\");\nworkdir(\"built\");\necho(\"<b>hello</b>\");\n"
                     "if (ask(\"Sure <i>now</i>?\")) { fput(\"said yes\", \"yes.txt\"); }\n"
                     "f = fask(\"Which file?\");\nif (f !== false) { echo(\"got it\"); }\n");
        script.close();
        QFile note(d.filePath(QStringLiteral("picked.bin")));
        QVERIFY(note.open(QIODevice::WriteOnly));
        note.write("x");
        note.close();
        PackJob job;
        job.sourceFolder = src;
        job.output = d.filePath(QStringLiteral("t.zip"));
        const ConvertResult packed = packFolder(job);
        QVERIFY2(packed.ok, qPrintable(packed.error));

        ProjectileDialog dlg(job.output, nullptr, QStringLiteral(TREBUCKET_BIN));
        auto *apply = [&] {
            for (QPushButton *b : dlg.findChildren<QPushButton *>())
                if (b->text() == QLatin1String("Apply"))
                    return b;
            return static_cast<QPushButton *>(nullptr);
        }();
        QVERIFY(apply);
        auto *facts = dlg.findChild<QPlainTextEdit *>(QStringLiteral("facts"));
        auto *terminal = dlg.findChild<QPlainTextEdit *>(QStringLiteral("terminal"));
        QTRY_VERIFY2(facts->toPlainText().contains(QLatin1String("Builds in:")), qPrintable(facts->toPlainText()));
        QVERIFY(facts->toPlainText().contains(QLatin1String("Which file?")));
        dlg.findChild<QLineEdit *>()->setText(d.filePath(QStringLiteral("games")));
        QTRY_VERIFY(apply->isEnabled());
        apply->click();

        QTRY_VERIFY(dlg.findChild<QMessageBox *>());
        auto *box = dlg.findChild<QMessageBox *>();
        // A script's words are text, never markup.
        QCOMPARE(box->textFormat(), Qt::PlainText);
        QVERIFY(box->text().contains(QLatin1String("<i>")));
        box->button(QMessageBox::Yes)->click();
        QTRY_VERIFY(dlg.findChild<QFileDialog *>());
        dlg.findChild<QFileDialog *>()->reject();
        QTRY_VERIFY(terminal->toPlainText().contains(QLatin1String("Finished:")));
        QVERIFY(terminal->toPlainText().contains(QLatin1String("[projectile] <b>hello</b>")));
        QVERIFY(QFileInfo::exists(d.filePath(QStringLiteral("games/built/yes.txt"))));
        // The first answer is remembered.
        QCOMPARE(setting(QStringLiteral("library/gamesDir")).toString(), d.filePath(QStringLiteral("games")));
        setSetting(QStringLiteral("library/gamesDir"), QVariant());
    }

    // The download box is on the first page; the run starts after the page
    // has changed, and must still see it ticked.
    void projectileDownloadBoxReachesTheRun()
    {
        QTemporaryDir d;
        const QString src = d.filePath(QStringLiteral("src"));
        QDir().mkpath(src);
        QFile script(src + QStringLiteral("/projectile.txt"));
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write("projectile(1, \"w\", \"1\");\nworkdir(\"net\");\n"
                     "f = fget(\"https://127.0.0.1:9/x.bin\", \"url\");\n");
        script.close();
        PackJob job;
        job.sourceFolder = src;
        job.output = d.filePath(QStringLiteral("t.zip"));
        QVERIFY(packFolder(job).ok);

        ProjectileDialog dlg(job.output, nullptr, QStringLiteral(TREBUCKET_BIN));
        auto *apply = [&] {
            for (QPushButton *b : dlg.findChildren<QPushButton *>())
                if (b->text() == QLatin1String("Apply"))
                    return b;
            return static_cast<QPushButton *>(nullptr);
        }();
        QVERIFY(apply);
        auto *terminal = dlg.findChild<QPlainTextEdit *>(QStringLiteral("terminal"));
        auto *box = [&] {
            for (QCheckBox *b : dlg.findChildren<QCheckBox *>())
                if (b->text().startsWith(QLatin1String("Allow downloads")))
                    return b;
            return static_cast<QCheckBox *>(nullptr);
        }();
        QVERIFY(box);
        QTRY_VERIFY(!box->isHidden());
        QVERIFY(box->isChecked());
        dlg.findChild<QLineEdit *>()->setText(d.filePath(QStringLiteral("games")));
        QTRY_VERIFY(apply->isEnabled());
        apply->click();
        QTRY_VERIFY(terminal->toPlainText().contains(QLatin1String("Finished:")));
        QVERIFY2(!terminal->toPlainText().contains(QLatin1String("network is off")), qPrintable(terminal->toPlainText()));
        setSetting(QStringLiteral("library/gamesDir"), QVariant());
    }

    void projectileAddsAGame()
    {
        QTemporaryDir d;
        const QString src = d.filePath(QStringLiteral("src"));
        QDir().mkpath(src);
        QFile script(src + QStringLiteral("/projectile.txt"));
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write("projectile(1, \"w\", \"1\");\nworkdir(\"entry\");\nfput(\"x\", \"run.sh\");\n"
                     "json['id'] = \"win-game\";\njson['title'] = \"Window Game\";\n"
                     "json['versions'][1]['id'] = \"a\";\njson['versions'][1]['executable'] = \"./run.sh\";\n"
                     "build_config();\n");
        script.close();
        PackJob job;
        job.sourceFolder = src;
        job.output = d.filePath(QStringLiteral("t.zip"));
        QVERIFY(packFolder(job).ok);

        ProjectileDialog dlg(job.output, nullptr, QStringLiteral(TREBUCKET_BIN));
        QSignalSpy added(&dlg, &ProjectileDialog::gameAdded);
        auto *facts = dlg.findChild<QPlainTextEdit *>(QStringLiteral("facts"));
        auto *terminal = dlg.findChild<QPlainTextEdit *>(QStringLiteral("terminal"));
        QTRY_VERIFY(facts->toPlainText().contains(QLatin1String("Can run:")));
        QVERIFY(facts->toPlainText().contains(QLatin1String("a: executable: ./run.sh")));
        dlg.findChild<QLineEdit *>()->setText(d.filePath(QStringLiteral("games")));
        QPushButton *apply = nullptr;
        for (QPushButton *b : dlg.findChildren<QPushButton *>())
            if (b->text() == QLatin1String("Apply"))
                apply = b;
        QVERIFY(apply);
        QTRY_VERIFY(apply->isEnabled());
        apply->click();

        QTRY_VERIFY(dlg.findChild<QMessageBox *>());
        auto *box = dlg.findChild<QMessageBox *>();
        QCOMPARE(box->icon(), QMessageBox::Question);
        QVERIFY(box->text().contains(QLatin1String("a (native): ./run.sh")));
        box->button(QMessageBox::Yes)->click();
        QTRY_VERIFY(terminal->toPlainText().contains(QLatin1String("Added to the library as win-game.")));
        QCOMPARE(added.size(), 1);
        setSetting(QStringLiteral("library/gamesDir"), QVariant());
        QString err;
        QVERIFY(Library::modify(
            [&](QStringList &f) {
                f.removeIf([](const QString &x) { return x.endsWith(QLatin1String("/entry")); });
                return true;
            },
            &err));
    }

    void projectileCancel()
    {
        QTemporaryDir d;
        const QString src = d.filePath(QStringLiteral("src"));
        QDir().mkpath(src);
        QFile script(src + QStringLiteral("/projectile.txt"));
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write("projectile(1, \"c\", \"1\");\nworkdir(\"built\");\nfput(\"one\", \"a.txt\");\n"
                     "if (ask(\"Go on?\")) { fput(\"two\", \"b.txt\"); }\n");
        script.close();
        PackJob pack;
        pack.sourceFolder = src;
        pack.output = d.filePath(QStringLiteral("c.zip"));
        const ConvertResult packed = packFolder(pack);
        QVERIFY2(packed.ok, qPrintable(packed.error));
        const QString games = d.filePath(QStringLiteral("games"));

        // Stopped at the question: the child dies, what it built stays.
        ProjectileJob job;
        job.setProgram(QStringLiteral(TREBUCKET_BIN));
        QString outcome;
        connect(&job, &ProjectileJob::finished, this, [&](const QString &o, const QString &, const QJsonObject &) { outcome = o; });
        QMetaObject::Connection ask = connect(&job, &ProjectileJob::asked, &job, [&] { job.cancel(); });
        job.start(pack.output, games, false);
        QTRY_COMPARE(outcome, QStringLiteral("cancelled"));
        QVERIFY(!job.running());
        QVERIFY(QFileInfo::exists(d.filePath(QStringLiteral("games/built/a.txt"))));
        QVERIFY(!QFileInfo::exists(d.filePath(QStringLiteral("games/built/b.txt"))));

        // The same projectile goes on in that folder.
        disconnect(ask);
        outcome.clear();
        connect(&job, &ProjectileJob::asked, &job, [&] { job.answer(true); });
        job.start(pack.output, games, false);
        QTRY_COMPARE(outcome, QStringLiteral("done"));
        QVERIFY(QFileInfo::exists(d.filePath(QStringLiteral("games/built/b.txt"))));

        // Closing the dialog with the question open ends the run and the box.
        ProjectileDialog dlg(pack.output, nullptr, QStringLiteral(TREBUCKET_BIN));
        QPushButton *apply = nullptr;
        for (QPushButton *b : dlg.findChildren<QPushButton *>())
            if (b->text() == QLatin1String("Apply"))
                apply = b;
        QVERIFY(apply);
        dlg.findChild<QLineEdit *>()->setText(d.filePath(QStringLiteral("games2")));
        QTRY_VERIFY(apply->isEnabled());
        apply->click();
        QTRY_VERIFY(dlg.findChild<QMessageBox *>());
        dlg.reject();
        QTRY_VERIFY(!dlg.findChild<QMessageBox *>() || !dlg.findChild<QMessageBox *>()->isVisible());
        setSetting(QStringLiteral("library/gamesDir"), QVariant());

        // A job dropped mid-run takes its child with it, and does not hang.
        {
            ProjectileJob dropped;
            dropped.setProgram(QStringLiteral(TREBUCKET_BIN));
            bool reached = false;
            connect(&dropped, &ProjectileJob::asked, this, [&] { reached = true; });
            dropped.start(pack.output, d.filePath(QStringLiteral("games3")), false);
            QTRY_VERIFY(reached);
        }
    }

    void padLevelEditor()
    {
        PadLevelEditor e;
        e.setValue(QJsonObject{{QStringLiteral("buttons"), QJsonObject{{QStringLiteral("south"), QStringLiteral("enter")}}}});
        int changes = 0;
        connect(&e, &PadLevelEditor::changed, this, [&changes] { ++changes; });
        QComboBox *south = nullptr;
        for (QComboBox *c : e.findChildren<QComboBox *>())
            if (c->isEditable() && c->currentText() == QLatin1String("enter"))
                south = c;
        QVERIFY(south);
        south->setCurrentText(QStringLiteral("ctrl+s"));
        QCOMPARE(e.value().value(QLatin1String("buttons")).toObject().value(QLatin1String("south")).toString(),
                 QStringLiteral("ctrl+s"));
        QVERIFY(changes > 0);
        // The turbo spin box of the same row (the first one).
        QDoubleSpinBox *turbo = nullptr;
        for (QDoubleSpinBox *sp : e.findChildren<QDoubleSpinBox *>())
            if (sp->specialValueText() == QLatin1String("off") && !turbo)
                turbo = sp;
        QVERIFY(turbo);
        turbo->setValue(10);
        QCOMPARE(e.value().value(QLatin1String("buttons")).toObject().value(QLatin1String("south")).toObject(),
                 (QJsonObject{{QStringLiteral("key"), QStringLiteral("ctrl+s")}, {QStringLiteral("turbo"), 10}}));
        QComboBox *stick = comboWith(&e, QStringLiteral("moves the mouse"));
        QVERIFY(stick);
        stick->setCurrentIndex(stick->findText(QStringLiteral("moves the mouse")));
        QCOMPARE(e.value().value(QLatin1String("leftStick")).toString(), QStringLiteral("mouse"));

        QPlainTextEdit *json = padJson(&e);
        QVERIFY(json);
        json->setPlainText(QStringLiteral(R"({"dpad":"wasd","layers":{"alt":{"buttons":{"east":"esc"}}}})"));
        QCOMPARE(e.value().value(QLatin1String("dpad")).toString(), QStringLiteral("wasd"));
        QComboBox *layer = comboWith(&e, QStringLiteral("Layer \"alt\""));
        QVERIFY(layer);
        QCOMPARE(layer->currentIndex(), 0);   // still the base mapping
        QVERIFY(comboWith(&e, QStringLiteral("W A S D"))->currentText() == QLatin1String("W A S D"));
    }

    // The Gamepad tab keeps the game's and the versions' levels, and turns
    // a level off; Settings → Gamepad writes gamepad.json.
    void gamepadTabs()
    {
        QTemporaryDir dir;
        const QString folder = dir.filePath(QStringLiteral("g"));
        put(folder + QStringLiteral("/run"), "#!/bin/sh\n");
        put(folder + QStringLiteral("/trebucket.json"), R"({"schema":1,"id":"padg","title":"Pad G",
            "gamepad":{"buttons":{"south":"enter"}},
            "versions":[{"id":"main","runner":"native","executable":"./run"},
                        {"id":"off","runner":"native","executable":"./run","gamepad":false}]})");
        {
            EditDialog d(folder, false);
            d.accept();
            const QJsonObject doc = readJson(folder + QStringLiteral("/trebucket.json"));
            QCOMPARE(doc.value(QLatin1String("gamepad")).toObject().value(QLatin1String("buttons")).toObject()
                         .value(QLatin1String("south")).toString(), QStringLiteral("enter"));
            const QJsonArray vs = doc.value(QLatin1String("versions")).toArray();
            QVERIFY(!vs.at(0).toObject().contains(QLatin1String("gamepad")));
            QCOMPARE(vs.at(1).toObject().value(QLatin1String("gamepad")), QJsonValue(false));
        }
        {
            EditDialog d(folder, false);
            QComboBox *mode = comboWith(&d, QStringLiteral("Mapped"));
            QVERIFY(mode);
            QCOMPARE(mode->currentIndex(), 1);
            mode->setCurrentIndex(0);
            d.accept();
            QVERIFY(!readJson(folder + QStringLiteral("/trebucket.json")).contains(QLatin1String("gamepad")));
        }

        SettingsDialog s({}, {});
        QComboBox *def = comboWith(&s, QStringLiteral("Default mapping"));
        QVERIFY(def);
        QCOMPARE(comboWith(&s, QStringLiteral("Other runner…"))->currentData().toString(), QStringLiteral("wine"));
        def->setCurrentIndex(1);
        PadLevelEditor *e = s.findChild<PadLevelEditor *>();
        QVERIFY(e);
        padJson(e)->setPlainText(QStringLiteral(R"({"buttons":{"start":"esc"}})"));
        s.accept();
        QCOMPARE(readJson(pad::defaultsFile()),
                 QJsonDocument::fromJson(R"({"runners":{"wine":{"buttons":{"start":"esc"}}}})").object());
    }

    // The Server tab writes this machine's serve/* settings, and refuses
    // what the daemon could not use.
    void settingsServerTab()
    {
        SettingsDialog d({}, {});
        QLineEdit *listen = nullptr, *proxies = nullptr;
        for (QLineEdit *e : d.findChildren<QLineEdit *>()) {
            if (e->placeholderText() == defaultServeListen())
                listen = e;
            else if (e->placeholderText() == QLatin1String("none"))
                proxies = e;
        }
        QCheckBox *http = nullptr, *sessions = nullptr;
        for (QCheckBox *c : d.findChildren<QCheckBox *>()) {
            if (c->text().startsWith(QLatin1String("Serve HTTP")))
                http = c;
            else if (c->text().startsWith(QLatin1String("Launch games")))
                sessions = c;
        }
        QVERIFY(listen && proxies && http && sessions);
        bool notRunning = false;
        for (QLabel *l : d.findChildren<QLabel *>())
            notRunning |= l->text().startsWith(QLatin1String("not running"));
        QVERIFY(notRunning);
        QVERIFY(!http->isChecked());
        QVERIFY(sessions->isChecked());

        const auto acceptWarned = [&d] {
            bool warned = false;
            QTimer::singleShot(0, &d, [&warned] {
                if (auto *m = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                    warned = true;
                    m->accept();
                }
            });
            d.accept();
            return warned;
        };
        proxies->setText(QStringLiteral("10.0.0.0/8, not-an-address"));
        QVERIFY(acceptWarned());
        QCOMPARE(d.result(), int(QDialog::Rejected));
        QVERIFY(serveSettings().trustedProxies.isEmpty());

        proxies->setText(QStringLiteral("10.0.0.0/8 192.168.0.1"));
        listen->setText(QStringLiteral("nohost:1"));
        QVERIFY(acceptWarned());

        listen->setText(QStringLiteral("127.0.0.1:7999"));
        http->setChecked(true);
        sessions->setChecked(false);
        d.accept();
        QCOMPARE(d.result(), int(QDialog::Accepted));
        const ServeSettings s = serveSettings();
        QVERIFY(s.http);
        QCOMPARE(s.listen, QStringLiteral("127.0.0.1:7999"));
        QCOMPARE(s.trustedProxies, (QStringList{QStringLiteral("10.0.0.0/8"), QStringLiteral("192.168.0.1")}));
        QVERIFY(!s.sessions);
        // This machine's own, never in a shared config folder.
        QVERIFY(QSettings(localSettingsFile(), QSettings::IniFormat).contains(QStringLiteral("serve/listen")));
        for (const char *k : {"http", "listen", "trustedProxies", "sessions"})
            setServeSetting(QLatin1String(k), QVariant());
    }

    // A shared config folder: synced at start, the window says when it is
    // gone, and a file changed on both sides is offered for resolving.
    void offlineShare()
    {
        const QString share = m_home.filePath(QStringLiteral("share"));
        const QString folder = share + QStringLiteral("/games/g");
        put(share + QStringLiteral("/library.json"), R"({"version":1,"games":["games/g"]})");
        put(folder + QStringLiteral("/trebucket.json"),
            R"({"schema":1,"id":"g","title":"G","versions":[{"id":"main","runner":"native","executable":"./x"}]})");
        {
            QSettings s(localSettingsFile(), QSettings::IniFormat);
            s.setValue(QStringLiteral("config/dir"), share);
        }
        const auto restore = qScopeGuard([] {
            QSettings(localSettingsFile(), QSettings::IniFormat).remove(QStringLiteral("config/dir"));
            forgetReachability();
        });
        forgetReachability();
        QVERIFY(localCopyEnabled());
        const QString mirror = mirrorPath(folder, folder + QStringLiteral("/trebucket.json"));
        const auto tooltip = [](MainWindow &w) {
            QAbstractItemView *v = w.findChild<QAbstractItemView *>();
            return v && v->model()->rowCount() > 0 ? v->model()->index(0, 0).data(Qt::ToolTipRole).toString() : QString();
        };
        {
            MainWindow w;
            w.show();
            QTRY_VERIFY(QFileInfo::exists(mirror));   // the start-up sync
            QVERIFY(conflictsButton(&w) == nullptr || !conflictsButton(&w)->isVisibleTo(&w));
            QVERIFY(!tooltip(w).startsWith(QLatin1String("Offline")));
        }

        // The share goes away: the window runs from the local copy.
        QVERIFY(QDir().rename(share, share + QStringLiteral(".gone")));
        forgetReachability();
        {
            MainWindow w;
            w.show();
            QLabel *l = offlineLabel(&w);
            QVERIFY(l);
            QVERIFY(l->isVisibleTo(&w));
            QVERIFY2(l->text().contains(share), qPrintable(l->text()));
            QVERIFY2(tooltip(w).startsWith(QLatin1String("Offline")), qPrintable(tooltip(w)));
            put(mirror, R"({"schema":1,"id":"g","title":"G here","versions":[{"id":"main","runner":"native","executable":"./x"}]})");
        }

        // Back, changed there too: a conflict, kept the share's way.
        QVERIFY(QDir().rename(share + QStringLiteral(".gone"), share));
        put(folder + QStringLiteral("/trebucket.json"),
            R"({"schema":1,"id":"g","title":"G there","versions":[{"id":"main","runner":"native","executable":"./x"}]})");
        forgetReachability();
        MainWindow w;
        w.show();
        QToolButton *b = nullptr;
        QTRY_VERIFY((b = conflictsButton(&w)) && b->isVisibleTo(&w));
        QVERIFY(!offlineLabel(&w) || !offlineLabel(&w)->isVisibleTo(&w));
        QCOMPARE(LocalCopy::conflicts().size(), 1);

        // Answer the dialog: "Use this machine's", then yes.
        int steps = 0;
        QTimer driver;
        driver.setInterval(50);
        connect(&driver, &QTimer::timeout, this, [&] {
            QWidget *m = QApplication::activeModalWidget();
            if (auto *box = qobject_cast<QMessageBox *>(m)) {
                QTimer::singleShot(0, box->button(QMessageBox::Yes), &QPushButton::click);   // not nested in this slot
                ++steps;
            } else if (auto *d = qobject_cast<QDialog *>(m); d && d->findChild<QTreeWidget *>()) {
                for (QPushButton *p : d->findChildren<QPushButton *>())
                    if (p->text() == QLatin1String("Use this machine's") && p->isEnabled()) {
                        QTimer::singleShot(0, p, &QPushButton::click);
                        ++steps;
                        break;
                    }
            }
        });
        driver.start();
        b->click();
        driver.stop();
        QCOMPARE(steps, 2);
        QVERIFY(LocalCopy::conflicts().isEmpty());
        QFile f(folder + QStringLiteral("/trebucket.json"));
        QVERIFY(f.open(QIODevice::ReadOnly));
        QVERIFY(f.readAll().contains("G here"));
        QTRY_VERIFY(!b->isVisibleTo(&w));
    }
};

QTEST_MAIN(TestWindow)
#include "test_window.moc"
