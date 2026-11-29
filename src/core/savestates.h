// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "schema.h"

#include <QDateTime>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>
#include <optional>

namespace tb {

struct LibInfo;
struct Version;

// Save states and pausing from the kiosk's PS menu, on keys typed into the
// emulator (core/quitkeys.h's keyboard). A version, or a shared library it
// takes (lib.json), can have:
//
//   "saveStates": {
//       "slots": 10,
//       "save": ["ctrl+f{n}"],    key combinations typed in order: {n} is
//       "load": ["f{n}"],         the slot (1..slots), {i} the slot from 0;
//                                 or one list per slot
//       "select": {"next": "f3", "previous": "shift+f3", "start": 1},
//                                 for emulators with relative slot keys
//                                 only: save/load act on the current slot,
//                                 which trebucket counts from start
//       "whilePaused": true,      the emulator acts on them while paused
//       "files": "sstates/*.{n:02}.p2s",
//                                 the state files, a glob in the game's tree
//                                 ({n:02}: zero-padded to 2 digits)
//       "thumbnail": "zip:Screenshot.png" | "sidecar:.jpg"
//   },
//   "pauseKeys": ["pause"],       typed when the menu opens over the game and
//                                 when it goes back (a toggle)
//   "pause": "focus"              the emulator pauses itself when it loses
//                                 the focus: nothing is typed
//
// The version's own keys win over its libraries', a later layer's over an
// earlier one's. saveStates merges per field; false turns it off, and an
// empty pauseKeys turns pausing off.
QJsonObject stateControls(const Version &v, const QList<LibInfo> &libs);
QJsonObject stateControls(const Version &v);   // the libraries from versionLibs(v)

struct StateControls {
    int slots = 0;                   // 0: no save states
    QList<QStringList> save, load;   // per slot (slot - 1); with select one, for the current slot
    QString next, previous;          // select
    int start = 1;                   // select: the emulator's slot at launch
    bool whilePaused = false;
    QString files, thumbnail;
    QStringList pauseKeys;           // empty: nothing to type
    bool pauseOnFocus = false;
    bool hasStates() const { return slots > 0; }
    bool relative() const { return !next.isEmpty(); }
    bool pauses() const { return !pauseKeys.isEmpty() && !pauseOnFocus; }
};
// Problems go to `issues` (paths below `path`); what is wrong is left out.
StateControls parseStateControls(const QJsonObject &controls, Issues *issues = nullptr, const QString &path = QString());
// The key combinations that save to (or load from) `slot`: with select, the
// moves from *current first, and *current becomes `slot`.
QStringList stateKeys(const StateControls &c, bool save, int slot, int *current);
// `files` or a key with {n}, {i}, {n:0W} filled in.
QString fillSlot(const QString &templ, int slot);

struct SlotFile {
    QString path;
    QDateTime modified;
};
// The newest file matching `files` for `slot` under `root` (without case).
std::optional<SlotFile> findSlotFile(const QString &root, const QString &files, int slot);
// The picture of a state (`thumbnail` as above): a sidecar file, or the zip
// entry extracted into `cacheDir`. Empty if there is none.
QString slotThumbnail(const SlotFile &f, const QString &thumbnail, const QString &cacheDir);

} // namespace tb
