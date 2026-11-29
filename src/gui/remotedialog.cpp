// SPDX-License-Identifier: EUPL-1.2
#include "remotedialog.h"

#include "core/profiles.h"
#include "core/remote.h"
#include "shared/remotejob.h"

#include <QCheckBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QTableWidget>
#include <QToolButton>
#include <QVBoxLayout>

namespace tb {

namespace {

constexpr int kListTimeoutMs = 30000;

// Who is signed in for the profile playing here, or why nobody is.
QString signInText(const RemoteConfig &cfg, bool *ok)
{
    *ok = false;
    if (cfg.url.isEmpty())
        return QObject::tr("No server is set: set one in Settings → Remote.");
    const RemoteSignIn *s = cfg.signIn(currentProfile());
    if (!s)
        return QObject::tr("%1: not signed in yet (Settings → Remote).").arg(cfg.url);
    *ok = true;
    return s->key ? QObject::tr("%1, with the server's key").arg(cfg.url)
                  : QObject::tr("%1, signed in as %2").arg(cfg.url, s->name.isEmpty() ? s->profile : s->name);
}

} // namespace

RemoteLibraryDialog::RemoteLibraryDialog(QWidget *parent) : QDialog(parent)
{
    setWindowTitle(tr("Games on the server"));
    auto *l = new QVBoxLayout(this);
    m_status = new QLabel;
    m_status->setWordWrap(true);
    l->addWidget(m_status);
    m_table = new QTableWidget(0, 3);
    m_table->setHorizontalHeaderLabels({tr("Title"), tr("Id"), tr("Here")});
    m_table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_table->verticalHeader()->hide();
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setSortingEnabled(true);
    l->addWidget(m_table);
    auto *row = new QHBoxLayout;
    m_add = new QToolButton;
    m_add->setText(tr("Add to my library"));
    m_add->setIcon(QIcon::fromTheme(QStringLiteral("list-add")));
    m_add->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_refresh = new QToolButton;
    m_refresh->setText(tr("Refresh"));
    m_refresh->setIcon(QIcon::fromTheme(QStringLiteral("view-refresh")));
    m_refresh->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_settings = new QToolButton;
    m_settings->setText(tr("Settings…"));
    m_settings->setIcon(QIcon::fromTheme(QStringLiteral("configure")));
    m_settings->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    row->addWidget(m_add);
    row->addWidget(m_refresh);
    row->addStretch();
    row->addWidget(m_settings);
    l->addLayout(row);
    auto *note = new QLabel(tr("A game added here is this machine's: its files are downloaded when it is first "
                               "played, and its saves go to your profile on the server."));
    note->setWordWrap(true);
    note->setEnabled(false);
    l->addWidget(note);
    auto *bb = new QDialogButtonBox(QDialogButtonBox::Close);
    connect(bb, &QDialogButtonBox::rejected, this, &QDialog::reject);
    l->addWidget(bb);

    connect(m_table, &QTableWidget::itemSelectionChanged, this, &RemoteLibraryDialog::updateButtons);
    connect(m_table, &QTableWidget::cellDoubleClicked, this, [this] { addSelected(); });
    connect(m_add, &QToolButton::clicked, this, &RemoteLibraryDialog::addSelected);
    connect(m_refresh, &QToolButton::clicked, this, &RemoteLibraryDialog::refresh);
    connect(m_settings, &QToolButton::clicked, this, [this] {
        Q_EMIT settingsWanted();
        reject();
    });
    resize(560, 420);
    refresh();
}

void RemoteLibraryDialog::setBusy(bool busy)
{
    m_busy = busy;
    m_refresh->setEnabled(!busy);
    updateButtons();
}

void RemoteLibraryDialog::updateButtons()
{
    const int r = m_table->currentRow();
    m_add->setEnabled(!m_busy && r >= 0 && m_table->item(r, 2) && m_table->item(r, 2)->text().isEmpty());
}

void RemoteLibraryDialog::refresh()
{
    bool ok = false;
    const QString who = signInText(RemoteConfig::load(), &ok);
    m_status->setText(ok ? tr("%1. Asking the server…").arg(who) : who);
    m_settings->setVisible(!ok);
    if (!ok) {
        m_table->setRowCount(0);
        updateButtons();
        return;
    }
    setBusy(true);
    runRemoteJob(this, {QStringLiteral("list")}, {}, kListTimeoutMs, [this, who](const RemoteJobResult &r) {
        setBusy(false);
        if (!r.ok) {
            m_status->setText(tr("%1: %2").arg(who, r.message));
            m_settings->setVisible(r.exitCode == 5);   // the sign-in is no longer valid
            return;
        }
        const QString keep = m_table->currentRow() >= 0 && m_table->item(m_table->currentRow(), 1)
                                 ? m_table->item(m_table->currentRow(), 1)->text()
                                 : QString();
        m_table->setSortingEnabled(false);
        m_table->setRowCount(0);
        const QJsonArray games = r.out.toArray();
        for (const QJsonValue &v : games) {
            const QJsonObject g = v.toObject();
            const int row = m_table->rowCount();
            m_table->insertRow(row);
            const QString id = g.value(QLatin1String("id")).toString();
            m_table->setItem(row, 0, new QTableWidgetItem(g.value(QLatin1String("title")).toString(id)));
            m_table->setItem(row, 1, new QTableWidgetItem(id));
            auto *here = new QTableWidgetItem(g.value(QLatin1String("added")).isString() ? tr("added") : QString());
            here->setToolTip(g.value(QLatin1String("added")).toString());
            m_table->setItem(row, 2, here);
        }
        m_table->setSortingEnabled(true);
        m_table->sortByColumn(0, Qt::AscendingOrder);
        for (int i = 0; i < m_table->rowCount(); ++i)
            if (m_table->item(i, 1)->text() == keep)
                m_table->selectRow(i);
        m_table->resizeColumnToContents(1);
        m_table->resizeColumnToContents(2);
        m_status->setText(tr("%1: %n game(s).", nullptr, int(games.size())).arg(who));
        updateButtons();
    });
}

void RemoteLibraryDialog::addSelected()
{
    const int r = m_table->currentRow();
    if (m_busy || r < 0 || !m_table->item(r, 2)->text().isEmpty())
        return;
    const QString id = m_table->item(r, 1)->text();
    const QString title = m_table->item(r, 0)->text();
    setBusy(true);
    m_status->setText(tr("Adding %1…").arg(title));
    runRemoteJob(this, {QStringLiteral("add"), id}, {}, kListTimeoutMs, [this, title](const RemoteJobResult &res) {
        setBusy(false);
        if (!res.ok) {
            m_status->setText(tr("%1 was not added: %2").arg(title, res.message));
            return;
        }
        Q_EMIT added(res.out.toObject().value(QLatin1String("folder")).toString());
        refresh();
        m_status->setText(tr("%1 is in your library; its files come when it is first played.").arg(title));
    });
}

bool remoteSignInDialog(QWidget *parent)
{
    const RemoteConfig cfg = RemoteConfig::load();
    const QString here = currentProfile();
    if (isLocalProfile(here)) {
        QMessageBox::information(parent, QObject::tr("Remote"), localProfileRefusal(here));
        return false;
    }
    QDialog d(parent);
    d.setWindowTitle(QObject::tr("Sign in to %1").arg(cfg.url));
    auto *f = new QFormLayout(&d);
    auto *intro = new QLabel(here.isEmpty()
                                 ? QObject::tr("This machine signs in as a profile of the server.")
                                 : QObject::tr("%1 signs in as a profile of the server (each profile here signs in "
                                               "on its own).")
                                       .arg(here));
    intro->setWordWrap(true);
    f->addRow(intro);
    auto *name = new QLineEdit(here);
    auto *pw = new QLineEdit;
    pw->setEchoMode(QLineEdit::Password);
    auto *key = new QCheckBox(QObject::tr("Use the server's admin key instead"));
    f->addRow(QObject::tr("Server profile:"), name);
    f->addRow(QObject::tr("Password:"), pw);
    f->addRow(key);
    QObject::connect(key, &QCheckBox::toggled, &d, [&](bool on) {
        name->setEnabled(!on);
        f->labelForField(pw)->setProperty("text", on ? QObject::tr("Key:") : QObject::tr("Password:"));
    });
    auto *msg = new QLabel;
    msg->setWordWrap(true);
    f->addRow(msg);
    auto *bb = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    bb->button(QDialogButtonBox::Ok)->setText(QObject::tr("Sign in"));
    f->addRow(bb);
    QObject::connect(bb, &QDialogButtonBox::rejected, &d, &QDialog::reject);
    QObject::connect(bb, &QDialogButtonBox::accepted, &d, [&] {
        if ((!key->isChecked() && name->text().trimmed().isEmpty()) || pw->text().isEmpty()) {
            msg->setText(QObject::tr("Fill in both."));
            return;
        }
        QStringList args{QStringLiteral("login")};
        if (key->isChecked())
            args << QStringLiteral("--key");
        else
            args << name->text().trimmed();
        bb->setEnabled(false);
        msg->setText(QObject::tr("Signing in…"));
        runRemoteJob(&d, args, pw->text().toUtf8() + '\n', 30000, [&](const RemoteJobResult &r) {
            bb->setEnabled(true);
            if (r.ok)
                d.accept();
            else
                msg->setText(r.message);
        });
    });
    pw->setFocus();
    return d.exec() == QDialog::Accepted;
}

} // namespace tb
