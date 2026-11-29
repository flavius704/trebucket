// SPDX-License-Identifier: EUPL-1.2
#include "screenshotgallery.h"

#include "core/settings.h"

#include <QAction>
#include <QClipboard>
#include "openexternal.h"
#include <QDir>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QImageReader>
#include <QKeyEvent>
#include <QLabel>
#include <QListView>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QPainter>
#include <QPushButton>
#include <QScreen>
#include <QSettings>
#include <QStackedWidget>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <cmath>

namespace tb {

namespace {
// Theme icon, or a text label where the desktop has no icon theme.
void setIconOr(QToolButton *b, const char *icon, const QString &text)
{
    const QIcon i = QIcon::fromTheme(QLatin1String(icon));
    if (i.isNull())
        b->setText(text);
    else
        b->setIcon(i);
}
} // namespace

// ---- ImageView ------------------------------------------------------------------

ImageView::ImageView(QWidget *parent) : QWidget(parent)
{
    setFocusPolicy(Qt::StrongFocus);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    setMinimumSize(200, 150);
    setAutoFillBackground(true);
    QPalette p = palette();
    p.setColor(QPalette::Window, QColor(24, 24, 24));
    p.setColor(QPalette::WindowText, QColor(200, 200, 200));
    setPalette(p);
}

void ImageView::setPixmap(const QPixmap &pm, QSize original)
{
    m_pm = pm;
    m_original = original;
    m_message.clear();
    update();
}

void ImageView::setMessage(const QString &text)
{
    m_pm = QPixmap();
    m_message = text;
    update();
}

void ImageView::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    if (m_pm.isNull()) {
        p.setPen(palette().color(QPalette::WindowText));
        p.drawText(rect().adjusted(16, 16, -16, -16), Qt::AlignCenter | Qt::TextWordWrap, m_message);
        return;
    }
    // Logical size of the image as it would be at 1:1 on this screen.
    const qreal dpr = devicePixelRatioF();
    const QSizeF natural = QSizeF(m_original.isValid() ? m_original : m_pm.deviceIndependentSize().toSize()) / dpr;
    const QSizeF avail = size();
    if (natural.isEmpty())
        return;
    qreal f = std::min(avail.width() / natural.width(), avail.height() / natural.height());
    bool sharp = false;
    if (f >= 2.0) {  // whole-number enlargement, nearest neighbour
        f = std::floor(f);
        sharp = true;
    } else if (f > 1.0) {
        f = 1.0;
    }
    const QSizeF target = natural * f;
    const QRectF r(QPointF((avail.width() - target.width()) / 2, (avail.height() - target.height()) / 2), target);
    p.setRenderHint(QPainter::SmoothPixmapTransform, !sharp);
    p.drawPixmap(r, m_pm, QRectF(QPointF(0, 0), m_pm.size()));
}

void ImageView::wheelEvent(QWheelEvent *e)
{
    const int dy = e->angleDelta().y();
    if (dy > 0)
        Q_EMIT previous();
    else if (dy < 0)
        Q_EMIT next();
    e->accept();
}

void ImageView::mouseDoubleClickEvent(QMouseEvent *e)
{
    if (e->button() == Qt::LeftButton)
        Q_EMIT back();
}

void ImageView::mouseReleaseEvent(QMouseEvent *e)
{
    if (e->button() == Qt::BackButton)
        Q_EMIT previous();
    else if (e->button() == Qt::ForwardButton)
        Q_EMIT next();
    else
        QWidget::mouseReleaseEvent(e);
}

// ---- ScreenshotGallery --------------------------------------------------------

