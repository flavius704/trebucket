// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QByteArray>
#include <QJsonValue>
#include <QString>
#include <QStringList>
#include <functional>

class QObject;

namespace tb {

struct RemoteJobResult {
    bool ok = false;
    QJsonValue out;         // the JSON on stdout
    QString code;           // on failure: the CLI's error code ("unreachable", "remote", …, "timeout")
    QString message;
    int exitCode = -1;
};

// Runs `trebucket remote ARGS --json` in a child process (the remote client
// blocks on the network) for the window and the kiosk. `input` goes to its
// stdin (a password). `done` runs in `ctx`'s thread, not at all once `ctx`
// is gone. timeoutMs > 0 kills the child after that long ("timeout").
void runRemoteJob(QObject *ctx, const QStringList &args, const QByteArray &input, int timeoutMs,
                  const std::function<void(const RemoteJobResult &)> &done);

} // namespace tb
