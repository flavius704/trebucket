// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QJsonObject>
#include <QObject>
#include <QString>
#include <functional>

namespace tb {

// A Model Context Protocol server. JSON-RPC 2.0: initialize, ping,
// tools/list, tools/call. Every tool runs this program's CLI with --json in
// a child process, so the server holds no library state of its own and sees
// changes made elsewhere at once.
//
// Transports:
//  - stdio (`trebucket mcp`): newline-delimited JSON on stdin/stdout. Works
//    over `ssh host trebucket mcp`.
//  - HTTP: `trebucket serve` (serve/serve.h) passes POST /mcp to handle().
class McpServer : public QObject {
public:
    explicit McpServer(QObject *parent = nullptr);
    ~McpServer() override;

    // Handles one JSON-RPC message. `reply` is called once with the response
    // for a request, never for a notification. Returns false for a
    // notification (or a response), true for a request. `profile`: the
    // profile tools act as when they are not given one (the client's login).
    bool handle(const QJsonValue &msg, const std::function<void(const QJsonObject &)> &reply,
                const QString &profile = QString());

    // Reads stdin until EOF; calls `done` when stdin is closed and every
    // pending request is answered.
    void serveStdio(const std::function<void()> &done);

private:
    void callTool(const QString &name, QJsonObject args, const QString &profile,
                  const std::function<void(const QJsonObject &)> &result);

    QByteArray m_stdinBuf;
    int m_pending = 0;
    bool m_stdinClosed = false;
    std::function<void()> m_stdioDone;
};

// Whether this build has the MCP server (TREBUCKET_MCP).
bool mcpBuiltIn();

// The CLI entry point: stdio.
int runMcpStdio();

// The text given to clients in `initialize`, and in the Settings dialog.
QString mcpClaudeCommand(const QString &url, const QString &key);

} // namespace tb