ScreenshotGallery::ScreenshotGallery(const QString &title, const QString &screenshotsDir, QWidget *parent)
    : QDialog(parent), m_dir(screenshotsDir), m_gameFolder(QFileInfo(screenshotsDir).absolutePath())
{
    setWindowTitle(tr("Screenshots — %1").arg(title));
    setWindowFlag(Qt::WindowMaximizeButtonHint);
    setSizeGripEnabled(true);

    const qreal dpr = devicePixelRatioF();
    m_thumbs = new ThumbnailLoader(QSize(200, 150), dpr, true, this);
    QSize screen(1920, 1080);
    if (QScreen *s = this->screen() ? this->screen() : QGuiApplication::primaryScreen())
        screen = s->size();
    m_full = new ThumbnailLoader(screen, dpr, false, this);
    m_model = new ImageListModel(m_thumbs, true, this);

    // Grid page
    auto *gridPage = new QWidget;
    auto *gl = new QVBoxLayout(gridPage);
    gl->setContentsMargins(0, 0, 0, 0);
    m_grid = new QListView;
    m_grid->setViewMode(QListView::IconMode);
    m_grid->setResizeMode(QListView::Adjust);
    m_grid->setMovement(QListView::Static);
    m_grid->setUniformItemSizes(true);
    m_grid->setSpacing(6);
    m_grid->setItemDelegate(new ThumbnailDelegate(QSize(200, 150), true, m_grid));
    m_grid->setSelectionMode(QAbstractItemView::SingleSelection);
    m_grid->setContextMenuPolicy(Qt::CustomContextMenu);
    m_grid->setModel(m_model);
    gl->addWidget(m_grid, 1);
    m_empty = new QLabel;
    m_empty->setAlignment(Qt::AlignCenter);
    m_empty->setWordWrap(true);
    m_empty->setEnabled(false);
    gl->addWidget(m_empty, 1);

    // Viewer page
    auto *viewPage = new QWidget;
    auto *vl = new QVBoxLayout(viewPage);
    vl->setContentsMargins(0, 0, 0, 0);
    m_view = new ImageView;
    m_view->setContextMenuPolicy(Qt::CustomContextMenu);
    vl->addWidget(m_view, 1);
    auto *nav = new QHBoxLayout;
    auto *backBtn = new QToolButton;
    backBtn->setIcon(QIcon::fromTheme(QStringLiteral("view-grid"), QIcon::fromTheme(QStringLiteral("go-up"))));
    backBtn->setText(tr("All screenshots"));
    backBtn->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    backBtn->setToolTip(tr("Back to the grid (Esc)"));
    m_prev = new QToolButton;
    setIconOr(m_prev, "go-previous", QStringLiteral("◀"));
    m_prev->setToolTip(tr("Previous (Left, PgUp, Backspace)"));
    m_next = new QToolButton;
    setIconOr(m_next, "go-next", QStringLiteral("▶"));
    m_next->setToolTip(tr("Next (Right, PgDown, Space)"));
    m_caption = new QLabel;
    m_caption->setAlignment(Qt::AlignCenter);
    m_caption->setTextInteractionFlags(Qt::TextSelectableByMouse);
    auto *extBtn = new QToolButton;
    setIconOr(extBtn, "document-open", tr("Open"));
    extBtn->setToolTip(tr("Open in the default image viewer"));
    auto *fsBtn = new QToolButton;
    setIconOr(fsBtn, "view-fullscreen", tr("Full screen"));
    fsBtn->setToolTip(tr("Full screen (F11)"));
    nav->addWidget(backBtn);
    nav->addStretch();
    nav->addWidget(m_prev);
    nav->addWidget(m_caption, 1);
    nav->addWidget(m_next);
    nav->addStretch();
    nav->addWidget(extBtn);
    nav->addWidget(fsBtn);
    vl->addLayout(nav);

    m_stack = new QStackedWidget;
    m_stack->addWidget(gridPage);
    m_stack->addWidget(viewPage);

    // Bottom bar
    auto *bottom = new QHBoxLayout;
    m_count = new QLabel;
    m_count->setEnabled(false);
    auto *folderBtn = new QPushButton(QIcon::fromTheme(QStringLiteral("folder-open")), tr("Open folder"));
    folderBtn->setAutoDefault(false);
    auto *closeBtn = new QPushButton(tr("Close"));
    closeBtn->setAutoDefault(false);
    bottom->addWidget(m_count, 1);
    bottom->addWidget(folderBtn);
    bottom->addWidget(closeBtn);

    auto *l = new QVBoxLayout(this);
    l->addWidget(m_stack, 1);
    l->addLayout(bottom);

    connect(m_grid, &QListView::activated, this, [this](const QModelIndex &i) {
        showImage(i.data(ImageListModel::PathRole).toString());
    });
    connect(m_grid, &QWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
        const QModelIndex i = m_grid->indexAt(pos);
        if (i.isValid())
            showMenu(m_grid->viewport()->mapToGlobal(pos), i.data(ImageListModel::PathRole).toString());
    });
    connect(m_view, &QWidget::customContextMenuRequested, this,
            [this](const QPoint &pos) { showMenu(m_view->mapToGlobal(pos), currentPath()); });
    connect(m_view, &ImageView::previous, this, [this] { step(-1); });
    connect(m_view, &ImageView::next, this, [this] { step(1); });
    connect(m_view, &ImageView::back, this, &ScreenshotGallery::showGrid);
    connect(backBtn, &QToolButton::clicked, this, &ScreenshotGallery::showGrid);
    connect(m_prev, &QToolButton::clicked, this, [this] { step(-1); });
    connect(m_next, &QToolButton::clicked, this, [this] { step(1); });
    connect(extBtn, &QToolButton::clicked, this, &ScreenshotGallery::openCurrentExternally);
    connect(fsBtn, &QToolButton::clicked, this, &ScreenshotGallery::toggleFullScreen);
    connect(folderBtn, &QPushButton::clicked, this, &ScreenshotGallery::openFolder);
    connect(closeBtn, &QPushButton::clicked, this, &QDialog::reject);
    connect(m_full, &ThumbnailLoader::loaded, this, [this](const QString &path) {
        if (path == m_currentPath)
            updateViewer();
    });
    // A grid thumbnail stands in until the full image arrives.
    connect(m_thumbs, &ThumbnailLoader::loaded, this, [this](const QString &path) {
        if (path == m_currentPath && m_stack->currentIndex() == 1)
            updateViewer();
    });

    // Follow the folder: new screenshots appear while a game runs.
    m_watcher = new QFileSystemWatcher(this);
    m_rescan = new QTimer(this);
    m_rescan->setSingleShot(true);
    m_rescan->setInterval(300);
    connect(m_rescan, &QTimer::timeout, this, &ScreenshotGallery::rescan);
    connect(m_watcher, &QFileSystemWatcher::directoryChanged, m_rescan, qOverload<>(&QTimer::start));

    QSettings s(settingsFile(), QSettings::IniFormat);
    if (!restoreGeometry(s.value(QStringLiteral("gui/galleryGeometry")).toByteArray()))
        resize(940, 680);

    rescan();
    showGrid();
}

