// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "core/projectilerun.h"

#include <QElapsedTimer>
#include <QJsonArray>

// The projectile run's outside world as the command line sees it.
namespace tb::cli {

// Downloads over QtNetwork; needs a QCoreApplication.
class NetFetcher : public projectile::Fetcher {
public:
    bool get(const QString &url, const QString &dest, qint64 maxSize,
             const std::function<void(qint64, qint64)> &progress, QString *why) override;
};

// A person at a terminal: output on stdout, prompts on stderr, answers on
// stdin. With no terminal on stdin nobody is there to answer.
class TerminalHost : public projectile::Host {
public:
    TerminalHost();
    void say(const QString &line, bool fromScript) override;
    void progress(const QString &what, qint64 done, qint64 total) override;
    projectile::Answer ask(const projectile::Prompt &p) override;
    std::optional<QString> askFile(const QString &text) override;
    std::optional<QString> askDisc(const QString &text, const QList<projectile::DriveChoice> &drives,
                                   const QString &media) override;

private:
    void endProgress();
    bool m_interactive, m_showProgress;
    QString m_what;
    int m_pct = -1;
    bool m_open = false;
    QString m_plainWhat;   // without a terminal
    int m_plainStep = -1;
    QElapsedTimer m_plainSince;
};

// --json: keeps what was said for the final document; nobody is there.
class CollectingHost : public projectile::Host {
public:
    QJsonArray output;
    void say(const QString &line, bool fromScript) override;
    void progress(const QString &, qint64, qint64) override {}
    projectile::Answer ask(const projectile::Prompt &) override { return projectile::Answer::Nobody; }
    std::optional<QString> askFile(const QString &) override { return std::nullopt; }
};

// --events: one JSON document per line on stdout, answers as JSON lines on
// stdin ({"answer":true|false}, {"path":"..."}). This is how the window and
// the kiosk drive a run; end of input means nobody is there any more.
class EventHost : public projectile::Host {
public:
    void say(const QString &line, bool fromScript) override;
    void progress(const QString &what, qint64 done, qint64 total) override;
    projectile::Answer ask(const projectile::Prompt &p) override;
    std::optional<QString> askFile(const QString &text) override;
    std::optional<QString> askDisc(const QString &text, const QList<projectile::DriveChoice> &drives,
                                   const QString &media) override;
    std::optional<QString> askFolder(const QString &text) override;
    void end(const QJsonObject &report);

private:
    QJsonObject readReply();
    QString m_what;
    int m_pct = -1;
};

} // namespace tb::cli
