// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QString>

namespace tb {

class Game;
struct Link;

// The local file a `links` entry of a game is: a file in the game folder as
// it is, a packed one (`archive`) extracted to the cache on first use, keyed
// by the archive's identity so a rebuilt archive is extracted afresh.
// Blocking (a solid 7z block can take a while): call it off the GUI thread.
// Empty with why when there is none (a web link, a missing file).
QString linkFile(const Game &g, const Link &link, QString *err);

// What a link holds, for a viewer: "pdf", "text" (plain text, Markdown),
// "image", "web" (has a scheme) or "other" (.doc, .rtf…).
QString linkKind(const Link &link);

// A text document's contents: UTF-8 when it is valid UTF-8, else the
// legacy code page its bytes look like (Cyrillic → Windows-1251, else
// Windows-1252, Latin-1 when Qt has neither). At most `maxBytes` are read.
QString readTextDocument(const QString &path, qint64 maxBytes = 4 * 1024 * 1024);

} // namespace tb
