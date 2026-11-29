// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QDateTime>
#include <QList>
#include <QString>

#include <functional>
#include <optional>

namespace tb {

// A floppy disk image: .ima, .imd, or an .img that holds no CD (.img is
// both; one of 4 MiB or less with no ISO 9660 descriptor is a floppy).
bool isFloppyImageName(const QString &path);   // .ima, .imd, .img
bool isFloppyImage(const QString &path);       // by name, and content for .img

// The disk's sectors in cylinder, head and sector-number order, as a .ima
// holds them. For an ImageDisk (.imd) file compressed sectors are expanded
// and sectors the file has no data for are zeros, counted in *missing.
std::optional<QByteArray> floppySectors(const QString &path, QString *why, int *missing = nullptr);

// "floppy-sha256:" and the SHA-256 of floppySectors(): an .img, a .ima
// and an .imd of one disk have the same hash.
std::optional<QString> floppyHash(const QString &path, QString *why, int *missing = nullptr);

// The files of a FAT12 or FAT16 file system: long (VFAT) names if there
// are any, else 8.3 names; deleted entries and the volume label left out.
// Folders come before what they hold.
struct FatEntry {
    QString path;            // '/'-separated
    bool dir = false;
    QByteArray data;
    QDateTime mtime;         // local time, as DOS kept it; invalid if none
};
struct FatVolume {
    QString label;           // the volume label, if it has one
    QList<FatEntry> entries;
};
std::optional<FatVolume> fatVolume(const QByteArray &sectors, QString *why);

// A floppy drive: a PC drive (/dev/fd0) or a USB one, a removable disk
// of 2.88 MB or less.
struct FloppyDrive {
    QString device;          // /dev/fd0, /dev/sdb
    QString name;            // "Floppy drive A: (/dev/fd0)", "TEAC FD-05PUB (/dev/sdb)"
};

class FloppyAccess {
public:
    virtual ~FloppyAccess();
    virtual QList<FloppyDrive> drives() = 0;
    // The disk in `device`, into `dest`: as many sectors as its boot sector
    // says, else as the drive reports. A sector that cannot be read after
    // the drive's own retries is written as zeros and counted in *bad.
    virtual bool read(const QString &device, const QString &dest, int *bad,
                      const std::function<void(qint64 done, qint64 total)> &progress, QString *why) = 0;
};

// The system's drives, read through the kernel.
class SystemFloppies : public FloppyAccess {
public:
    QList<FloppyDrive> drives() override;
    bool read(const QString &device, const QString &dest, int *bad,
              const std::function<void(qint64, qint64)> &progress, QString *why) override;
};

} // namespace tb
