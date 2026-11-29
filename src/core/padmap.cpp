// SPDX-License-Identifier: EUPL-1.2
#include "padmap.h"

#include "game.h"
#include "libs.h"
#include "util.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>

#include <algorithm>
#include <linux/input-event-codes.h>

namespace tb::pad {

namespace {

const char *const kButtonNames[ButtonCount] = {
    "south", "east", "west", "north", "l1", "r1", "l2", "r2", "l3", "r3",
    "select", "start", "touchpad", "up", "down", "left", "right", "guide",
};

struct KeyName {
    const char *name;
    int code;
};

// The first name of a code is the one printed. Letters, digits and F-keys
// are added in keyTable().
const KeyName kNamed[] = {
    {"esc", KEY_ESC}, {"escape", KEY_ESC},
    {"enter", KEY_ENTER}, {"return", KEY_ENTER},
    {"space", KEY_SPACE}, {"tab", KEY_TAB}, {"backspace", KEY_BACKSPACE},
    {"delete", KEY_DELETE}, {"del", KEY_DELETE}, {"insert", KEY_INSERT}, {"ins", KEY_INSERT},
    {"home", KEY_HOME}, {"end", KEY_END}, {"pageup", KEY_PAGEUP}, {"pagedown", KEY_PAGEDOWN},
    {"up", KEY_UP}, {"down", KEY_DOWN}, {"left", KEY_LEFT}, {"right", KEY_RIGHT},
    {"shift", KEY_LEFTSHIFT}, {"lshift", KEY_LEFTSHIFT}, {"rshift", KEY_RIGHTSHIFT},
    {"ctrl", KEY_LEFTCTRL}, {"lctrl", KEY_LEFTCTRL}, {"rctrl", KEY_RIGHTCTRL},
    {"alt", KEY_LEFTALT}, {"lalt", KEY_LEFTALT}, {"ralt", KEY_RIGHTALT}, {"altgr", KEY_RIGHTALT},
    {"meta", KEY_LEFTMETA}, {"super", KEY_LEFTMETA}, {"win", KEY_LEFTMETA},
    {"menu", KEY_COMPOSE}, {"capslock", KEY_CAPSLOCK}, {"numlock", KEY_NUMLOCK},
    {"scrolllock", KEY_SCROLLLOCK}, {"pause", KEY_PAUSE}, {"printscreen", KEY_SYSRQ}, {"sysrq", KEY_SYSRQ},
    {"grave", KEY_GRAVE}, {"`", KEY_GRAVE}, {"minus", KEY_MINUS}, {"-", KEY_MINUS},
    {"equal", KEY_EQUAL}, {"=", KEY_EQUAL},
    {"bracketleft", KEY_LEFTBRACE}, {"[", KEY_LEFTBRACE}, {"bracketright", KEY_RIGHTBRACE}, {"]", KEY_RIGHTBRACE},
    {"backslash", KEY_BACKSLASH}, {"\\", KEY_BACKSLASH}, {"semicolon", KEY_SEMICOLON}, {";", KEY_SEMICOLON},
    {"apostrophe", KEY_APOSTROPHE}, {"'", KEY_APOSTROPHE}, {"comma", KEY_COMMA}, {",", KEY_COMMA},
    {"period", KEY_DOT}, {".", KEY_DOT}, {"slash", KEY_SLASH}, {"/", KEY_SLASH},
    {"kp0", KEY_KP0}, {"kp1", KEY_KP1}, {"kp2", KEY_KP2}, {"kp3", KEY_KP3}, {"kp4", KEY_KP4},
    {"kp5", KEY_KP5}, {"kp6", KEY_KP6}, {"kp7", KEY_KP7}, {"kp8", KEY_KP8}, {"kp9", KEY_KP9},
    {"kpplus", KEY_KPPLUS}, {"kpminus", KEY_KPMINUS}, {"kpmultiply", KEY_KPASTERISK},
    {"kpdivide", KEY_KPSLASH}, {"kpenter", KEY_KPENTER}, {"kpperiod", KEY_KPDOT},
    {"mouse_left", BTN_LEFT}, {"mouse_right", BTN_RIGHT}, {"mouse_middle", BTN_MIDDLE},
    {"mouse_back", BTN_SIDE}, {"mouse_forward", BTN_EXTRA},
    {"wheel_up", WheelUp}, {"wheel_down", WheelDown}, {"wheel_left", WheelLeft}, {"wheel_right", WheelRight},
};

struct KeyTable {
    QHash<QString, int> byName;
    QHash<int, QString> byCode;
    QStringList names;   // printed names, in table order
};

const KeyTable &keyTable()
{
    static const KeyTable t = [] {
        KeyTable k;
        const auto add = [&k](const QString &name, int code) {
            k.byName.insert(name, code);
            if (!k.byCode.contains(code)) {
                k.byCode.insert(code, name);
                k.names << name;
            }
        };
        const int letters[] = {KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I, KEY_J, KEY_K, KEY_L, KEY_M,
                               KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z};
        for (int i = 0; i < 26; ++i)
            add(QString(QChar(u'a' + i)), letters[i]);
        const int digits[] = {KEY_0, KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9};
        for (int i = 0; i < 10; ++i)
            add(QString::number(i), digits[i]);
        const int fkeys[] = {KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6, KEY_F7, KEY_F8, KEY_F9, KEY_F10, KEY_F11, KEY_F12};
        for (int i = 0; i < 12; ++i)
            add(QStringLiteral("f%1").arg(i + 1), fkeys[i]);
        for (const KeyName &n : kNamed)
            add(QString::fromLatin1(n.name), n.code);
        return k;
    }();
    return t;
}

const QHash<QString, QPair<StickMap::Mode, QString>> &stickShorthands()
{
    static const QHash<QString, QPair<StickMap::Mode, QString>> m = {
        {QStringLiteral("none"), {StickMap::None, {}}},
        {QStringLiteral("mouse"), {StickMap::Mouse, {}}},
        {QStringLiteral("wheel"), {StickMap::Wheel, {}}},
        {QStringLiteral("arrows"), {StickMap::Keys, QStringLiteral("up down left right")}},
        {QStringLiteral("wasd"), {StickMap::Keys, QStringLiteral("w s a d")}},
    };
    return m;
}

const QStringList kDirs = {QStringLiteral("up"), QStringLiteral("down"), QStringLiteral("left"), QStringLiteral("right")};

QString join(const QString &path, const QString &seg) { return path.isEmpty() ? seg : path + QLatin1Char('.') + seg; }

// Reads levels, collecting problems and the layers referred to.
struct Parser {
    Issues *issues = nullptr;
    QStringList layerRefs;        // "path\nname" of each {"layer": …}

