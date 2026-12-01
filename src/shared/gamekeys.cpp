// SPDX-License-Identifier: EUPL-1.2
#include "shared/gamekeys.h"

#include "core/util.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLocale>
#include <QSet>
#include <QTimer>
#include <QUrl>

#include <cstdio>

namespace tb {

namespace {

constexpr int kStepGapMs = 200;      // between pausing, the keys and resuming
constexpr int kWatchEveryMs = 250;   // a save's file is looked for this often
constexpr int kWatchTries = 60;      // for 15 s

} // namespace

GameKeys::GameKeys(QObject *parent) : QObject(parent), m_thumbDir(runtimeDir() + QStringLiteral("/kiosk-thumbnails")) {}

StateControls GameKeys::controlsOf(const SessionInfo &s)
{
    return s.controls.isEmpty() ? StateControls() : parseStateControls(s.controls);
}

void GameKeys::setSessions(const QList<SessionInfo> &sessions)
{
    bool wanted = false;
    m_alive.clear();
    for (const SessionInfo &s : sessions) {
        m_alive << s.pid;
        const StateControls c = controlsOf(s);
        wanted = wanted || c.hasStates() || c.pauses();
    }
    for (auto it = m_paused.begin(); it != m_paused.end();)
        it = m_alive.contains(it.key()) ? std::next(it) : m_paused.erase(it);
    for (auto it = m_slot.begin(); it != m_slot.end();)
        it = m_alive.contains(it.key()) ? std::next(it) : m_slot.erase(it);
    if (m_typist)
        return;
    if (wanted && !m_keyboard.isOpen()) {
        m_keyboardError.clear();
        if (!m_keyboard.open(&m_keyboardError))
            std::fprintf(stderr, "trebucket: kiosk: no keys for save states and pause: %s\n", qPrintable(m_keyboardError));
    } else if (!wanted && m_keyboard.isOpen()) {
        m_keyboard.close();
    }
}

bool GameKeys::type(const QStringList &keys)
{
    if (keys.isEmpty())
        return true;
    if (m_typist) {
        m_typist(keys);
        return true;
    }
    if (!m_keyboard.isOpen())
        return false;
    QString e;
    const QList<QList<int>> combos = parseQuitKeys(keys, &e);
    if (combos.isEmpty())
        return false;
    m_keyboard.type(combos);
    return true;
}

void GameKeys::typeSteps(QList<QStringList> steps, std::function<void()> done)
{
    while (!steps.isEmpty() && steps.first().isEmpty())
        steps.removeFirst();
    if (steps.isEmpty()) {
        if (done)
            done();
        return;
    }
    type(steps.takeFirst());
    QTimer::singleShot(kStepGapMs, this, [this, steps, done] { typeSteps(steps, done); });
}

void GameKeys::pause(const SessionInfo &s)
{
    const StateControls c = controlsOf(s);
    if (!c.pauses() || m_paused.contains(s.pid))
        return;
    if (type(c.pauseKeys))
        m_paused.insert(s.pid, true);
}

void GameKeys::resume(const SessionInfo &s)
{
    if (!m_paused.contains(s.pid))
        return;
    m_paused.remove(s.pid);
    type(controlsOf(s).pauseKeys);
}

void GameKeys::forget(qint64 pid)
{
    m_paused.remove(pid);
}

QString GameKeys::whenText(const QDateTime &t, const QDateTime &now)
{
    const QLocale l;
    const QString time = l.toString(t.time(), QStringLiteral("HH:mm"));
    const qint64 days = t.date().daysTo(now.date());
    if (days == 0)
        return tr("Today %1").arg(time);
    if (days == 1)
        return tr("Yesterday %1").arg(time);
    if (t.date().year() == now.date().year())
        return l.toString(t.date(), QStringLiteral("d MMM"));
    return l.toString(t.date(), QStringLiteral("d MMM yyyy"));
}

QVariantMap GameKeys::slotList(const SessionInfo &s)
{
    const StateControls c = controlsOf(s);
    QVariantList rows;
    QSet<QString> pictures;
    const QDateTime now = QDateTime::currentDateTime();
    for (int n = 1; n <= c.slots; ++n) {
        QVariantMap row{{QStringLiteral("slot"), n}};
        const auto f = c.files.isEmpty() ? std::nullopt : findSlotFile(s.root, c.files, n);
        row.insert(QStringLiteral("used"), f.has_value());
        row.insert(QStringLiteral("when"), f ? whenText(f->modified.toLocalTime(), now) : QString());
        row.insert(QStringLiteral("time"), f ? double(f->modified.toMSecsSinceEpoch()) : 0.0);
        QString image;
        if (f && !c.thumbnail.isEmpty())
            image = slotThumbnail(*f, c.thumbnail, m_thumbDir);
        if (!image.isEmpty())
            pictures.insert(QFileInfo(image).fileName());
        row.insert(QStringLiteral("image"), image.isEmpty() ? QString() : QUrl::fromLocalFile(image).toString());
        rows << row;
    }
    // Only the pictures of the slots now are kept.
    if (c.thumbnail.startsWith(QLatin1String("zip:")))
        for (const QString &name : QDir(m_thumbDir).entryList(QDir::Files))
            if (!pictures.contains(name))
                QFile::remove(m_thumbDir + QLatin1Char('/') + name);
    return {{QStringLiteral("slots"), rows}, {QStringLiteral("known"), !c.files.isEmpty()}};
}

void GameKeys::act(const SessionInfo &s, bool save, int slot)
{
    const StateControls c = controlsOf(s);
    if (!c.hasStates() || slot < 1 || slot > c.slots)
        return;
    if (!m_typist && !m_keyboard.isOpen()) {
        Q_EMIT said(tr("Cannot type into the game: %1").arg(m_keyboardError.isEmpty() ? tr("no keyboard") : m_keyboardError), true);
        return;
    }
    QList<QStringList> steps;
    bool paused = m_paused.contains(s.pid);
    if (paused && !c.whilePaused) {
        steps << c.pauseKeys;
        paused = false;
    }
    int current = m_slot.value(s.pid, c.start);
    steps << stateKeys(c, save, slot, &current);
    if (c.relative())
        m_slot.insert(s.pid, current);
    if (paused)
        steps << c.pauseKeys;
    m_paused.remove(s.pid);
    const auto before = save && !c.files.isEmpty() ? findSlotFile(s.root, c.files, slot) : std::nullopt;
    const qint64 pid = s.pid;
    const QString root = s.root, files = save ? c.files : QString();
    typeSteps(steps, [this, pid, root, files, slot, before] {
        if (!files.isEmpty())
            watchSave(pid, root, files, slot, before, kWatchTries);
    });
}

void GameKeys::watchSave(qint64 pid, const QString &root, const QString &files, int slot,
                         const std::optional<SlotFile> &before, int triesLeft)
{
    if (!m_alive.contains(pid))
        return;
    const auto now = findSlotFile(root, files, slot);
    if (now && (!before || now->path != before->path || now->modified > before->modified)) {
        Q_EMIT said(tr("Saved to slot %1").arg(slot), false);
        return;
    }
    if (triesLeft <= 0) {
        Q_EMIT said(tr("Saving failed: slot %1 did not change").arg(slot), true);
        return;
    }
    QTimer::singleShot(kWatchEveryMs, this,
                       [this, pid, root, files, slot, before, triesLeft] { watchSave(pid, root, files, slot, before, triesLeft - 1); });
}

} // namespace tb
