// SPDX-License-Identifier: EUPL-1.2
#include "gamelist.h"

#include "core/gamenetwork.h"
#include "core/launchspec.h"
#include "core/library.h"
#include "core/util.h"
#include "shared/images.h"

#include <QDateTime>
#include <QHash>
#include <QLocale>
#include <QRegularExpression>
#include <QUrl>
#include <QVariantMap>

#include <algorithm>

namespace tb {

namespace {

QString subtitleOf(const Game &g)
{
    QStringList parts;
    const QJsonValue year = g.doc.value(QLatin1String("year"));
    if (year.isDouble())
        parts << QString::number(year.toInt());
    for (const char *k : {"developer", "platform", "genre"})
        if (const QString s = g.str(k).trimmed(); !s.isEmpty())
            parts << s;
    return parts.join(QStringLiteral(" · "));
}

QString lastPlayedText(const Stats &s)
{
    const QDateTime t = QDateTime::fromString(s.lastPlayed(), Qt::ISODate);
    return t.isValid() ? QLocale().toString(t.toLocalTime().date(), QLocale::ShortFormat) : QString();
}

} // namespace

GameList::GameList(QObject *parent) : QAbstractListModel(parent) {}

int GameList::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : int(m_rows.size());
}

QHash<int, QByteArray> GameList::roleNames() const
{
    return {{FolderRole, "folder"},
            {IdRole, "gameId"},
            {TitleRole, "title"},
            {SubtitleRole, "subtitle"},
            {CoverRole, "cover"},
            {PlayTimeRole, "playTime"},
            {LastPlayedRole, "lastPlayed"},
            {VersionsRole, "versions"},
            {DefaultVersionRole, "defaultVersion"},
            {RunningRole, "running"},
            {RunningVersionRole, "runningVersion"},
            {StateRole, "sessionState"},  // "state" is taken by Item.state
            {PlatformsRole, "platforms"},
            {FavoriteRole, "favorite"},
            {YearRole, "year"},
            {LastPlayedIsoRole, "lastPlayedIso"},
            {PlaySecondsRole, "playSeconds"},
            {PlayableRole, "playable"}};
}

QVariant GameList::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() >= m_rows.size())
        return {};
    const Row &r = m_rows.at(index.row());
    switch (role) {
    case Qt::DisplayRole:
    case TitleRole: return r.game.title();
    case FolderRole: return r.game.folder;
    case IdRole: return r.game.id();
    case SubtitleRole: return r.subtitle;
    case CoverRole: return r.cover;
    case PlayTimeRole: return formatDuration(r.game.stats.totalSeconds());
    case LastPlayedRole: return lastPlayedText(r.game.stats);
    case VersionsRole: return r.versions;
    case DefaultVersionRole: return r.defaultVersion;
    case RunningRole: return !r.state.isEmpty();
    case RunningVersionRole: return r.runningVersion;
    case StateRole: return r.state;
    case PlatformsRole: return r.platforms;
    case FavoriteRole: return r.favorite;
    case YearRole: return r.year;
    case LastPlayedIsoRole: return r.game.stats.lastPlayed();
    case PlaySecondsRole: return r.game.stats.totalSeconds();
    case PlayableRole: return r.playable;
    }
    return {};
}

bool GameList::reload(QStringList *skipped, QString *err)
{
    Library lib;
    if (!lib.load(err))
        return false;
    QList<Row> rows;
    for (Game &g : lib.loadGames()) {
        QString why;
        const QList<Version> vs = g.versions();
        if (g.missing)
            why = QStringLiteral("folder or trebucket.json missing");
        else if (!g.loadError.isEmpty())
            why = g.loadError;
        else if (vs.isEmpty())
            why = QStringLiteral("no versions");
        if (!why.isEmpty()) {
            if (skipped)
                *skipped << QStringLiteral("%1: %2").arg(g.folder, why);
            continue;
        }
        Row r;
        r.subtitle = subtitleOf(g);
        r.platforms = splitPlatforms(g.str("platform"));
        if (const QJsonValue year = g.doc.value(QLatin1String("year")); year.isDouble())
            r.year = year.toInt();
        r.favorite = m_favorites.contains(g.id());
        if (const QList<ImageFile> covers = imageFilesIn(g.coverDir()); !covers.isEmpty())
            r.cover = QUrl::fromLocalFile(covers.first().path).toString();
        const QString def = g.defaultVersionId();
        for (const Version &v : vs) {
            const QString problem = runnerProblem(v);
            if (problem.isEmpty())
                r.playable = true;
            if (v.id == def)
                r.defaultVersion = int(r.versions.size());
            r.versions << QVariantMap{{QStringLiteral("id"), v.id},
                                      {QStringLiteral("label"), v.displayName()},
                                      {QStringLiteral("problem"), problem},
                                      {QStringLiteral("isDefault"), v.id == def},
                                      {QStringLiteral("offline"), gameNetwork(g.doc, v.id).blocked}};
        }
        r.game = std::move(g);
        rows << std::move(r);
    }
    std::stable_sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) {
        return naturalCompare(a.game.title(), b.game.title()) < 0;
    });
    // Platforms by name without case, spelt as first seen.
    QList<QPair<QString, int>> platforms;
    for (const Row &r : rows)
        for (const QString &p : r.platforms) {
            auto it = std::find_if(platforms.begin(), platforms.end(),
                                   [&p](const auto &e) { return e.first.compare(p, Qt::CaseInsensitive) == 0; });
            if (it == platforms.end())
                platforms.append({p, 1});
            else
                ++it->second;
        }
    std::sort(platforms.begin(), platforms.end(), [](const auto &a, const auto &b) { return naturalCompare(a.first, b.first) < 0; });
    QVariantList plist;
    for (const auto &p : platforms)
        plist << QVariantMap{{QStringLiteral("name"), p.first}, {QStringLiteral("count"), p.second}};

    const bool countDiffers = rows.size() != m_rows.size();
    beginResetModel();
    m_rows = std::move(rows);
    endResetModel();
    if (countDiffers)
        Q_EMIT countChanged();
    if (plist != m_platforms) {
        m_platforms = plist;
        Q_EMIT platformsChanged();
    }
    return true;
}