    void error(const QString &path, const QString &msg)
    {
        if (issues)
            issues->append({Issue::Error, path, msg});
    }

    Action action(const QJsonValue &v, const QString &path, bool allowLayer)
    {
        Action a;
        if (v.isString()) {
            const QString s = v.toString().trimmed().toLower();
            if (s == QLatin1String("none") || s.isEmpty())
                return a;
            QString why;
            a.codes = parseCombo(s, &why);
            if (a.codes.isEmpty())
                error(path, why);
            return a;
        }
        if (!v.isObject()) {
            error(path, QStringLiteral("expected a key name or an object"));
            return a;
        }
        const QJsonObject o = v.toObject();
        for (auto it = o.begin(); it != o.end(); ++it)
            if (it.key() != QLatin1String("key") && it.key() != QLatin1String("turbo") && it.key() != QLatin1String("toggle")
                && it.key() != QLatin1String("layer") && it.key() != QLatin1String("disc") && it.key() != QLatin1String("drive"))
                error(join(path, it.key()), QStringLiteral("unknown field"));
        if (o.contains(QLatin1String("disc"))) {
            const QJsonValue d = o.value(QLatin1String("disc"));
            const QString t = d.isDouble() ? QString::number(d.toInt()) : d.toString().trimmed().toLower();
            const bool number = d.isDouble() ? d.toDouble() == d.toInt() && d.toInt() >= 1
                                             : (t.toInt() >= 1 && QString::number(t.toInt()) == t);
            if (!number && t != QLatin1String("next") && t != QLatin1String("previous") && t != QLatin1String("eject"))
                error(join(path, QStringLiteral("disc")), QStringLiteral("must be next, previous, eject or a disc number"));
            else if (o.contains(QLatin1String("key")) || o.contains(QLatin1String("turbo"))
                     || o.contains(QLatin1String("toggle")) || o.contains(QLatin1String("layer")))
                error(path, QStringLiteral("a disc button cannot also send a key or be a layer button"));
            else
                a.disc = t;
            if (o.contains(QLatin1String("drive"))) {
                QString l = o.value(QLatin1String("drive")).toString().trimmed().toLower();
                if (l.endsWith(QLatin1Char(':')))
                    l.chop(1);
                if (l.size() != 1 || l.at(0) < QLatin1Char('a') || l.at(0) > QLatin1Char('z'))
                    error(join(path, QStringLiteral("drive")), QStringLiteral("must be a drive letter"));
                else
                    a.discDrive = l;
            }
            return a;
        }
        if (o.contains(QLatin1String("drive")))
            error(join(path, QStringLiteral("drive")), QStringLiteral("goes only with \"disc\""));
        if (o.contains(QLatin1String("layer"))) {
            const QString name = o.value(QLatin1String("layer")).toString();
            if (!allowLayer)
                error(join(path, QStringLiteral("layer")), QStringLiteral("layer buttons work only in the base mapping"));
            else if (name.isEmpty())
                error(join(path, QStringLiteral("layer")), QStringLiteral("needs a layer name"));
            else if (o.contains(QLatin1String("key")) || o.contains(QLatin1String("turbo")) || o.contains(QLatin1String("toggle")))
                error(path, QStringLiteral("a layer button cannot also send a key"));
            else {
                a.layer = name;
                layerRefs << path + QLatin1Char('\n') + name;
            }
            return a;
        }
        const QJsonValue key = o.value(QLatin1String("key"));
        if (!key.isString()) {
            error(join(path, QStringLiteral("key")), QStringLiteral("required field is missing"));
            return a;
        }
        if (key.toString().trimmed().toLower() != QLatin1String("none")) {
            QString why;
            a.codes = parseCombo(key.toString(), &why);
            if (a.codes.isEmpty())
                error(join(path, QStringLiteral("key")), why);
        }
        if (o.contains(QLatin1String("turbo"))) {
            const QJsonValue t = o.value(QLatin1String("turbo"));
            if (!t.isDouble() || t.toDouble() < 0 || t.toDouble() > 30)
                error(join(path, QStringLiteral("turbo")), QStringLiteral("must be presses per second, 0 to 30"));
            else
                a.turbo = t.toDouble();
        }
        if (o.contains(QLatin1String("toggle"))) {
            if (!o.value(QLatin1String("toggle")).isBool())
                error(join(path, QStringLiteral("toggle")), QStringLiteral("expected boolean"));
            else
                a.toggle = o.value(QLatin1String("toggle")).toBool();
        }
        if (a.toggle && a.turbo > 0)
            error(path, QStringLiteral("turbo and toggle do not go together"));
        return a;
    }