void ScreenshotGallery::done(int r)
{
    QSettings s(settingsFile(), QSettings::IniFormat);
    if (!isFullScreen())
        s.setValue(QStringLiteral("gui/galleryGeometry"), saveGeometry());
    QDialog::done(r);
}

void ScreenshotGallery::rewatch()
{
    if (!m_watcher->directories().isEmpty())
        m_watcher->removePaths(m_watcher->directories());
    // Until Screenshots/ exists, watch the game folder for it to appear.
    const QString target = QFileInfo(m_dir).isDir() ? m_dir : m_gameFolder;
    if (QFileInfo(target).isDir())
        m_watcher->addPath(target);
}

void ScreenshotGallery::rescan()
{
    rewatch();
    m_model->setFiles(imageFilesIn(m_dir));
    const int n = m_model->rowCount();
    m_grid->setVisible(n > 0);
    m_empty->setVisible(n == 0);
    m_empty->setText(tr("No screenshots yet.\n\nImages put in %1 show up here.").arg(QDir::toNativeSeparators(m_dir)));
    updateCount();

    if (!m_currentPath.isEmpty()) {
        const int row = m_model->rowOf(m_currentPath);
        if (row >= 0) {
            m_current = row;
        } else if (n > 0) {  // the shown image was deleted: stay near its place
            m_current = std::clamp(m_current, 0, n - 1);
            m_currentPath = m_model->files().at(m_current).path;
        } else {
            m_current = -1;
            m_currentPath.clear();
        }
        if (m_current >= 0)
            m_grid->setCurrentIndex(m_model->index(m_current));
    }
    if (m_stack->currentIndex() == 1) {
        if (m_current < 0)
            showGrid();
        else
            updateViewer();
    }
}

void ScreenshotGallery::updateCount()
{
    const int n = m_model->rowCount();
    m_count->setText(n == 1 ? tr("1 screenshot") : tr("%1 screenshots").arg(n));
}

bool ScreenshotGallery::inViewer() const { return m_stack->currentIndex() == 1; }

QString ScreenshotGallery::caption() const { return m_caption->text(); }

void ScreenshotGallery::showGrid()
{
    m_stack->setCurrentIndex(0);
    if (m_current >= 0) {
        const QModelIndex i = m_model->index(m_current);
        m_grid->setCurrentIndex(i);
        m_grid->scrollTo(i);
    }
    m_grid->setFocus();
}

void ScreenshotGallery::showImage(const QString &path)
{
    const int row = path.isEmpty() ? -1 : m_model->rowOf(path);
    if (row < 0) {
        showGrid();
        return;
    }
    m_current = row;
    m_currentPath = path;
    m_stack->setCurrentIndex(1);
    m_view->setFocus();
    updateViewer();
}

void ScreenshotGallery::step(int delta)
{
    const int n = m_model->rowCount();
    if (n == 0 || m_current < 0)
        return;
    const int row = std::clamp(m_current + delta, 0, n - 1);
    if (row == m_current)
        return;
    m_current = row;
    m_currentPath = m_model->files().at(row).path;
    m_grid->setCurrentIndex(m_model->index(row));
    updateViewer();
}

