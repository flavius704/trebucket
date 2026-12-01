// SPDX-License-Identifier: EUPL-1.2
#include "settings.h"
#include "profiles.h"
#include "library.h"
#include "localcopy.h"
#include "lock.h"
#include "util.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRandomGenerator>
#include <QSettings>

#include <algorithm>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tb {

static const QString kPointer = QStringLiteral("config/dir");

QString localSettingsFile() { return defaultConfigDir() + QStringLiteral("/trebucket.conf"); }
QString settingsFile() { return configDir() + QStringLiteral("/trebucket.conf"); }

bool isPointerKey(const QString &key)
{
    return key.startsWith(QLatin1String("config/")) || key.startsWith(QLatin1String("serve/"))
        || key.startsWith(QLatin1String("security/")) || key.startsWith(QLatin1String("audio/"));
}

QString settingsFileFor(const QString &key) { return isPointerKey(key) ? localSettingsFile() : settingsFile(); }

QVariant setting(const QString &key, const QVariant &def)
{
    QSettings s(settingsFileFor(key), QSettings::IniFormat);
    return s.value(key, def);
}

void setSetting(const QString &key, const QVariant &value)
{
    QSettings s(settingsFileFor(key), QSettings::IniFormat);
    if (value.isValid())
        s.setValue(key, value);
    else
        s.remove(key);
    s.sync();
}

int logsToKeep()
{
    const int n = setting(QStringLiteral("logs/keep"), 20).toInt();
    return n < 1 ? 1 : n;
}

QString globalWorkRoot()
{
    const QString w = setting(QStringLiteral("archive/workRoot")).toString();
    return w.isEmpty() ? defaultWorkRoot() : expandTilde(w);
}

const QList<int> &buildExpiryChoices()
{
    static const QList<int> c{0, 7, 14, 30, 91, 183, 365};
    return c;
}

int monthsToDays(int months) { return qRound(months * 365.0 / 12); }

int buildExpiryDays()
{
    bool ok = false;
    const QVariant d = setting(QStringLiteral("archive/buildExpiryDays"));
    if (d.isValid()) {
        const int n = d.toInt(&ok);
        return ok && n > 0 && n <= kMaxBuildExpiryDays ? n : 0;
    }
    // Before days: archive/buildExpiryMonths, one of 0, 1, 3, 6, 12.
    const int m = setting(QStringLiteral("archive/buildExpiryMonths"), 0).toInt(&ok);
    return ok && m > 0 && m <= 12 ? monthsToDays(m) : 0;
}

void setBuildExpiryDays(int days)
{
    setSetting(QStringLiteral("archive/buildExpiryDays"), days);
    setSetting(QStringLiteral("archive/buildExpiryMonths"), QVariant());
}

QString describeExpiry(int days)
{
    if (days <= 0)
        return QStringLiteral("never");
    for (const int m : {1, 3, 6, 12})
        if (days == monthsToDays(m))
            return m == 12 ? QStringLiteral("1 year") : QStringLiteral("%1 month%2").arg(m).arg(m == 1 ? "" : "s");
    if (days % 7 == 0 && days <= 12 * 7)
        return QStringLiteral("%1 week%2").arg(days / 7).arg(days == 7 ? "" : "s");
    return QStringLiteral("%1 day%2").arg(days).arg(days == 1 ? "" : "s");
}

std::optional<int> parseExpiry(const QString &text)
{
    QString t = text.trimmed().toLower();
    if (t == QLatin1String("never") || t == QLatin1String("off"))
        return 0;
    int unit = 0;   // days per unit; 0: months
    if (t.endsWith(QLatin1Char('d')))
        unit = 1;
    else if (t.endsWith(QLatin1Char('w')))
        unit = 7;
    else if (t.endsWith(QLatin1Char('y')))
        unit = 365;
    else if (t.endsWith(QLatin1Char('m')))
        unit = -1;
    if (unit != 0)
        t.chop(1);
    bool ok = false;
    const int n = t.toInt(&ok);
    if (!ok || n < 0 || n > kMaxBuildExpiryDays)
        return std::nullopt;
    const qint64 days = unit > 0 ? qint64(n) * unit : monthsToDays(n);
    if (days > kMaxBuildExpiryDays)
        return std::nullopt;
    return int(days);
}

bool relativeLibraryPaths() { return setting(QStringLiteral("library/relativePaths"), false).toBool(); }