    void setDirs(StickMap &s, const QString &spaced)
    {
        const QStringList keys = spaced.split(QLatin1Char(' '));
        Action *dirs[] = {&s.up, &s.down, &s.left, &s.right};
        for (int i = 0; i < 4; ++i)
            dirs[i]->codes = parseCombo(keys[i]);
    }

    std::optional<StickMap> stick(const QJsonValue &v, const QString &path)
    {
        StickMap s;
        if (v.isString()) {
            const auto it = stickShorthands().constFind(v.toString().trimmed().toLower());
            if (it == stickShorthands().constEnd()) {
                error(path, QStringLiteral("must be mouse, wheel, arrows, wasd, none or an object"));
                return std::nullopt;
            }
            s.mode = it->first;
            if (!it->second.isEmpty())
                setDirs(s, it->second);
            return s;
        }
        if (!v.isObject()) {
            error(path, QStringLiteral("must be mouse, wheel, arrows, wasd, none or an object"));
            return std::nullopt;
        }
        const QJsonObject o = v.toObject();
        static const QSet<QString> known = {QStringLiteral("mode"), QStringLiteral("speed"), QStringLiteral("deadzone"),
                                            QStringLiteral("threshold"), QStringLiteral("up"), QStringLiteral("down"),
                                            QStringLiteral("left"), QStringLiteral("right")};
        for (auto it = o.begin(); it != o.end(); ++it)
            if (!known.contains(it.key()))
                error(join(path, it.key()), QStringLiteral("unknown field"));
        const QString mode = o.value(QLatin1String("mode")).toString(
            o.contains(QLatin1String("up")) || o.contains(QLatin1String("down")) || o.contains(QLatin1String("left"))
                    || o.contains(QLatin1String("right"))
                ? QStringLiteral("keys")
                : QStringLiteral("none"));
        if (mode == QLatin1String("mouse"))
            s.mode = StickMap::Mouse;
        else if (mode == QLatin1String("wheel"))
            s.mode = StickMap::Wheel;
        else if (mode == QLatin1String("keys"))
            s.mode = StickMap::Keys;
        else if (mode != QLatin1String("none"))
            error(join(path, QStringLiteral("mode")), QStringLiteral("must be mouse, wheel, keys or none"));
        const auto number = [&](const char *name, double lo, double hi, double *into) {
            const QJsonValue n = o.value(QLatin1String(name));
            if (n.isUndefined())
                return;
            if (!n.isDouble() || n.toDouble() < lo || n.toDouble() > hi)
                error(join(path, QLatin1String(name)), QStringLiteral("must be a number from %1 to %2").arg(lo).arg(hi));
            else
                *into = n.toDouble();
        };
        number("speed", 0, 20000, &s.speed);
        number("deadzone", 0, 0.9, &s.deadzone);
        number("threshold", 0.1, 0.95, &s.threshold);
        Action *dirs[] = {&s.up, &s.down, &s.left, &s.right};
        for (int i = 0; i < 4; ++i)
            if (o.contains(kDirs[i]))
                *dirs[i] = action(o.value(kDirs[i]), join(path, kDirs[i]), false);
        if (s.mode != StickMap::Keys)
            for (const QString &d : kDirs)
                if (o.contains(d))
                    error(join(path, d), QStringLiteral("directions are keys: only with mode keys"));
        return s;
    }

