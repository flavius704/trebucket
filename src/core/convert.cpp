// SPDX-License-Identifier: EUPL-1.2
#include "convert.h"
#include "discs.h"
#include "profiles.h"
#include "archive.h"
#include "hash.h"
#include "util.h"

#include <QDir>
#include <QFileInfo>
#include <QMap>
#include <QSet>

#include <archive.h>
#include <archive_entry.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tb {

ConvertPlan planConversion(const Game &g, const Version &v, const QString &output)
{
    ConvertPlan p;
    if (v.isArchive()) {
        p.error = QStringLiteral("version '%1' already uses an archive").arg(v.id);
        return p;
    }
    p.sourceFolder = g.sourcePath(v);
    if (!QFileInfo(p.sourceFolder).isDir()) {
        p.error = QStringLiteral("source folder not found: %1").arg(p.sourceFolder);
        return p;
    }
    p.output = output.isEmpty() ? g.folder + QLatin1Char('/') + v.id + QStringLiteral(".zip")
                                : resolvePath(g.folder, expandTilde(output));
    if (!p.output.endsWith(QLatin1String(".zip"), Qt::CaseInsensitive)) {
        p.error = QStringLiteral("convert writes ZIP archives; the output must end in .zip");
        return p;
    }
    if (QFileInfo::exists(p.output)) {
        p.error = QStringLiteral("%1 already exists").arg(p.output);
        return p;
    }
    QStringList ex;
    for (const char *f : {kGameFile, kStatsFile, kLockFile})
        ex << g.folder + QLatin1Char('/') + QLatin1String(f);
    // The profiles' stats and run locks.
    for (const QString &f : QDir(g.folder).entryList({QStringLiteral("stats.*.json"), QStringLiteral(".trebucket.*.lock")},
                                                    QDir::Files | QDir::Hidden))
        ex << g.folder + QLatin1Char('/') + f;
    // Profiles' dirs are inside the unprofiled ones unless {profile} is
    // written in the middle of a path; this profile's are listed too.
    const QString me = currentProfile();
    ex << g.logsDir() << g.coverDir() << g.screenshotsDir(QString()) << g.screenshotsDir(me) << g.wineSavesDir() << p.output;
    for (const Version &o : g.versions()) {
        for (const Layer &l : o.layers)
            ex << g.layerPath(l);
        for (const PatchRef &pr : o.patches)
            ex << g.patchPath(pr);
        ex << g.dataDirs(o, QString()) << g.dataDirs(o, me);
        // Discs stay where `discs` says they are.
        for (const DiscRef &d : o.discs)
            ex << discSourceFiles(g, d);
    }
    ex << g.folder + QStringLiteral("/disc-cache");
    // Also the default data dir this version gets after conversion.
    ex << g.dataDir(v, QString()) << g.dataDir(v, me);
    ex.removeDuplicates();
    for (const QString &e : ex)
        if (isInside(e, p.sourceFolder, false))
            p.excluded << e;
    return p;
}

namespace {
struct Writer {
    struct archive *a = archive_write_new();
    ~Writer() { archive_write_free(a); }
    QString error() const { return dec(archive_error_string(a)); }
};

struct Item {
    QString rel;
    struct stat st;
};

// False with *err when something cannot be read: the archive takes the
// folder's place, so it must not lack files that are there.
bool collect(const QString &root, const QString &rel, const QSet<QString> &excluded, QList<Item> *out, QStringList *warnings,
             QString *err)
{
    const QString dir = rel.isEmpty() ? root : root + QLatin1Char('/') + rel;
    DIR *d = opendir(enc(dir).constData());
    if (!d) {
        *err = QStringLiteral("cannot read %1: %2").arg(dir, dec(strerror(errno)));
        return false;
    }
    QStringList names;
    errno = 0;
    while (struct dirent *de = readdir(d)) {
        if (strcmp(de->d_name, ".") && strcmp(de->d_name, ".."))
            names << dec(de->d_name);
        errno = 0;
    }
    const int readError = errno;
    closedir(d);
    if (readError) {
        *err = QStringLiteral("cannot read %1: %2").arg(dir, dec(strerror(readError)));
        return false;
    }
    std::sort(names.begin(), names.end());
    for (const QString &n : names) {
        const QString r = rel.isEmpty() ? n : rel + QLatin1Char('/') + n;
        const QString full = root + QLatin1Char('/') + r;
        if (excluded.contains(full))
            continue;
        Item it{r, {}};
        if (lstat(enc(full).constData(), &it.st) != 0) {
            if (errno == ENOENT)
                continue;   // deleted since
            *err = QStringLiteral("cannot read %1: %2").arg(full, dec(strerror(errno)));
            return false;
        }
        if (!S_ISREG(it.st.st_mode) && !S_ISDIR(it.st.st_mode) && !S_ISLNK(it.st.st_mode)) {
            warnings->append(QStringLiteral("skipped special file %1").arg(r));
            continue;
        }
        out->append(it);
        if (S_ISDIR(it.st.st_mode) && !collect(root, r, excluded, out, warnings, err))
            return false;
    }
    return true;
}
} // namespace

