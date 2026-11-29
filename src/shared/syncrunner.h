// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "core/localcopy.h"

#include <QObject>
#include <QPointer>
#include <QThread>

class QProcess;
class QThread;
class QTimer;

namespace tb {

// The local copy's full sync (core/localcopy.h) on a worker thread, every
// minute and on demand, for the window, the kiosk and `trebucket serve`.
// Does nothing while localCopyEnabled() is false. Each run also sends what
// remote games queued for their server (`trebucket remote sync`, a child
// process) when there is something.
class SyncRunner : public QObject {
    Q_OBJECT
public:
    explicit SyncRunner(QObject *parent = nullptr, int intervalMs = 60 * 1000);
    // Waits up to 10 s for a running sync; one stuck on a mount that died
    // under it is left to the exit.
    ~SyncRunner() override;

    // Starts the timer and syncs now.
    void start();
    // Holds the timer off (resolving a conflict takes the sync lock).
    void pause();
    bool busy() const { return m_thread; }

public Q_SLOTS:
    // Syncs now; while one runs, once more after it.
    void run();

Q_SIGNALS:
    void finished(const tb::SyncReport &report);
    // A `remote sync` ended; `pending`: something still waits.
    void remoteFinished(bool pending);

private:
    void runRemote();

    QTimer *m_timer = nullptr;
    QPointer<QThread> m_thread;
    QPointer<QProcess> m_remote;
    bool m_again = false;
};

} // namespace tb