    Layer layer(const QJsonObject &o, const QString &path, bool base)
    {
        Layer l;
        const QJsonValue dpad = o.value(QLatin1String("dpad"));
        if (!dpad.isUndefined()) {
            const QString d = dpad.toString().trimmed().toLower();
            const auto it = stickShorthands().constFind(d);
            if (!dpad.isString() || it == stickShorthands().constEnd()
                || (it->first != StickMap::Keys && it->first != StickMap::None)) {
                error(join(path, QStringLiteral("dpad")), QStringLiteral("must be arrows, wasd or none"));
            } else {
                const QStringList keys = it->second.split(QLatin1Char(' '), Qt::SkipEmptyParts);
                const Button dirs[] = {Up, Down, Left, Right};
                for (int i = 0; i < 4; ++i)
                    l.buttons.insert(dirs[i], Action{keys.isEmpty() ? QList<int>() : parseCombo(keys[i]), 0, false, {}, {}, {}});
            }
        }
        const QJsonValue buttons = o.value(QLatin1String("buttons"));
        if (!buttons.isUndefined() && !buttons.isObject())
            error(join(path, QStringLiteral("buttons")), QStringLiteral("expected object"));
        const QJsonObject bo = buttons.toObject();
        for (auto it = bo.begin(); it != bo.end(); ++it) {
            const QString bpath = join(join(path, QStringLiteral("buttons")), it.key());
            const auto b = buttonFromName(it.key());
            if (!b) {
                error(bpath, QStringLiteral("unknown button; one of %1").arg(mappableButtonNames().join(QLatin1String(", "))));
                continue;
            }
            if (*b == Guide) {
                error(bpath, QStringLiteral("the PS / Guide button is the kiosk's and cannot be mapped"));
                continue;
            }
            l.buttons.insert(*b, action(it.value(), bpath, base));
        }
        if (o.contains(QLatin1String("leftStick")))
            l.left = stick(o.value(QLatin1String("leftStick")), join(path, QStringLiteral("leftStick")));
        if (o.contains(QLatin1String("rightStick")))
            l.right = stick(o.value(QLatin1String("rightStick")), join(path, QStringLiteral("rightStick")));
        static const QSet<QString> known = {QStringLiteral("buttons"), QStringLiteral("dpad"), QStringLiteral("leftStick"),
                                            QStringLiteral("rightStick"), QStringLiteral("layers"),
                                            QStringLiteral("passthrough"), QStringLiteral("virtualPad")};
        const auto baseOnly = [](const QString &k) {
            return k == QLatin1String("layers") || k == QLatin1String("passthrough") || k == QLatin1String("virtualPad");
        };
        for (auto it = o.begin(); it != o.end(); ++it)
            if (!known.contains(it.key()) || (!base && baseOnly(it.key())))
                error(join(path, it.key()), QStringLiteral("unknown field"));
        return l;
    }

