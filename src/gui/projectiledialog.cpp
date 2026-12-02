// SPDX-License-Identifier: EUPL-1.2
#include "projectiledialog.h"

#include "core/projectilerun.h"
#include "core/settings.h"
#include "openexternal.h"
#include "shared/projectilejob.h"

#include <QCheckBox>
#include <QDir>
#include <QFileDialog>
#include <QFontDatabase>
#include <QFormLayout>
#include <QHash>
#include <QJsonArray>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QStackedWidget>
#include <QTabWidget>
#include <QToolButton>
#include <QVBoxLayout>

namespace tb {

static QPlainTextEdit *textBox()
{
    auto *t = new QPlainTextEdit;
    t->setReadOnly(true);
    t->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    t->setLineWrapMode(QPlainTextEdit::NoWrap);
    return t;
}

ProjectileDialog::ProjectileDialog(const QString &file, QWidget *parent, const QString &program)
    : QDialog(parent), m_job(new ProjectileJob(this)), m_file(file)
{
    setWindowTitle(tr("Apply projectile"));
    resize(760, 560);
    m_pages = new QStackedWidget;
    auto *top = new QVBoxLayout(this);
    top->addWidget(m_pages);

    // Before: what it would do.
    auto *before = new QWidget;
    auto *bl = new QVBoxLayout(before);
    bl->setContentsMargins(0, 0, 0, 0);
    // Plain text wherever a script's words appear: a question must not get to
    // lay itself out as a page of its own.
    auto *notice = new QLabel(projectile::trustNotice());
    notice->setTextFormat(Qt::PlainText);
    notice->setWordWrap(true);
    bl->addWidget(notice);
    auto *tabs = new QTabWidget;
    m_facts = textBox();
    m_facts->setObjectName(QStringLiteral("facts"));
    m_script = textBox();
    tabs->addTab(m_facts, tr("Summary"));
    tabs->addTab(m_script, tr("Script"));
    bl->addWidget(tabs, 1);
    m_collection = new QLineEdit(setting(QStringLiteral("library/gamesDir")).toString());
    auto *browse = new QToolButton;
    browse->setText(tr("Browse…"));
    auto *row = new QHBoxLayout;
    row->addWidget(m_collection);
    row->addWidget(browse);
    auto *form = new QFormLayout;
    form->addRow(tr("Games folder:"), row);
    bl->addLayout(form);
    m_network = new QCheckBox(tr("Allow downloads from the addresses above"));
    m_network->setChecked(true);
    m_network->hide();
    bl->addWidget(m_network);
    auto *buttons = new QHBoxLayout;
    buttons->addStretch();
    m_cancel = new QPushButton(tr("Cancel"));
    m_apply = new QPushButton(tr("Apply"));
    m_apply->setEnabled(false);
    buttons->addWidget(m_cancel);
    buttons->addWidget(m_apply);
    bl->addLayout(buttons);
    m_pages->addWidget(before);

    connect(browse, &QToolButton::clicked, this, [this] {
        const QString dir = QFileDialog::getExistingDirectory(this, tr("Games folder"), m_collection->text());
        if (!dir.isEmpty())
            m_collection->setText(dir);
    });
    connect(m_collection, &QLineEdit::textChanged, this, &ProjectileDialog::updateFacts);
    connect(m_cancel, &QPushButton::clicked, this, &ProjectileDialog::reject);
    connect(m_apply, &QPushButton::clicked, this, &ProjectileDialog::startRun);

    // During: the terminal box.
    auto *during = new QWidget;
    auto *dl = new QVBoxLayout(during);
    dl->setContentsMargins(0, 0, 0, 0);
    m_terminal = textBox();
    m_terminal->setObjectName(QStringLiteral("terminal"));
    m_terminal->setMaximumBlockCount(5000);
    dl->addWidget(m_terminal, 1);
    m_what = new QLabel;
    m_what->setTextFormat(Qt::PlainText);
    dl->addWidget(m_what);
    m_bar = new QProgressBar;
    m_bar->hide();
    dl->addWidget(m_bar);
    auto *runButtons = new QHBoxLayout;
    runButtons->addStretch();
    m_openFolder = new QPushButton(tr("Open folder"));
    m_openFolder->hide();
    m_stop = new QPushButton(tr("Stop"));
    runButtons->addWidget(m_openFolder);
    runButtons->addWidget(m_stop);
    dl->addLayout(runButtons);
    m_pages->addWidget(during);

    connect(m_stop, &QPushButton::clicked, this, &ProjectileDialog::reject);
    connect(m_openFolder, &QPushButton::clicked, this, [this] { openExternal(QUrl::fromLocalFile(m_folder)); });

    connect(m_job, &ProjectileJob::inspected, this, &ProjectileDialog::showPreview);
    connect(m_job, &ProjectileJob::line, this, [this](const QString &text, bool) {
        say(text);
    });
    connect(m_job, &ProjectileJob::progress, this, &ProjectileDialog::showProgress);
    connect(m_job, &ProjectileJob::asked, this,
            [this](const QString &kind, const QString &text, const QString &) { askYesNo(kind, text); });
    connect(m_job, &ProjectileJob::fileAsked, this, &ProjectileDialog::askForFile);
    connect(m_job, &ProjectileJob::folderAsked, this, &ProjectileDialog::askForFolder);
    connect(m_job, &ProjectileJob::discAsked, this, &ProjectileDialog::askForDisc);
    connect(m_job, &ProjectileJob::finished, this, &ProjectileDialog::runEnded);

    m_facts->setPlainText(tr("Reading %1…").arg(file));
    if (!program.isEmpty())
        m_job->setProgram(program);
    m_job->inspect(file);
}

void ProjectileDialog::showPreview(const QJsonObject &preview, const QString &error)
{
    if (preview.isEmpty()) {
        m_facts->setPlainText(error);
        return;
    }
    m_preview = preview;
    m_script->setPlainText(preview.value(QLatin1String("script")).toString());
    m_network->setVisible(projectileWantsNetwork(preview));
    updateFacts();
}

void ProjectileDialog::updateFacts()
{
    if (m_preview.isEmpty())
        return;
    const QString collection = m_collection->text().trimmed();
    m_facts->setPlainText(projectileFacts(m_preview, collection).join(QLatin1Char('\n')));
    // A script without workdir() builds no game, so it needs no games folder.
    m_apply->setEnabled(!collection.isEmpty() || m_preview.value(QLatin1String("workdir")).toString().isEmpty());
}

void ProjectileDialog::startRun()
{
    const QString collection = m_collection->text().trimmed();
    // The first answer is remembered; a later one-off stays a one-off.
    if (setting(QStringLiteral("library/gamesDir")).toString().isEmpty() && !collection.isEmpty())
        setSetting(QStringLiteral("library/gamesDir"), collection);
    // isVisible() would be false once the first page is gone: ask whether
    // the box itself was hidden, and before the page changes.
    const bool network = !m_network->isHidden() && m_network->isChecked();
    m_pages->setCurrentIndex(1);
    m_job->start(m_file, collection, network);
}

void ProjectileDialog::say(const QString &text) { m_terminal->appendPlainText(text); }

void ProjectileDialog::showProgress(const QString &what, qint64 done, qint64 total)
{
    m_what->setText(what);
    m_bar->show();
    // QProgressBar counts in int; a game's archive does not fit.
    m_bar->setRange(0, total > 0 ? 1000 : 0);
    if (total > 0)
        m_bar->setValue(int(qBound(qint64(0), done * 1000 / total, qint64(1000))));
}

void ProjectileDialog::askYesNo(const QString &kind, const QString &text)
{
    say(text);
    const bool risky = kind == QLatin1String("mismatch") || kind == QLatin1String("nohash");
    auto *box = new QMessageBox(risky ? QMessageBox::Warning : QMessageBox::Question, tr("Projectile"), text,
                                QMessageBox::Yes | QMessageBox::No, this);
    box->setTextFormat(Qt::PlainText);
    box->setDefaultButton(QMessageBox::No);
    box->setEscapeButton(QMessageBox::No);
    box->setAttribute(Qt::WA_DeleteOnClose);
    connect(box, &QMessageBox::buttonClicked, this, [this, box](QAbstractButton *b) {
        const bool yes = box->standardButton(b) == QMessageBox::Yes;
        say(yes ? tr("> Yes") : tr("> No"));
        m_job->answer(yes);
    });
    m_prompt = box;
    box->open();
}

void ProjectileDialog::askForFile(const QString &text)
{
    say(text);
    auto *d = new QFileDialog(this, text, QDir::homePath());
    d->setFileMode(QFileDialog::ExistingFile);
    d->setAttribute(Qt::WA_DeleteOnClose);
    connect(d, &QFileDialog::fileSelected, this, [this](const QString &path) {
        say(QStringLiteral("> ") + path);
        m_job->answerFile(path);
    });
    connect(d, &QDialog::rejected, this, [this] {
        say(tr("> (no file)"));
        m_job->answerFile(QString());
    });
    m_prompt = d;
    d->open();
}

void ProjectileDialog::askForFolder(const QString &text)
{
    say(text);
    auto *d = new QFileDialog(this, text, QDir::homePath());
    d->setFileMode(QFileDialog::Directory);
    d->setOption(QFileDialog::ShowDirsOnly);
    d->setAttribute(Qt::WA_DeleteOnClose);
    connect(d, &QFileDialog::fileSelected, this, [this](const QString &path) {
        say(QStringLiteral("> ") + path);
        m_job->answerFile(path);
    });
    connect(d, &QDialog::rejected, this, [this] {
        say(tr("> (no folder)"));
        m_job->answerFile(QString());
    });
    m_prompt = d;
    d->open();
}

// A drive to rip from, or an image the person has.
void ProjectileDialog::askForDisc(const QString &text, const QJsonArray &drives, const QString &media)
{
    const bool floppy = media == QLatin1String("floppy");
    say(text);
    if (drives.isEmpty()) {
        chooseImage(text, floppy);
        return;
    }
    QStringList notes;
    for (const QJsonValue &v : drives)
        notes << tr("%1: %2").arg(v[QLatin1String("name")].toString(), v[QLatin1String("note")].toString());
    auto *box = new QMessageBox(QMessageBox::Question, tr("Projectile"),
                                text + QStringLiteral("\n\n")
                                    + (floppy ? tr("Read the floppy disk in a drive, or choose an image of it "
                                                   "(.ima, .img or .imd).")
                                              : tr("Rip the disc in a drive, or choose an image of it (.iso, .cue or .mds).")),
                                QMessageBox::NoButton, this);
    box->setTextFormat(Qt::PlainText);
    box->setInformativeText(notes.join(QLatin1Char('\n')));
    box->setAttribute(Qt::WA_DeleteOnClose);
    QHash<QAbstractButton *, QString> devices;
    for (const QJsonValue &v : drives)
        devices.insert(box->addButton(tr("Rip from %1").arg(v[QLatin1String("name")].toString()), QMessageBox::AcceptRole),
                       v[QLatin1String("device")].toString());
    QAbstractButton *image = box->addButton(tr("Choose image…"), QMessageBox::ActionRole);
    QAbstractButton *cancel = box->addButton(QMessageBox::Cancel);
    box->setEscapeButton(cancel);
    connect(box, &QMessageBox::buttonClicked, this, [this, text, devices, image, floppy](QAbstractButton *b) {
        if (b == image) {
            // After this box has closed.
            QMetaObject::invokeMethod(this, [this, text, floppy] { chooseImage(text, floppy); }, Qt::QueuedConnection);
        } else if (devices.contains(b)) {
            say(QStringLiteral("> ") + devices.value(b));
            m_job->answerFile(devices.value(b));
        } else {
            say(floppy ? tr("> (no disk)") : tr("> (no disc)"));
            m_job->answerFile(QString());
        }
    });
    m_prompt = box;
    box->open();
}

void ProjectileDialog::chooseImage(const QString &text, bool floppy)
{
    auto *d = new QFileDialog(this, text, QDir::homePath());
    d->setFileMode(QFileDialog::ExistingFile);
    d->setNameFilters({floppy ? tr("Floppy images (*.ima *.img *.imd *.IMA *.IMG *.IMD)")
                              : tr("Disc images (*.iso *.cue *.mds *.ISO *.CUE *.MDS)"),
                       tr("All files (*)")});
    d->setAttribute(Qt::WA_DeleteOnClose);
    connect(d, &QFileDialog::fileSelected, this, [this](const QString &path) {
        say(QStringLiteral("> ") + path);
        m_job->answerFile(path);
    });
    connect(d, &QDialog::rejected, this, [this, floppy] {
        say(floppy ? tr("> (no disk)") : tr("> (no disc)"));
        m_job->answerFile(QString());
    });
    m_prompt = d;
    d->open();
}

void ProjectileDialog::runEnded(const QString &outcome, const QString &message, const QJsonObject &report)
{
    if (m_prompt)
        m_prompt->close();
    m_what->clear();
    m_bar->hide();
    for (const QString &l : projectileSummary(report))
        say(l);
    m_folder = report.value(QLatin1String("folder")).toString();
    say(projectileEnding(outcome, message, report));
    if (report.contains(QLatin1String("game")))
        Q_EMIT gameAdded();
    m_openFolder->setVisible(!m_folder.isEmpty() && QDir(m_folder).exists());
    m_stop->setText(tr("Close"));
    m_stop->setFocus();
}

void ProjectileDialog::reject()
{
    // Stop first; the dialog closes on Close, once the result has been seen.
    if (m_job->running()) {
        m_job->cancel();
        return;
    }
    QDialog::reject();
}

} // namespace tb
