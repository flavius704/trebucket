// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>
#include <optional>

namespace tb {

// Dot-separated paths into a JSON document. A segment selects an object key,
// a numeric array index, or - in an array of objects - the element whose "id"
// equals the segment ("versions.en.wine.binary"). An id wins over an index,
// and an id may have dots ("versions.1.3.label" is the version "1.3").
std::optional<QJsonValue> jsonGet(const QJsonValue &root, const QString &path, QString *err = nullptr);
// Sets (creating intermediate objects as needed). A null value with
// remove=true deletes the key/element instead.
bool jsonSet(QJsonObject &root, const QString &path, const QJsonValue &value, QString *err = nullptr,
             bool remove = false);

// Parses a CLI value: JSON if it parses (number, bool, null, quoted string,
// object, array), the raw string otherwise.
QJsonValue parseCliValue(const QString &text);

// RFC 7396 JSON merge patch.
QJsonValue mergePatch(const QJsonValue &target, const QJsonValue &patch);

// A list of {path, old, new} changes ("old"/"new" absent for added/removed).
QJsonArray jsonDiff(const QJsonValue &a, const QJsonValue &b, const QString &prefix = QString());

} // namespace tb
