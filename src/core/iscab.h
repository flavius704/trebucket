// SPDX-License-Identifier: EUPL-1.2 AND MIT
//
// InstallShield cabinets: the data1.hdr + data1.cab, data2.cab... sets of
// InstallShield 5 and later (signature "ISc("). Not Microsoft's MSCF
// cabinets, which libarchive reads. See iscab.cpp for the credit.
#pragma once

#include "archive.h"

#include <QList>
#include <QString>
#include <QStringList>

#include <functional>
#include <memory>

class QIODevice;

namespace tb {

// Whether the file starts like an InstallShield cabinet or its header.
bool isIsCab(const QString &path);

// The files of the set `path` (any of them) belongs to, as they exist
// beside it: the header (data1.hdr) and the volumes (data1.cab,
// data2.cab... up to the first missing number), names matched regardless
// of case. Empty when there is no volume 1.
QStringList isCabSet(const QString &path);

struct IsCabEntry {
    int index = 0;
    QString path;      // "<file group>/<directory>/<name>", as stored, / separated
    qint64 size = 0;
};

class IsCab
{
public:
    IsCab();
    ~IsCab();
    IsCab(const IsCab &) = delete;
    IsCab &operator=(const IsCab &) = delete;

    bool open(const QString &path, QString *err);
    int majorVersion() const;
    // The files of every file group, in the cabinet's order. A file in two
    // groups is listed twice. Files in no group are not listed.
    QList<IsCabEntry> entries() const;
    // Writes file `index` to `out`. Fails on a short, corrupt or missing
    // volume, on a size mismatch, and (InstallShield 6 and later) on an MD5
    // mismatch. `progress` gets the bytes written so far.
    bool extract(int index, QIODevice *out, QString *err, const std::function<void(qint64)> &progress = {}) const;

    struct Impl;   // public for the reader in iscab.cpp

private:
    std::unique_ptr<Impl> d;
};

// Extracts every listed file to dest/<entry path>. Unsafe paths abort it.
ExtractResult extractIsCab(const QString &path, const QString &dest, const ArchiveLimits &limits,
                           const std::function<void(qint64 done, qint64 total)> &progress = {});

} // namespace tb
