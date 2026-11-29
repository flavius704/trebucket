// SPDX-License-Identifier: EUPL-1.2
#include "core/game.h"
#include "core/padmap.h"
#include "core/padmapper.h"
#include "core/players.h"
#include "core/validate.h"

#include <QCoreApplication>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QTest>

#include <algorithm>

#include <linux/input-event-codes.h>

using namespace tb;
using namespace tb::pad;

namespace {

QJsonObject obj(const char *json)
{
    QJsonParseError e;
    const QJsonDocument d = QJsonDocument::fromJson(QByteArray(json), &e);
    if (!d.isObject())
        qFatal("bad test JSON: %s: %s", json, qPrintable(e.errorString()));
    return d.object();
}

// Records what a mapper sends: "+30" key 30 down, "-30" up, "m dx,dy",
// "w v,h", "|" sync.
struct Recorder : Sink {
    QStringList out;
    void key(int code, bool down) override { out << QStringLiteral("%1%2").arg(down ? '+' : '-').arg(code); }
    void move(int dx, int dy) override { out << QStringLiteral("m %1,%2").arg(dx).arg(dy); }
    void wheel(int v, int h) override { out << QStringLiteral("w %1,%2").arg(v).arg(h); }
    void sync() override { out << QStringLiteral("|"); }
    void disc(const QString &target, const QString &drive) override { out << QStringLiteral("disc %1 %2").arg(target, drive).trimmed(); }
    QStringList take() { return std::exchange(out, {}); }
};

QString k(int code, bool down) { return QStringLiteral("%1%2").arg(down ? '+' : '-').arg(code); }

Mapping mapping(const char *json)
{
    Issues issues;
    const Mapping m = parse(obj(json), &issues);
    if (!issues.isEmpty())
        qFatal("mapping has issues: %s: %s", qPrintable(issues.first().path), qPrintable(issues.first().message));
    return m;
}

QStringList messages(const Issues &issues)
{
    QStringList out;
    for (const Issue &i : issues)
        out << i.path + QStringLiteral(": ") + i.message;
    return out;
}

} // namespace