    Mapping mapping(const QJsonObject &o, const QString &path)
    {
        Mapping m;
        m.base = layer(o, path, true);
        const QJsonValue layers = o.value(QLatin1String("layers"));
        if (!layers.isUndefined() && !layers.isObject())
            error(join(path, QStringLiteral("layers")), QStringLiteral("expected object"));
        const QJsonObject lo = layers.toObject();
        for (auto it = lo.begin(); it != lo.end(); ++it) {
            const QString lpath = join(join(path, QStringLiteral("layers")), it.key());
            if (!it.value().isObject()) {
                error(lpath, QStringLiteral("expected object"));
                continue;
            }
            m.layers.insert(it.key(), layer(it.value().toObject(), lpath, false));
        }
        const QJsonValue pt = o.value(QLatin1String("passthrough"));
        if (!pt.isUndefined() && !pt.isBool())
            error(join(path, QStringLiteral("passthrough")), QStringLiteral("expected boolean"));
        m.passthrough = pt.toBool();
        const QJsonValue vp = o.value(QLatin1String("virtualPad"));
        if (!vp.isUndefined() && !vp.isBool())
            error(join(path, QStringLiteral("virtualPad")), QStringLiteral("expected boolean"));
        m.virtualPad = vp.toBool();
        return m;
    }

