// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QByteArray>
#include <QFile>
#include <QString>
#include <optional>

namespace tb {

// BPS binary patches (byuu's format, as made by Flips and beat): one file's
// changes, with the CRC32 of the source, the target and the patch itself.
// A patch is applied only to the exact file it was made from, and the
// result is checked before it replaces anything.

quint32 crc32(const char *data, qsizetype len, quint32 crc = 0);
inline quint32 crc32(const QByteArray &b) { return crc32(b.constData(), b.size()); }

bool isBpsPath(const QString &path);  // ends in .bps (any case)

struct BpsInfo {
    qint64 sourceSize = 0;
    qint64 targetSize = 0;
    quint32 sourceCrc = 0;
    quint32 targetCrc = 0;
    QByteArray metadata;
};

// Parses the header and trailer and checks the patch's own CRC.
std::optional<BpsInfo> bpsInfo(const QByteArray &patch, QString *err);
std::optional<BpsInfo> bpsInfoFile(const QString &path, QString *err);

// Checks the source size and CRC, applies, and checks the target's size and CRC.
std::optional<QByteArray> bpsApply(const QByteArray &patch, const QByteArray &source, QString *err);

// Whether `patch` applied to `source` gives exactly `target`, without
// making the result: for checking a patch just made from two big files.
bool bpsReproduces(const QByteArray &patch, const uchar *source, qint64 sourceSize, const uchar *target,
                   qint64 targetSize, QString *err);

// Search: greedy, with source and target copies found through a hash of
// 8-byte runs; it finds moved data, and needs about 4 bytes of memory per
// byte of the two files. Linear: compares the files at the same offsets
// (SourceRead where they match, the target's bytes where not), for changes
// made in place, at any size. Auto: Search up to kBpsSearchMax, Linear
// above it, or for two files of the same size over kBpsSearchMax / 8.
enum class BpsMethod { Auto, Search, Linear };
constexpr qint64 kBpsSearchMax = qint64(512) << 20;
constexpr qint64 kBpsMaxFile = qint64(1) << 40;   // what a patch's header may say
bool bpsLinearFor(qint64 sourceSize, qint64 targetSize);   // what Auto picks
QByteArray bpsMake(const QByteArray &source, const QByteArray &target, BpsMethod method = BpsMethod::Auto);
QByteArray bpsMake(const uchar *source, qint64 sourceSize, const uchar *target, qint64 targetSize,
                   BpsMethod method = BpsMethod::Auto);

// A file mapped into memory to read, so a big one is not copied into RAM.
class MappedFile {
public:
    bool open(const QString &path, QString *err);
    const uchar *data() const { return m_data; }
    qint64 size() const { return m_size; }
private:
    QFile m_file;
    const uchar *m_data = nullptr;
    qint64 m_size = 0;
};

// Applies the patch file `patch` to the file `rel` under `dir`, matching
// `rel` regardless of case. The file is replaced atomically and keeps its
// permissions; both are mapped, so a big file is not read into memory; a patch made from an empty source may create it. On success
// `*written` is the work-dir path as spelled on disk.
bool bpsApplyFile(const QString &patch, const QString &dir, const QString &rel, QString *written, QString *err);

// `rel` under `dir` with every existing part spelled as on disk (any case);
// missing parts as written.
QString foldCase(const QString &dir, const QString &rel);

} // namespace tb
