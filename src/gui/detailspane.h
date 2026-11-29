// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "core/game.h"

#include <QScrollArea>
#include <QSet>

class QLabel;
class QTextBrowser;
class QVBoxLayout;
class QWidget;

namespace tb {

class ThumbnailLoader;

// Right-hand pane: cover (click to step through Cover/), metadata, play
// stats, versions with Play buttons, links, notes and screenshots.
class DetailsPane : public QScrollArea {
    Q_OBJECT
public:
    explicit DetailsPane(QWidget *parent = nullptr);
    void setGame(const Game *g, bool busy);
    void clear();
    QString folder() const { return m_game.folder; }

Q_SIGNALS:
    void playRequested(const QString &folder, const QString &version);
    void editRequested(const QString &folder);
    // Open the gallery at `path` (empty: the grid).
    void screenshotsRequested(const QString &folder, const QString &path);

protected:
    bool eventFilter(QObject *o, QEvent *e) override;
    void resizeEvent(QResizeEvent *e) override;

private:
    void showCover();
    void replaceContent(QWidget *w);
    // A link's href: a URL, or tb-link:<index> for a relative path (in the
    // folder, else extracted from a version's archive to the cache).
    void openLink(const QString &href);
    Game m_game;
    bool m_hasGame = false;
    QStringList m_covers;
    int m_cover = 0;
    QWidget *m_content = nullptr;
    QVBoxLayout *m_layout = nullptr;
    QLabel *m_coverLabel = nullptr;
    QLabel *m_coverIndex = nullptr;
    ThumbnailLoader *m_thumbs = nullptr;
};

} // namespace tb
