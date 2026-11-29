// SPDX-License-Identifier: EUPL-1.2
#include "migrate.h"
#include "schema.h"

namespace tb {

namespace {

// Step N upgrades schema N to N + 1. Schema 0 is a file written before the
// key existed.
QList<Migration> builtinSteps()
{
    return {
        {0, QStringLiteral("add the schema key"), [](QJsonObject &, QStringList *) {}},
    };
}

struct Table {
    QList<Migration> steps = builtinSteps();
    int current = kSchemaVersion;
};

Table &table()
{
    static Table t;
    return t;
}

} // namespace

int currentSchema() { return table().current; }

int schemaOf(const QJsonObject &doc)
{
    const QJsonValue v = doc.value(QLatin1String("schema"));
    return v.isDouble() ? v.toInt() : 0;
}

std::optional<MigrateResult> migrateDocument(QJsonObject &doc, QString *err)
{
    MigrateResult r;
    r.from = schemaOf(doc);
    r.to = currentSchema();
    if (r.from > r.to) {
        if (err)
            *err = QStringLiteral("trebucket.json has schema %1, made by a newer trebucket; this one reads up to %2")
                       .arg(r.from)
                       .arg(r.to);
        return std::nullopt;
    }
    if (r.from == r.to)
        return r;
    QJsonObject out = doc;
    for (int s = r.from; s < r.to; ++s) {
        const Migration *step = nullptr;
        for (const Migration &m : table().steps)
            if (m.from == s)
                step = &m;
        if (!step) {
            if (err)
                *err = QStringLiteral("no migration from schema %1 to %2").arg(s).arg(s + 1);
            return std::nullopt;
        }
        r.notes << QStringLiteral("%1 -> %2: %3").arg(s).arg(s + 1).arg(step->summary);
        if (step->apply)
            step->apply(out, &r.notes);
        out.insert(QStringLiteral("schema"), s + 1);
    }
    doc = out;
    return r;
}

void setMigrationsForTest(const QList<Migration> &steps, int current)
{
    table().steps = builtinSteps() + steps;
    table().current = current;
}

void resetMigrationsForTest() { table() = Table(); }

} // namespace tb
