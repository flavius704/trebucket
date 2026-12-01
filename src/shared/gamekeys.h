// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "core/quitkeys.h"
#include "core/savestates.h"
#include "core/supervisor.h"

#include <QHash>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <functional>
#include <optional>

namespace tb {

// The kiosk's save states and pause (core/savestates.h): keys typed into
// the running game through a uinput keyboard of the kiosk's own (made while
// a game that has them runs, so the display server knows it by the time it
// is typed on). The pause key is a toggle, so whether the game was paused
// here is kept, per session; with select, so is the emulator's slot.
// Everything is typed to whatever has the focus: the kiosk hands it to the
// game first.
class GameKeys : public QObject {
    Q_OBJECT
public:
    explicit GameKeys(QObject *parent = nullptr);

    // What would be typed goes here instead (tests).
    void setTypistForTest(std::function<void(const QStringList &)> f) { m_typist = std::move(f); }
    // The picture cache (zip thumbnails); default runtimeDir()/kiosk-thumbnails.
    void setThumbnailDir(const QString &dir) { m_thumbDir = dir; }

    static StateControls controlsOf(const SessionInfo &s);
    // The running sessions: the keyboard is there while one has controls;
    // what was kept about the others is dropped.
    void setSessions(const QList<SessionInfo> &sessions);

    // PS over the game: types pauseKeys unless it is paused already.
    void pause(const SessionInfo &s);
    bool isPaused(qint64 pid) const { return m_paused.contains(pid); }
    // Back to the game (which has the focus): types pauseKeys if paused here.
    void resume(const SessionInfo &s);
    // Stopping: a paused game is not resumed.
    void forget(qint64 pid);

    // The slots for the menu: {slots: [{slot, used, when, time, image}], known}
    // (known: from saveStates.files; when: "Today 14:05", "22 Nov"...;
    // time: ms since the epoch, 0 when unused; image: a file URL or empty).
    QVariantMap slotList(const SessionInfo &s);
    // Saves to (or loads) `slot`, the game having the focus: resumes first
    // unless whilePaused, types the keys, resumes after if still paused.
    // A save with files is watched for, then said() tells how it went.
    void act(const SessionInfo &s, bool save, int slot);

    // "Today 14:05", "Yesterday 09:12", "22 Nov", "3 Mar 2025".
    static QString whenText(const QDateTime &t, const QDateTime &now);

Q_SIGNALS:
    // For the toast, over the game if it is in front.
    void said(const QString &text, bool error);

private:
    bool type(const QStringList &keys);
    void typeSteps(QList<QStringList> steps, std::function<void()> done);
    void watchSave(qint64 pid, const QString &root, const QString &files, int slot,
                   const std::optional<SlotFile> &before, int triesLeft);

    QuitKeyboard m_keyboard;
    QString m_keyboardError;
    std::function<void(const QStringList &)> m_typist;
    QString m_thumbDir;
    QHash<qint64, bool> m_paused;
    QHash<qint64, int> m_slot;
    QList<qint64> m_alive;
};

} // namespace tb
