// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QString>
#include <QStringList>

namespace tb {

// Case-insensitive glob matching on '/'-separated relative paths.
//   *   any run of characters except '/'
//   **  any run of characters including '/'
//   ?   one character except '/'
//   [..] character class ([!..] negates)
// A pattern without '/' matches the last path component at any depth
// ("*.log" matches "a/b/x.LOG"). A pattern ending in "/**" also matches the
// directory itself ("Save/**" matches "Save").
bool globMatch(const QString &pattern, const QString &path);
bool globMatchAny(const QStringList &patterns, const QString &path);
// Returns an error message for a malformed pattern, or an empty string.
QString globError(const QString &pattern);

} // namespace tb
