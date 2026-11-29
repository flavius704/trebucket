// SPDX-License-Identifier: EUPL-1.2
#include "whoplaysdialog.h"

#include "core/profiles.h"
#ifdef TREBUCKET_HAVE_SDL
#include "pad/sdlreader.h"
#endif

#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QGridLayout>
#include <QInputDialog>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QVBoxLayout>

namespace tb {

namespace {

const QString kNewProfile = QStringLiteral("+new");

class WhoPlaysDialog : public QDialog {
public:
    WhoPlaysDialog(QWidget *parent, const QString &title, const Multiplayer &m)
        : QDialog(parent)
    {
        setWindowTitle(tr("Who is playing?"));
        auto *grid = new QGridLayout;
        grid->addWidget(new QLabel(tr("Profile"), this), 0, 1);
        grid->addWidget(new QLabel(tr("Gamepad"), this), 0, 2);
        for (int i = 0; i < m.maxPlayers; ++i) {
            Row r{new QComboBox(this), new QComboBox(this)};
            grid->addWidget(new QLabel(tr("Player %1").arg(i + 1), this), i + 1, 0);
            grid->addWidget(r.profile, i + 1, 1);
            grid->addWidget(r.pad, i + 1, 2);
            connect(r.profile, &QComboBox::activated, this, [this, i] { picked(i); });
            m_rows << r;
        }
        fillProfiles();
        // The profile in use plays first; the rest of the rows wait.
        if (!m_rows.isEmpty())
            if (const int at = m_rows[0].profile->findData(currentProfile()); at >= 0)
                m_rows[0].profile->setCurrentIndex(at);

        auto *buttons = new QDialogButtonBox(this);
        QPushButton *start = buttons->addButton(tr("Start"), QDialogButtonBox::AcceptRole);
        start->setDefault(true);
        QPushButton *alone = buttons->addButton(tr("I'm playing alone"), QDialogButtonBox::ActionRole);
        buttons->addButton(QDialogButtonBox::Cancel);
        connect(start, &QPushButton::clicked, this, &WhoPlaysDialog::start);
        connect(alone, &QPushButton::clicked, this, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);

        auto *layout = new QVBoxLayout(this);
        auto *intro = new QLabel(tr("Up to %1 players can play %2 together. Saves and play time stay with the "
                                    "profile in use.").arg(m.maxPlayers).arg(title), this);
        intro->setWordWrap(true);
        layout->addWidget(intro);
        layout->addLayout(grid);
        layout->addWidget(buttons);

#ifdef TREBUCKET_HAVE_SDL
        auto *reader = new pad::SdlReader(this);
        connect(reader, &pad::SdlReader::added, this, [this, reader] {
            m_pads.clear();
            for (const pad::PadDevice &d : reader->devices())
                m_pads << Pad{d.key(), d.name};
            fillPads();
        });
        connect(reader, &pad::SdlReader::removed, this, [this, reader](quint32 gone) {
            m_pads.clear();
            for (const pad::PadDevice &d : reader->devices())
                if (d.id != gone)
                    m_pads << Pad{d.key(), d.name};
            fillPads();
        });
        reader->start(nullptr);
#endif
        fillPads();
    }

    QStringList players() const { return m_players; }

private:
    struct Row {
        QComboBox *profile, *pad;
    };
    struct Pad {
        QString key, name;
    };

    void fillProfiles()
    {
        const Profiles all = Profiles::loadOrEmpty();
        for (const Row &r : std::as_const(m_rows)) {
            const QString was = r.profile->currentData().toString();
            r.profile->clear();
            r.profile->addItem(tr("Nobody"), QString());
            for (const Profile &p : all.list)
                r.profile->addItem(p.local ? tr("%1 (local)").arg(p.displayName()) : p.displayName(), p.id);
            r.profile->addItem(tr("New local profile…"), kNewProfile);
            r.profile->setCurrentIndex(qMax(0, r.profile->findData(was)));
        }
    }

    void fillPads()
    {
        const Profiles all = Profiles::loadOrEmpty();
        for (const Row &r : std::as_const(m_rows)) {
            const QString was = r.pad->currentData().toString();
            r.pad->clear();
            r.pad->addItem(tr("As assigned"), QString());
            for (const Pad &p : std::as_const(m_pads)) {
                const Profile *owner = padOwner(all, p.key);
                r.pad->addItem(owner ? tr("%1 (%2)").arg(p.name, owner->displayName()) : p.name, p.key);
            }
            r.pad->setCurrentIndex(qMax(0, r.pad->findData(was)));
        }
    }

    void picked(int i)
    {
        if (m_rows[i].profile->currentData().toString() != kNewProfile)
            return;
        m_rows[i].profile->setCurrentIndex(0);
        const QString name = QInputDialog::getText(this, tr("New local profile"),
                                                   tr("Name (a Local profile has no password and no remote access):"))
                                 .simplified();
        if (name.isEmpty())
            return;
        const ProfileOp op = addProfile(name, QString(), false, QString(), false, true);
        if (!op.ok) {
            QMessageBox::warning(this, tr("New local profile"), op.error);
            return;
        }
        fillProfiles();
        m_rows[i].profile->setCurrentIndex(m_rows[i].profile->findData(op.profile.id));
    }

    void start()
    {
        QStringList ids, pads;
        for (const Row &r : std::as_const(m_rows)) {
            const QString id = r.profile->currentData().toString();
            const QString key = r.pad->currentData().toString();
            if (id.isEmpty())
                continue;
            if (ids.contains(id)) {
                QMessageBox::information(this, windowTitle(), tr("%1 is picked twice.").arg(r.profile->currentText()));
                return;
            }
            if (!key.isEmpty() && pads.contains(key)) {
                QMessageBox::information(this, windowTitle(), tr("%1 is picked twice.").arg(r.pad->currentText()));
                return;
            }
            ids << id;
            pads << key;
        }
        if (ids.isEmpty()) {
            QMessageBox::information(this, windowTitle(), tr("Pick who is playing, or play alone."));
            return;
        }
        for (qsizetype i = 0; i < ids.size(); ++i) {
            if (pads[i].isEmpty())
                continue;
            if (const QString why = usePadFor(pads[i], ids[i]); !why.isEmpty()) {
                QMessageBox::warning(this, windowTitle(), why);
                return;
            }
        }
        m_players = ids;
        accept();
    }

    QList<Row> m_rows;
    QList<Pad> m_pads;
    QStringList m_players;
};

} // namespace

std::optional<QStringList> askWhoPlays(QWidget *parent, const QString &title, const Multiplayer &m)
{
    WhoPlaysDialog d(parent, title, m);
    if (d.exec() != QDialog::Accepted)
        return std::nullopt;
    return d.players();
}

} // namespace tb
