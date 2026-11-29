// SPDX-License-Identifier: EUPL-1.2
#include "archive.h"
#include "datastore.h"
#include "disc.h"
#include "floppy.h"
#include "game.h"
#include "glob.h"
#include "hash.h"
#include "settings.h"
#include "util.h"

#include <QDir>
#include <QCryptographicHash>
#include <QDirIterator>
#include <QFileInfo>
#include <QRegularExpression>
#include <QScopeGuard>

#include <archive.h>
#include <archive_entry.h>

#include <algorithm>
#include <memory>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace tb {

namespace {

// A disc image as libarchive wants it: the 2048 bytes of each sector of the
// data track, one after another.
struct DiscStream {
    int fd = -1;
    DiscLayout l;
    qint64 pos = 0;          // in the 2048-byte view
    QByteArray raw, out;
    static constexpr int kBatch = 64;
    ~DiscStream()
    {
        if (fd >= 0)
            ::close(fd);
    }
    qint64 size() const { return l.sectors * 2048; }

    static la_ssize_t read(struct archive *a, void *self, const void **buf)
    {
        auto *d = static_cast<DiscStream *>(self);
        if (d->pos >= d->size())
            return 0;
        const qint64 first = d->pos / 2048, within = d->pos % 2048;
        const qint64 n = qMin<qint64>(kBatch, d->l.sectors - first);
        d->raw.resize(n * d->l.sectorSize);
        const qint64 got = pread(d->fd, d->raw.data(), d->raw.size(), d->l.start + first * d->l.sectorSize);
        if (got < 0) {
            archive_set_error(a, errno, "cannot read the disc image");
            return -1;
        }
        // A short file just ends the track there.
        const qint64 lead = d->l.userOffset + 2048;
        const qint64 whole = got >= lead ? (got - lead) / d->l.sectorSize + 1 : 0;
        if (whole * 2048 <= within)
            return 0;
        d->out.resize(whole * 2048);
        for (qint64 i = 0; i < whole; ++i)
            std::memcpy(d->out.data() + i * 2048, d->raw.constData() + i * d->l.sectorSize + d->l.userOffset, 2048);
        // Some mastering tools put Joliet's escape sequence in the primary
        // volume descriptor's reserved bytes 88-119, others leave bytes in
        // the reserved tail from 1395, and libarchive then takes the disc
        // for no ISO 9660 at all. Others name the root directory in a
        // volume descriptor 0x01, the parent's name, instead of 0x00, which
        // libarchive refuses too.
        for (qint64 i = qMax<qint64>(0, 16 - first); i < whole && first + i < 64; ++i) {
            char *s = d->out.data() + i * 2048;
            if (std::memcmp(s, "\x01" "CD001\x01", 7) == 0)
                std::memset(s + 88, 0, 32);
            if ((s[0] == 1 || s[0] == 2) && std::memcmp(s + 1, "CD001", 5) == 0) {
                std::memset(s + 1395, 0, 2048 - 1395);
                if (s[156] == 34 && s[156 + 32] == 1 && s[156 + 33] == 1)
                    s[156 + 33] = 0;
            }
        }
        *buf = d->out.constData() + within;
        const qint64 len = whole * 2048 - within;
        d->pos += len;
        return la_ssize_t(len);
    }
    static la_int64_t seek(struct archive *, void *self, la_int64_t offset, int whence)
    {
        auto *d = static_cast<DiscStream *>(self);
        const qint64 base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? d->pos : d->size();
        const qint64 to = base + offset;
        if (to < 0)
            return ARCHIVE_FATAL;
        d->pos = qMin(to, d->size());
        return d->pos;
    }
    static la_int64_t skip(struct archive *, void *self, la_int64_t request)
    {
        auto *d = static_cast<DiscStream *>(self);
        const qint64 n = qBound(qint64(0), qint64(request), d->size() - d->pos);
        d->pos += n;
        return n;
    }
};

struct Reader {
    struct archive *a = nullptr;
    QString warning;
    std::unique_ptr<DiscStream> disc;
    // Bytes read for the entries: the file itself, or for a disc image the
    // data track, which is in another file when the image is a .cue or .mds.
    qint64 inputSize = 0;
    ~Reader()
    {
        if (a)
            archive_read_free(a);
    }
    bool open(const QString &path, const QString &encoding, QString *err)
    {
        if (isFloppyImage(path))
            return openFloppy(path, err);
        if (isDiscImageName(path))
            return openDisc(path, err);
        inputSize = QFileInfo(path).size();
        a = archive_read_new();
        archive_read_support_filter_all(a);
        archive_read_support_format_zip(a);
        archive_read_support_format_7zip(a);
        archive_read_support_format_tar(a);
        if (!encoding.isEmpty() && encoding.compare(QLatin1String("UTF-8"), Qt::CaseInsensitive) != 0) {
            if (archive_read_set_format_option(a, "zip", "hdrcharset", encoding.toLatin1().constData()) < ARCHIVE_WARN)
                warning = QStringLiteral("charset %1 is not supported; names are read as stored").arg(encoding);
        }
        if (archive_read_open_filename(a, enc(path).constData(), 1 << 16) != ARCHIVE_OK) {
            if (err)
                *err = QStringLiteral("cannot open archive %1: %2").arg(path, dec(archive_error_string(a)));
            return false;
        }
        return true;
    }
    // A floppy's FAT file system, read whole (a few MB at most) and served
    // to libarchive as a tar built in memory.
    QByteArray floppyTar;
    bool openFloppy(const QString &path, QString *err)
    {
        QString why;
        int missing = 0;
        const auto sectors = floppySectors(path, &why, &missing);
        std::optional<FatVolume> v;
        if (sectors)
            v = fatVolume(*sectors, &why);
        if (!v) {
            if (err)
                *err = QStringLiteral("cannot open floppy image %1: %2").arg(path, why);
            return false;
        }
        if (missing)
            warning = QStringLiteral("%1 has no data for %2 sector(s); they read as zeros").arg(QFileInfo(path).fileName()).arg(missing);
        struct archive *w = archive_write_new();
        const auto freeW = qScopeGuard([w] { archive_write_free(w); });
        archive_write_set_format_pax_restricted(w);
        archive_write_set_bytes_in_last_block(w, 1);
        const auto put = [](struct archive *, void *self, const void *buf, size_t n) -> la_ssize_t {
            static_cast<QByteArray *>(self)->append(static_cast<const char *>(buf), qsizetype(n));
            return la_ssize_t(n);
        };
        bool ok = archive_write_open2(w, &floppyTar, nullptr, put, nullptr, nullptr) == ARCHIVE_OK;
        for (const FatEntry &f : std::as_const(v->entries)) {
            if (!ok)
                break;
            struct archive_entry *e = archive_entry_new();
            archive_entry_update_pathname_utf8(e, f.path.toUtf8().constData());
            archive_entry_set_filetype(e, f.dir ? AE_IFDIR : AE_IFREG);
            archive_entry_set_perm(e, f.dir ? 0755 : 0644);
            archive_entry_set_size(e, f.dir ? 0 : f.data.size());
            if (f.mtime.isValid())
                archive_entry_set_mtime(e, f.mtime.toSecsSinceEpoch(), 0);
            ok = archive_write_header(w, e) == ARCHIVE_OK
                 && (f.dir || f.data.isEmpty()
                     || archive_write_data(w, f.data.constData(), size_t(f.data.size())) == la_ssize_t(f.data.size()));
            archive_entry_free(e);
        }
        if (!ok || archive_write_close(w) != ARCHIVE_OK) {
            if (err)
                *err = QStringLiteral("cannot read floppy image %1: %2").arg(path, dec(archive_error_string(w)));
            return false;
        }
        inputSize = floppyTar.size();
        a = archive_read_new();
        archive_read_support_format_tar(a);
        if (archive_read_open_memory(a, floppyTar.constData(), size_t(floppyTar.size())) != ARCHIVE_OK) {
            if (err)
                *err = QStringLiteral("cannot open floppy image %1: %2").arg(path, dec(archive_error_string(a)));
            return false;
        }
        return true;
    }
    bool openDisc(const QString &path, QString *err)
    {
        QString why;
        const auto l = discLayout(path, &why);
        if (!l) {
            if (err)
                *err = QStringLiteral("cannot open disc image %1: %2").arg(path, why);
            return false;
        }
        disc = std::make_unique<DiscStream>();
        disc->l = *l;
        inputSize = l->sectors * l->sectorSize;
        disc->fd = ::open(enc(l->data).constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        a = archive_read_new();
        archive_read_support_format_iso9660(a);
        if (disc->fd < 0) {
            if (err)
                *err = QStringLiteral("cannot open %1: %2").arg(l->data, dec(strerror(errno)));
            return false;
        }
        archive_read_set_read_callback(a, &DiscStream::read);
        archive_read_set_seek_callback(a, &DiscStream::seek);
        archive_read_set_skip_callback(a, &DiscStream::skip);
        archive_read_set_callback_data(a, disc.get());
        if (archive_read_open1(a) != ARCHIVE_OK) {
            if (err)
                *err = QStringLiteral("cannot open disc image %1: %2").arg(path, dec(archive_error_string(a)));
            return false;
        }
        return true;
    }
    QString error() const
    {
        const char *s = archive_error_string(a);
        return s ? dec(s) : QStringLiteral("unknown archive error");
    }
};

QString entryName(struct archive_entry *e)
{
    if (const char *u = archive_entry_pathname_utf8(e))
        return QString::fromUtf8(u);
    if (const char *p = archive_entry_pathname(e))
        return QString::fromLocal8Bit(p);
    return QString();
}

EntryType entryType(struct archive_entry *e, bool *supported)
{
    *supported = true;
    switch (archive_entry_filetype(e)) {
    case AE_IFDIR: return EntryType::Dir;
    case AE_IFLNK: return EntryType::Link;
    case AE_IFREG: return EntryType::File;
    case 0: return EntryType::File;  // some writers leave the type unset
    default: *supported = false; return EntryType::File;
    }
}

bool mkdirs(const QString &root, const QString &rel, Manifest *m, QString *err, CaseIndex *idx = nullptr)
{
    if (rel.isEmpty())
        return true;
    QString cur;
    for (const QString &c : rel.split(QLatin1Char('/'))) {
        cur = cur.isEmpty() ? c : cur + QLatin1Char('/') + c;
        const QByteArray full = enc(root + QLatin1Char('/') + cur);
        struct stat st;
        if (lstat(full.constData(), &st) == 0) {
            if (S_ISDIR(st.st_mode))
                continue;
            if (err)
                *err = QStringLiteral("%1 exists and is not a directory").arg(cur);
            return false;
        }
        if (::mkdir(full.constData(), 0700) != 0 && errno != EEXIST) {
            if (err)
                *err = QStringLiteral("cannot create %1: %2").arg(cur, dec(strerror(errno)));
            return false;
        }
        if (m && !m->current.contains(cur)) {
            Entry d;
            d.type = EntryType::Dir;
            d.mode = 0755;
            m->current.insert(cur, d);
            m->original.insert(cur, d);
            if (idx)
                idx->add(cur);
        }
    }
    return true;
}

bool underSkip(const QString &rel, const QStringList &skip);

// A layer entry's work-dir path: mapped, not under a `skip` path, and folded
// to the existing spelling in overlay mode. nullopt: leave the entry out.
std::optional<QString> targetPath(const QString &rel, const ExtractOptions &opts, const CaseIndex &idx)
{
    if (rel.isEmpty())
        return std::nullopt;
    const auto mapped = opts.map.apply(rel);
    if (!mapped || mapped->isEmpty())
        return std::nullopt;
    if (underSkip(*mapped, opts.skip))
        return std::nullopt;
    QString rel2 = opts.overlay ? idx.fold(*mapped) : *mapped;
    if (opts.only && !opts.only->contains(rel2))
        return std::nullopt;
    return rel2;
}

CaseIndex indexOf(const Manifest &m)
{
    CaseIndex idx;
    for (auto it = m.current.constBegin(); it != m.current.constEnd(); ++it)
        idx.add(it.key());
    return idx;
}

bool checkDest(const QString &dest, bool mustBeEmpty, QString *err)
{
    // A real directory; for the first layer also an empty one: anything
    // already in it (a symlink left by someone else) could redirect what is
    // written.
    struct stat st;
    if (lstat(enc(dest).constData(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        *err = QStringLiteral("%1 is not a directory").arg(dest);
        return false;
    }
    if (mustBeEmpty && !QDir(dest).isEmpty(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System)) {
        *err = QStringLiteral("%1 is not empty").arg(dest);
        return false;
    }
    return true;
}

bool checkFreeSpace(const QString &dest, qint64 need, QString *err)
{
    struct statvfs sv;
    if (statvfs(enc(dest).constData(), &sv) == 0) {
        const qint64 avail = qint64(sv.f_bavail) * qint64(sv.f_frsize);
        if (avail < need + (16LL << 20)) {
            *err = QStringLiteral("not enough free space in %1: need %2 MB, have %3 MB")
                       .arg(dest)
                       .arg((need >> 20) + 16)
                       .arg(avail >> 20);
            return false;
        }
    }
    return true;
}

// Makes room for a regular file at `full`: a link there (from a lower layer)
// is removed; a directory is a conflict.
bool prepareFileTarget(const QByteArray &full, const QString &rel, bool overlay, QString *err)
{
    struct stat st;
    if (lstat(full.constData(), &st) != 0 || S_ISREG(st.st_mode))
        return true;
    if (S_ISDIR(st.st_mode)) {
        *err = overlay ? QStringLiteral("%1 is a file in this layer but a directory in a layer below").arg(rel)
                       : QStringLiteral("duplicate entry %1 conflicts with a directory").arg(rel);
        return false;
    }
    if (overlay && S_ISLNK(st.st_mode) && ::unlink(full.constData()) == 0)
        return true;
    *err = QStringLiteral("%1 already exists and is not a regular file").arg(rel);
    return false;
}

QString lexicalJoin(const QString &dir, const QString &target, bool *escapes)
{
    QStringList stack = dir.isEmpty() ? QStringList() : dir.split(QLatin1Char('/'));
    for (const QString &c : target.split(QLatin1Char('/'))) {
        if (c.isEmpty() || c == QLatin1String("."))
            continue;
        if (c == QLatin1String("..")) {
            if (stack.isEmpty()) {
                *escapes = true;
                return QString();
            }
            stack.removeLast();
        } else {
            stack << c;
        }
    }
    *escapes = false;
    return stack.join(QLatin1Char('/'));
}

bool underSkip(const QString &rel, const QStringList &skip)
{
    for (const QString &s : skip) {
        const QString x = s.endsWith(QLatin1Char('/')) ? s.chopped(1) : s;
        if (rel == x || rel.startsWith(x + QLatin1Char('/')))
            return true;
    }
    return false;
}

} // namespace

std::optional<QString> LayerMap::apply(const QString &rel) const
{
    QString r = rel;
    if (strip > 0) {
        const QStringList parts = rel.split(QLatin1Char('/'));
        if (parts.size() <= strip)
            return std::nullopt;
        r = parts.mid(strip).join(QLatin1Char('/'));
    }
    if (!include.isEmpty() && !globMatchAny(include, r))
        return std::nullopt;
    if (!exclude.isEmpty() && globMatchAny(exclude, r))
        return std::nullopt;
    return into.isEmpty() ? r : into + QLatin1Char('/') + r;
}

void CaseIndex::add(const QString &rel)
{
    const QString k = rel.toLower();
    if (!m_lower.contains(k))
        m_lower.insert(k, rel);
}

QString CaseIndex::fold(const QString &rel) const
{
    if (m_lower.isEmpty())
        return rel;
    const QStringList parts = rel.split(QLatin1Char('/'));
    QString cur;
    for (int i = 0; i < parts.size(); ++i) {
        const QString cand = cur.isEmpty() ? parts[i] : cur + QLatin1Char('/') + parts[i];
        const auto it = m_lower.constFind(cand.toLower());
        if (it == m_lower.constEnd()) {
            const QString rest = parts.mid(i).join(QLatin1Char('/'));
            return cur.isEmpty() ? rest : cur + QLatin1Char('/') + rest;
        }
        cur = *it;
    }
    return cur;
}

std::optional<QString> safeEntryPath(const QString &nameIn, QString *why)
{
    QString name = nameIn;
    name.replace(QLatin1Char('\\'), QLatin1Char('/'));
    if (name.startsWith(QLatin1Char('/'))) {
        if (why)
            *why = QStringLiteral("absolute path");
        return std::nullopt;
    }
    static const QRegularExpression drive(QStringLiteral("^[A-Za-z]:"));
    if (drive.match(name).hasMatch()) {
        if (why)
            *why = QStringLiteral("drive letter");
        return std::nullopt;
    }
    QStringList out;
    for (const QString &c : name.split(QLatin1Char('/'))) {
        if (c.isEmpty() || c == QLatin1String("."))
            continue;
        if (c == QLatin1String("..")) {
            if (why)
                *why = QStringLiteral("'..' component");
            return std::nullopt;
        }
        if (c.contains(QChar(0))) {
            if (why)
                *why = QStringLiteral("NUL in name");
            return std::nullopt;
        }
        out << c;
    }
    return out.join(QLatin1Char('/'));
}

bool resolvesInside(const QString &root, const QString &rel)
{
    QStringList stack;
    QStringList todo = rel.split(QLatin1Char('/'));
    int hops = 0;
    while (!todo.isEmpty()) {
        const QString c = todo.takeFirst();
        if (c.isEmpty() || c == QLatin1String("."))
            continue;
        if (c == QLatin1String("..")) {
            if (stack.isEmpty())
                return false;
            stack.removeLast();
            continue;
        }
        stack << c;
        const QByteArray full = enc(root + QLatin1Char('/') + stack.join(QLatin1Char('/')));
        struct stat st;
        if (lstat(full.constData(), &st) != 0)
            continue;  // dangling: the rest is resolved lexically
        if (S_ISLNK(st.st_mode)) {
            if (++hops > 40)
                return false;
            char buf[4096];
            const ssize_t n = readlink(full.constData(), buf, sizeof(buf));
            if (n <= 0)
                return false;
            const QString target = QString::fromUtf8(buf, int(n));
            if (target.startsWith(QLatin1Char('/')))
                return false;
            stack.removeLast();
            todo = target.split(QLatin1Char('/')) + todo;
        }
    }
    return true;
}

bool isArchiveFileName(const QString &path)
{
    return path.endsWith(QLatin1String(".zip"), Qt::CaseInsensitive)
        || path.endsWith(QLatin1String(".7z"), Qt::CaseInsensitive);
}

QStringList archiveNameFilters()
{
    return {QStringLiteral("*.zip"), QStringLiteral("*.7z")};
}

bool listArchive(const QString &archive, const QString &encoding, QList<ArchiveEntryInfo> *out, QString *err)
{
    Reader r;
    if (!r.open(archive, encoding, err))
        return false;
    struct archive_entry *e;
    int rc;
    while ((rc = archive_read_next_header(r.a, &e)) == ARCHIVE_OK || rc == ARCHIVE_WARN) {
        QString why;
        auto p = safeEntryPath(entryName(e), &why);
        bool supported;
        ArchiveEntryInfo info;
        info.type = entryType(e, &supported);
        info.path = p ? *p : entryName(e);
        info.size = archive_entry_size_is_set(e) ? archive_entry_size(e) : 0;
        info.mode = archive_entry_perm(e);
        if (p && !p->isEmpty())
            out->append(info);
        archive_read_data_skip(r.a);
    }
    if (rc != ARCHIVE_EOF) {
        if (err)
            *err = r.error();
        return false;
    }
    return true;
}

ExtractResult extractArchive(const QString &archive, const QString &dest, const ExtractOptions &opts, Manifest *m)
{
    ExtractResult res;
    if (!checkDest(dest, !opts.overlay, &res.error))
        return res;
    Manifest local;
    Manifest *man = m ? m : &local;
    CaseIndex idx = opts.overlay ? indexOf(*man) : CaseIndex();
    // ---- pass 1: names, types, sizes ------------------------------------
    qint64 declared = 0, count = 0, archiveSize = 0;
    {
        Reader r;
        if (!r.open(archive, opts.encoding, &res.error))
            return res;
        archiveSize = r.inputSize;
        if (!r.warning.isEmpty())
            res.warnings << r.warning;
        struct archive_entry *e;
        int rc;
        while ((rc = archive_read_next_header(r.a, &e)) == ARCHIVE_OK || rc == ARCHIVE_WARN) {
            QString why;
            const QString name = entryName(e);
            const auto rel = safeEntryPath(name, &why);
            if (!rel) {
                res.error = QStringLiteral("unsafe entry '%1' (%2); archive rejected").arg(name, why);
                return res;
            }
            if (!opts.map.apply(*rel)) {
                archive_read_data_skip(r.a);
                continue;
            }
            if (archive_entry_size_is_set(e))
                declared += archive_entry_size(e);
            ++count;
            if (count > opts.limits.maxFiles) {
                res.error = QStringLiteral("archive has more than %1 entries").arg(opts.limits.maxFiles);
                return res;
            }
            if (declared > opts.limits.maxSize) {
                res.error = QStringLiteral("archive expands to more than %1 bytes").arg(opts.limits.maxSize);
                return res;
            }
            archive_read_data_skip(r.a);
        }
        if (rc != ARCHIVE_EOF) {
            res.error = QStringLiteral("cannot read archive: %1").arg(r.error());
            return res;
        }
    }
    if (archiveSize > 0 && double(declared) / double(archiveSize) > opts.limits.warnRatio)
        res.warnings << QStringLiteral("extreme compression ratio (%1:1); possible zip bomb")
                            .arg(qint64(double(declared) / double(archiveSize)));
    if (!checkFreeSpace(dest, declared, &res.error))
        return res;

    // ---- pass 2: extract ------------------------------------------------
    Reader r;
    if (!r.open(archive, opts.encoding, &res.error))
        return res;
    struct DirMeta { QString rel; quint32 mode; qint64 mtime; long nsec; };
    QList<DirMeta> dirs;
    QList<QPair<QString, QString>> symlinks, hardlinks;
    QByteArray buf(1 << 20, Qt::Uninitialized);
    qint64 written = 0, lastProgress = 0;
    auto record = [&](const QString &rel, const Entry &en) {
        man->current.insert(rel, en);
        man->original.insert(rel, en);
        idx.add(rel);
        if (opts.placed)
            opts.placed(QString(), rel);
    };

    struct archive_entry *e;
    int rc;
    while ((rc = archive_read_next_header(r.a, &e)) == ARCHIVE_OK || rc == ARCHIVE_WARN) {
        const QString name = entryName(e);
        QString why;
        const auto relOpt = safeEntryPath(name, &why);
        if (!relOpt) {
            res.error = QStringLiteral("unsafe entry '%1' (%2)").arg(name, why);
            return res;
        }
        const auto target = targetPath(*relOpt, opts, idx);
        if (!target) {
            archive_read_data_skip(r.a);
            continue;
        }
        const QString rel = *target;
        bool supported;
        const EntryType type = entryType(e, &supported);
        if (!supported) {
            res.warnings << QStringLiteral("skipped special file %1").arg(rel);
            archive_read_data_skip(r.a);
            continue;
        }
        const QString parent = rel.section(QLatin1Char('/'), 0, -2);
        if (!mkdirs(dest, parent, man, &res.error, &idx))
            return res;
        if (const char *hl = archive_entry_hardlink(e)) {
            const auto t = safeEntryPath(QString::fromUtf8(hl), &why);
            const auto tt = t ? targetPath(*t, opts, idx) : std::nullopt;
            if (!tt)
                res.warnings << QStringLiteral("skipped hard link %1 (target outside the archive or left out)").arg(rel);
            else
                hardlinks.append({rel, *tt});
            archive_read_data_skip(r.a);
            continue;
        }
        if (type == EntryType::Dir) {
            if (!mkdirs(dest, rel, man, &res.error, &idx))
                return res;
            dirs.append({rel, quint32(archive_entry_perm(e) & 0777), archive_entry_mtime(e), archive_entry_mtime_nsec(e)});
            Entry d;
            d.type = EntryType::Dir;
            d.mode = (archive_entry_perm(e) & 0777) | 0700;
            record(rel, d);
            archive_read_data_skip(r.a);
            continue;
        }
        if (type == EntryType::Link) {
            const char *t = archive_entry_symlink_utf8(e);
            if (!t)
                t = archive_entry_symlink(e);
            symlinks.append({rel, t ? QString::fromUtf8(t) : QString()});
            archive_read_data_skip(r.a);
            continue;
        }
        // Regular file.
        const QByteArray full = enc(dest + QLatin1Char('/') + rel);
        struct stat st;
        if (!prepareFileTarget(full, rel, opts.overlay, &res.error))
            return res;
        const int fd = ::open(full.constData(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) {
            res.error = QStringLiteral("cannot create %1: %2").arg(rel, dec(strerror(errno)));
            return res;
        }
        Hasher h;
        qint64 size = 0;
        for (;;) {
            const la_ssize_t n = archive_read_data(r.a, buf.data(), size_t(buf.size()));
            if (n < 0) {
                ::close(fd);
                res.error = QStringLiteral("cannot read %1 from the archive: %2").arg(rel, r.error());
                return res;
            }
            if (n == 0)
                break;
            size += n;
            written += n;
            if (written > opts.limits.maxSize) {
                ::close(fd);
                res.error = QStringLiteral("archive expands to more than %1 bytes; aborted").arg(opts.limits.maxSize);
                return res;
            }
            h.add(buf.constData(), size_t(n));
            const char *p = buf.constData();
            la_ssize_t left = n;
            while (left > 0) {
                const ssize_t w = ::write(fd, p, size_t(left));
                if (w < 0 && errno == EINTR)
                    continue;
                if (w < 0) {
                    const int er = errno;
                    ::close(fd);
                    res.error = QStringLiteral("cannot write %1: %2").arg(rel, dec(strerror(er)));
                    return res;
                }
                p += w;
                left -= w;
            }
            if (opts.progress && written - lastProgress > (4 << 20)) {
                lastProgress = written;
                opts.progress(written, declared);
            }
        }
        // Owner rw is always added, as for directories: the work dir is a
        // throwaway copy, and games copied from CDs (or an NTFS read-only
        // attribute) often carry read-only files that the game itself
        // opens for writing. The archive stays untouched.
        const quint32 mode = (archive_entry_perm(e) & 0777) | 0600;
        fchmod(fd, mode);
        struct timespec times[2];
        times[0].tv_sec = archive_entry_mtime(e);
        times[0].tv_nsec = archive_entry_mtime_nsec(e);
        times[1] = times[0];
        futimens(fd, times);
        ::close(fd);
        Entry fe;
        fe.type = EntryType::File;
        fe.mode = mode;
        fe.size = size;
        fe.mtimeNs = qint64(times[1].tv_sec) * 1000000000LL + times[1].tv_nsec;
        fe.hash = h.hex();
        // Read back the actual mtime (file systems may round).
        if (lstat(full.constData(), &st) == 0)
            fe.mtimeNs = qint64(st.st_mtim.tv_sec) * 1000000000LL + st.st_mtim.tv_nsec;
        record(rel, fe);
        ++res.files;
        res.bytes += size;
    }
    if (rc != ARCHIVE_EOF) {
        res.error = QStringLiteral("cannot read archive: %1").arg(r.error());
        return res;
    }

    // Hard links become copies of their (already extracted) target.
    for (const auto &hl : hardlinks) {
        const auto it = man->current.constFind(hl.second);
        if (it == man->current.constEnd() || it->type != EntryType::File) {
            res.warnings << QStringLiteral("skipped hard link %1 -> %2 (target missing)").arg(hl.first, hl.second);
            continue;
        }
        QString err;
        if (!prepareFileTarget(enc(dest + QLatin1Char('/') + hl.first), hl.first, opts.overlay, &err)) {
            res.error = err;
            return res;
        }
        auto en = copyFileAtomic(dest + QLatin1Char('/') + hl.second, dest + QLatin1Char('/') + hl.first, &err);
        if (!en) {
            res.warnings << err;
            continue;
        }
        record(hl.first, *en);
        ++res.files;
    }

    // Symlinks last, so nothing is ever written through one. Only links that
    // stay inside the work dir are kept.
    QStringList created;
    for (const auto &sl : symlinks) {
        const QString &rel = sl.first;
        const QString &target = sl.second;
        bool escapes = true;
        const QString linkDir = rel.section(QLatin1Char('/'), 0, -2);
        if (!target.isEmpty() && !target.startsWith(QLatin1Char('/')))
            lexicalJoin(linkDir, target, &escapes);
        if (escapes) {
            res.warnings << QStringLiteral("skipped symlink %1 -> %2 (points outside)").arg(rel, target);
            continue;
        }
        const QByteArray full = enc(dest + QLatin1Char('/') + rel);
        struct stat st;
        if (lstat(full.constData(), &st) == 0) {
            res.warnings << QStringLiteral("skipped symlink %1 (path already exists)").arg(rel);
            continue;
        }
        if (::symlink(enc(target).constData(), full.constData()) != 0) {
            res.warnings << QStringLiteral("cannot create symlink %1: %2").arg(rel, dec(strerror(errno)));
            continue;
        }
        created << rel;
    }
    for (const QString &rel : created) {
        if (!resolvesInside(dest, rel)) {
            ::unlink(enc(dest + QLatin1Char('/') + rel).constData());
            res.warnings << QStringLiteral("skipped symlink %1 (resolves outside via other links)").arg(rel);
            continue;
        }
        if (auto en = scanPath(dest + QLatin1Char('/') + rel, false))
            record(rel, *en);
    }

    // Directory modes and mtimes, deepest first. Owner rwx is kept so the
    // overlay and the game can write.
    std::sort(dirs.begin(), dirs.end(), [](const DirMeta &a, const DirMeta &b) { return a.rel > b.rel; });
    for (const DirMeta &d : dirs) {
        const QByteArray full = enc(dest + QLatin1Char('/') + d.rel);
        ::chmod(full.constData(), d.mode | 0700);
        struct timespec times[2];
        times[0].tv_sec = d.mtime;
        times[0].tv_nsec = d.nsec;
        times[1] = times[0];
        utimensat(AT_FDCWD, full.constData(), times, AT_SYMLINK_NOFOLLOW);
    }
    if (opts.progress)
        opts.progress(written, declared);
    res.ok = true;
    return res;
}

ExtractResult copyFolder(const QString &src, const QString &dest, const ExtractOptions &opts, Manifest *m)
{
    ExtractResult res;
    struct stat st;
    if (stat(enc(src).constData(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        res.error = QStringLiteral("folder not found: %1").arg(src);
        return res;
    }
    if (!checkDest(dest, !opts.overlay, &res.error))
        return res;
    Manifest local;
    Manifest *man = m ? m : &local;
    CaseIndex idx = opts.overlay ? indexOf(*man) : CaseIndex();

    // ---- pass 1: what goes where ------------------------------------------
    struct Item { QString from, to; bool dir; quint32 mode; qint64 size; };
    QList<Item> items;
    qint64 total = 0;
    std::function<bool(const QString &)> walk = [&](const QString &rel) {
        DIR *d = opendir(enc(rel.isEmpty() ? src : src + QLatin1Char('/') + rel).constData());
        if (!d) {
            res.error = QStringLiteral("cannot read %1: %2").arg(rel.isEmpty() ? src : rel, dec(strerror(errno)));
            return false;
        }
        QStringList names;
        while (struct dirent *de = readdir(d))
            if (strcmp(de->d_name, ".") && strcmp(de->d_name, ".."))
                names << dec(de->d_name);
        closedir(d);
        std::sort(names.begin(), names.end());
        for (const QString &n : names) {
            const QString p = rel.isEmpty() ? n : rel + QLatin1Char('/') + n;
            struct stat est;
            if (lstat(enc(src + QLatin1Char('/') + p).constData(), &est) != 0)
                continue;
            const bool isDir = S_ISDIR(est.st_mode);
            if (!isDir && !S_ISREG(est.st_mode)) {
                if (opts.map.apply(p))
                    res.warnings << QStringLiteral("skipped %1 (not a regular file or folder)").arg(p);
                continue;
            }
            if (const auto to = opts.map.apply(p); to && !to->isEmpty() && !underSkip(*to, opts.skip)) {
                items.append({p, *to, isDir, quint32(est.st_mode & 0777), isDir ? 0 : qint64(est.st_size)});
                total += isDir ? 0 : qint64(est.st_size);
                if (items.size() > opts.limits.maxFiles) {
                    res.error = QStringLiteral("folder has more than %1 entries").arg(opts.limits.maxFiles);
                    return false;
                }
                if (total > opts.limits.maxSize) {
                    res.error = QStringLiteral("folder holds more than %1 bytes").arg(opts.limits.maxSize);
                    return false;
                }
            }
            if (isDir && !walk(p))
                return false;
        }
        return true;
    };
    if (!walk(QString()))
        return res;
    if (!checkFreeSpace(dest, total, &res.error))
        return res;

    // ---- pass 2: copy -------------------------------------------------------
    qint64 written = 0, lastProgress = 0;
    for (const Item &it : items) {
        const QString rel = opts.overlay ? idx.fold(it.to) : it.to;
        if (opts.only && !opts.only->contains(rel))
            continue;
        if (it.dir) {
            if (!mkdirs(dest, rel, man, &res.error, &idx))
                return res;
            ::chmod(enc(dest + QLatin1Char('/') + rel).constData(), it.mode | 0700);
            continue;
        }
        if (!mkdirs(dest, rel.section(QLatin1Char('/'), 0, -2), man, &res.error, &idx))
            return res;
        const QString full = dest + QLatin1Char('/') + rel;
        if (!prepareFileTarget(enc(full), rel, opts.overlay, &res.error))
            return res;
        std::optional<Entry> en;
        if (opts.move && ::rename(enc(src + QLatin1Char('/') + it.from).constData(), enc(full).constData()) == 0) {
            en = scanPath(full, true, &res.error);
            if (!en)
                return res;
        } else {
            en = copyFileAtomic(src + QLatin1Char('/') + it.from, full, &res.error);
        }
        if (!en)
            return res;
        if ((en->mode & 0600) != 0600) {
            en->mode |= 0600;
            ::chmod(enc(full).constData(), en->mode);
        }
        man->current.insert(rel, *en);
        man->original.insert(rel, *en);
        idx.add(rel);
        if (opts.placed)
            opts.placed(it.from, rel);
        ++res.files;
        res.bytes += en->size;
        written += en->size;
        if (opts.progress && written - lastProgress > (4 << 20)) {
            lastProgress = written;
            opts.progress(written, total);
        }
    }
    if (opts.progress)
        opts.progress(written, total);
    res.ok = true;
    return res;
}

bool extractEntry(const QString &archive, const QString &encoding, const QString &rel, const QString &destFile,
                  QString *err)
{
    err->clear();
    Reader r;
    if (!r.open(archive, encoding, err))
        return false;
    const QString want = rel.toLower();
    QByteArray buf(1 << 20, Qt::Uninitialized);
    struct archive_entry *e;
    int rc;
    while ((rc = archive_read_next_header(r.a, &e)) == ARCHIVE_OK || rc == ARCHIVE_WARN) {
        bool supported;
        const EntryType t = entryType(e, &supported);
        const auto p = safeEntryPath(entryName(e), nullptr);
        if (!p || !supported || t != EntryType::File || archive_entry_hardlink(e) || p->toLower() != want) {
            archive_read_data_skip(r.a);
            continue;
        }
        const QFileInfo fi(destFile);
        if (!mkpath(fi.absolutePath(), err))
            return false;
        QByteArray tmpl = enc(fi.absolutePath() + QStringLiteral("/.tb-") + fi.fileName().left(40) + QStringLiteral(".XXXXXX"));
        const int fd = mkostemp(tmpl.data(), O_CLOEXEC);
        if (fd < 0) {
            *err = QStringLiteral("cannot write %1: %2").arg(destFile, dec(strerror(errno)));
            return false;
        }
        bool ok = true;
        for (;;) {
            const la_ssize_t n = archive_read_data(r.a, buf.data(), size_t(buf.size()));
            if (n < 0) {
                *err = QStringLiteral("cannot read %1 from %2: %3").arg(*p, archive, r.error());
                ok = false;
                break;
            }
            if (n == 0)
                break;
            const char *q = buf.constData();
            la_ssize_t left = n;
            while (ok && left > 0) {
                const ssize_t w = ::write(fd, q, size_t(left));
                if (w < 0 && errno == EINTR)
                    continue;
                if (w < 0) {
                    *err = QStringLiteral("cannot write %1: %2").arg(destFile, dec(strerror(errno)));
                    ok = false;
                    break;
                }
                q += w;
                left -= w;
            }
            if (!ok)
                break;
        }
        if (ok) {
            fchmod(fd, 0644);
            struct timespec times[2];
            times[0].tv_sec = archive_entry_mtime(e);
            times[0].tv_nsec = archive_entry_mtime_nsec(e);
            times[1] = times[0];
            futimens(fd, times);
        }
        ::close(fd);
        if (ok && ::rename(tmpl.constData(), enc(destFile).constData()) != 0) {
            *err = QStringLiteral("cannot write %1: %2").arg(destFile, dec(strerror(errno)));
            ok = false;
        }
        if (!ok)
            ::unlink(tmpl.constData());
        return ok;
    }
    if (rc != ARCHIVE_EOF)
        *err = QStringLiteral("cannot read %1: %2").arg(archive, r.error());
    return false;
}

QList<LayerSource> layerSources(const Game &g, const Version &v)
{
    QList<LayerSource> out;
    for (const Layer &l : v.layers) {
        LayerSource s;
        s.path = g.layerPath(l);
        s.archive = l.isArchive();
        s.encoding = l.encoding.isEmpty() ? v.encoding : l.encoding;
        s.map.strip = l.strip;
        s.map.into = l.into;
        s.map.include = l.include;
        s.map.exclude = l.exclude;
        s.extractor = layerExtractor(l);
        out << s;
    }
    return out;
}

QStringList layerExtractor(const Layer &l)
{
    if (!l.isArchive())
        return {};
    return !l.extractor.isEmpty() ? l.extractor : extractorFor(l.path);
}

QStringList extractorArgv(const QStringList &command, const QString &in, const QString &out, const QString &gameDir)
{
    QStringList argv;
    for (QString a : command) {
        a.replace(QLatin1String("{in}"), in);
        a.replace(QLatin1String("{out}"), out);
        a.replace(QLatin1String("{gamedir}"), gameDir);
        argv << a;
    }
    return argv;
}

QString layerKey(const LayerSource &s)
{
    const QString canon = QFileInfo(s.path).canonicalFilePath();
    return QStringList{canon.isEmpty() ? s.path : canon, s.encoding, QString::number(s.map.strip), s.map.into,
                       s.map.include.join(QChar(1)), s.map.exclude.join(QChar(1))}
        .join(QChar(2));
}

bool compositeEntries(const QList<LayerSource> &layers, QMap<QString, CompositeEntry> *out, QString *err)
{
    out->clear();
    CaseIndex idx;
    for (int i = 0; i < layers.size(); ++i) {
        const LayerSource &l = layers[i];
        QList<ArchiveEntryInfo> entries;
        if (!l.extractor.isEmpty()) {
            *err = QStringLiteral("%1 is unpacked by %2; its files are known only once it has run")
                       .arg(QFileInfo(l.path).fileName(), QFileInfo(l.extractor.first()).fileName());
            return false;
        }
        if (l.archive) {
            if (!listArchive(l.path, l.encoding, &entries, err))
                return false;
        } else {
            if (!QFileInfo(l.path).isDir()) {
                *err = QStringLiteral("folder not found: %1").arg(l.path);
                return false;
            }
            QDirIterator it(l.path, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System,
                            QDirIterator::Subdirectories);
            while (it.hasNext()) {
                it.next();
                const QFileInfo fi = it.fileInfo();
                ArchiveEntryInfo e;
                e.path = QDir(l.path).relativeFilePath(fi.filePath());
                e.type = fi.isSymLink() ? EntryType::Link : fi.isDir() ? EntryType::Dir : EntryType::File;
                e.size = fi.isFile() && !fi.isSymLink() ? fi.size() : 0;
                entries << e;
            }
        }
        for (const ArchiveEntryInfo &e : entries) {
            const auto mapped = l.map.apply(e.path);
            if (!mapped || mapped->isEmpty())
                continue;
            const QString to = i > 0 ? idx.fold(*mapped) : *mapped;
            const QStringList parts = to.split(QLatin1Char('/'));
            for (int k = 1; k < parts.size(); ++k) {
                const QString dir = parts.mid(0, k).join(QLatin1Char('/'));
                if (!out->contains(dir)) {
                    CompositeEntry d;
                    d.layer = i;
                    d.info.path = dir;
                    d.info.type = EntryType::Dir;
                    out->insert(dir, d);
                }
                idx.add(dir);
            }
            CompositeEntry c;
            c.layer = i;
            c.from = e.path;
            c.info = e;
            c.info.path = to;
            out->insert(to, c);
            idx.add(to);
        }
    }
    return true;
}

// "path\0<sha256 hex>\n" per file, sorted by the UTF-8 path, then sha256.
static QString finishContentHash(const QMap<QString, QByteArray> &files)
{
    QList<QPair<QByteArray, QByteArray>> v;
    v.reserve(files.size());
    for (auto it = files.cbegin(); it != files.cend(); ++it)
        v.append({it.key().toUtf8(), it.value()});
    std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    QCryptographicHash h(QCryptographicHash::Sha256);
    for (const auto &p : v) {
        h.addData(p.first);
        h.addData(QByteArrayView("\0", 1));
        h.addData(p.second);
        h.addData(QByteArrayView("\n", 1));
    }
    return QString::fromLatin1(h.result().toHex());
}

static LayerMap withoutInto(const LayerMap *map)
{
    LayerMap m = map ? *map : LayerMap();
    m.into.clear();
    return m;
}

ExtractResult testArchive(const QString &archive, const QString &encoding, const LayerMap *map, QString *contentHash)
{
    ExtractResult res;
    Reader r;
    if (!r.open(archive, encoding, &res.error))
        return res;
    const LayerMap lm = withoutInto(map);
    QMap<QString, QByteArray> bySource, files;  // entry path / mapped path -> sha256 hex
    QByteArray buf(1 << 20, Qt::Uninitialized);
    struct archive_entry *e;
    int rc;
    while ((rc = archive_read_next_header(r.a, &e)) == ARCHIVE_OK || rc == ARCHIVE_WARN) {
        const QString name = entryName(e);
        QString why;
        const auto rel = safeEntryPath(name, &why);
        if (!rel)
            res.warnings << QStringLiteral("unsafe entry '%1' (%2)").arg(name, why);
        bool supported;
        const EntryType t = entryType(e, &supported);
        std::optional<QString> to;
        if (contentHash && rel && !rel->isEmpty() && supported && t == EntryType::File)
            to = lm.apply(*rel);
        if (to && to->isEmpty())
            to.reset();
        if (to && archive_entry_hardlink(e)) {
            // Same data as an earlier entry: a repack may store it as a file.
            const auto target = safeEntryPath(QString::fromUtf8(archive_entry_hardlink(e)), nullptr);
            if (target && bySource.contains(*target))
                files.insert(*to, bySource.value(*target));
            to.reset();
        }
        QCryptographicHash h(QCryptographicHash::Sha256);
        for (;;) {
            const la_ssize_t n = archive_read_data(r.a, buf.data(), size_t(buf.size()));
            if (n < 0) {
                res.error = QStringLiteral("%1: %2").arg(name, r.error());
                return res;
            }
            if (n == 0)
                break;
            if (contentHash && rel && t == EntryType::File)
                h.addData(QByteArrayView(buf.constData(), n));
            res.bytes += n;
        }
        if (contentHash && rel && t == EntryType::File && !archive_entry_hardlink(e)) {
            const QByteArray hex = h.result().toHex();
            bySource.insert(*rel, hex);
            if (to)
                files.insert(*to, hex);
        }
        ++res.files;
    }
    if (rc != ARCHIVE_EOF) {
        res.error = r.error();
        return res;
    }
    if (contentHash)
        *contentHash = finishContentHash(files);
    res.ok = true;
    return res;
}

std::optional<QString> folderContentHash(const QString &folder, const LayerMap &map, QString *err)
{
    struct stat st;
    if (stat(enc(folder).constData(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        if (err)
            *err = QStringLiteral("folder not found: %1").arg(folder);
        return std::nullopt;
    }
    const LayerMap lm = withoutInto(&map);
    QMap<QString, QByteArray> files;
    std::function<bool(const QString &)> walk = [&](const QString &rel) {
        DIR *d = opendir(enc(rel.isEmpty() ? folder : folder + QLatin1Char('/') + rel).constData());
        if (!d) {
            if (err)
                *err = QStringLiteral("cannot read %1: %2").arg(rel.isEmpty() ? folder : rel, dec(strerror(errno)));
            return false;
        }
        QStringList names;
        while (struct dirent *de = readdir(d))
            if (strcmp(de->d_name, ".") && strcmp(de->d_name, ".."))
                names << dec(de->d_name);
        closedir(d);
        for (const QString &n : names) {
            const QString p = rel.isEmpty() ? n : rel + QLatin1Char('/') + n;
            const QString full = folder + QLatin1Char('/') + p;
            struct stat est;
            if (lstat(enc(full).constData(), &est) != 0)
                continue;
            if (S_ISDIR(est.st_mode)) {
                if (!walk(p))
                    return false;
            } else if (S_ISREG(est.st_mode)) {
                const auto to = lm.apply(p);
                if (!to || to->isEmpty())
                    continue;
                const QByteArray hex = sha256File(full, err);
                if (hex.isEmpty())
                    return false;
                files.insert(*to, hex);
            }
        }
        return true;
    };
    if (!walk(QString()))
        return std::nullopt;
    return finishContentHash(files);
}

std::optional<QMap<QString, QByteArray>> hashArchiveEntries(const QString &archive, const QString &encoding,
                                                           const QSet<QString> &wanted, QString *err)
{
    Reader r;
    if (!r.open(archive, encoding, err))
        return std::nullopt;
    QMap<QString, QByteArray> out;
    QByteArray buf(1 << 20, Qt::Uninitialized);
    struct archive_entry *e;
    int rc;
    while ((rc = archive_read_next_header(r.a, &e)) == ARCHIVE_OK || rc == ARCHIVE_WARN) {
        bool supported;
        const EntryType t = entryType(e, &supported);
        const auto rel = safeEntryPath(entryName(e), nullptr);
        if (!rel || rel->isEmpty() || !supported || t != EntryType::File || archive_entry_hardlink(e)
            || (!wanted.isEmpty() && !wanted.contains(*rel))) {
            archive_read_data_skip(r.a);
            continue;
        }
        Hasher h;
        for (;;) {
            const la_ssize_t n = archive_read_data(r.a, buf.data(), size_t(buf.size()));
            if (n < 0) {
                if (err)
                    *err = r.error();
                return std::nullopt;
            }
            if (n == 0)
                break;
            h.add(buf.constData(), size_t(n));
        }
        out.insert(*rel, h.hex());
    }
    if (rc != ARCHIVE_EOF) {
        if (err)
            *err = r.error();
        return std::nullopt;
    }
    return out;
}

namespace {

// One path component as a file system manifest has it: no ISO 9660
// version number, no trailing dot.
QString fsComponent(QString c)
{
    static const QRegularExpression version(QStringLiteral(";[0-9]*\\z"));
    c.remove(version);
    while (c.endsWith(QLatin1Char('.')) && c != QLatin1String(".") && c != QLatin1String(".."))
        c.chop(1);
    return c;
}

QString fsPath(const QString &rel)
{
    QStringList parts = rel.split(QLatin1Char('/'));
    for (QString &p : parts)
        p = fsComponent(p);
    return parts.join(QLatin1Char('/'));
}

void fsAdd(FsManifest *m, const FsEntry &e)
{
    QString key = e.path.toUpper();
    const auto it = m->constFind(key);
    if (it != m->cend()) {
        if (it->dir && e.dir)
            return;
        // Two names that differ only in case: both stay.
        key += QChar(1) + e.path;
    }
    m->insert(key, e);
}

void fsAddParents(FsManifest *m, const QString &path)
{
    for (qsizetype i = path.indexOf(QLatin1Char('/')); i > 0; i = path.indexOf(QLatin1Char('/'), i + 1)) {
        const QString dir = path.left(i);
        if (!m->contains(dir.toUpper()))
            m->insert(dir.toUpper(), FsEntry{dir, true, 0, {}});
    }
}

} // namespace

std::optional<FsManifest> imageFsManifest(const QString &image, QString *err,
                                          const std::function<void(qint64, qint64)> &progress)
{
    Reader r;
    if (!isDiscImageName(image) && !isFloppyImage(image)) {
        if (err)
            *err = QStringLiteral("%1 is not a disc or floppy image").arg(image);
        return std::nullopt;
    }
    if (!r.open(image, QString(), err))
        return std::nullopt;
    FsManifest m;
    QMap<QString, FsEntry> bySource;  // entry path -> its file, for hard links
    QByteArray buf(1 << 20, Qt::Uninitialized);
    qint64 done = 0;
    struct archive_entry *e;
    int rc;
    while ((rc = archive_read_next_header(r.a, &e)) == ARCHIVE_OK || rc == ARCHIVE_WARN) {
        const QString name = entryName(e);
        QString why;
        const auto rel = safeEntryPath(name, &why);
        if (!rel) {
            if (err)
                *err = QStringLiteral("unsafe entry '%1' (%2)").arg(name, why);
            return std::nullopt;
        }
        bool supported;
        const EntryType t = entryType(e, &supported);
        if (rel->isEmpty() || !supported || t == EntryType::Link) {
            archive_read_data_skip(r.a);
            continue;
        }
        const QString path = fsPath(*rel);
        fsAddParents(&m, path);
        if (t == EntryType::Dir) {
            archive_read_data_skip(r.a);
            fsAdd(&m, FsEntry{path, true, 0, {}});
            continue;
        }
        if (const char *hl = archive_entry_hardlink(e)) {
            archive_read_data_skip(r.a);
            const auto target = safeEntryPath(QString::fromUtf8(hl), nullptr);
            if (target && bySource.contains(*target)) {
                FsEntry f = bySource.value(*target);
                f.path = path;
                fsAdd(&m, f);
            }
            continue;
        }
        QCryptographicHash h(QCryptographicHash::Sha256);
        FsEntry f{path, false, 0, {}};
        for (;;) {
            const la_ssize_t n = archive_read_data(r.a, buf.data(), size_t(buf.size()));
            if (n < 0) {
                if (err)
                    *err = QStringLiteral("%1: %2").arg(name, r.error());
                return std::nullopt;
            }
            if (n == 0)
                break;
            h.addData(QByteArrayView(buf.constData(), n));
            f.size += n;
            done += n;
            if (progress)
                progress(qMin(done, r.inputSize), r.inputSize);
        }
        f.sha256 = h.result().toHex();
        bySource.insert(*rel, f);
        fsAdd(&m, f);
    }
    if (rc != ARCHIVE_EOF) {
        if (err)
            *err = r.error();
        return std::nullopt;
    }
    return m;
}

QString fsManifestHash(const FsManifest &m)
{
    QList<QPair<QByteArray, const FsEntry *>> v;
    v.reserve(m.size());
    for (auto it = m.cbegin(); it != m.cend(); ++it)
        v.append({it->path.toUpper().toUtf8(), &*it});
    std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) {
        return a.first < b.first || (a.first == b.first && a.second->path.toUtf8() < b.second->path.toUtf8());
    });
    QCryptographicHash h(QCryptographicHash::Sha256);
    const QByteArrayView nul("\0", 1), nl("\n", 1);
    for (const auto &[path, e] : v) {
        h.addData(QByteArrayView(e->dir ? "D" : "F", 1));
        h.addData(nul);
        h.addData(path);
        if (!e->dir) {
            h.addData(nul);
            h.addData(QByteArray::number(e->size));
            h.addData(nul);
            h.addData(e->sha256);
        }
        h.addData(nl);
    }
    return QString::fromLatin1(h.result().toHex());
}

FsDiff compareFsManifests(const FsManifest &a, const FsManifest &b)
{
    FsDiff d;
    for (auto it = a.cbegin(); it != a.cend(); ++it) {
        const auto o = b.constFind(it.key());
        if (o == b.cend())
            d.onlyA << it->path;
        else if (o->dir != it->dir || o->size != it->size || o->sha256 != it->sha256)
            d.differ << it->path;
    }
    for (auto it = b.cbegin(); it != b.cend(); ++it)
        if (!a.contains(it.key()))
            d.onlyB << it->path;
    return d;
}

} // namespace tb
