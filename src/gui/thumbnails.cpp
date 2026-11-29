// SPDX-License-Identifier: EUPL-1.2
#include "thumbnails.h"

#include <QApplication>
#include <QDir>
#include <QFileInfo>
#include <QIcon>
#include <QImageReader>
#include <QLocale>
#include <QPainter>
#include <QPointer>
#include <QThread>
#include <QThreadPool>

#include <algorithm>

namespace tb {

namespace {

QThreadPool *pool()
{
    static QThreadPool *p = [] {
        auto *tp = new QThreadPool(qApp);
        tp->setMaxThreadCount(std::clamp(QThread::idealThreadCount() / 2, 1, 4));
        return tp;
    }();
    return p;
}

// Keys of images that could not be decoded (until the file changes).
QSet<QString> &failedKeys()
{
    static QSet<QString> s;
    return s;
}

QCache<QString, QPixmap> &sharedCache()
{
    static QCache<QString, QPixmap> c(64 * 1024);  // KiB
    return c;
}

// Runs on a pool thread.
QImage loadScaled(const QString &path, QSize box, QSize *original)
{
    QImageReader r(path);
    r.setAutoTransform(true);
    const QSize sz = r.size();
    if (box.isValid() && sz.isValid()) {
        const QSize t = sz.scaled(box, Qt::KeepAspectRatio);
        if (t.width() < sz.width())
            r.setScaledSize(t);
    }
    QImage img = r.read();
    if (img.isNull())
        return img;
    *original = sz.isValid() ? sz : img.size();
    if (r.transformation() & QImageIOHandler::TransformationRotate90)
        original->transpose();
    if (box.isValid() && (img.width() > box.width() || img.height() > box.height()))
        img = img.scaled(box, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    return img;
}

} // namespace

// ---- ThumbnailLoader ---------------------------------------------------------

ThumbnailLoader::ThumbnailLoader(QSize box, qreal dpr, bool shared, QObject *parent)
    : QObject(parent), m_box(box), m_dpr(dpr > 0 ? dpr : 1.0), m_shared(shared),
      m_maxRunning(shared ? std::max(1, pool()->maxThreadCount()) : 2), m_alive(std::make_shared<bool>(true))
{
    if (!shared)
        m_ownCache = std::make_unique<QCache<QString, QPixmap>>(96 * 1024);
}

ThumbnailLoader::~ThumbnailLoader() { *m_alive = false; }

QCache<QString, QPixmap> &ThumbnailLoader::cache() { return m_shared ? sharedCache() : *m_ownCache; }

QString ThumbnailLoader::keyOf(const ImageFile &f) const
{
    return QStringLiteral("%1|%2|%3|%4x%5@%6")
        .arg(f.path)
        .arg(f.mtime.toMSecsSinceEpoch())
        .arg(f.size)
        .arg(m_box.width())
        .arg(m_box.height())
        .arg(m_dpr);
}

QPixmap ThumbnailLoader::get(const ImageFile &f)
{
    const QString key = keyOf(f);
    if (QPixmap *p = cache().object(key))
        return *p;
    if (m_running.contains(key))
        return {};
    if (m_queued.contains(key)) {
        // Asked again: move it to the front.
        for (qsizetype i = 0; i < m_queue.size(); ++i)
            if (m_queue.at(i).key == key) {
                m_queue.move(i, 0);
                break;
            }
        return {};
    }
    if (failedKeys().contains(key))
        return {};
    m_queue.prepend({key, f.path});
    m_queued.insert(key);
    // Items scrolled far past are dropped; the view asks again if they return.
    while (m_queue.size() > 256)
        m_queued.remove(m_queue.takeLast().key);
    pump();
    return {};
}

bool ThumbnailLoader::failed(const ImageFile &f) const
{
    return failedKeys().contains(keyOf(f));
}

void ThumbnailLoader::pump()
{
    while (m_running.size() < m_maxRunning && !m_queue.isEmpty()) {
        const Job job = m_queue.takeFirst();
        m_queued.remove(job.key);
        m_running.insert(job.key);
        const QSize px = m_box.isValid() ? m_box * m_dpr : QSize();
        std::weak_ptr<bool> alive = m_alive;
        QPointer<ThumbnailLoader> self(this);
        pool()->start([job, px, alive, self] {
            if (alive.expired())
                return;
            QSize original;
            const QImage img = loadScaled(job.path, px, &original);
            QMetaObject::invokeMethod(
                qApp, [job, img, original, self] {
                    if (self)
                        self->done(job.key, job.path, img, original);
                },
                Qt::QueuedConnection);
        });
    }
}

void ThumbnailLoader::done(const QString &key, const QString &path, const QImage &img, QSize original)
{
    m_running.remove(key);
    if (img.isNull()) {
        failedKeys().insert(key);
    } else {
        auto *pm = new QPixmap(QPixmap::fromImage(img));
        pm->setDevicePixelRatio(m_dpr);
        cache().insert(key, pm, std::max<qsizetype>(1, qsizetype(img.sizeInBytes() / 1024)));
        m_original.insert(path, original);
    }
    Q_EMIT loaded(path);
    pump();
}

// ---- ImageListModel ----------------------------------------------------------

ImageListModel::ImageListModel(ThumbnailLoader *loader, bool showNames, QObject *parent)
    : QAbstractListModel(parent), m_loader(loader), m_showNames(showNames)
{
    connect(loader, &ThumbnailLoader::loaded, this, [this](const QString &path) {
        const int row = m_rows.value(path, -1);
        if (row >= 0)
            Q_EMIT dataChanged(index(row), index(row), {Qt::DecorationRole, Qt::ToolTipRole, FailedRole});
    });
}

void ImageListModel::setFiles(const QList<ImageFile> &files)
{
    if (files == m_files)
        return;
    beginResetModel();
    m_files = files;
    m_rows.clear();
    for (int i = 0; i < m_files.size(); ++i)
        m_rows.insert(m_files.at(i).path, i);
    endResetModel();
}

int ImageListModel::rowOf(const QString &path) const { return m_rows.value(path, -1); }

int ImageListModel::rowCount(const QModelIndex &parent) const { return parent.isValid() ? 0 : int(m_files.size()); }

QVariant ImageListModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() >= m_files.size())
        return {};
    const ImageFile &f = m_files.at(index.row());
    switch (role) {
    case Qt::DisplayRole:
        return m_showNames ? QFileInfo(f.path).fileName() : QVariant();
    case Qt::DecorationRole: {
        const QPixmap pm = m_loader->get(f);
        return pm.isNull() ? QVariant() : QVariant(pm);
    }
    case FailedRole:
        return m_loader->failed(f);
    case Qt::ToolTipRole: {
        QString t = QFileInfo(f.path).fileName();
        const QSize o = m_loader->originalSize(f.path);
        if (o.isValid())
            t += QStringLiteral("\n%1 × %2").arg(o.width()).arg(o.height());
        t += QStringLiteral("\n%1 · %2").arg(QLocale().formattedDataSize(f.size),
                                            QLocale().toString(f.mtime, QLocale::ShortFormat));
        return t;
    }
    case PathRole:
        return f.path;
    }
    return {};
}

