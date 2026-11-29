// SPDX-License-Identifier: EUPL-1.2
#include "gamefilter.h"

#include "gamelist.h"
#include "shared/images.h"

namespace tb {

GameFilter::GameFilter(QObject *parent) : QSortFilterProxyModel(parent)
{
    setDynamicSortFilter(true);
    connect(this, &QAbstractItemModel::rowsInserted, this, &GameFilter::countChanged);
    connect(this, &QAbstractItemModel::rowsRemoved, this, &GameFilter::countChanged);
    connect(this, &QAbstractItemModel::modelReset, this, &GameFilter::countChanged);
    connect(this, &QAbstractItemModel::layoutChanged, this, &GameFilter::countChanged);
}

void GameFilter::setSourceModel(QAbstractItemModel *model)
{
    if (sourceModel())
        disconnect(sourceModel(), nullptr, this, nullptr);
    QSortFilterProxyModel::setSourceModel(model);
    // Favourites and play time decide sections and order: look again when
    // they change (the proxy alone would only for its own roles).
    if (model)
        connect(model, &QAbstractItemModel::dataChanged, this,
                [this](const QModelIndex &, const QModelIndex &, const QList<int> &roles) {
                    for (int r : {int(GameList::FavoriteRole), int(GameList::LastPlayedIsoRole),
                                  int(GameList::PlaySecondsRole), int(GameList::RunningRole)})
                        if (roles.isEmpty() || roles.contains(r)) {
                            refilter();
                            return;
                        }
                });
    sort(0);
}

void GameFilter::refilter()
{
    invalidate();
    Q_EMIT countChanged();
}

void GameFilter::setSection(const QString &s)
{
    if (s == m_section)
        return;
    m_section = s;
    refilter();
    Q_EMIT sectionChanged();
}

void GameFilter::setSearch(const QString &s)
{
    if (s == m_search)
        return;
    m_search = s;
    m_words = s.simplified().split(QLatin1Char(' '), Qt::SkipEmptyParts);
    refilter();
    Q_EMIT searchChanged();
}

void GameFilter::setSortBy(const QString &s)
{
    if (s == m_sortBy)
        return;
    m_sortBy = s;
    refilter();
    Q_EMIT sortByChanged();
}

void GameFilter::setHideUnplayable(bool on)
{
    if (on == m_hideUnplayable)
        return;
    m_hideUnplayable = on;
    refilter();
    Q_EMIT hideUnplayableChanged();
}

int GameFilter::indexOf(const QString &folder) const
{
    for (int i = 0; i < rowCount(); ++i)
        if (data(index(i, 0), GameList::FolderRole).toString() == folder)
            return i;
    return -1;
}

QString GameFilter::folderAt(int row) const
{
    return row < 0 || row >= rowCount() ? QString() : data(index(row, 0), GameList::FolderRole).toString();
}

bool GameFilter::filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const
{
    const QModelIndex ix = sourceModel()->index(sourceRow, 0, sourceParent);
    auto role = [&ix](int r) { return ix.data(r); };
    if (m_hideUnplayable && !role(GameList::PlayableRole).toBool() && !role(GameList::RunningRole).toBool())
        return false;
    if (m_section == QLatin1String("recent"))
        return !role(GameList::LastPlayedIsoRole).toString().isEmpty();
    if (m_section == QLatin1String("favorites"))
        return role(GameList::FavoriteRole).toBool();
    if (m_section.startsWith(QLatin1String("platform:"))) {
        const QString want = m_section.mid(9);
        const QStringList ps = role(GameList::PlatformsRole).toStringList();
        return std::any_of(ps.cbegin(), ps.cend(), [&want](const QString &p) { return p.compare(want, Qt::CaseInsensitive) == 0; });
    }
    if (m_section == QLatin1String("search")) {
        const QString hay = role(GameList::TitleRole).toString() + QLatin1Char(' ') + role(GameList::SubtitleRole).toString();
        return std::all_of(m_words.cbegin(), m_words.cend(), [&hay](const QString &w) { return hay.contains(w, Qt::CaseInsensitive); });
    }
    return true;
}

bool GameFilter::lessThan(const QModelIndex &left, const QModelIndex &right) const
{
    const auto byTitle = [&] {
        return naturalCompare(left.data(GameList::TitleRole).toString(), right.data(GameList::TitleRole).toString()) < 0;
    };
    const QString by = m_section == QLatin1String("recent") ? QStringLiteral("recent") : m_sortBy;
    if (by == QLatin1String("recent")) {
        // ISO 8601 in UTC sorts as text; never played last.
        const QString a = left.data(GameList::LastPlayedIsoRole).toString();
        const QString b = right.data(GameList::LastPlayedIsoRole).toString();
        if (a != b)
            return b.isEmpty() || (!a.isEmpty() && a > b);
    } else if (by == QLatin1String("year")) {
        const int a = left.data(GameList::YearRole).toInt(), b = right.data(GameList::YearRole).toInt();
        if (a != b)
            return b == 0 || (a != 0 && a < b);
    } else if (by == QLatin1String("playtime")) {
        const qint64 a = left.data(GameList::PlaySecondsRole).toLongLong(), b = right.data(GameList::PlaySecondsRole).toLongLong();
        if (a != b)
            return a > b;
    }
    return byTitle();
}

} // namespace tb