class TestPadMap : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void combos()
    {
        QCOMPARE(parseCombo(QStringLiteral("ctrl+s")), (QList<int>{KEY_LEFTCTRL, KEY_S}));
        QCOMPARE(parseCombo(QStringLiteral(" Shift + F5 ")), (QList<int>{KEY_LEFTSHIFT, KEY_F5}));
        QCOMPARE(parseCombo(QStringLiteral("mouse_left")), QList<int>{BTN_LEFT});
        QCOMPARE(parseCombo(QStringLiteral("wheel_up")), QList<int>{WheelUp});
        QCOMPARE(parseCombo(QStringLiteral("shift+=")), (QList<int>{KEY_LEFTSHIFT, KEY_EQUAL}));
        QString err;
        QVERIFY(parseCombo(QStringLiteral("ctrl+bogus"), &err).isEmpty());
        QVERIFY(err.contains(QLatin1String("bogus")));
        QVERIFY(parseCombo(QStringLiteral("ctrl+wheel_up"), &err).isEmpty());
        QVERIFY(parseCombo(QStringLiteral("a+a"), &err).isEmpty());
        QVERIFY(parseCombo(QStringLiteral("ctrl+"), &err).isEmpty());
        QCOMPARE(comboName({KEY_LEFTCTRL, KEY_S}), QStringLiteral("ctrl+s"));
        QCOMPARE(comboName({KEY_ESC}), QStringLiteral("esc"));
        QVERIFY(keyNames().contains(QStringLiteral("mouse_forward")));
        QVERIFY(!keyNames().contains(QStringLiteral("escape")));   // aliases are not listed
    }

    void parsing()
    {
        const Mapping m = mapping(R"({"buttons": {"south": "mouse_left", "west": {"key": "space", "turbo": 10},
            "l1": {"key": "shift", "toggle": true}, "l2": {"layer": "alt"}, "east": "none"},
            "dpad": "wasd", "leftStick": "mouse", "rightStick": {"mode": "wheel", "speed": 5},
            "layers": {"alt": {"buttons": {"south": "f5"}, "leftStick": "arrows"}}})");
        QCOMPARE(m.base.buttons.value(South).codes, QList<int>{BTN_LEFT});
        QCOMPARE(m.base.buttons.value(West).turbo, 10.0);
        QVERIFY(m.base.buttons.value(L1).toggle);
        QCOMPARE(m.base.buttons.value(L2).layer, QStringLiteral("alt"));
        QVERIFY(m.base.buttons.value(East).isNone());
        QCOMPARE(m.base.buttons.value(Up).codes, QList<int>{KEY_W});
        QCOMPARE(m.base.buttons.value(Right).codes, QList<int>{KEY_D});
        QCOMPARE(m.base.left->mode, StickMap::Mouse);
        QCOMPARE(m.base.right->mode, StickMap::Wheel);
        QCOMPARE(m.base.right->effectiveSpeed(), 5.0);
        QCOMPARE(m.layers.value(QStringLiteral("alt")).left->up.codes, QList<int>{KEY_UP});
        QVERIFY(m.needsMotion());
        QVERIFY(m.hasTurbo());

        Issues issues;
        parse(obj(R"({"buttons": {"guide": "esc", "nope": "a", "south": "ctrl+nope", "north": {"layer": "gone"},
            "west": {"key": "a", "turbo": 5, "toggle": true}}, "leftStick": "spin",
            "layers": {"x": {"buttons": {"south": {"layer": "x"}}, "passthrough": true}}, "extra": 1})"), &issues);
        const QString all = messages(issues).join(QLatin1Char('\n'));
        QVERIFY2(all.contains(QLatin1String("buttons.guide: the PS / Guide button")), qPrintable(all));
        QVERIFY2(all.contains(QLatin1String("buttons.nope: unknown button")), qPrintable(all));
        QVERIFY2(all.contains(QLatin1String("buttons.south: unknown key 'nope'")), qPrintable(all));
        QVERIFY2(all.contains(QLatin1String("buttons.north.layer: no layer 'gone'")), qPrintable(all));
        QVERIFY2(all.contains(QLatin1String("buttons.west: turbo and toggle")), qPrintable(all));
        QVERIFY2(all.contains(QLatin1String("leftStick: must be mouse")), qPrintable(all));
        QVERIFY2(all.contains(QLatin1String("layers.x.buttons.south.layer: layer buttons work only")), qPrintable(all));
        QVERIFY2(all.contains(QLatin1String("layers.x.passthrough: unknown field")), qPrintable(all));
        QVERIFY2(all.contains(QLatin1String("extra: unknown field")), qPrintable(all));

        // A layer named at another level is fine for check().
        Issues ok;
        check(obj(R"({"buttons": {"l2": {"layer": "alt"}}})"), QStringLiteral("gamepad"), ok, {QStringLiteral("alt")});
        QVERIFY2(ok.isEmpty(), qPrintable(messages(ok).join(QLatin1Char('\n'))));
    }

    void merging()
    {
        const QJsonObject runner = obj(R"({"buttons": {"south": "enter", "east": "esc", "up": "w"},
            "dpad": "arrows", "leftStick": {"mode": "mouse", "speed": 900, "deadzone": 0.2},
            "layers": {"alt": {"buttons": {"south": "f1", "east": "f2"}}}})");
        const QJsonObject game = obj(R"({"buttons": {"east": "backspace"}, "leftStick": {"speed": 1500},
            "layers": {"alt": {"buttons": {"east": "f3"}}}})");
        const QJsonObject version = obj(R"({"dpad": "wasd", "buttons": {"left": "q"},
            "rightStick": "wheel", "passthrough": true})");

        // Not opted in: no mapping, whatever the runner has.
        QVERIFY(!resolve(runner, Levels{}));
        QVERIFY(!resolve(runner, Levels{QJsonValue(false), QJsonValue()}));
        // {} takes the runner's default as it is.
        QCOMPARE(*resolve(runner, Levels{QJsonObject(), QJsonValue()}), runner);
        // A version can opt out of a mapped game.
        QVERIFY(!resolve(runner, Levels{game, QJsonValue(false)}));

        const Mapping m = parse(*resolve(runner, Levels{game, version}));
        QCOMPARE(m.base.buttons.value(South).codes, QList<int>{KEY_ENTER});      // runner
        QCOMPARE(m.base.buttons.value(East).codes, QList<int>{KEY_BACKSPACE});   // game
        // The version's d-pad shorthand replaced the runner's arrows and its
        // single "up", and its own single "left" still wins.
        QCOMPARE(m.base.buttons.value(Up).codes, QList<int>{KEY_W});
        QCOMPARE(m.base.buttons.value(Down).codes, QList<int>{KEY_S});
        QCOMPARE(m.base.buttons.value(Left).codes, QList<int>{KEY_Q});
        // Stick fields merge; layers merge per button.
        QCOMPARE(m.base.left->mode, StickMap::Mouse);
        QCOMPARE(m.base.left->speed, 1500.0);
        QCOMPARE(m.base.left->deadzone, 0.2);
        QCOMPARE(m.base.right->mode, StickMap::Wheel);
        QCOMPARE(m.layers.value(QStringLiteral("alt")).buttons.value(South).codes, QList<int>{KEY_F1});
        QCOMPARE(m.layers.value(QStringLiteral("alt")).buttons.value(East).codes, QList<int>{KEY_F3});
        QVERIFY(m.passthrough);

        // A new stick mode starts over instead of keeping the old fields.
        const QJsonObject keys = merge(runner, obj(R"({"leftStick": {"mode": "keys", "up": "w"}})"));
        QCOMPARE(keys.value(QLatin1String("leftStick")).toObject(), obj(R"({"mode": "keys", "up": "w"})"));

        // The runner a default comes from.
        Version v;
        v.runner = QStringLiteral("wine");
        QCOMPARE(runnerKey(v), QStringLiteral("wine"));
        v.runner = QStringLiteral("custom");
        v.executable = QStringLiteral("dosbox-x");
        QCOMPARE(runnerKey(v), QStringLiteral("dosbox-x"));
        v.executable = QStringLiteral("{root}/game.sh");
        QCOMPARE(runnerKey(v), QStringLiteral("custom"));
    }

    void buttonsAndLayers()
    {
        Recorder r;
        Mapper m(mapping(R"({"buttons": {"south": "ctrl+s", "east": "shift", "west": "shift+a",
            "l2": {"layer": "alt"}, "north": "wheel_down"},
            "layers": {"alt": {"buttons": {"south": "f5"}}}})"), &r);
        m.button(South, true, 0);
        m.button(South, false, 10);
        QCOMPARE(r.take(), (QStringList{k(KEY_LEFTCTRL, true), k(KEY_S, true), "|", k(KEY_S, false),
                                        k(KEY_LEFTCTRL, false), "|"}));
        // Shift held by two buttons goes up with the last one.
        m.button(East, true, 0);
        m.button(West, true, 0);
        m.button(East, false, 0);
        QCOMPARE(r.take(), (QStringList{k(KEY_LEFTSHIFT, true), "|", k(KEY_A, true), "|"}));
        m.button(West, false, 0);
        QCOMPARE(r.take(), (QStringList{k(KEY_A, false), k(KEY_LEFTSHIFT, false), "|"}));
        // A wheel step on press, nothing on release.
        m.button(North, true, 0);
        m.button(North, false, 0);
        QCOMPARE(r.take(), (QStringList{"w -1,0", "|"}));
        // A layer: what the button does is picked at the press.
        m.button(L2, true, 0);
        QCOMPARE(m.activeLayer(), QStringLiteral("alt"));
        QCOMPARE(m.describe(South), QStringLiteral("f5"));
        QCOMPARE(m.describe(East), QStringLiteral("shift"));   // not in the layer: the base's
        m.button(South, true, 0);
        m.button(L2, false, 0);
        m.button(South, false, 0);
        QCOMPARE(r.take(), (QStringList{k(KEY_F5, true), "|", k(KEY_F5, false), "|"}));
        QCOMPARE(m.describe(L2), QStringLiteral("layer alt"));
        // Guide is never mapped; repeated presses are ignored.
        m.button(Guide, true, 0);
        QVERIFY(r.take().isEmpty());
        m.button(Guide, false, 0);
    }

    // PS + the d-pad is the kiosk's volume: the game sees neither the press
    // nor its release, even when PS lets go first. Other buttons with PS
    // held, and the d-pad without it, go through.
    void guideChord()
    {
        Recorder r;
        Mapper m(mapping(R"({"buttons": {"up": "up", "south": "space"}})"), &r);
        m.button(Guide, true, 0);
        m.button(Up, true, 0);
        m.button(Guide, false, 0);
        m.button(Up, false, 0);
        QVERIFY(r.take().isEmpty());
        m.button(Guide, true, 0);
        m.button(South, true, 0);
        m.button(South, false, 0);
        m.button(Guide, false, 0);
        QCOMPARE(r.take(), (QStringList{k(KEY_SPACE, true), "|", k(KEY_SPACE, false), "|"}));
        m.button(Up, true, 0);
        m.button(Up, false, 0);
        QCOMPARE(r.take(), (QStringList{k(KEY_UP, true), "|", k(KEY_UP, false), "|"}));
        // A d-pad button already down when PS comes is the game's.
        m.button(Up, true, 0);
        m.button(Guide, true, 0);
        m.button(Up, false, 0);
        m.button(Guide, false, 0);
        QCOMPARE(r.take(), (QStringList{k(KEY_UP, true), "|", k(KEY_UP, false), "|"}));

        GuideChord c;
        QVERIFY(c.filter(Guide, true));   // PS itself is never the game's
        QVERIFY(c.filter(Left, true));
        c.reset();
        QVERIFY(!c.filter(Left, false));
    }

    // A disc button: the change is asked for at the press, once; it works
    // from a layer too. SharedSink hands it to onDisc when that is set.
    void discButtons()
    {
        Recorder r;
        Mapper m(mapping(R"({"buttons": {"select": {"disc": "next"}, "l2": {"layer": "alt"}},
            "layers": {"alt": {"buttons": {"select": {"disc": 2, "drive": "E:"}, "start": {"disc": "Eject"}}}}})"), &r);
        QCOMPARE(m.describe(Select), QStringLiteral("disc next"));
        m.button(Select, true, 0);
        m.button(Select, true, 5);
        m.button(Select, false, 10);
        QCOMPARE(r.take(), QStringList{QStringLiteral("disc next")});
        m.button(L2, true, 0);
        QCOMPARE(m.describe(Select), QStringLiteral("disc 2 e:"));
        m.button(Select, true, 0);
        m.button(Select, false, 0);
        m.button(Start, true, 0);
        QCOMPARE(r.take(), (QStringList{QStringLiteral("disc 2 e"), QStringLiteral("disc eject")}));

        SharedSink shared(&r);
        shared.disc(QStringLiteral("next"), QString());
        QCOMPARE(r.take(), QStringList{QStringLiteral("disc next")});
        QStringList got;
        shared.onDisc = [&](const QString &t, const QString &d) { got << t + QLatin1Char('/') + d; };
        shared.disc(QStringLiteral("3"), QStringLiteral("d"));
        QCOMPARE(got, QStringList{QStringLiteral("3/d")});
        QVERIFY(r.take().isEmpty());

        Issues issues;
        parse(obj(R"({"buttons": {"south": {"disc": "later"}, "east": {"disc": 0}, "west": {"disc": "next", "key": "a"},
            "north": {"disc": 1, "drive": "dd"}, "start": {"key": "a", "drive": "d"}, "select": {"disc": 1.5}}})"), &issues);
        const QString all = messages(issues).join(QLatin1Char('\n'));
        QVERIFY2(all.contains(QLatin1String("buttons.south.disc: must be next, previous, eject or a disc number")), qPrintable(all));
        QVERIFY2(all.contains(QLatin1String("buttons.east.disc: must be")), qPrintable(all));
        QVERIFY2(all.contains(QLatin1String("buttons.select.disc: must be")), qPrintable(all));
        QVERIFY2(all.contains(QLatin1String("buttons.west: a disc button cannot also send a key")), qPrintable(all));
        QVERIFY2(all.contains(QLatin1String("buttons.north.drive: must be a drive letter")), qPrintable(all));
        QVERIFY2(all.contains(QLatin1String("buttons.start.drive: goes only with \"disc\"")), qPrintable(all));
    }

    void toggleAndTurbo()
    {
        Recorder r;
        Mapper m(mapping(R"({"buttons": {"l1": {"key": "shift", "toggle": true},
            "south": {"key": "space", "turbo": 10}}})"), &r);
        m.button(L1, true, 0);
        m.button(L1, false, 0);
        QCOMPARE(r.take(), (QStringList{k(KEY_LEFTSHIFT, true), "|"}));
        m.button(L1, true, 0);
        m.button(L1, false, 0);
        QCOMPARE(r.take(), (QStringList{k(KEY_LEFTSHIFT, false), "|"}));

        // 10/s: down 50 ms, up 50 ms.
        QVERIFY(!m.wantsTicks());
        m.button(South, true, 1000);
        QVERIFY(m.wantsTicks());
        m.tick(1020);
        m.tick(1050);
        m.tick(1100);
        m.tick(1150);
        QCOMPARE(r.take(), (QStringList{k(KEY_SPACE, true), "|", k(KEY_SPACE, false), "|", k(KEY_SPACE, true), "|",
                                        k(KEY_SPACE, false), "|"}));
        m.button(South, false, 1160);   // already up: nothing to let go
        QVERIFY(r.take().isEmpty());
        QVERIFY(!m.wantsTicks());

        // releaseAll lets go of what a toggle holds too.
        m.button(L1, true, 0);
        r.take();
        m.releaseAll();
        QCOMPARE(r.take(), (QStringList{k(KEY_LEFTSHIFT, false), "|"}));
    }

    void triggersAndStickKeys()
    {
        Recorder r;
        Mapper m(mapping(R"({"buttons": {"r2": "mouse_right"}, "leftStick": "wasd"})"), &r);
        m.axis(TriggerR, 0.4, 0);
        QVERIFY(r.take().isEmpty());
        m.axis(TriggerR, 0.6, 0);
        m.axis(TriggerR, 0.4, 0);   // above the release point: still held
        m.axis(TriggerR, 0.2, 0);
        QCOMPARE(r.take(), (QStringList{k(BTN_RIGHT, true), "|", k(BTN_RIGHT, false), "|"}));

        // Up-left: both keys; easing back under the threshold keeps them
        // until kKeyRelease under it.
        m.axis(LeftY, -0.7, 0);
        m.axis(LeftX, -0.6, 0);
        QCOMPARE(r.take(), (QStringList{k(KEY_W, true), "|", k(KEY_A, true), "|"}));
        m.axis(LeftX, -0.45, 0);
        QVERIFY(r.take().isEmpty());
        m.axis(LeftX, -0.3, 0);
        m.axis(LeftY, 0, 0);
        QCOMPARE(r.take(), (QStringList{k(KEY_A, false), "|", k(KEY_W, false), "|"}));
    }

    void mouseAndWheel()
    {
        Recorder r;
        Mapper m(mapping(R"({"leftStick": {"mode": "mouse", "speed": 1000, "deadzone": 0},
            "rightStick": {"mode": "wheel", "speed": 10, "deadzone": 0.2},
            "buttons": {"l2": {"layer": "keys"}},
            "layers": {"keys": {"leftStick": "arrows"}}})"), &r);
        m.axis(LeftX, 0.1, 0);   // inside no dead zone, but tiny: fractions add up
        QVERIFY(m.wantsTicks());
        m.tick(50);              // 1000 * 0.01 * 0.05 = 0.5 px
        QVERIFY(r.take().isEmpty());
        m.tick(100);
        QCOMPARE(r.take(), (QStringList{"m 1,0", "|"}));
        m.axis(LeftX, 1.0, 100);
        m.tick(150);             // full tilt: 1000 px/s * 50 ms
        QCOMPARE(r.take(), (QStringList{"m 50,0", "|"}));
        m.tick(1150);            // a long gap counts as kMaxStepMs
        QCOMPARE(r.take(), (QStringList{"m 50,0", "|"}));

        // In the layer the stick is arrows: pressed at once, let go when the
        // layer goes.
        m.button(L2, true, 1150);
        QCOMPARE(r.take(), (QStringList{k(KEY_RIGHT, true), "|"}));
        m.tick(1200);
        QVERIFY(r.take().isEmpty());
        m.button(L2, false, 1200);
        QCOMPARE(r.take(), (QStringList{k(KEY_RIGHT, false), "|"}));
        m.axis(LeftX, 0, 1200);

        // Wheel: stick up scrolls up; inside the dead zone nothing.
        m.axis(RightY, -0.1, 1200);
        QVERIFY(!m.wantsTicks());
        m.axis(RightY, -1.0, 1200);
        m.tick(1250);
        m.tick(1300);
        QCOMPARE(r.take(), (QStringList{"w 1,0", "|"}));
    }

    // One set of keys, two players: a key stays down for the one still on it.
    void sharedKeys()
    {
        Recorder r;
        SharedSink shared(&r);
        shared.key(KEY_A, true);
        shared.key(KEY_A, true);
        shared.key(KEY_A, false);
        QCOMPARE(r.take(), (QStringList{k(KEY_A, true)}));
        shared.key(KEY_A, false);
        QCOMPARE(r.take(), (QStringList{k(KEY_A, false)}));
        shared.key(KEY_A, false);   // already up
        QVERIFY(r.take().isEmpty());
    }

    void players()
    {
        const QJsonObject defaults = obj(R"({"native": {"buttons": {"south": "enter"}}})");
        const QJsonObject doc = obj(R"({"isMultiplayer": "split", "maxPlayers": 3,
            "gamepad": {"buttons": {"east": "esc"}},
            "player1Mapping": {"buttons": {"south": "a"}},
            "player2Mapping": {"virtualPad": true},
            "player3Mapping": false,
            "versions": [{"id": "main", "runner": "native", "player1Mapping": {"buttons": {"west": "b"}}},
                         {"id": "bare", "runner": "native", "player2Mapping": false, "maxPlayers": 2}]})");
        Version main, bare;
        main.id = QStringLiteral("main");
        main.runner = QStringLiteral("native");
        bare.id = QStringLiteral("bare");
        bare.runner = QStringLiteral("native");

        // The defaults, the game's mapping, the player's, the version's player's.
        const Mapping one = parse(*resolvePlayer(doc, main, defaults, 1));
        QCOMPARE(one.base.buttons.value(South).codes, QList<int>{KEY_A});
        QCOMPARE(one.base.buttons.value(East).codes, QList<int>{KEY_ESC});
        QCOMPARE(one.base.buttons.value(West).codes, QList<int>{KEY_B});
        QVERIFY(!one.virtualPad);
        QVERIFY(parse(*resolvePlayer(doc, main, defaults, 2)).virtualPad);
        QVERIFY(!resolvePlayer(doc, main, defaults, 3));   // false: this player has none
        QVERIFY(!resolvePlayer(doc, bare, defaults, 2));
        // Nothing of their own: what everybody gets.
        QCOMPARE(parse(*resolvePlayer(doc, bare, defaults, 4)).base.buttons.value(East).codes, QList<int>{KEY_ESC});

        QCOMPARE(playerMappings(doc), (QList<int>{1, 2, 3}));
        QCOMPARE(virtualPadSdlId(), QStringLiteral("0x045e/0x028e"));

        const Multiplayer m = multiplayerOf(doc, QStringLiteral("main"));
        QVERIFY(m.split());
        QCOMPARE(m.maxPlayers, 3);
        QCOMPARE(multiplayerOf(doc, QStringLiteral("bare")).maxPlayers, 2);
        QCOMPARE(multiplayerOf(obj(R"({"isMultiplayer": "hotSeat", "maxPlayers": 8})"), QString()).mode, PlayMode::HotSeat);
        QCOMPARE(multiplayerOf(obj(R"({})"), QString()).mode, PlayMode::Single);
        QCOMPARE(multiplayerOf(obj(R"({})"), QString()).maxPlayers, 1);
        QCOMPARE(multiplayerOf(obj(R"({"isMultiplayer": false})"), QString()).mode, PlayMode::Single);
    }

    void playersFile()
    {
        QTemporaryDir dir;
        const QString f = dir.filePath(QStringLiteral("1.players"));
        QVERIFY(readPlayers(f).isEmpty());
        QVERIFY(writePlayers(f, {Player{QStringLiteral("ada"), QStringLiteral("Ada"), {QStringLiteral("a"), QStringLiteral("b")}},
                                 Player{QStringLiteral("bo"), QStringLiteral("Bo"), {}}}));
        const QList<Player> back = readPlayers(f);
        QCOMPARE(back.size(), 2);
        QCOMPARE(back[0].name, QStringLiteral("Ada"));
        QCOMPARE(back[0].pads, (QStringList{QStringLiteral("a"), QStringLiteral("b")}));
        QCOMPARE(back[1].profile, QStringLiteral("bo"));
        QVERIFY(back[1].pads.isEmpty());
        // Nothing but ourselves may be signalled as the helper.
        QVERIFY(!isPadHelper(QCoreApplication::applicationPid()));
        QVERIFY(!isPadHelper(0));
    }

    void validation()
    {
        const auto issues = [](const char *top) {
            QJsonObject doc = obj(R"({"schema": 1, "id": "g", "title": "G",
                                      "versions": [{"id": "main", "runner": "native", "executable": "/bin/true"}]})");
            const QJsonObject extra = obj(top);
            for (auto it = extra.begin(); it != extra.end(); ++it)
                doc.insert(it.key(), it.value());
            return validateDocument(doc, QStringLiteral("/tmp"));
        };
        const auto says = [](const Issues &all, const char *what) {
            return std::any_of(all.cbegin(), all.cend(), [what](const Issue &i) { return i.message.contains(QLatin1String(what)); });
        };
        QVERIFY(!hasErrors(issues(R"({"isMultiplayer": false})")));
        QVERIFY(!hasErrors(issues(R"({"isMultiplayer": "split", "maxPlayers": 2, "player2Mapping": {"virtualPad": true}})")));
        QVERIFY(hasErrors(issues(R"({"isMultiplayer": "together"})")));
        QVERIFY(hasErrors(issues(R"({"maxPlayers": 0})")));
        QVERIFY(hasErrors(issues(R"({"isMultiplayer": "split"})")));
        QVERIFY(says(issues(R"({"player1Mapping": {}})"), "only used with isMultiplayer split"));
        QVERIFY(says(issues(R"({"isMultiplayer": "split", "maxPlayers": 2, "player3Mapping": {}})"), "2 players at most"));
        QVERIFY(says(issues(R"({"isMultiplayer": "split", "maxPlayers": 1})"), "nobody to split with"));
    }
};

QTEST_GUILESS_MAIN(TestPadMap)
#include "test_padmap.moc"
