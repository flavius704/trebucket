// SPDX-License-Identifier: EUPL-1.2
#include "detailspane.h"

#include "core/launchspec.h"

#include "thumbnails.h"

#include "shared/doclinks.h"
#include "core/util.h"
#include <QApplication>
#include <QMessageBox>
#include <QPointer>
#include <QThread>

#include "openexternal.h"
#include <QDir>
#include <QEvent>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QListView>
#include <QScrollBar>
#include <QPushButton>
#include <QTextBrowser>
#include <QUrl>
#include <QVBoxLayout>

namespace tb {

static QStringList imagesIn(const QString &dir)
{
    QStringList out;
    for (const ImageFile &f : imageFilesIn(dir))
        out << f.path;
    return out;
}

DetailsPane::DetailsPane(QWidget *parent) : QScrollArea(parent)
{
    setWidgetResizable(true);
    setFrameShape(QFrame::NoFrame);
    setMinimumWidth(280);
    m_thumbs = new ThumbnailLoader(QSize(160, 120), devicePixelRatioF(), true, this);
    clear();
}

void DetailsPane::clear()
{
    m_hasGame = false;
    m_game = Game();
    auto *w = new QWidget;
    auto *l = new QVBoxLayout(w);
    auto *hint = new QLabel(tr("Select a game."));
    hint->setAlignment(Qt::AlignCenter);
    hint->setEnabled(false);
    l->addWidget(hint);
    replaceContent(w);
    m_content = w;
    m_coverLabel = nullptr;
    m_coverIndex = nullptr;
}

static QLabel *wrapLabel(const QString &text)
{
    auto *l = new QLabel(text);
    l->setWordWrap(true);
    l->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::LinksAccessibleByMouse);
    return l;
}

