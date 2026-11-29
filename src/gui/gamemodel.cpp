// SPDX-License-Identifier: EUPL-1.2
#include "gamemodel.h"

#include "core/launchspec.h"
#include "core/library.h"
#include "core/util.h"

#include <QApplication>
#include <QFileInfo>
#include <QFont>
#include <QIcon>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPalette>

namespace tb {

GameModel::GameModel(QObject *parent) : QAbstractTableModel(parent) {}

void GameModel::reload()
{
    Library lib;
    lib.load();
    beginResetModel();
    m_games = lib.loadGames();
    m_runnerProblem.clear();
    for (const Game &g : m_games)
        checkRunner(g);
    endResetModel();
    updateCustomKeys();
}

void GameModel::reloadGame(const QString &folder)
{
    const int r = rowOf(folder);
    if (r < 0)
        return;
    m_games[r] = Game::load(folder);
    checkRunner(m_games[r]);
    Q_EMIT dataChanged(index(r, 0), index(r, columnCount() - 1));
    updateCustomKeys();
}

void GameModel::setBusy(const QSet<QString> &folders)
{
    const QSet<QString> changed = (m_busy - folders) + (folders - m_busy);
    m_busy = folders;
    for (const QString &f : changed) {
        const int r = rowOf(f);
        if (r >= 0)
            Q_EMIT dataChanged(index(r, 0), index(r, columnCount() - 1));
    }
}

void GameModel::checkRunner(const Game &g)
{
    m_runnerProblem.remove(g.folder);
    if (g.missing || !g.loadError.isEmpty())
        return;
    const QString def = g.defaultVersionId();
    for (const Version &v : g.versions())
        if (v.id == def) {
            const QString p = tb::runnerProblem(v);
            if (!p.isEmpty())
                m_runnerProblem.insert(g.folder, p);
            return;
        }
}

void GameModel::recheckRunners()
{
    for (const Game &g : m_games)
        checkRunner(g);
    if (!m_games.isEmpty())
        Q_EMIT dataChanged(index(0, 0), index(rowCount() - 1, columnCount() - 1));
}

void GameModel::updateCustomKeys()
{
    QStringList keys;
    for (const Game &g : m_games)
        for (const QString &k : g.doc.value(QLatin1String("custom")).toObject().keys())
            if (!keys.contains(k))
                keys << k;
    keys.sort(Qt::CaseInsensitive);
    if (keys == m_custom)
        return;
    beginResetModel();
    m_custom = keys;
    endResetModel();
    Q_EMIT customColumnsChanged();
}

const Game *GameModel::gameAt(int row) const { return row >= 0 && row < m_games.size() ? &m_games.at(row) : nullptr; }

int GameModel::rowOf(const QString &folder) const
{
    for (int i = 0; i < m_games.size(); ++i)
        if (m_games.at(i).folder == folder)
            return i;
    return -1;
}

int GameModel::rowCount(const QModelIndex &parent) const { return parent.isValid() ? 0 : int(m_games.size()); }
int GameModel::columnCount(const QModelIndex &parent) const { return parent.isValid() ? 0 : FixedCount + int(m_custom.size()); }

QString GameModel::columnKey(int c) const
{
    static const char *keys[] = {"title", "year", "developer", "publisher", "genre", "platform", "status", "runner",
                                 "source", "versions", "played", "lastPlayed", "id", "folder"};
    if (c >= 0 && c < FixedCount)
        return QLatin1String(keys[c]);
    if (c >= FixedCount && c < columnCount())
        return QStringLiteral("custom.") + m_custom.at(c - FixedCount);
    return QString();
}

static QString customText(const QJsonValue &v)
{
    if (v.isString())
        return v.toString();
    if (v.isBool())
        return v.toBool() ? QStringLiteral("yes") : QStringLiteral("no");
    if (v.isDouble())
        return QString::number(v.toDouble(), 'g', 12);
    if (v.isNull() || v.isUndefined())
        return QString();
    return QString::fromUtf8(v.isArray() ? QJsonDocument(v.toArray()).toJson(QJsonDocument::Compact)
                                         : QJsonDocument(v.toObject()).toJson(QJsonDocument::Compact));
}

QVariant GameModel::data(const QModelIndex &index, int role) const
{
    const Game *g = gameAt(index.row());
    if (!g)
        return {};
    const int c = index.column();
    const bool broken = g->missing || !g->loadError.isEmpty();
    if (role == FolderRole)
        return g->folder;
    if (role == KeyRole)
        return columnKey(c);
    const QString runner = broken ? QString() : m_runnerProblem.value(g->folder);
    if (role == Qt::ForegroundRole && (broken || !runner.isEmpty()))
        return QApplication::palette().brush(QPalette::Disabled, QPalette::Text);
    if (role == Qt::FontRole && (m_busy.contains(g->folder) || g->offline)) {
        QFont f;
        f.setBold(m_busy.contains(g->folder));
        f.setItalic(g->offline);
        return f;
    }
    if (role == Qt::ToolTipRole) {
        if (g->missing)
            return QStringLiteral("Missing: %1 (not mounted, moved or no trebucket.json)").arg(g->folder);
        if (!g->loadError.isEmpty())
            return QStringLiteral("trebucket.json cannot be read: %1").arg(g->loadError);
        if (!runner.isEmpty())
            return QStringLiteral("Cannot start here: %1").arg(runner);
        if (g->offline)
            return QStringLiteral("Offline: %1 cannot be reached. Read from the local copy; "
                                  "its kept builds play here and save to the local copy.")
                .arg(g->folder);
        if (c == Folder)
            return g->folder;
        return {};
    }
    if (role == Qt::DecorationRole && c == Title) {
        if (m_busy.contains(g->folder))
            return QIcon::fromTheme(QStringLiteral("media-playback-start"));
        if (broken || !runner.isEmpty())
            return QIcon::fromTheme(QStringLiteral("dialog-warning"));
        if (g->offline)
            return QIcon::fromTheme(QStringLiteral("network-offline"));
        if (g->doc.value(QLatin1String("favourite")).toBool())
            return QIcon::fromTheme(QStringLiteral("starred"), QIcon::fromTheme(QStringLiteral("emblem-favorite")));
        return {};
    }
    if (role == Qt::TextAlignmentRole && (c == Year || c == Played))
        return int(Qt::AlignRight | Qt::AlignVCenter);
    if (role != Qt::DisplayRole && role != SortRole)
        return {};

    const bool sort = role == SortRole;
    if (broken) {
        if (c == Title)
            return sort ? QVariant(QFileInfo(g->folder).fileName().toLower())
                        : QVariant(QStringLiteral("%1 (%2)").arg(QFileInfo(g->folder).fileName(),
                                                                g->missing ? QStringLiteral("missing") : QStringLiteral("invalid")));
        if (c == Folder)
            return g->folder;
        return sort ? QVariant(QString()) : QVariant();
    }
    switch (c) {
    case Title: {
        const QString t = g->title();
        return sort ? QVariant(t.toLower()) : QVariant(t);
    }
    case Year: {
        const QJsonValue y = g->doc.value(QLatin1String("year"));
        if (!y.isDouble())
            return sort ? QVariant(0) : QVariant();
        return sort ? QVariant(y.toInt()) : QVariant(QString::number(y.toInt()));
    }
    case Developer: return sort ? QVariant(g->str("developer").toLower()) : QVariant(g->str("developer"));
    case Publisher: return sort ? QVariant(g->str("publisher").toLower()) : QVariant(g->str("publisher"));
    case Genre: return sort ? QVariant(g->str("genre").toLower()) : QVariant(g->str("genre"));
    case Platform: return sort ? QVariant(g->str("platform").toLower()) : QVariant(g->str("platform"));
    case Status: return sort ? QVariant(g->str("status").toLower()) : QVariant(g->str("status"));
    case Runner: return g->runnerSummary();
    case Source: return g->sourceSummary();
    case Versions: {
        QStringList ids;
        for (const Version &v : g->versions())
            ids << v.id;
        return sort ? QVariant(int(ids.size())) : QVariant(ids.join(QLatin1String(", ")));
    }
    case Played:
        return sort ? QVariant(g->stats.totalSeconds()) : QVariant(formatDuration(g->stats.totalSeconds()));
    case LastPlayed: {
        const QString lp = g->stats.lastPlayed();
        if (sort)
            return lp;
        const QDateTime dt = QDateTime::fromString(lp, Qt::ISODate);
        return dt.isValid() ? QVariant(QLocale().toString(dt.date(), QLocale::ShortFormat)) : QVariant();
    }
    case Id: return g->id();
    case Folder: return g->folder;
    default: {
        const QString k = m_custom.value(c - FixedCount);
        const QJsonValue v = g->doc.value(QLatin1String("custom")).toObject().value(k);
        if (sort && v.isDouble())
            return v.toDouble();
        return sort ? QVariant(customText(v).toLower()) : QVariant(customText(v));
    }
    }
}

QVariant GameModel::headerData(int section, Qt::Orientation o, int role) const
{
    if (o != Qt::Horizontal || role != Qt::DisplayRole)
        return {};
    static const char *names[] = {"Title", "Year", "Developer", "Publisher", "Genre", "Platform", "Status", "Runner",
                                  "Source", "Versions", "Played", "Last played", "Id", "Folder"};
    if (section >= 0 && section < FixedCount)
        return tr(names[section]);
    return m_custom.value(section - FixedCount);
}

// ---- filter ----------------------------------------------------------------------

GameFilterProxy::GameFilterProxy(QObject *parent) : QSortFilterProxyModel(parent)
{
    setSortRole(GameModel::SortRole);
    setSortCaseSensitivity(Qt::CaseInsensitive);
    setDynamicSortFilter(true);
}

void GameFilterProxy::change(const std::function<void()> &fn)
{
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    beginFilterChange();
    fn();
    endFilterChange(QSortFilterProxyModel::Direction::Rows);
#else
    fn();
    invalidateFilter();
#endif
}

void GameFilterProxy::setText(const QString &text)
{
    change([&] { m_words = text.split(QLatin1Char(' '), Qt::SkipEmptyParts); });
}

void GameFilterProxy::setQuick(Quick q)
{
    change([&] { m_quick = q; });
}

void GameFilterProxy::refilter()
{
    change([] {});
}

bool GameFilterProxy::filterAcceptsRow(int row, const QModelIndex &) const
{
    const auto *m = static_cast<const GameModel *>(sourceModel());
    const Game *g = m->gameAt(row);
    if (!g)
        return false;
    const bool broken = g->missing || !g->loadError.isEmpty();
    switch (m_quick) {
    case All: break;
    case Favourites: if (!g->doc.value(QLatin1String("favourite")).toBool()) return false; break;
    case Running: if (!m->isBusy(g->folder)) return false; break;
    case NeverPlayed: if (broken || g->stats.totalSeconds() > 0) return false; break;
    case Missing: if (!broken) return false; break;
    case Wine: if (!g->runnerSummary().contains(QLatin1String("wine"))) return false; break;
    case Archive: if (!g->sourceSummary().contains(QLatin1String("archive"))) return false; break;
    }
    if (m_words.isEmpty())
        return true;
    QString hay = g->folder;
    if (!broken) {
        for (const char *k : {"id", "title", "developer", "publisher", "genre", "platform", "status"})
            hay += QLatin1Char('\n') + g->str(k);
        const QJsonValue y = g->doc.value(QLatin1String("year"));
        if (y.isDouble())
            hay += QLatin1Char('\n') + QString::number(y.toInt());
        for (const QJsonValue &v : g->doc.value(QLatin1String("custom")).toObject())
            hay += QLatin1Char('\n') + customText(v);
        hay += QLatin1Char('\n') + g->runnerSummary();
    }
    for (const QString &w : m_words)
        if (!hay.contains(w, Qt::CaseInsensitive))
            return false;
    return true;
}

} // namespace tb
