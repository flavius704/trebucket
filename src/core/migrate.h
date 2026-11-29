// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>
#include <functional>
#include <optional>

namespace tb {

// trebucket.json carries "schema": N. When the format changes in a way an
// older file would be read wrongly, kSchemaVersion goes up by one and a step
// from N-1 to N is added here; files are then upgraded in memory as they are
// read, written back with the current schema whenever trebucket saves them,
// and rewritten in place by `trebucket migrate`. A file with a newer schema
// than this build knows is refused rather than half-understood.

struct Migration {
    int from = 0;                 // upgrades schema `from` to `from + 1`
    QString summary;              // one line for `migrate`
    std::function<void(QJsonObject &doc, QStringList *notes)> apply;
};

// The schema written by this build (kSchemaVersion unless a test overrode it).
int currentSchema();
// The schema of a document; 0 when the key is missing.
int schemaOf(const QJsonObject &doc);

struct MigrateResult {
    int from = 0;
    int to = 0;
    QStringList notes;  // what changed, one line per step or detail
    bool changed() const { return from != to; }
};

// Upgrades `doc` to currentSchema(). Fails, leaving `doc` alone, when the
// document is newer than this build.
std::optional<MigrateResult> migrateDocument(QJsonObject &doc, QString *err);

void setMigrationsForTest(const QList<Migration> &steps, int current);
void resetMigrationsForTest();

} // namespace tb
