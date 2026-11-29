// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <functional>

#include "core/game.h"

#include <QAbstractTableModel>
#include <QHash>
#include <QSet>
#include <QSortFilterProxyModel>
#include <QStringList>

namespace tb {

// One row per library folder. Columns: the fixed ones below, then one per
// custom field found in any game ("custom.<name>").
class GameModel : public QAbstractTableModel {
    Q_OBJECT
public:
    enum Column { Title, Year, Developer, Publisher, Genre, Platform, Status, Runner, Source, Versions, Played,
                  LastPlayed, Id, Folder, FixedCount };
    enum Roles { SortRole = Qt::UserRole + 1, FolderRole, KeyRole };

    explicit GameModel(QObject *parent = nullptr);

    void reload();                         // library.json and every game
    void reloadGame(const QString &folder);  // one trebucket.json/stats.json changed
    void setBusy(const QSet<QString> &folders);
    // Runners are machine settings: recheck every game after they change.
    void recheckRunners();
    // Why the default version cannot start here (a missing runner), or empty.
    QString runnerProblem(const QString &folder) const { return m_runnerProblem.value(folder); }

    const QList<Game> &games() const { return m_games; }
    const Game *gameAt(int row) const;
    int rowOf(const QString &folder) const;
    bool isBusy(const QString &folder) const { return m_busy.contains(folder); }
    QStringList customKeys() const { return m_custom; }
    QString columnKey(int column) const;   // "title", "custom.region", ...

    int rowCount(const QModelIndex &parent = {}) const override;
    int columnCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QVariant headerData(int section, Qt::Orientation o, int role) const override;

Q_SIGNALS:
    void customColumnsChanged();

private:
    void updateCustomKeys();
    void checkRunner(const Game &g);
    QList<Game> m_games;
    QHash<QString, QString> m_runnerProblem;
    QStringList m_custom;
    QSet<QString> m_busy;
};

class GameFilterProxy : public QSortFilterProxyModel {
    Q_OBJECT
public:
    enum Quick { All, Favourites, Running, NeverPlayed, Missing, Wine, Archive };
    explicit GameFilterProxy(QObject *parent = nullptr);
    void setText(const QString &text);
    void setQuick(Quick q);
    void refilter();  // busy/stat changes affect the quick filters

protected:
    bool filterAcceptsRow(int row, const QModelIndex &parent) const override;

private:
    void change(const std::function<void()> &fn);
    QStringList m_words;
    Quick m_quick = All;
};

} // namespace tb
