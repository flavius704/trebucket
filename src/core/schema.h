// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <optional>

namespace tb {

constexpr int kSchemaVersion = 1;

// The JSON Schema (draft 2020-12) of trebucket.json, as printed by
// `trebucket schema`.
QJsonObject trebucketSchema();

struct Issue {
    enum Level { Error, Warning };
    Level level = Error;
    QString path;      // dot path, e.g. "versions.en.wine.arch"
    QString message;
    QJsonObject toJson() const;
};
using Issues = QList<Issue>;

// Validates `doc` against the schema. Supports the keywords the schema uses:
// type, enum, pattern, minLength, minItems, minimum, maximum, properties,
// required, additionalProperties, items, $ref (#/$defs/...).
Issues validateSchema(const QJsonObject &doc);

// Walking the schema one key at a time, for a projectile that assigns keys
// one by one. A node is a part of trebucketSchema().
QJsonObject schemaResolve(const QJsonObject &node);      // follows $ref
// What `key` of an object holds; nullopt if it cannot have that key.
std::optional<QJsonObject> schemaChild(const QJsonObject &node, const QString &key);
// What the items of a list hold; nullopt if `node` is not a list.
std::optional<QJsonObject> schemaItem(const QJsonObject &node);
// One value against one node, with `path` as the start of the issues' paths.
Issues validateValue(const QJsonValue &v, const QJsonObject &node, const QString &path = QString());

} // namespace tb