void DetailsPane::setGame(const Game *g, bool busy)
{
    if (!g) {
        clear();
        return;
    }
    const int keepCover = (m_hasGame && m_game.folder == g->folder) ? m_cover : 0;
    m_game = *g;
    m_hasGame = true;

    m_content = new QWidget;
    m_layout = new QVBoxLayout(m_content);
    m_layout->setSpacing(8);

    if (g->missing || !g->loadError.isEmpty()) {
        auto *t = new QLabel(QStringLiteral("<h2>%1</h2>").arg(QFileInfo(g->folder).fileName().toHtmlEscaped()));
        m_layout->addWidget(t);
        m_layout->addWidget(wrapLabel(g->missing ? tr("This game's folder is missing (not mounted, moved, or it has no "
                                                      "trebucket.json):\n%1").arg(g->folder)
                                                 : tr("trebucket.json cannot be read:\n%1").arg(g->loadError)));
        m_layout->addStretch();
        replaceContent(m_content);
        m_coverLabel = nullptr;
        m_coverIndex = nullptr;
        m_covers.clear();
        return;
    }

    // Cover
    m_covers = imagesIn(g->coverDir());
    m_cover = m_covers.isEmpty() ? 0 : keepCover % int(m_covers.size());
    if (!m_covers.isEmpty()) {
        m_coverLabel = new QLabel;
        m_coverLabel->setAlignment(Qt::AlignCenter);
        m_coverLabel->setCursor(m_covers.size() > 1 ? Qt::PointingHandCursor : Qt::ArrowCursor);
        m_coverLabel->setToolTip(m_covers.size() > 1 ? tr("Click for the next cover") : QString());
        m_coverLabel->installEventFilter(this);
        m_layout->addWidget(m_coverLabel);
        m_coverIndex = new QLabel;
        m_coverIndex->setAlignment(Qt::AlignCenter);
        m_coverIndex->setEnabled(false);
        m_coverIndex->setVisible(m_covers.size() > 1);
        m_layout->addWidget(m_coverIndex);
    } else {
        m_coverLabel = nullptr;
        m_coverIndex = nullptr;
    }

    // Title and subtitle
    auto *title = wrapLabel(QStringLiteral("<h2 style='margin:0'>%1</h2>").arg(g->title().toHtmlEscaped()));
    m_layout->addWidget(title);
    QStringList sub;
    const QJsonValue year = g->doc.value(QLatin1String("year"));
    if (year.isDouble())
        sub << QString::number(year.toInt());
    for (const char *k : {"developer", "publisher"})
        if (!g->str(k).isEmpty() && !sub.contains(g->str(k)))
            sub << g->str(k);
    if (!sub.isEmpty())
        m_layout->addWidget(wrapLabel(sub.join(QStringLiteral(" · ")).toHtmlEscaped()));

    // Fields
    auto *form = new QFormLayout;
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    auto addRow = [&](const QString &label, const QString &value) {
        if (!value.isEmpty())
            form->addRow(label + QLatin1Char(':'), wrapLabel(value.toHtmlEscaped()));
    };
    addRow(tr("Genre"), g->str("genre"));
    addRow(tr("Platform"), g->str("platform"));
    addRow(tr("Status"), g->str("status"));
    const QJsonObject custom = g->doc.value(QLatin1String("custom")).toObject();
    for (auto it = custom.begin(); it != custom.end(); ++it) {
        const QJsonValue v = it.value();
        addRow(it.key(), v.isString() ? v.toString()
                         : v.isBool() ? (v.toBool() ? tr("yes") : tr("no"))
                         : v.isDouble() ? QString::number(v.toDouble(), 'g', 12)
                         : QString::fromUtf8(QJsonDocument(QJsonArray{v}).toJson(QJsonDocument::Compact)).mid(1).chopped(1));
    }
    if (g->stats.totalSeconds() > 0) {
        const QDateTime lp = QDateTime::fromString(g->stats.lastPlayed(), Qt::ISODate);
        addRow(tr("Played"), tr("%1, last on %2").arg(formatDuration(g->stats.totalSeconds()),
                                                     QLocale().toString(lp.date(), QLocale::LongFormat)));
    } else {
        addRow(tr("Played"), tr("never"));
    }
    auto *folderLabel = new QLabel(QStringLiteral("<a href='%1'>%2</a>")
                                       .arg(QUrl::fromLocalFile(g->folder).toString().toHtmlEscaped(), g->folder.toHtmlEscaped()));
    folderLabel->setWordWrap(true);
    folderLabel->setOpenExternalLinks(true);
    form->addRow(tr("Folder:"), folderLabel);
    m_layout->addLayout(form);

    // Versions
    const QList<Version> versions = g->versions();
    if (!versions.isEmpty()) {
        auto *h = new QLabel(QStringLiteral("<b>%1</b>").arg(tr("Versions")));
        m_layout->addWidget(h);
        for (const Version &v : versions) {
            auto *row = new QHBoxLayout;
            auto *play = new QPushButton(QIcon::fromTheme(QStringLiteral("media-playback-start")), tr("Play"));
            const QString problem = runnerProblem(v);
            play->setEnabled(!busy && problem.isEmpty());
            if (busy)
                play->setToolTip(tr("A version of this game is running"));
            else if (!problem.isEmpty())
                play->setToolTip(problem);
            const QString folder = g->folder, vid = v.id;
            connect(play, &QPushButton::clicked, this, [this, folder, vid] { Q_EMIT playRequested(folder, vid); });
            QString text = QStringLiteral("<b>%1</b>").arg(v.displayName().toHtmlEscaped());
            if (v.id == g->defaultVersionId() && versions.size() > 1)
                text += tr(" (default)");
            text += QStringLiteral("<br><small>%1 · %2</small>")
                        .arg(v.runner.toHtmlEscaped(), v.isLayered() ? tr("layers") : v.isArchive() ? tr("archive") : tr("folder"));
            const VersionStats st = g->stats.versions.value(v.id);
            if (st.playSeconds > 0)
                text += QStringLiteral("<small> · %1</small>").arg(formatDuration(st.playSeconds));
            if (!problem.isEmpty())
                text += QStringLiteral("<br><small><i>%1</i></small>").arg(tr("Cannot start here: %1").arg(problem.toHtmlEscaped()));
            auto *lbl = new QLabel(text);
            lbl->setWordWrap(true);
            lbl->setEnabled(problem.isEmpty());
            row->addWidget(lbl, 1);
            row->addWidget(play);
            m_layout->addLayout(row);
        }
    }

    // Links
    const QJsonArray links = g->doc.value(QLatin1String("links")).toArray();
    if (!links.isEmpty()) {
        QStringList items;
        for (int i = 0; i < links.size(); ++i) {
            const QJsonObject l = links[i].toObject();
            QString url = l.value(QLatin1String("url")).toString();
            if (url.isEmpty())
                continue;
            QUrl u(url);
            // Relative paths are resolved on click: the file may be in an archive.
            const QString href = u.scheme().isEmpty() ? QStringLiteral("tb-link:%1").arg(i) : u.toString();
            const QString t = l.value(QLatin1String("title")).toString();
            items << QStringLiteral("<a href='%1'>%2</a>").arg(href.toHtmlEscaped(), (t.isEmpty() ? url : t).toHtmlEscaped());
        }
        auto *ll = new QLabel(QStringLiteral("<b>%1</b><br>%2").arg(tr("Links"), items.join(QLatin1String("<br>"))));
        ll->setWordWrap(true);
        ll->setOpenExternalLinks(false);
        ll->setTextInteractionFlags(Qt::TextBrowserInteraction);
        connect(ll, &QLabel::linkActivated, this, &DetailsPane::openLink);
        m_layout->addWidget(ll);
    }

    // Notes
    const QString notes = g->str("notes");
    if (!notes.trimmed().isEmpty()) {
        auto *nb = new QTextBrowser;
        nb->setOpenExternalLinks(true);
        nb->setFrameShape(QFrame::NoFrame);
        if (g->str("notesFormat") == QLatin1String("plain"))
            nb->setPlainText(notes);
        else
            nb->setMarkdown(notes);
        nb->document()->setDocumentMargin(0);
        nb->setMinimumHeight(80);
        nb->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Expanding);
        m_layout->addWidget(nb, 1);
    }

    // Screenshots: thumbnails load in the background; a click opens the gallery.
    const QList<ImageFile> shots = imageFilesIn(g->screenshotsDir());
    if (!shots.isEmpty()) {
        const QString folder = g->folder;
        auto *head = new QLabel(QStringLiteral("<b>%1</b> &nbsp;<a href='#all'>%2</a>")
                                    .arg(tr("Screenshots"), shots.size() == 1 ? tr("view") : tr("view all %1").arg(shots.size())));
        head->setTextInteractionFlags(Qt::LinksAccessibleByMouse);
        connect(head, &QLabel::linkActivated, this, [this, folder] { Q_EMIT screenshotsRequested(folder, QString()); });
        m_layout->addWidget(head);
        auto *list = new QListView;
        auto *model = new ImageListModel(m_thumbs, false, list);
        model->setFiles(shots);
        list->setModel(model);
        list->setViewMode(QListView::IconMode);
        list->setFlow(QListView::LeftToRight);
        list->setWrapping(false);
        list->setUniformItemSizes(true);
        list->setItemDelegate(new ThumbnailDelegate(QSize(160, 120), false, list));
        list->setFixedHeight(120 + 8 + list->horizontalScrollBar()->sizeHint().height() + 2 * list->frameWidth());
        list->setMovement(QListView::Static);
        list->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
        list->setCursor(Qt::PointingHandCursor);
        // Single click opens: there is nothing else to do with a selected thumbnail.
        connect(list, &QListView::clicked, this, [this, folder](const QModelIndex &i) {
            Q_EMIT screenshotsRequested(folder, i.data(ImageListModel::PathRole).toString());
        });
        connect(list, &QListView::activated, this, [this, folder](const QModelIndex &i) {
            Q_EMIT screenshotsRequested(folder, i.data(ImageListModel::PathRole).toString());
        });
        m_layout->addWidget(list);
    }

    if (notes.trimmed().isEmpty())
        m_layout->addStretch();
    replaceContent(m_content);
    showCover();
}

