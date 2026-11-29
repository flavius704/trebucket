// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "thumbnails.h"

#include <QDialog>
#include <QPixmap>

class QFileSystemWatcher;
class QLabel;
class QListView;
class QPushButton;
class QStackedWidget;
class QTimer;
class QToolButton;

namespace tb {

// Shows one image scaled to fit; small images are enlarged by whole factors
// with sharp pixels (DOS-era screenshots stay crisp).
class ImageView : public QWidget {
    Q_OBJECT
public:
    explicit ImageView(QWidget *parent = nullptr);
    void setPixmap(const QPixmap &pm, QSize original);
    void setMessage(const QString &text);

Q_SIGNALS:
    void previous();
    void next();
    void back();

protected:
    void paintEvent(QPaintEvent *e) override;
    void wheelEvent(QWheelEvent *e) override;
    void mouseDoubleClickEvent(QMouseEvent *e) override;
    void mouseReleaseEvent(QMouseEvent *e) override;

private:
    QPixmap m_pm;
    QSize m_original;
    QString m_message;
};

// Browser for <game folder>/Screenshots/: a thumbnail grid, and a viewer
// with previous/next. Follows the folder while it is open.
class ScreenshotGallery : public QDialog {
    Q_OBJECT
public:
    ScreenshotGallery(const QString &title, const QString &screenshotsDir, QWidget *parent = nullptr);
    // Opens `path` in the viewer, or shows the grid if it is empty or gone.
    void showImage(const QString &path);
    void showGrid();
    QString dir() const { return m_dir; }
    QString currentPath() const { return m_currentPath; }
    bool inViewer() const;
    int count() const { return m_model->rowCount(); }
    QString caption() const;

protected:
    void keyPressEvent(QKeyEvent *e) override;
    void done(int r) override;

private:
    void rescan();
    void rewatch();
    void step(int delta);
    void updateViewer();
    void updateCount();
    void openCurrentExternally();
    void openFolder();
    void copyImage();
    void showMenu(const QPoint &globalPos, const QString &path);
    void toggleFullScreen();

    QString m_dir;
    QString m_gameFolder;
    ThumbnailLoader *m_thumbs = nullptr;
    ThumbnailLoader *m_full = nullptr;
    ImageListModel *m_model = nullptr;

    QStackedWidget *m_stack = nullptr;
    QListView *m_grid = nullptr;
    QLabel *m_empty = nullptr;
    QLabel *m_count = nullptr;
    ImageView *m_view = nullptr;
    QLabel *m_caption = nullptr;
    QToolButton *m_prev = nullptr;
    QToolButton *m_next = nullptr;
    int m_current = -1;
    QString m_currentPath;

    QFileSystemWatcher *m_watcher = nullptr;
    QTimer *m_rescan = nullptr;
};

} // namespace tb
