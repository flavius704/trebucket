// SPDX-License-Identifier: EUPL-1.2
#include "savestates.h"

#include "archive.h"
#include "game.h"
#include "glob.h"
#include "libs.h"
#include "quitkeys.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QRegularExpression>

namespace tb {

namespace {

constexpr int kMaxSlots = 99;

const QRegularExpression &slotField()
{
    static const QRegularExpression re(QStringLiteral("\\{([ni])(?::0([1-9]))?\\}"));
    return re;
}

// The {…} in `t` that are not {n}, {i} or {n:0W}.
QString badField(const QString &t)
{
    static const QRegularExpression any(QStringLiteral("\\{[^}]*\\}?"));
    for (auto it = any.globalMatch(t); it.hasNext();) {
        const QString f = it.next().captured(0);
        if (!slotField().match(f).hasMatch() || slotField().match(f).capturedLength(0) != f.size())
            return f;
    }
    return QString();
}

void merge(QJsonObject &into, const QJsonObject &from)
{
    if (from.contains(QLatin1String("saveStates"))) {
        const QJsonValue s = from.value(QLatin1String("saveStates"));
        if (s.isObject() && into.value(QLatin1String("saveStates")).isObject()) {
            QJsonObject m = into.value(QLatin1String("saveStates")).toObject();
            const QJsonObject o = s.toObject();
            for (auto it = o.begin(); it != o.end(); ++it)
                m.insert(it.key(), it.value());
            into.insert(QStringLiteral("saveStates"), m);
        } else {
            into.insert(QStringLiteral("saveStates"), s);
        }
    }
    for (const char *k : {"pauseKeys", "pause"})
        if (from.contains(QLatin1String(k)))
            into.insert(QLatin1String(k), from.value(QLatin1String(k)));
}

} // namespace

QJsonObject stateControls(const Version &v, const QList<LibInfo> &libs)
{
    QJsonObject out;
    for (const LibInfo &l : libs)
        merge(out, l.manifest);
    merge(out, v.stateControls);
    if (out.value(QLatin1String("saveStates")).isBool())
        out.remove(QStringLiteral("saveStates"));
    if (out.value(QLatin1String("pauseKeys")).toArray().isEmpty())
        out.remove(QStringLiteral("pauseKeys"));
    return out;
}

QJsonObject stateControls(const Version &v)
{
    return stateControls(v, versionLibs(v));
}

QString fillSlot(const QString &templ, int slot)
{
    QString out;
    qsizetype at = 0;
    for (auto it = slotField().globalMatch(templ); it.hasNext();) {
        const QRegularExpressionMatch m = it.next();
        out += templ.mid(at, m.capturedStart(0) - at);
        const int n = m.captured(1) == QLatin1String("n") ? slot : slot - 1;
        const int width = m.captured(2).isEmpty() ? 0 : m.captured(2).toInt();
        out += QStringLiteral("%1").arg(n, width, 10, QLatin1Char('0'));
        at = m.capturedEnd(0);
    }
    return out + templ.mid(at);
}

StateControls parseStateControls(const QJsonObject &controls, Issues *issues, const QString &path)
{
    StateControls c;
    const QString prefix = path.isEmpty() ? QString() : path + QLatin1Char('.');
    const auto problem = [&](const QString &p, const QString &msg) {
        if (issues)
            issues->append({Issue::Error, prefix + p, msg});
    };
    const auto keyError = [](const QString &k) {
        QString e;
        if (parseQuitKeys({k}, &e).isEmpty())
            return e.isEmpty() ? QStringLiteral("not a key") : e;
        return QString();
    };
    // A key combination, maybe with {n}/{i}: checked for slot 1.
    const auto checkKey = [&](const QString &k, const QString &p) {
        if (const QString f = badField(k); !f.isEmpty()) {
            problem(p, QStringLiteral("%1: only {n} and {i} are filled in").arg(f));
            return false;
        }
        if (const QString e = keyError(fillSlot(k, 1)); !e.isEmpty()) {
            problem(p, e);
            return false;
        }
        return true;
    };

    const QJsonValue pk = controls.value(QLatin1String("pauseKeys"));
    if (!pk.isUndefined()) {
        bool ok = pk.isArray();
        QStringList keys;
        const QJsonArray a = pk.toArray();
        for (int i = 0; ok && i < a.size(); ++i) {
            if (!a.at(i).isString()) {
                problem(QStringLiteral("pauseKeys.%1").arg(i), QStringLiteral("expected a key combination"));
                ok = false;
            } else if (const QString e = keyError(a.at(i).toString()); !e.isEmpty()) {
                problem(QStringLiteral("pauseKeys.%1").arg(i), e);
                ok = false;
            } else {
                keys << a.at(i).toString();
            }
        }
        if (!pk.isArray())
            problem(QStringLiteral("pauseKeys"), QStringLiteral("expected a list of key combinations"));
        if (ok)
            c.pauseKeys = keys;
    }
    const QJsonValue pause = controls.value(QLatin1String("pause"));
    if (!pause.isUndefined()) {
        if (pause.toString() == QLatin1String("focus"))
            c.pauseOnFocus = true;
        else if (pause.toString() != QLatin1String("keys"))
            problem(QStringLiteral("pause"), QStringLiteral("expected \"keys\" or \"focus\""));
    }

    const QJsonValue sv = controls.value(QLatin1String("saveStates"));
    if (sv.isUndefined() || sv.isBool())
        return c;
    if (!sv.isObject()) {
        problem(QStringLiteral("saveStates"), QStringLiteral("expected an object or false"));
        return c;
    }
    const QJsonObject s = sv.toObject();
    const QString sp = QStringLiteral("saveStates.");
    static const QStringList known{QStringLiteral("slots"), QStringLiteral("save"), QStringLiteral("load"),
                                   QStringLiteral("select"), QStringLiteral("whilePaused"), QStringLiteral("files"),
                                   QStringLiteral("thumbnail")};
    for (auto it = s.begin(); it != s.end(); ++it)
        if (!known.contains(it.key()))
            problem(sp + it.key(), QStringLiteral("unknown key"));
    const int slots = s.value(QLatin1String("slots")).toInt(0);
    if (!s.value(QLatin1String("slots")).isDouble() || slots < 1 || slots > kMaxSlots
        || s.value(QLatin1String("slots")).toDouble() != slots) {
        problem(sp + QStringLiteral("slots"), QStringLiteral("a number of slots from 1 to %1").arg(kMaxSlots));
        return c;
    }
    bool ok = true;
    const QJsonValue sel = s.value(QLatin1String("select"));
    if (!sel.isUndefined()) {
        const QJsonObject o = sel.toObject();
        const QString next = o.value(QLatin1String("next")).toString(), prev = o.value(QLatin1String("previous")).toString();
        const int start = o.value(QLatin1String("start")).toInt(1);
        for (auto it = o.begin(); it != o.end(); ++it)
            if (it.key() != QLatin1String("next") && it.key() != QLatin1String("previous") && it.key() != QLatin1String("start"))
                problem(sp + QStringLiteral("select.") + it.key(), QStringLiteral("unknown key"));
        if (!sel.isObject() || next.isEmpty() || prev.isEmpty()) {
            problem(sp + QStringLiteral("select"), QStringLiteral("needs the next and previous keys"));
            ok = false;
        } else {
            ok = checkKey(next, sp + QStringLiteral("select.next")) && ok;
            ok = checkKey(prev, sp + QStringLiteral("select.previous")) && ok;
            if (start < 1 || start > slots) {
                problem(sp + QStringLiteral("select.start"), QStringLiteral("a slot from 1 to %1").arg(slots));
                ok = false;
            }
            c.next = next;
            c.previous = prev;
            c.start = start;
        }
    }
    const bool relative = !sel.isUndefined();
    // save / load: a template list, or one list per slot.
    const auto keyLists = [&](const char *name, QList<QStringList> *out) {
        const QString p = sp + QLatin1String(name);
        const QJsonValue v = s.value(QLatin1String(name));
        const QJsonArray a = v.toArray();
        if (!v.isArray() || a.isEmpty()) {
            problem(p, QStringLiteral("expected a list of key combinations"));
            return false;
        }
        if (a.first().isArray()) {
            if (relative) {
                problem(p, QStringLiteral("with select, one list of keys for the current slot"));
                return false;
            }
            if (a.size() != slots) {
                problem(p, QStringLiteral("%1 lists for %2 slots").arg(a.size()).arg(slots));
                return false;
            }
            for (int n = 0; n < a.size(); ++n) {
                const QJsonArray keys = a.at(n).toArray();
                if (!a.at(n).isArray() || keys.isEmpty()) {
                    problem(QStringLiteral("%1.%2").arg(p).arg(n), QStringLiteral("expected a list of key combinations"));
                    return false;
                }
                QStringList list;
                for (int k = 0; k < keys.size(); ++k) {
                    const QString key = keys.at(k).toString();
                    if (!checkKey(key, QStringLiteral("%1.%2.%3").arg(p).arg(n).arg(k)))
                        return false;
                    list << fillSlot(key, n + 1);
                }
                out->append(list);
            }
            return true;
        }
        QStringList templ;
        for (int k = 0; k < a.size(); ++k) {
            if (!a.at(k).isString()) {
                problem(QStringLiteral("%1.%2").arg(p).arg(k), QStringLiteral("expected a key combination"));
                return false;
            }
            if (!checkKey(a.at(k).toString(), QStringLiteral("%1.%2").arg(p).arg(k)))
                return false;
            templ << a.at(k).toString();
        }
        for (int n = 1; n <= (relative ? 1 : slots); ++n) {
            QStringList list;
            for (const QString &k : std::as_const(templ))
                list << (relative ? k : fillSlot(k, n));
            if (!relative)
                for (const QString &k : std::as_const(list))
                    if (const QString e = keyError(k); !e.isEmpty()) {
                        problem(p, QStringLiteral("slot %1: %2").arg(n).arg(e));
                        return false;
                    }
            out->append(list);
        }
        return true;
    };
    ok = keyLists("save", &c.save) && ok;
    ok = keyLists("load", &c.load) && ok;
    if (relative)
        for (const QString &k : c.save.value(0) + c.load.value(0))
            if (slotField().match(k).hasMatch()) {
                problem(sp + QStringLiteral("save"), QStringLiteral("with select, the keys name no slot ({n}, {i})"));
                ok = false;
                break;
            }
    const QJsonValue wp = s.value(QLatin1String("whilePaused"));
    if (!wp.isUndefined() && !wp.isBool())
        problem(sp + QStringLiteral("whilePaused"), QStringLiteral("expected true or false"));
    c.whilePaused = wp.toBool(false);
    const QJsonValue fv = s.value(QLatin1String("files"));
    if (!fv.isUndefined()) {
        const QString f = fv.toString();
        QString why;
        if (!fv.isString() || f.isEmpty())
            why = QStringLiteral("expected a glob");
        else if (f.startsWith(QLatin1Char('/')) || f.contains(QLatin1Char('\\')))
            why = QStringLiteral("relative to the game's tree, with /");
        else if (f.split(QLatin1Char('/')).contains(QStringLiteral("..")) || f.contains(QLatin1String("**")))
            why = QStringLiteral("no .. or ** in it");
        else if (const QString b = badField(f); !b.isEmpty())
            why = QStringLiteral("%1: only {n}, {i} and {n:0W} are filled in").arg(b);
        else if (!slotField().match(f).hasMatch())
            why = QStringLiteral("needs {n} or {i} for the slot");
        else if (const QString e = globError(fillSlot(f, 1)); !e.isEmpty())
            why = e;
        if (why.isEmpty())
            c.files = f;
        else
            problem(sp + QStringLiteral("files"), why);
    }
    const QJsonValue tv = s.value(QLatin1String("thumbnail"));
    if (!tv.isUndefined()) {
        const QString t = tv.toString();
        static const QRegularExpression sidecar(QStringLiteral("^sidecar:\\.[A-Za-z0-9]{1,8}$"));
        if ((t.startsWith(QLatin1String("zip:")) && t.size() > 4 && !t.contains(QLatin1String(".."))) || sidecar.match(t).hasMatch())
            c.thumbnail = t;
        else
            problem(sp + QStringLiteral("thumbnail"), QStringLiteral("expected zip:ENTRY or sidecar:.EXT"));
        if (c.files.isEmpty() && fv.isUndefined())
            problem(sp + QStringLiteral("thumbnail"), QStringLiteral("needs files, to know where the states are"));
    }
    if (ok) {
        c.slots = slots;
    } else {
        c.save.clear();
        c.load.clear();
    }
    return c;
}

QStringList stateKeys(const StateControls &c, bool save, int slot, int *current)
{
    if (!c.hasStates() || slot < 1 || slot > c.slots)
        return {};
    const QList<QStringList> &lists = save ? c.save : c.load;
    if (!c.relative())
        return lists.value(slot - 1);
    QStringList out;
    int at = current ? *current : c.start;
    for (; at < slot; ++at)
        out << c.next;
    for (; at > slot; --at)
        out << c.previous;
    if (current)
        *current = slot;
    return out + lists.value(0);
}

std::optional<SlotFile> findSlotFile(const QString &root, const QString &files, int slot)
{
    if (root.isEmpty() || files.isEmpty())
        return std::nullopt;
    const QStringList parts = fillSlot(files, slot).split(QLatin1Char('/'), Qt::SkipEmptyParts);
    static const QRegularExpression wild(QStringLiteral("[*?\\[]"));
    QStringList dirs{root};
    for (int i = 0; i < parts.size() && !dirs.isEmpty(); ++i) {
        const QString &part = parts.at(i);
        const bool last = i == parts.size() - 1;
        const QDir::Filters kind = (last ? QDir::Files : QDir::Dirs) | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot;
        QStringList next;
        for (const QString &d : std::as_const(dirs)) {
            // A plain name as it is if it is there, else without case, as
            // the globs match.
            const bool plain = !wild.match(part).hasMatch();
            if (plain) {
                const QFileInfo fi(d + QLatin1Char('/') + part);
                if (last ? fi.isFile() : fi.isDir()) {
                    next << fi.filePath();
                    continue;
                }
            }
            for (const QString &name : QDir(d).entryList(kind))
                if (plain ? name.compare(part, Qt::CaseInsensitive) == 0 : globMatch(part, name))
                    next << d + QLatin1Char('/') + name;
        }
        dirs = next;
    }
    std::optional<SlotFile> best;
    for (const QString &f : std::as_const(dirs)) {
        const QDateTime m = QFileInfo(f).lastModified();
        if (!best || m > best->modified)
            best = SlotFile{f, m};
    }
    return best;
}

QString slotThumbnail(const SlotFile &f, const QString &thumbnail, const QString &cacheDir)
{
    if (thumbnail.startsWith(QLatin1String("sidecar:"))) {
        const QString ext = thumbnail.mid(8);
        const QFileInfo fi(f.path);
        const QString suffix = fi.suffix();
        const QString base = suffix.isEmpty() ? f.path : f.path.left(f.path.size() - suffix.size() - 1);
        for (const QString &c : {base + ext, f.path + ext})
            if (QFileInfo(c).isFile())
                return c;
        return QString();
    }
    if (!thumbnail.startsWith(QLatin1String("zip:")) || cacheDir.isEmpty())
        return QString();
    const QString entry = thumbnail.mid(4);
    const QByteArray key = QCryptographicHash::hash(
        (f.path + QLatin1Char('\n') + QString::number(f.modified.toMSecsSinceEpoch()) + QLatin1Char('\n') + entry).toUtf8(),
        QCryptographicHash::Sha1);
    const QString out = QStringLiteral("%1/%2.%3").arg(cacheDir, QString::fromLatin1(key.toHex()),
                                                       QFileInfo(entry).suffix().isEmpty() ? QStringLiteral("img")
                                                                                          : QFileInfo(entry).suffix());
    if (QFileInfo(out).isFile())
        return out;
    QDir().mkpath(cacheDir);
    QString err;
    if (!extractEntry(f.path, QString(), entry, out, &err))
        return QString();
    return out;
}

} // namespace tb