// The old content may hold the button or link whose signal led here, so it
// goes once that handler has returned.
void DetailsPane::replaceContent(QWidget *w)
{
    if (QWidget *old = takeWidget()) {
        old->hide();
        old->deleteLater();
    }
    setWidget(w);
}

void DetailsPane::openLink(const QString &href)
{
    if (!href.startsWith(QLatin1String("tb-link:"))) {
        openExternal(QUrl(href));
        return;
    }
    const int i = href.mid(8).toInt();
    const QList<Link> links = m_game.links();
    if (i < 0 || i >= links.size())
        return;
    const Link link = links[i];
    if (link.archive.isEmpty()) {
        const QString local = resolvePath(m_game.folder, link.url);
        if (QFileInfo::exists(local))
            openExternal(QUrl::fromLocalFile(local));
        else
            QMessageBox::warning(this, tr("Link"), tr("%1 does not exist.").arg(local));
        return;
    }
    // A packed file: extracted to the cache on first use. Extracting can take
    // a while (a solid 7z block), so off the GUI thread.
    struct Result {
        QString file, error;
    };
    auto res = std::make_shared<Result>();
    const Game game = m_game;
    QThread *t = QThread::create([game, link, res] { res->file = linkFile(game, link, &res->error); });
    QApplication::setOverrideCursor(Qt::BusyCursor);
    QPointer<DetailsPane> self(this);
    connect(t, &QThread::finished, this, [self, t, res] {
        QApplication::restoreOverrideCursor();
        t->deleteLater();
        if (!self)
            return;
        if (res->file.isEmpty())
            QMessageBox::warning(self, tr("Link"), res->error);
        else
            openExternal(QUrl::fromLocalFile(res->file));
    });
    t->start();
}

void DetailsPane::showCover()
{
    if (!m_coverLabel || m_covers.isEmpty())
        return;
    QImageReader r(m_covers.at(m_cover));
    r.setAutoTransform(true);
    const int w = qMax(100, viewport()->width() - 24);
    const QSize sz = r.size();
    if (sz.isValid())
        r.setScaledSize(sz.scaled(w, w * 3 / 2, Qt::KeepAspectRatio));
    m_coverLabel->setPixmap(QPixmap::fromImage(r.read()));
    if (m_coverIndex)
        m_coverIndex->setText(QStringLiteral("%1 / %2").arg(m_cover + 1).arg(m_covers.size()));
}

bool DetailsPane::eventFilter(QObject *o, QEvent *e)
{
    if (o == m_coverLabel && e->type() == QEvent::MouseButtonRelease && m_covers.size() > 1) {
        m_cover = (m_cover + 1) % int(m_covers.size());
        showCover();
        return true;
    }
    return QScrollArea::eventFilter(o, e);
}

void DetailsPane::resizeEvent(QResizeEvent *e)
{
    QScrollArea::resizeEvent(e);
    showCover();
}

} // namespace tb