void ScreenshotGallery::updateViewer()
{
    const QList<ImageFile> &files = m_model->files();
    if (m_current < 0 || m_current >= files.size())
        return;
    const ImageFile &f = files.at(m_current);
    // Neighbours first: the loader serves the newest request first.
    if (m_current + 1 < files.size())
        m_full->prefetch(files.at(m_current + 1));
    if (m_current > 0)
        m_full->prefetch(files.at(m_current - 1));
    QPixmap pm = m_full->get(f);
    QSize original = m_full->originalSize(f.path);
    if (pm.isNull()) {
        if (m_full->failed(f)) {
            m_view->setMessage(tr("%1 cannot be read.").arg(QFileInfo(f.path).fileName()));
        } else {
            const QPixmap thumb = m_thumbs->get(f);
            if (!thumb.isNull())
                m_view->setPixmap(thumb, m_thumbs->originalSize(f.path));
            else
                m_view->setMessage(tr("Loading…"));
        }
        if (!original.isValid())
            original = m_thumbs->originalSize(f.path);
    } else {
        m_view->setPixmap(pm, original);
    }
    QString cap = QStringLiteral("%1  ·  %2 / %3").arg(QFileInfo(f.path).fileName()).arg(m_current + 1).arg(files.size());
    if (original.isValid())
        cap += QStringLiteral("  ·  %1 × %2").arg(original.width()).arg(original.height());
    m_caption->setText(cap);
    m_prev->setEnabled(m_current > 0);
    m_next->setEnabled(m_current + 1 < files.size());
}

void ScreenshotGallery::keyPressEvent(QKeyEvent *e)
{
    const bool viewer = m_stack->currentIndex() == 1;
    switch (e->key()) {
    case Qt::Key_Escape:
        if (isFullScreen()) {
            toggleFullScreen();
            return;
        }
        if (viewer) {
            showGrid();
            return;
        }
        break;
    case Qt::Key_F11:
        toggleFullScreen();
        return;
    case Qt::Key_Left:
    case Qt::Key_PageUp:
    case Qt::Key_Backspace:
        if (viewer) {
            step(-1);
            return;
        }
        break;
    case Qt::Key_Right:
    case Qt::Key_PageDown:
    case Qt::Key_Space:
        if (viewer) {
            step(1);
            return;
        }
        break;
    case Qt::Key_Home:
    case Qt::Key_End:
        if (viewer) {
            step(e->key() == Qt::Key_Home ? -m_current : m_model->rowCount());
            return;
        }
        break;
    case Qt::Key_Return:
    case Qt::Key_Enter:
        if (!viewer && m_grid->currentIndex().isValid()) {
            showImage(m_grid->currentIndex().data(ImageListModel::PathRole).toString());
            return;
        }
        if (viewer)
            return;  // don't trigger a default button
        break;
    default:
        if (e->matches(QKeySequence::Copy) && !currentPath().isEmpty()) {
            copyImage();
            return;
        }
    }
    QDialog::keyPressEvent(e);
}

void ScreenshotGallery::toggleFullScreen()
{
    if (isFullScreen())
        showNormal();
    else
        showFullScreen();
}

void ScreenshotGallery::openCurrentExternally()
{
    if (!m_currentPath.isEmpty())
        openExternal(QUrl::fromLocalFile(m_currentPath));
}

void ScreenshotGallery::openFolder()
{
    // Opening an absent Screenshots/ creates it: it's where the user is about to put files.
    if (!QFileInfo(m_dir).isDir() && !QDir().mkpath(m_dir)) {
        QMessageBox::warning(this, tr("Screenshots"), tr("Cannot create %1.").arg(m_dir));
        return;
    }
    openExternal(QUrl::fromLocalFile(m_dir));
}

void ScreenshotGallery::copyImage()
{
    QImageReader r(m_currentPath);
    r.setAutoTransform(true);
    const QImage img = r.read();
    if (img.isNull())
        return;
    auto *md = new QMimeData;
    md->setImageData(img);
    md->setUrls({QUrl::fromLocalFile(m_currentPath)});
    QGuiApplication::clipboard()->setMimeData(md);
}

void ScreenshotGallery::showMenu(const QPoint &globalPos, const QString &path)
{
    if (path.isEmpty())
        return;
    QMenu m(this);
    if (m_stack->currentIndex() == 0)
        m.addAction(QIcon::fromTheme(QStringLiteral("zoom-fit-best")), tr("View"), this, [this, path] { showImage(path); });
    m.addAction(QIcon::fromTheme(QStringLiteral("document-open")), tr("Open in default viewer"), this,
                [path] { openExternal(QUrl::fromLocalFile(path)); });
    m.addAction(QIcon::fromTheme(QStringLiteral("edit-copy")), tr("Copy image"), this, [this, path] {
        const QString keep = m_currentPath;
        m_currentPath = path;
        copyImage();
        m_currentPath = keep;
    });
    m.addAction(tr("Copy path"), this, [path] { QGuiApplication::clipboard()->setText(path); });
    m.addSeparator();
    m.addAction(QIcon::fromTheme(QStringLiteral("folder-open")), tr("Open folder"), this, &ScreenshotGallery::openFolder);
    m.exec(globalPos);
}

} // namespace tb
