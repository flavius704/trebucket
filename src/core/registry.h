// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QByteArray>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <optional>

namespace tb {

// The Windows registry of a Wine prefix, read from the files wineserver
// writes (user.reg = HKEY_CURRENT_USER, system.reg = HKEY_LOCAL_MACHINE),
// and sets of changes to it as .reg files (regedit's format), for
// wine.registryCapture: what a game changes in the registry is saved to its
// data dir and imported before the next launch.
//
// Key paths are full and use the long root names (HKEY_CURRENT_USER\…);
// maps are keyed by the lower-case path or value name, since the registry
// ignores case.

struct RegValue {
    QString name;        // as spelled; empty = the key's default value (@)
    quint32 type = 1;    // REG_SZ 1, REG_EXPAND_SZ 2, REG_BINARY 3, REG_DWORD 4, REG_MULTI_SZ 7, …
    QByteArray data;     // as Windows has it: strings are UTF-16LE with their terminator
    bool remove = false; // in a patch: delete the value ("name"=-)

    bool sameAs(const RegValue &o) const { return type == o.type && data == o.data; }
    static RegValue string(const QString &name, const QString &s, quint32 type = 1);
    static RegValue dword(const QString &name, quint32 v);
};

struct RegKey {
    QString path;                    // full, as spelled
    QMap<QString, RegValue> values;  // by lower-case name
};

// A whole registry (or the part of one that was read).
struct RegTree {
    QMap<QString, RegKey> keys;      // by lower-case path
    RegKey &key(const QString &path);  // created if missing
    const RegKey *find(const QString &path) const;
};

// A set of changes, as a .reg file holds them: keys deleted (with what is
// below them), then keys created or changed with the values set or deleted.
struct RegPatch {
    QStringList deletedKeys;         // full paths, as spelled
    QMap<QString, RegKey> keys;      // by lower-case path
    bool isEmpty() const { return deletedKeys.isEmpty() && keys.isEmpty(); }
    int valueCount() const;
    // Keys it touches: deleted ones and those with values or created empty.
    QStringList keyPaths() const;
};

// Reads a registry file written by wineserver into `into`; its keys are
// put under `root` (HKEY_CURRENT_USER or HKEY_LOCAL_MACHINE).
bool readWineRegistryFile(const QString &file, const QString &root, RegTree &into, QString *err = nullptr);
// user.reg and system.reg of a prefix (or of a folder holding copies).
std::optional<RegTree> readWinePrefixRegistry(const QString &dir, QString *err = nullptr);

// regedit's format ("Windows Registry Editor Version 5.00" or REGEDIT4;
// UTF-16LE with a BOM, UTF-8 or ASCII). Root names may be short (HKCU,
// HKLM, HKCR = HKLM\Software\Classes).
std::optional<RegPatch> readRegFile(const QString &file, QString *err = nullptr);
std::optional<RegPatch> parseRegText(const QString &text, QString *err = nullptr);
// Writes the patch for `wine regedit /S`: ASCII, or UTF-16LE with a BOM
// when a name or string needs it. Strings with control characters are
// written as hex(1), other types as dword/hex/hex(N).
QString regText(const RegPatch &p);
bool writeRegFile(const QString &file, const RegPatch &p, QString *err = nullptr);

// A key as written in a game's json (HKCU\Software\Studio, HKEY_LOCAL_MACHINE\…)
// in the long form, lower case, without a trailing backslash; CurrentControlSet
// becomes ControlSet001 (where Wine keeps it). nullopt with `why` for an
// unknown root.
std::optional<QString> normalizeRegKey(const QString &key, QString *why = nullptr);

// Which keys a capture covers.
struct RegFilter {
    enum Mode { Off, All, Listed };
    Mode mode = Off;
    QStringList keys;     // normalized; Listed: these keys and below
    QStringList ignore;   // normalized; never captured
    // From wine.registryCapture / registryKeys / registryIgnore; keys that do
    // not normalize are dropped (validate reports them).
    static RegFilter from(const QString &mode, const QStringList &keys, const QStringList &ignore);
    // `path` lower case. In All mode a built-in list of keys Wine itself
    // keeps changing (devices, fonts, drives…) is left out too. A key under
    // HKLM\Software matches its Wow6432Node twin and the other way round.
    bool matches(const QString &path) const;
    // The built-in list (lower case).
    static const QStringList &noise();
};

// What changed from `before` to `after` in the keys `f` covers.
RegPatch diffRegistry(const RegTree &before, const RegTree &after, const RegFilter &f);

// The patch that puts everything `touched` touches back as `baseline` has
// it: keys created or deleted are deleted and rebuilt from the baseline;
// values are set back or deleted. Applying it and then a capture gives the
// baseline plus that capture, whatever capture was imported before.
RegPatch undoPatch(const RegTree &baseline, const QList<RegPatch> &touched);

} // namespace tb
