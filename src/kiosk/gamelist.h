// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "core/game.h"
#include "core/supervisor.h"

#include <QAbstractListModel>
#include <QSet>
#include <QVariantList>

namespace tb {

// The kiosk's games: those of the library that can be played (folder and
// trebucket.json readable, at least one version), sorted by title. Rows
// carry what a tile and the details page show, as QML roles; GameFilter
// (gamefilter.h) picks and orders them for the grid.
class GameList : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    // The platforms the games are for, [{name, count}] by name: `platform`
    // split at "/", "," and "&" ("Windows / Linux" counts for both), names
    // compared without case.
    Q_PROPERTY(QVariantList platforms READ platforms NOTIFY platformsChanged)
public:
    enum Role {
        FolderRole = Qt::UserRole + 1,
        IdRole,
        TitleRole,
        SubtitleRole,  // year · developer · platform · genre
        CoverRole,     // file URL of the first cover image, or empty
        PlayTimeRole,  // "12h 05m", empty if never played
        LastPlayedRole,
        VersionsRole,  // [{id, label, problem, isDefault, offline}]; offline: cut off the network (core/gamenetwork.h)
        DefaultVersionRole,  // index into versions
        RunningRole,   // a session of this game is preparing, running or saving
        RunningVersionRole,
        StateRole,     // preparing / running / saving / starting, or empty
        PlatformsRole, // ["Windows", "Linux"]
        FavoriteRole,
        YearRole,      // 0 when unknown
        LastPlayedIsoRole,  // ISO 8601, for sorting
        PlaySecondsRole,
        PlayableRole,  // some version can run here (no runner problem)
    };

    explicit GameList(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;
    int count() const { return int(m_rows.size()); }

    // Reads the library again. `skipped` gets the games left out, as
    // "folder: why".
    bool reload(QStringList *skipped, QString *err);
    // Session states from the registry plus games being started.
    void setSessions(const QList<SessionInfo> &sessions, const QSet<QString> &starting);
    // Play time and last played of one game, after a session.
    void reloadStats(const QString &folder);

    Q_INVOKABLE int indexOf(const QString &folder) const;
    Q_INVOKABLE QString titleOf(const QString &folder) const;
    // A game's row as {role name: value}, empty for none (the details page
    // follows a game by folder, whatever the grid shows).
    Q_INVOKABLE QVariantMap get(const QString &folder) const;
    // The game in a row, or null.
    const Game *game(const QString &folder) const;
    QVariantList platforms() const { return m_platforms; }
    // Marks the games with these ids as favourites.
    void setFavorites(const QStringList &ids);
    // The versions' "offline" again, after the network settings changed.
    void refreshNetwork();
    // The platform names of a `platform` field.
    static QStringList splitPlatforms(const QString &field);

Q_SIGNALS:
    void countChanged();
    void platformsChanged();

private:
    struct Row {
        Game game;
        QString subtitle;
        QString cover;
        QVariantList versions;
        int defaultVersion = 0;
        QString state;
        QString runningVersion;
        QStringList platforms;
        int year = 0;
        bool playable = false;
        bool favorite = false;
    };
    QList<Row> m_rows;
    QVariantList m_platforms;
    QStringList m_favorites;
};

} // namespace tb