ConvertResult writeZipFromFolder(const ConvertPlan &plan, const std::function<void(qint64, qint64)> &progress)
{
    return packFolder({plan.sourceFolder, plan.output, plan.excluded, PackLevel::Normal}, progress);
}

// The format follows the file name. libarchive's option names differ between
// the two; a level a format has no use for (store) is simply not set.
static bool setPackFormat(struct archive *a, const QString &output, PackLevel level, QString *err)
{
    const char *fmt = "zip";
    if (output.endsWith(QLatin1String(".7z"), Qt::CaseInsensitive)) {
        fmt = "7zip";
        archive_write_set_format_7zip(a);
    } else if (output.endsWith(QLatin1String(".zip"), Qt::CaseInsensitive)) {
        archive_write_set_format_zip(a);
        archive_write_set_format_option(a, "zip", "hdrcharset", "UTF-8");
    } else {
        *err = QStringLiteral("%1: only .zip and .7z can be written").arg(output);
        return false;
    }
    const char *method = level == PackLevel::Store ? "store" : strcmp(fmt, "zip") == 0 ? "deflate" : "lzma2";
    if (archive_write_set_format_option(a, fmt, "compression", method) < ARCHIVE_WARN) {
        *err = dec(archive_error_string(a));
        return false;
    }
    if (level == PackLevel::Store)
        return true;
    const char *lvl = level == PackLevel::Fast ? "1" : level == PackLevel::Max ? "9" : "6";
    if (archive_write_set_format_option(a, fmt, "compression-level", lvl) < ARCHIVE_WARN) {
        *err = dec(archive_error_string(a));
        return false;
    }
    return true;
}

