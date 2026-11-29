// SPDX-License-Identifier: EUPL-1.2
#include "jsonpath.h"

#include <QJsonDocument>

namespace tb {

static int findIndex(const QJsonArray &arr, const QString &seg)
{
    bool ok = false;
    const int idx = seg.toInt(&ok);
    if (ok && idx >= 0 && idx < arr.size())
        return idx;
    for (int i = 0; i < arr.size(); ++i)
        if (arr.at(i).isObject() && arr.at(i).toObject().value(QLatin1String("id")).toString() == seg)
            return i;
    return -1;
}

// The element segs[k] selects, as findIndex. An id with dots in it ("en-1.1")
// was split into several segments, so when segs[k] alone selects nothing,
// it and the segments after it are tried joined, shortest first. `used` is
// how many segments the match took.
static int findElement(const QJsonArray &arr, const QStringList &segs, int k, int *used)
{
    *used = 1;
    if (const int i = findIndex(arr, segs.at(k)); i >= 0)
        return i;
    QString id = segs.at(k);
    for (int j = k + 1; j < segs.size(); ++j) {
        id += QLatin1Char('.') + segs.at(j);
        for (int i = 0; i < arr.size(); ++i)
            if (arr.at(i).isObject() && arr.at(i).toObject().value(QLatin1String("id")).toString() == id) {
                *used = j - k + 1;
                return i;
            }
    }
    return -1;
}

static QStringList splitPath(const QString &path)
{
    QStringList segs = path.split(QLatin1Char('.'), Qt::SkipEmptyParts);
    return segs;
}

std::optional<QJsonValue> jsonGet(const QJsonValue &root, const QString &path, QString *err)
{
    QJsonValue cur = root;
    QString walked;
    const QStringList segs = splitPath(path);
    for (int k = 0; k < segs.size(); ++k) {
        const QString &seg = segs.at(k);
        walked += (walked.isEmpty() ? QString() : QStringLiteral(".")) + seg;
        if (cur.isObject()) {
            const QJsonObject o = cur.toObject();
            if (!o.contains(seg)) {
                if (err)
                    *err = QStringLiteral("no such field: %1").arg(walked);
                return std::nullopt;
            }
            cur = o.value(seg);
        } else if (cur.isArray()) {
            const QJsonArray a = cur.toArray();
            int used = 1;
            const int i = findElement(a, segs, k, &used);
            if (i < 0) {
                if (err)
                    *err = QStringLiteral("no such element: %1").arg(walked);
                return std::nullopt;
            }
            for (int j = 1; j < used; ++j)
                walked += QLatin1Char('.') + segs.at(k + j);
            k += used - 1;
            cur = a.at(i);
        } else {
            if (err)
                *err = QStringLiteral("%1 is not an object or array").arg(walked);
            return std::nullopt;
        }
    }
    return cur;
}

static bool setIn(QJsonValue &cur, const QStringList &segs, int k, const QJsonValue &value, bool remove,
                  QString *err)
{
    const QString &seg = segs.at(k);
    bool last = k == segs.size() - 1;
    if (cur.isUndefined() || cur.isNull())
        cur = QJsonObject();
    if (cur.isObject()) {
        QJsonObject o = cur.toObject();
        if (last) {
            if (remove)
                o.remove(seg);
            else
                o.insert(seg, value);
        } else {
            QJsonValue child = o.value(seg);
            if (!setIn(child, segs, k + 1, value, remove, err))
                return false;
            o.insert(seg, child);
        }
        cur = o;
        return true;
    }
    if (cur.isArray()) {
        QJsonArray a = cur.toArray();
        int used = 1;
        const int i = findElement(a, segs, k, &used);
        k += used - 1;
        last = k == segs.size() - 1;
        if (i < 0) {
            if (seg == QLatin1String("+") && last && !remove) {
                a.append(value);
                cur = a;
                return true;
            }
            if (err)
                *err = QStringLiteral("no such element: %1").arg(segs.mid(0, k + 1).join(QLatin1Char('.')));
            return false;
        }
        if (last) {
            if (remove)
                a.removeAt(i);
            else
                a.replace(i, value);
        } else {
            QJsonValue child = a.at(i);
            if (!setIn(child, segs, k + 1, value, remove, err))
                return false;
            a.replace(i, child);
        }
        cur = a;
        return true;
    }
    if (err)
        *err = QStringLiteral("%1 is not an object or array").arg(segs.mid(0, k).join(QLatin1Char('.')));
    return false;
}

bool jsonSet(QJsonObject &root, const QString &path, const QJsonValue &value, QString *err, bool remove)
{
    const QStringList segs = splitPath(path);
    if (segs.isEmpty()) {
        if (err)
            *err = QStringLiteral("empty path");
        return false;
    }
    QJsonValue v = root;
    if (!setIn(v, segs, 0, value, remove, err))
        return false;
    root = v.toObject();
    return true;
}

QJsonValue parseCliValue(const QString &text)
{
    QJsonParseError pe;
    const QByteArray wrapped = "[" + text.toUtf8() + "]";
    const QJsonDocument doc = QJsonDocument::fromJson(wrapped, &pe);
    if (pe.error == QJsonParseError::NoError && doc.isArray() && doc.array().size() == 1)
        return doc.array().at(0);
    return QJsonValue(text);
}

QJsonValue mergePatch(const QJsonValue &target, const QJsonValue &patch)
{
    if (!patch.isObject())
        return patch;
    QJsonObject t = target.isObject() ? target.toObject() : QJsonObject();
    const QJsonObject p = patch.toObject();
    for (auto it = p.begin(); it != p.end(); ++it) {
        if (it.value().isNull())
            t.remove(it.key());
        else
            t.insert(it.key(), mergePatch(t.value(it.key()), it.value()));
    }
    return t;
}

static QString join(const QString &prefix, const QString &seg)
{
    return prefix.isEmpty() ? seg : prefix + QLatin1Char('.') + seg;
}

static QString arraySeg(const QJsonValue &elem, int i)
{
    if (elem.isObject()) {
        const QString id = elem.toObject().value(QLatin1String("id")).toString();
        if (!id.isEmpty())
            return id;
    }
    return QString::number(i);
}

QJsonArray jsonDiff(const QJsonValue &a, const QJsonValue &b, const QString &prefix)
{
    QJsonArray out;
    if (a == b)
        return out;
    if (a.isObject() && b.isObject()) {
        const QJsonObject oa = a.toObject(), ob = b.toObject();
        QStringList keys = oa.keys();
        for (const QString &k : ob.keys())
            if (!oa.contains(k))
                keys << k;
        for (const QString &k : keys) {
            const QString p = join(prefix, k);
            if (!ob.contains(k))
                out.append(QJsonObject{{QStringLiteral("path"), p}, {QStringLiteral("old"), oa.value(k)}});
            else if (!oa.contains(k))
                out.append(QJsonObject{{QStringLiteral("path"), p}, {QStringLiteral("new"), ob.value(k)}});
            else
                for (const QJsonValue &c : jsonDiff(oa.value(k), ob.value(k), p))
                    out.append(c);
        }
        return out;
    }
    if (a.isArray() && b.isArray()) {
        const QJsonArray aa = a.toArray(), ab = b.toArray();
        // Arrays of objects with ids are compared element-wise by id.
        auto idOf = [](const QJsonValue &v) { return v.isObject() ? v.toObject().value(QLatin1String("id")).toString() : QString(); };
        bool byId = !aa.isEmpty() || !ab.isEmpty();
        for (const QJsonValue &v : aa)
            byId = byId && !idOf(v).isEmpty();
        for (const QJsonValue &v : ab)
            byId = byId && !idOf(v).isEmpty();
        if (byId) {
            for (int i = 0; i < aa.size(); ++i) {
                const QString id = idOf(aa.at(i));
                int j = -1;
                for (int k = 0; k < ab.size(); ++k)
                    if (idOf(ab.at(k)) == id)
                        j = k;
                const QString p = join(prefix, id);
                if (j < 0)
                    out.append(QJsonObject{{QStringLiteral("path"), p}, {QStringLiteral("old"), aa.at(i)}});
                else
                    for (const QJsonValue &c : jsonDiff(aa.at(i), ab.at(j), p))
                        out.append(c);
            }
            for (int k = 0; k < ab.size(); ++k) {
                bool found = false;
                for (const QJsonValue &v : aa)
                    found = found || idOf(v) == idOf(ab.at(k));
                if (!found)
                    out.append(QJsonObject{{QStringLiteral("path"), join(prefix, idOf(ab.at(k)))}, {QStringLiteral("new"), ab.at(k)}});
            }
            return out;
        }
        if (aa.size() == ab.size()) {
            for (int i = 0; i < aa.size(); ++i)
                for (const QJsonValue &c : jsonDiff(aa.at(i), ab.at(i), join(prefix, arraySeg(aa.at(i), i))))
                    out.append(c);
            return out;
        }
    }
    QJsonObject c{{QStringLiteral("path"), prefix}};
    if (!a.isUndefined())
        c.insert(QStringLiteral("old"), a);
    if (!b.isUndefined())
        c.insert(QStringLiteral("new"), b);
    out.append(c);
    return out;
}

} // namespace tb