// ---- ThumbnailDelegate -------------------------------------------------------

namespace {
constexpr int kPad = 4;
}

ThumbnailDelegate::ThumbnailDelegate(QSize box, bool showNames, QObject *parent)
    : QStyledItemDelegate(parent), m_box(box), m_names(showNames)
{
}

QSize ThumbnailDelegate::sizeHint(const QStyleOptionViewItem &option, const QModelIndex &) const
{
    return QSize(m_box.width() + 2 * kPad,
                 m_box.height() + 2 * kPad + (m_names ? option.fontMetrics.height() + kPad : 0));
}

void ThumbnailDelegate::paint(QPainter *p, const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    QStyleOptionViewItem opt = option;
    initStyleOption(&opt, index);
    opt.text.clear();
    opt.icon = QIcon();
    opt.features &= ~QStyleOptionViewItem::HasDecoration;
    const QWidget *w = option.widget;
    QStyle *style = w ? w->style() : QApplication::style();
    style->drawPrimitive(QStyle::PE_PanelItemViewItem, &opt, p, w);  // hover/selection background

    const QRect cell = option.rect;
    const QRect box(cell.left() + (cell.width() - m_box.width()) / 2, cell.top() + kPad, m_box.width(), m_box.height());
    const QPixmap pm = index.data(Qt::DecorationRole).value<QPixmap>();
    p->save();
    if (!pm.isNull()) {
        const QSize s = pm.deviceIndependentSize().toSize().scaled(m_box, Qt::KeepAspectRatio).boundedTo(pm.deviceIndependentSize().toSize());
        const QRect r(box.left() + (box.width() - s.width()) / 2, box.top() + (box.height() - s.height()) / 2, s.width(), s.height());
        p->setRenderHint(QPainter::SmoothPixmapTransform);
        p->drawPixmap(r, pm);
    } else {
        QColor c = option.palette.color(QPalette::Text);
        c.setAlphaF(0.12);
        p->fillRect(box.adjusted(8, 8, -8, -8), c);
        if (index.data(ImageListModel::FailedRole).toBool()) {
            c.setAlphaF(0.6);
            p->setPen(c);
            p->drawText(box, Qt::AlignCenter, tr("cannot read"));
        }
    }
    if (m_names) {
        const QString name = index.data(Qt::DisplayRole).toString();
        const QRect textRect(cell.left() + kPad, box.bottom() + 1 + kPad, cell.width() - 2 * kPad, option.fontMetrics.height());
        const bool sel = option.state & QStyle::State_Selected;
        p->setPen(option.palette.color(sel ? QPalette::HighlightedText : QPalette::Text));
        p->drawText(textRect, Qt::AlignHCenter | Qt::AlignTop, option.fontMetrics.elidedText(name, Qt::ElideMiddle, textRect.width()));
    }
    p->restore();
}

} // namespace tb