void GameList::setSessions(const QList<SessionInfo> &sessions, const QSet<QString> &starting)
{
    QHash<QString, SessionInfo> by;
    for (const SessionInfo &s : sessions)
        by.insert(s.gameFolder, s);
    for (int i = 0; i < m_rows.size(); ++i) {
        Row &r = m_rows[i];
        QString state, version;
        if (const auto it = by.constFind(r.game.folder); it != by.constEnd()) {
            state = it->state.isEmpty() ? QStringLiteral("running") : it->state;
            version = it->version;
        } else if (starting.contains(r.game.folder)) {
            state = QStringLiteral("starting");
        }
        if (state == r.state && version == r.runningVersion)
            continue;
        r.state = state;
        r.runningVersion = version;
        const QModelIndex ix = index(i);
        Q_EMIT dataChanged(ix, ix, {RunningRole, RunningVersionRole, StateRole});
    }
}

void GameList::reloadStats(const QString &folder)
{
    const int i = indexOf(folder);
    if (i < 0)
        return;
    m_rows[i].game.stats = Stats::load(folder);
    const QModelIndex ix = index(i);
    Q_EMIT dataChanged(ix, ix, {PlayTimeRole, LastPlayedRole, LastPlayedIsoRole, PlaySecondsRole});
}

void GameList::setFavorites(const QStringList &ids)
{
    m_favorites = ids;
    const QSet<QString> set(ids.cbegin(), ids.cend());
    for (int i = 0; i < m_rows.size(); ++i) {
        Row &r = m_rows[i];
        const bool fav = set.contains(r.game.id());
        if (fav == r.favorite)
            continue;
        r.favorite = fav;
        const QModelIndex ix = index(i);
        Q_EMIT dataChanged(ix, ix, {FavoriteRole});
    }
}

void GameList::refreshNetwork()
{
    for (int i = 0; i < m_rows.size(); ++i) {
        Row &r = m_rows[i];
        bool changed = false;
        for (QVariant &x : r.versions) {
            QVariantMap v = x.toMap();
            const bool offline = gameNetwork(r.game.doc, v.value(QStringLiteral("id")).toString()).blocked;
            if (v.value(QStringLiteral("offline")).toBool() == offline)
                continue;
            v.insert(QStringLiteral("offline"), offline);
            x = v;
            changed = true;
        }
        if (changed) {
            const QModelIndex ix = index(i);
            Q_EMIT dataChanged(ix, ix, {VersionsRole});
        }
    }
}

const Game *GameList::game(const QString &folder) const
{
    const int i = indexOf(folder);
    return i < 0 ? nullptr : &m_rows.at(i).game;
}

QStringList GameList::splitPlatforms(const QString &field)
{
    QStringList out;
    static const QRegularExpression sep(QStringLiteral("\\s*[/,&;|]\\s*"));
    for (QString p : field.split(sep, Qt::SkipEmptyParts)) {
        p = p.trimmed();
        if (p.isEmpty())
            continue;
        if (std::none_of(out.cbegin(), out.cend(), [&p](const QString &o) { return o.compare(p, Qt::CaseInsensitive) == 0; }))
            out << p;
    }
    return out;
}

int GameList::indexOf(const QString &folder) const
{
    for (int i = 0; i < m_rows.size(); ++i)
        if (m_rows.at(i).game.folder == folder)
            return i;
    return -1;
}

QVariantMap GameList::get(const QString &folder) const
{
    const int i = indexOf(folder);
    if (i < 0)
        return {};
    QVariantMap m;
    const QHash<int, QByteArray> names = roleNames();
    for (auto it = names.cbegin(); it != names.cend(); ++it)
        m.insert(QString::fromLatin1(it.value()), data(index(i), it.key()));
    return m;
}

QString GameList::titleOf(const QString &folder) const
{
    const int i = indexOf(folder);
    return i < 0 ? QString() : m_rows.at(i).game.title();
}

} // namespace tb