ConvertResult packFolder(const PackJob &plan, const std::function<void(qint64, qint64)> &progress)
{
    ConvertResult res;
    QList<Item> items;
    if (!collect(plan.sourceFolder, QString(), QSet<QString>(plan.excluded.cbegin(), plan.excluded.cend()), &items,
                 &res.warnings, &res.error))
        return res;
    qint64 total = 0;
    for (const Item &i : items)
        if (S_ISREG(i.st.st_mode))
            total += i.st.st_size;

    QByteArray tmpl = enc(plan.output + QStringLiteral(".tmp-XXXXXX"));
    const int fd = mkostemp(tmpl.data(), O_CLOEXEC);
    if (fd < 0) {
        res.error = QStringLiteral("cannot create %1: %2").arg(plan.output, dec(strerror(errno)));
        return res;
    }
    const QString tmp = QString::fromUtf8(tmpl);
    // Closed after the archive writer is gone: freeing a writer that was not
    // closed still flushes to its file.
    struct Fd {
        int fd;
        ~Fd() { reset(); }
        void reset()
        {
            if (fd >= 0)
                ::close(fd);
            fd = -1;
        }
    } closer{fd};
    auto failTmp = [&](const QString &e) {
        res.error = e;
        QFile::remove(tmp);
        return res;
    };

    QMap<QString, QByteArray> hashes;
    {
        Writer w;
        QString formatError;
        if (!setPackFormat(w.a, plan.output, plan.level, &formatError))
            return failTmp(formatError);
        if (archive_write_open_fd(w.a, fd) != ARCHIVE_OK)
            return failTmp(w.error());
        QByteArray buf(1 << 20, Qt::Uninitialized);
        qint64 done = 0;
        for (const Item &i : items) {
            struct archive_entry *e = archive_entry_new();
            const QByteArray name = enc(i.rel);
            archive_entry_set_pathname_utf8(e, name.constData());
            archive_entry_set_perm(e, i.st.st_mode & 0777);
            archive_entry_set_mtime(e, i.st.st_mtim.tv_sec, i.st.st_mtim.tv_nsec);
            const QString full = plan.sourceFolder + QLatin1Char('/') + i.rel;
            if (S_ISDIR(i.st.st_mode)) {
                archive_entry_set_filetype(e, AE_IFDIR);
            } else if (S_ISLNK(i.st.st_mode)) {
                char t[4096];
                const ssize_t n = readlink(enc(full).constData(), t, sizeof(t) - 1);
                t[n > 0 ? n : 0] = 0;
                archive_entry_set_filetype(e, AE_IFLNK);
                archive_entry_set_symlink_utf8(e, t);
                bool escapes = t[0] == '/';
                if (!escapes)
                    escapes = !isInside(resolvePath(QFileInfo(full).absolutePath(), dec(t)), plan.sourceFolder);
                if (escapes)
                    res.warnings << QStringLiteral("symlink %1 points outside the folder; it will not be extracted").arg(i.rel);
            } else {
                archive_entry_set_filetype(e, AE_IFREG);
                archive_entry_set_size(e, i.st.st_size);
            }
            if (archive_write_header(w.a, e) < ARCHIVE_WARN) {
                archive_entry_free(e);
                return failTmp(QStringLiteral("%1: %2").arg(i.rel, w.error()));
            }
            archive_entry_free(e);
            if (S_ISREG(i.st.st_mode)) {
                const int in = ::open(enc(full).constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
                if (in < 0)
                    return failTmp(QStringLiteral("cannot read %1: %2").arg(i.rel, dec(strerror(errno))));
                Hasher h;
                qint64 got = 0;
                for (;;) {
                    const ssize_t n = ::read(in, buf.data(), size_t(buf.size()));
                    if (n < 0 && errno == EINTR)
                        continue;
                    if (n < 0) {
                        ::close(in);
                        return failTmp(QStringLiteral("cannot read %1: %2").arg(i.rel, dec(strerror(errno))));
                    }
                    if (n == 0)
                        break;
                    h.add(buf.constData(), size_t(n));
                    if (archive_write_data(w.a, buf.constData(), size_t(n)) < 0) {
                        ::close(in);
                        return failTmp(QStringLiteral("%1: %2").arg(i.rel, w.error()));
                    }
                    got += n;
                    done += n;
                    if (progress)
                        progress(done, total);
                }
                ::close(in);
                if (got != i.st.st_size)
                    return failTmp(QStringLiteral("%1 changed while it was read").arg(i.rel));
                hashes.insert(i.rel, h.hex());
                ++res.files;
                res.bytes += got;
            }
        }
        if (archive_write_close(w.a) != ARCHIVE_OK)
            return failTmp(w.error());
    }
    if (fsync(fd) != 0)
        return failTmp(QStringLiteral("fsync: %1").arg(dec(strerror(errno))));
    closer.reset();

    // Verify: read every entry back.
    QString e;
    const auto back = hashArchiveEntries(tmp, QStringLiteral("UTF-8"), {}, &e);
    if (!back)
        return failTmp(QStringLiteral("verification failed: %1").arg(e));
    if (*back != hashes) {
        QStringList bad;
        for (auto it = hashes.begin(); it != hashes.end(); ++it)
            if (back->value(it.key()) != it.value())
                bad << it.key();
        return failTmp(QStringLiteral("verification failed: %1 file(s) differ (%2)")
                           .arg(qMax(qsizetype(1), bad.size()))
                           .arg(bad.mid(0, 5).join(QLatin1String(", "))));
    }
    const QByteArray sha = sha256File(tmp, &e);
    if (sha.isEmpty())
        return failTmp(e);
    if (::rename(enc(tmp).constData(), enc(plan.output).constData()) != 0)
        return failTmp(QStringLiteral("cannot rename to %1: %2").arg(plan.output, dec(strerror(errno))));
    ::chmod(enc(plan.output).constData(), 0444);
    res.sha256 = QString::fromLatin1(sha);
    res.ok = true;
    return res;
}

QJsonObject convertedVersion(const QJsonObject &version, const Game &g, const ConvertPlan &plan, const QString &sha256)
{
    QJsonObject v = version;
    QJsonObject src = v.value(QLatin1String("source")).toObject();
    src.insert(QStringLiteral("type"), QStringLiteral("archive"));
    src.insert(QStringLiteral("path"), isInside(plan.output, g.folder) ? relativeTo(plan.output, g.folder) : plan.output);
    if (!sha256.isEmpty())
        src.insert(QStringLiteral("sha256"), sha256);
    src.remove(QStringLiteral("encoding"));  // written as UTF-8 names
    v.insert(QStringLiteral("source"), src);
    return v;
}

} // namespace tb