    void checkLayerRefs(const QStringList &known)
    {
        for (const QString &r : std::as_const(layerRefs)) {
            const QString p = r.section(QLatin1Char('\n'), 0, 0), name = r.section(QLatin1Char('\n'), 1);
            if (!known.contains(name))
                error(join(p, QStringLiteral("layer")), QStringLiteral("no layer '%1' in layers").arg(name));
        }
    }
};

QJsonObject mergeLayer(const QJsonObject &lower, const QJsonObject &upper, bool base);

QJsonValue mergeStick(const QJsonValue &lower, const QJsonValue &upper)
{
    if (!lower.isObject() || !upper.isObject())
        return upper;
    QJsonObject o = lower.toObject();
    const QJsonObject u = upper.toObject();
    // A new mode starts over: what the old one had does not fit it.
    if (u.contains(QLatin1String("mode")) && u.value(QLatin1String("mode")) != o.value(QLatin1String("mode")))
        return u;
    for (auto it = u.begin(); it != u.end(); ++it)
        o.insert(it.key(), it.value());
    return o;
}

QJsonObject mergeLayer(const QJsonObject &lower, const QJsonObject &upper, bool base)
{
    QJsonObject o = lower;
    // The d-pad shorthand is four buttons: an upper level's shorthand
    // replaces the lower level's single d-pad buttons, and goes first so the
    // upper level's own single buttons still win over it.
    if (upper.contains(QLatin1String("dpad"))) {
        o.insert(QStringLiteral("dpad"), upper.value(QLatin1String("dpad")));
        if (o.value(QLatin1String("buttons")).isObject()) {
            QJsonObject b = o.value(QLatin1String("buttons")).toObject();
            for (const QString &d : kDirs)
                b.remove(d);
            o.insert(QStringLiteral("buttons"), b);
        }
    }
    for (auto it = upper.begin(); it != upper.end(); ++it) {
        const QString k = it.key();
        if (k == QLatin1String("dpad"))
            continue;
        if (k == QLatin1String("buttons") && it.value().isObject() && o.value(k).isObject()) {
            QJsonObject b = o.value(k).toObject();
            const QJsonObject ub = it.value().toObject();
            for (auto bt = ub.begin(); bt != ub.end(); ++bt)
                b.insert(bt.key(), bt.value());
            o.insert(k, b);
        } else if (k == QLatin1String("leftStick") || k == QLatin1String("rightStick")) {
            o.insert(k, mergeStick(o.value(k), it.value()));
        } else if (base && k == QLatin1String("layers") && it.value().isObject() && o.value(k).isObject()) {
            QJsonObject ls = o.value(k).toObject();
            const QJsonObject ul = it.value().toObject();
            for (auto lt = ul.begin(); lt != ul.end(); ++lt)
                ls.insert(lt.key(), lt.value().isObject() && ls.value(lt.key()).isObject()
                                        ? QJsonValue(mergeLayer(ls.value(lt.key()).toObject(), lt.value().toObject(), false))
                                        : lt.value());
            o.insert(k, ls);
        } else {
            o.insert(k, it.value());
        }
    }
    return o;
}

} // namespace

QString buttonName(Button b)
{
    return b >= 0 && b < ButtonCount ? QString::fromLatin1(kButtonNames[b]) : QString();
}

std::optional<Button> buttonFromName(const QString &name)
{
    const QString n = name.trimmed().toLower();
    for (int i = 0; i < ButtonCount; ++i)
        if (n == QLatin1String(kButtonNames[i]))
            return Button(i);
    return std::nullopt;
}

QStringList mappableButtonNames()
{
    QStringList out;
    for (int i = 0; i < Guide; ++i)
        out << QString::fromLatin1(kButtonNames[i]);
    return out;
}

QList<int> parseCombo(const QString &s, QString *err)
{
    QList<int> codes;
    const QString t = s.trimmed().toLower();
    if (t.isEmpty()) {
        if (err)
            *err = QStringLiteral("empty key");
        return {};
    }
    // "+" alone or at the end is the key itself only as "kpplus"; split on
    // '+' between names.
    const QStringList parts = t.split(QLatin1Char('+'));
    for (const QString &raw : parts) {
        const QString p = raw.trimmed();
        const auto it = keyTable().byName.constFind(p);
        if (p.isEmpty() || it == keyTable().byName.constEnd()) {
            if (err)
                *err = p.isEmpty() ? QStringLiteral("'%1': an empty key in the combination").arg(s)
                                   : QStringLiteral("unknown key '%1' (`trebucket pad keys` lists them)").arg(p);
            return {};
        }
        if (codes.contains(*it)) {
            if (err)
                *err = QStringLiteral("'%1' twice in '%2'").arg(p, s);
            return {};
        }
        codes << *it;
    }
    int wheels = 0;
    for (int c : codes)
        wheels += c < 0;
    if (wheels && codes.size() > 1) {
        if (err)
            *err = QStringLiteral("a wheel step cannot be combined with keys");
        return {};
    }
    return codes;
}

QString keyName(int code)
{
    return keyTable().byCode.value(code, QStringLiteral("#%1").arg(code));
}

QString comboName(const QList<int> &codes)
{
    if (codes.isEmpty())
        return QStringLiteral("none");
    QStringList parts;
    for (int c : codes)
        parts << keyName(c);
    return parts.join(QLatin1Char('+'));
}

QStringList keyNames() { return keyTable().names; }

bool Mapping::needsMotion() const
{
    const auto moves = [](const std::optional<StickMap> &s) {
        return s && (s->mode == StickMap::Mouse || s->mode == StickMap::Wheel);
    };
    if (moves(base.left) || moves(base.right))
        return true;
    for (const Layer &l : layers)
        if (moves(l.left) || moves(l.right))
            return true;
    return false;
}

bool Mapping::hasTurbo() const
{
    const auto turbo = [](const Layer &l) {
        for (const Action &a : l.buttons)
            if (a.turbo > 0)
                return true;
        return false;
    };
    if (turbo(base))
        return true;
    for (const Layer &l : layers)
        if (turbo(l))
            return true;
    return false;
}

QJsonObject merge(const QJsonObject &lower, const QJsonObject &upper)
{
    return mergeLayer(lower, upper, true);
}

Mapping parse(const QJsonObject &o, Issues *issues, const QString &path)
{
    Parser p;
    p.issues = issues;
    Mapping m = p.mapping(o, path);
    p.checkLayerRefs(m.layers.keys());
    return m;
}

void check(const QJsonValue &level, const QString &path, Issues &out, const QStringList &knownLayers)
{
    if (level.isUndefined() || level.isNull() || level.isBool())
        return;
    if (!level.isObject()) {
        out.append({Issue::Error, path, QStringLiteral("expected an object (the mapping) or false")});
        return;
    }
    Parser p;
    p.issues = &out;
    const Mapping m = p.mapping(level.toObject(), path);
    QStringList layers = knownLayers;
    layers << m.layers.keys();
    p.checkLayerRefs(layers);
}

QString defaultsFile() { return configDir() + QStringLiteral("/gamepad.json"); }

QJsonObject loadDefaults(QString *err)
{
    QFile f(defaultsFile());
    if (!f.exists())
        return {};
    if (!f.open(QIODevice::ReadOnly)) {
        if (err)
            *err = QStringLiteral("%1: %2").arg(f.fileName(), f.errorString());
        return {};
    }
    QJsonParseError pe;
    const QJsonDocument d = QJsonDocument::fromJson(f.readAll(), &pe);
    if (!d.isObject()) {
        if (err)
            *err = QStringLiteral("%1: %2").arg(f.fileName(), pe.errorString());
        return {};
    }
    return d.object();
}

bool saveDefaults(const QJsonObject &doc, QString *err)
{
    QSaveFile f(defaultsFile());
    QFileInfo(f.fileName()).dir().mkpath(QStringLiteral("."));
    if (!f.open(QIODevice::WriteOnly) || f.write(QJsonDocument(doc).toJson(QJsonDocument::Indented)) < 0 || !f.commit()) {
        if (err)
            *err = QStringLiteral("%1: %2").arg(f.fileName(), f.errorString());
        return false;
    }
    return true;
}

QJsonObject runnerDefault(const QJsonObject &defaults, const QString &runner)
{
    return defaults.value(QLatin1String("runners")).toObject().value(runner).toObject();
}

QString runnerKey(const Version &v)
{
    if ((v.runner == QLatin1String("custom") || v.runner == QLatin1String("native") || v.runner.isEmpty())
        && !v.executable.isEmpty() && !v.executable.contains(QLatin1Char('/')) && !v.executable.contains(QLatin1Char('{')))
        return v.executable;
    return v.runner;
}

QJsonObject libsDefault(const QList<LibInfo> &libs)
{
    QJsonObject m;
    for (const LibInfo &l : libs)
        if (const QJsonValue p = l.manifest.value(QLatin1String("gamepad")); p.isObject())
            m = merge(m, p.toObject());
    return m;
}

QJsonObject versionDefault(const QJsonObject &defaults, const Version &v, bool *fromLibs)
{
    const QJsonObject libs = v.layers.isEmpty() ? QJsonObject() : libsDefault(versionLibs(v));
    if (fromLibs)
        *fromLibs = !libs.isEmpty();
    const QJsonObject runner = runnerDefault(defaults, runnerKey(v));
    return libs.isEmpty() ? runner : merge(runner, libs);
}

std::optional<QJsonObject> resolve(const QJsonObject &base, const Levels &levels, bool optedIn)
{
    if (levels.version.isBool() && !levels.version.toBool())
        return std::nullopt;
    if (!optedIn && !levels.game.isObject() && !levels.version.isObject())
        return std::nullopt;
    QJsonObject m = base;
    if (levels.game.isObject())
        m = merge(m, levels.game.toObject());
    if (levels.version.isObject())
        m = merge(m, levels.version.toObject());
    return m;
}

std::optional<QJsonObject> resolve(const QJsonObject &gameDoc, const Version &v, const QJsonObject &defaults)
{
    QJsonValue versionLevel;
    for (const QJsonValue &x : gameDoc.value(QLatin1String("versions")).toArray())
        if (x.toObject().value(QLatin1String("id")).toString() == v.id)
            versionLevel = x.toObject().value(QLatin1String("gamepad"));
    bool fromLibs = false;
    const QJsonObject base = versionDefault(defaults, v, &fromLibs);
    return resolve(base, Levels{gameDoc.value(QLatin1String("gamepad")), versionLevel}, fromLibs);
}

std::optional<QJsonObject> resolvePlayer(const QJsonObject &gameDoc, const Version &v, const QJsonObject &defaults, int n)
{
    const QString key = QStringLiteral("player%1Mapping").arg(n);
    QJsonObject versionDoc;
    for (const QJsonValue &x : gameDoc.value(QLatin1String("versions")).toArray())
        if (x.toObject().value(QLatin1String("id")).toString() == v.id)
            versionDoc = x.toObject();
    const QJsonValue game = gameDoc.value(key), version = versionDoc.value(key);
    if (version.isBool() ? !version.toBool() : (game.isBool() && !game.toBool() && !version.isObject()))
        return std::nullopt;
    std::optional<QJsonObject> m = resolve(gameDoc, v, defaults);
    if (!m && !game.isObject() && !version.isObject())
        return std::nullopt;
    QJsonObject out = m ? *m : versionDefault(defaults, v);
    if (game.isObject())
        out = merge(out, game.toObject());
    if (version.isObject())
        out = merge(out, version.toObject());
    return out;
}

QString virtualPadSdlId()
{
    return QStringLiteral("0x%1/0x%2").arg(kVirtualPadVendor, 4, 16, QLatin1Char('0')).arg(kVirtualPadProduct, 4, 16, QLatin1Char('0'));
}

QList<int> playerMappings(const QJsonObject &level)
{
    static const QRegularExpression re(QStringLiteral("^player([1-9][0-9]*)Mapping$"));
    QList<int> out;
    for (auto it = level.begin(); it != level.end(); ++it)
        if (const QRegularExpressionMatch m = re.match(it.key()); m.hasMatch())
            out << m.captured(1).toInt();
    std::sort(out.begin(), out.end());
    return out;
}

QString actionText(const Action &a)
{
    if (!a.layer.isEmpty())
        return QStringLiteral("layer %1").arg(a.layer);
    if (!a.disc.isEmpty())
        return a.discDrive.isEmpty() ? QStringLiteral("disc %1").arg(a.disc)
                                     : QStringLiteral("disc %1 %2:").arg(a.disc, a.discDrive);
    if (a.codes.isEmpty())
        return QStringLiteral("none");
    QString s = comboName(a.codes);
    if (a.turbo > 0)
        s += QStringLiteral(" (turbo %1/s)").arg(a.turbo);
    if (a.toggle)
        s += QStringLiteral(" (toggle)");
    return s;
}

QString stickText(const StickMap &s)
{
    switch (s.mode) {
    case StickMap::Mouse:
        return QStringLiteral("mouse %1 px/s, dead zone %2").arg(s.effectiveSpeed()).arg(s.deadzone);
    case StickMap::Wheel:
        return QStringLiteral("wheel %1 steps/s, dead zone %2").arg(s.effectiveSpeed()).arg(s.deadzone);
    case StickMap::Keys:
        return QStringLiteral("keys %1/%2/%3/%4 past %5")
            .arg(actionText(s.up), actionText(s.down), actionText(s.left), actionText(s.right))
            .arg(s.threshold);
    case StickMap::None:
        break;
    }
    return QStringLiteral("none");
}

} // namespace tb::pad
