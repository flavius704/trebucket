// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QAbstractListModel>
#include <QStyledItemDelegate>
#include <QCache>
#include <QDateTime>
#include <QHash>
#include <QPixmap>
#include <QSet>
#include <QSize>
#include <QStringList>

#include <memory>

#include "shared/images.h"

namespace tb {

// Decodes images on a thread pool and hands them back on the GUI thread, so a
// folder of large screenshots never blocks the UI. Requests are served newest
// first: a view asks for the items it paints, so what is on screen loads
// before what was scrolled past.
class ThumbnailLoader : public QObject {
    Q_OBJECT
public:
    // `box` is in logical pixels; images are scaled down (never up) to fit it
    // at `dpr`. Loaders with sharedCache use one process-wide cache, the others
    // keep their own (for large viewer images that should go with the window).
    ThumbnailLoader(QSize box, qreal dpr, bool sharedCache, QObject *parent = nullptr);
    ~ThumbnailLoader() override;

    // The cached image, or a null pixmap while it loads (loaded() follows).
    QPixmap get(const ImageFile &f);
    // Queues `f` without returning anything (prefetch).
    void prefetch(const ImageFile &f) { get(f); }
    bool failed(const ImageFile &f) const;
    // Size of the original image, once it has been loaded.
    QSize originalSize(const QString &path) const { return m_original.value(path); }
    QSize box() const { return m_box; }

Q_SIGNALS:
    void loaded(const QString &path);

private:
    struct Job {
        QString key;
        QString path;
    };
    QString keyOf(const ImageFile &f) const;
    void pump();
    void done(const QString &key, const QString &path, const QImage &img, QSize original);
    QCache<QString, QPixmap> &cache();

    QSize m_box;
    qreal m_dpr;
    bool m_shared;
    std::unique_ptr<QCache<QString, QPixmap>> m_ownCache;
    QList<Job> m_queue;                 // newest first
    QSet<QString> m_queued, m_running;  // keys
    QHash<QString, QSize> m_original;   // path -> size
    int m_maxRunning;
    std::shared_ptr<bool> m_alive;
};

// A list of image files for a QListView; thumbnails come from a loader as
// the view asks for them.
class ImageListModel : public QAbstractListModel {
    Q_OBJECT
public:
    enum Roles { PathRole = Qt::UserRole + 1, FailedRole };
    ImageListModel(ThumbnailLoader *loader, bool showNames, QObject *parent = nullptr);
    void setFiles(const QList<ImageFile> &files);
    const QList<ImageFile> &files() const { return m_files; }
    int rowOf(const QString &path) const;
    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;

private:
    ThumbnailLoader *m_loader;
    bool m_showNames;
    QList<ImageFile> m_files;
    QHash<QString, int> m_rows;
};

// Draws each thumbnail centred in a fixed box (stable layout while images
// load), with an optional elided file name under it.
class ThumbnailDelegate : public QStyledItemDelegate {
    Q_OBJECT
public:
    ThumbnailDelegate(QSize box, bool showNames, QObject *parent = nullptr);
    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override;
    void paint(QPainter *p, const QStyleOptionViewItem &option, const QModelIndex &index) const override;

private:
    QSize m_box;
    bool m_names;
};

} // namespace tb