bool gamesNetworkBlocked() { return setting(QStringLiteral("network/blockGames"), false).toBool(); }
bool gamesMayLiftNetworkBlock() { return setting(QStringLiteral("network/allowGameOverride"), false).toBool(); }

QString configDirSource()
{
    if (!qgetenv("TREBUCKET_CONFIG_DIR").isEmpty())
        return QStringLiteral("env");
    if (QFileInfo::exists(localSettingsFile())
        && !QSettings(localSettingsFile(), QSettings::IniFormat).value(kPointer).toString().isEmpty())
        return QStringLiteral("pointer");
    return QStringLiteral("default");
}

static QStringList settingKeys(const QString &conf)
{
    QStringList out;
    if (!QFileInfo::exists(conf))
        return out;
    QSettings s(conf, QSettings::IniFormat);
    for (const QString &k : s.allKeys())
        if (!isPointerKey(k))
            out << k;
    return out;
}

bool configDirHasConfig(const QString &dir)
{
    return QFileInfo::exists(dir + QStringLiteral("/library.json"))
        || QFileInfo::exists(dir + QStringLiteral("/profiles.json"))
        || !settingKeys(dir + QStringLiteral("/trebucket.conf")).isEmpty();
}

SwitchResult switchConfigDir(const QString &dirIn, bool useExisting, bool replace)
{
    SwitchResult r;
    if (!qgetenv("TREBUCKET_CONFIG_DIR").isEmpty()) {
        r.error = QStringLiteral("TREBUCKET_CONFIG_DIR is set; unset it to change the config folder");
        return r;
    }
    if (configDirOffline()) {
        r.error = QStringLiteral("%1 cannot be reached (trebucket is using its local copy); change the config folder "
                                 "once it is back")
                      .arg(configDirTarget());
        return r;
    }
    // What was changed here reaches the current folder first.
    if (localCopyEnabled())
        LocalCopy::sync(LocalCopy::Scope::Light);
    const QString def = defaultConfigDir();
    const QString target = dirIn.isEmpty() ? def : canonicalFolder(dirIn);
    const QString current = configDir();
    if (canonicalFolder(current) == target) {
        r.ok = true;
        return r;
    }
    if (!QDir().mkpath(target)) {
        r.error = QStringLiteral("cannot create %1").arg(target);
        return r;
    }
    if (!QFileInfo(target).isWritable()) {
        r.error = QStringLiteral("%1 is not writable").arg(target);
        return r;
    }

    const QString targetConf = target + QStringLiteral("/trebucket.conf");
    const QString targetLib = target + QStringLiteral("/library.json");
    const bool has = configDirHasConfig(target);
    if (has && !useExisting && !replace) {
        r.error = QStringLiteral("%1 already holds a trebucket config; use it as is or replace it").arg(target);
        return r;
    }
    if (has && useExisting) {
        r.usedExisting = true;
    } else {
        // Copy the settings and the library from the current dir.
        Library lib;
        QString err;
        if (!lib.loadShared(&err)) {
            r.error = err;
            return r;
        }
        const QString curConf = settingsFile();
        const bool relative = relativeLibraryPaths();
        {
            QSettings src(curConf, QSettings::IniFormat);
            QSettings dst(targetConf, QSettings::IniFormat);
            for (const QString &k : settingKeys(targetConf))
                dst.remove(k);
            for (const QString &k : settingKeys(curConf))
                dst.setValue(k, src.value(k));
            dst.sync();
            if (dst.status() != QSettings::NoError) {
                r.error = QStringLiteral("cannot write %1").arg(targetConf);
                return r;
            }
        }
        // The MCP key is a secret: its file is readable only by the owner.
        if (settingKeys(targetConf).contains(QStringLiteral("mcp/key")))
            QFile::setPermissions(targetConf, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        auto lock = lockForWrite(targetLib, &err);
        if (!lock || !Library::write(targetLib, lib.folders, relative, &err)) {
            r.error = err;
            return r;
        }
        // The profiles go along (which one this machine uses does not: it is
        // local). Without any here, the target's are moved aside.
        const QString curProfiles = configDir() + QStringLiteral("/profiles.json");
        const QString targetProfiles = target + QStringLiteral("/profiles.json");
        if (QFileInfo::exists(targetProfiles)) {
            const QString bak = targetProfiles + QStringLiteral(".bak");
            QFile::remove(bak);
            if (!QFile::rename(targetProfiles, bak)) {
                r.error = QStringLiteral("cannot move %1 aside").arg(targetProfiles);
                return r;
            }
        }
        if (QFileInfo::exists(curProfiles)) {
            if (!QFile::copy(curProfiles, targetProfiles)) {
                r.error = QStringLiteral("cannot copy %1 to %2").arg(curProfiles, target);
                return r;
            }
            QFile::setPermissions(targetProfiles, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        }
    }

    QSettings local(localSettingsFile(), QSettings::IniFormat);
    if (target == canonicalFolder(def)) {
        local.remove(kPointer);
    } else {
        // Everything else now lives in the target; the local file is only the
        // pointer, this machine's profile choice and serve/*.
        QVariantMap keep;
        for (const QString &k : local.allKeys())
            if (isPointerKey(k))
                keep.insert(k, local.value(k));
        local.clear();
        for (auto it = keep.cbegin(); it != keep.cend(); ++it)
            local.setValue(it.key(), it.value());
        local.setValue(kPointer, target);
    }
    local.sync();
    if (local.status() != QSettings::NoError) {
        r.error = QStringLiteral("cannot write %1").arg(localSettingsFile());
        return r;
    }
    LocalCopy::forgetConfig();  // it was the copy of the previous folder
    r.ok = true;
    return r;
}

QMap<QString, QString> runners()
{
    QMap<QString, QString> out;
    if (!QFileInfo::exists(settingsFile()))
        return out;
    QSettings s(settingsFile(), QSettings::IniFormat);
    s.beginGroup(QStringLiteral("runners"));
    for (const QString &k : s.childKeys())
        out.insert(k, s.value(k).toString());
    return out;
}

QString runner(const QString &name)
{
    if (name.isEmpty() || name.contains(QLatin1Char('/')))
        return QString();
    return setting(QStringLiteral("runners/") + name).toString();
}

void setRunner(const QString &name, const QString &path)
{
    setSetting(QStringLiteral("runners/") + name, path.isEmpty() ? QVariant() : QVariant(path));
}

QMap<QString, QStringList> extractors()
{
    QMap<QString, QStringList> out;
    if (!QFileInfo::exists(settingsFile()))
        return out;
    QSettings s(settingsFile(), QSettings::IniFormat);
    s.beginGroup(QStringLiteral("extractors"));
    for (const QString &k : s.childKeys()) {
        QStringList cmd;
        for (const QJsonValue &v : QJsonDocument::fromJson(s.value(k).toString().toUtf8()).array())
            cmd << v.toString();
        if (!cmd.isEmpty() && !cmd.first().isEmpty())
            out.insert(k, cmd);
    }
    return out;
}

QStringList extractorFor(const QString &fileName)
{
    const QString name = QFileInfo(fileName).fileName().toLower();
    if (!name.contains(QLatin1Char('.')))
        return {};
    const auto all = extractors();
    QString best;
    for (auto it = all.cbegin(); it != all.cend(); ++it)
        if (name.endsWith(QLatin1Char('.') + it.key()) && it.key().size() > best.size())
            best = it.key();
    return best.isEmpty() ? QStringList() : all.value(best);
}

void setExtractor(const QString &ext, const QStringList &command)
{
    setSetting(QStringLiteral("extractors/") + ext,
               command.isEmpty() ? QVariant()
                                 : QVariant(QString::fromUtf8(
                                       QJsonDocument(QJsonArray::fromStringList(command)).toJson(QJsonDocument::Compact))));
}

// ---- serve -----------------------------------------------------------------

static QVariant serveValue(const QString &name, const char *legacy)
{
    const QVariant v = QSettings(localSettingsFile(), QSettings::IniFormat).value(QStringLiteral("serve/") + name);
    if (v.isValid() || !legacy)
        return v;
    return QSettings(settingsFile(), QSettings::IniFormat).value(QLatin1String(legacy));
}

QString defaultServeListen() { return QStringLiteral("127.0.0.1:7480"); }

ServeSettings serveSettings()
{
    ServeSettings s;
    s.http = serveValue(QStringLiteral("http"), "mcp/serveInGui").toBool();
    s.listen = serveValue(QStringLiteral("listen"), "mcp/listen").toString().trimmed();
    if (s.listen.isEmpty())
        s.listen = defaultServeListen();
    s.key = serveValue(QStringLiteral("key"), "mcp/key").toString();
    s.haKey = serveValue(QStringLiteral("haKey"), nullptr).toString();
    const QVariant p = serveValue(QStringLiteral("trustedProxies"), nullptr);
    const QStringList raw = p.typeId() == QMetaType::QStringList ? p.toStringList()
                                                                 : p.toString().split(QLatin1Char(','));
    for (const QString &x : raw)
        if (!x.trimmed().isEmpty())
            s.trustedProxies << x.trimmed();
    s.sessions = serveValue(QStringLiteral("sessions"), nullptr).toString() != QLatin1String("false");
    s.tokenDays = std::clamp(serveValue(QStringLiteral("tokenDays"), nullptr).toInt(), 0, kMaxTokenDays);
    return s;
}

QString serveKey() { return serveSettings().key; }
QString serveListen() { return serveSettings().listen; }

// The key is a secret: the file is readable only by its owner, from before
// the secret goes in.
static void prepareLocalFile()
{
    mkpath(QFileInfo(localSettingsFile()).absolutePath());
    if (const int fd = ::open(enc(localSettingsFile()).constData(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600); fd >= 0) {
        ::fchmod(fd, 0600);
        ::close(fd);
    }
}

void setServeSetting(const QString &name, const QVariant &value)
{
    prepareLocalFile();
    QSettings s(localSettingsFile(), QSettings::IniFormat);
    if (value.isValid())
        s.setValue(QStringLiteral("serve/") + name, value);
    else
        s.remove(QStringLiteral("serve/") + name);
    s.sync();
    QFile::setPermissions(localSettingsFile(), QFileDevice::ReadOwner | QFileDevice::WriteOwner);
}

static const QString kCodeExecutionKey = QStringLiteral("security/codeExecution");

bool codeExecutionAllowed()
{
    const QString file = localSettingsFile();
    if (!QFile::exists(file))
        return true;
    if (QFile f(file); !f.open(QIODevice::ReadOnly))
        return false;
    QSettings s(file, QSettings::IniFormat);
    if (s.status() != QSettings::NoError)
        return false;
    // Not toString() alone: "forbid, please" reads as a list, and a list
    // converts to an empty string.
    const QVariant v = s.value(kCodeExecutionKey);
    return !v.isValid() || v.toString().trimmed().compare(QLatin1String("allow"), Qt::CaseInsensitive) == 0;
}

QString codeExecutionSetting()
{
    return codeExecutionAllowed() ? QStringLiteral("allow") : QStringLiteral("forbid");
}

QString codeExecutionRefusal()
{
    return QStringLiteral("code execution is forbidden on this machine; only editing codeExecution in %1 by hand allows it")
        .arg(localSettingsFile());
}

bool forbidCodeExecution(QString *err)
{
    prepareLocalFile();
    QSettings s(localSettingsFile(), QSettings::IniFormat);
    s.setValue(kCodeExecutionKey, QStringLiteral("forbid"));
    s.sync();
    QFile::setPermissions(localSettingsFile(), QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    if (s.status() == QSettings::NoError && !codeExecutionAllowed())
        return true;
    if (err)
        *err = QStringLiteral("cannot write %1").arg(localSettingsFile());
    return false;
}

QString serveTokenSecret()
{
    {
        QSettings s(localSettingsFile(), QSettings::IniFormat);
        const QString have = s.value(QStringLiteral("serve/tokenSecret")).toString();
        if (have.size() >= 32)
            return have;
    }
    QByteArray raw(32, Qt::Uninitialized);
    QRandomGenerator::system()->fillRange(reinterpret_cast<quint32 *>(raw.data()), raw.size() / 4);
    const QString secret = QString::fromLatin1(raw.toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals));
    mkpath(defaultConfigDir());
    setServeSetting(QStringLiteral("tokenSecret"), secret);
    return secret;
}

static QString newServeKey(const QString &name, const QString &prefix)
{
    QByteArray raw(32, Qt::Uninitialized);
    QRandomGenerator::system()->fillRange(reinterpret_cast<quint32 *>(raw.data()), raw.size() / 4);
    const QString key = prefix + QString::fromLatin1(raw.toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals));
    mkpath(defaultConfigDir());
    setServeSetting(name, key);
    return key;
}

QString generateServeKey() { return newServeKey(QStringLiteral("key"), QStringLiteral("tbk_")); }
QString generateServeHaKey() { return newServeKey(QStringLiteral("haKey"), QStringLiteral("tbh_")); }

} // namespace tb
