// SPDX-License-Identifier: EUPL-1.2
// Built with -DTREBUCKET_MCP=OFF: the MCP server is left out (`trebucket
// mcp` fails, `trebucket serve` answers /mcp with 501).
#include "mcp.h"

#include <cstdio>

namespace tb {

namespace {
QString offMessage() { return QStringLiteral("this trebucket was built without MCP support (TREBUCKET_MCP=OFF)"); }
} // namespace

McpServer::McpServer(QObject *parent) : QObject(parent) {}
McpServer::~McpServer() = default;
bool McpServer::handle(const QJsonValue &, const std::function<void(const QJsonObject &)> &, const QString &)
{
    return false;
}
void McpServer::serveStdio(const std::function<void()> &done) { done(); }

bool mcpBuiltIn() { return false; }

int runMcpStdio()
{
    std::fprintf(stderr, "trebucket: %s\n", offMessage().toUtf8().constData());
    return 1;
}

QString mcpClaudeCommand(const QString &, const QString &) { return offMessage(); }

} // namespace tb
