// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QSortFilterProxyModel>
#include <QStringList>

namespace tb {

// The games the grid shows: one section of the side menu, in the order the
// kiosk settings ask for.
//   all         every game
//   recent      the ones played, last played first (whatever the order)
//   favorites   the favourites
//   platform:X  the ones for platform X (GameList::PlatformsRole, no case)
//   search      the ones whose title or subtitle has every word of `search`
// With hideUnplayable, games none of whose versions can run here are left
// out, unless one is running.
class GameFilter : public QSortFilterProxyModel {
    Q_OBJECT
    Q_PROPERTY(QString section READ section WRITE setSection NOTIFY sectionChanged)
    Q_PROPERTY(QString search READ search WRITE setSearch NOTIFY searchChanged)
    Q_PROPERTY(QString sortBy READ sortBy WRITE setSortBy NOTIFY sortByChanged)
    Q_PROPERTY(bool hideUnplayable READ hideUnplayable WRITE setHideUnplayable NOTIFY hideUnplayableChanged)
    Q_PROPERTY(int count READ count NOTIFY countChanged)
public:
    explicit GameFilter(QObject *parent = nullptr);

    void setSourceModel(QAbstractItemModel *model) override;

    QString section() const { return m_section; }
    void setSection(const QString &s);
    QString search() const { return m_search; }
    void setSearch(const QString &s);
    QString sortBy() const { return m_sortBy; }
    void setSortBy(const QString &s);
    bool hideUnplayable() const { return m_hideUnplayable; }
    void setHideUnplayable(bool on);
    int count() const { return rowCount(); }

    // The row of a game folder here, -1 when it is not shown.
    Q_INVOKABLE int indexOf(const QString &folder) const;
    // The game folder of a row, or empty.
    Q_INVOKABLE QString folderAt(int row) const;

Q_SIGNALS:
    void sectionChanged();
    void searchChanged();
    void sortByChanged();
    void hideUnplayableChanged();
    void countChanged();

protected:
    bool filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const override;
    bool lessThan(const QModelIndex &left, const QModelIndex &right) const override;

private:
    void refilter();

    QString m_section = QStringLiteral("all");
    QString m_search;
    QStringList m_words;
    QString m_sortBy = QStringLiteral("title");
    bool m_hideUnplayable = false;
};

} // namespace tb
