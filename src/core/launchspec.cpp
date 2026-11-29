// SPDX-License-Identifier: EUPL-1.2
#include "launchspec.h"
#include "discs.h"
#include "libs.h"
#include "padmap.h"
#include "players.h"
#include "profiles.h"
#include "settings.h"
#include "util.h"

#include <QDir>
#include <QFileInfo>
#include <QProcessEnvironment>
#include <QRegularExpression>

namespace tb {

static QString discPlaceholder(const QString &name, const Placeholders &ph, bool *known, QStringList *problems)
{
    static const QRegularExpression re(QStringLiteral("\\Adisc(s)?(?:([1-9][0-9]?)|_([a-z]))?\\z"));
    const auto m = re.match(name);
    *known = m.hasMatch() && !(m.hasCaptured(1) && m.hasCaptured(2));
    if (!*known)
        return QString();
    const auto problem = [&](const QString &p) {
        if (problems && !problems->contains(p))
            problems->append(p);
        return QString();
    };
    if (m.hasCaptured(2)) {
        const int n = m.captured(2).toInt();
        if (n > ph.discImages.size())
            return problem(QStringLiteral("{%1}: the version has no disc %2").arg(name).arg(n));
        return ph.discImages.at(n - 1);
    }
    const QString drive = m.captured(3);
    const QList<int> *discs = nullptr;
    for (const auto &d : ph.discDrives)
        if (drive.isEmpty() || d.first == drive) {
            discs = &d.second;
            break;
        }
    if (!discs || discs->isEmpty())
        return problem(drive.isEmpty() ? QStringLiteral("{%1}: the version has no discs").arg(name)
                                       : QStringLiteral("{%1}: the version has no disc in drive %2").arg(name, drive));
    if (!m.hasCaptured(1))
        return ph.discImages.value(discs->first());
    QStringList quoted;
    for (int i : *discs) {
        const QString img = ph.discImages.value(i);
        if (img.contains(QLatin1Char('"')))
            return problem(QStringLiteral("{%1}: %2 has a double quote in its path").arg(name, img));
        quoted << QLatin1Char('"') + img + QLatin1Char('"');
    }
    return quoted.join(QLatin1Char(' '));
}

QString expandPlaceholders(const QString &s, const Placeholders &ph, QStringList *unknown, bool *usedData,
                           QStringList *problems)
{
    static const QRegularExpression re(QStringLiteral("\\{([A-Za-z_][A-Za-z0-9_]*)\\}"));
    QString out;
    int last = 0;
    auto it = re.globalMatch(s);
    while (it.hasNext()) {
        const auto m = it.next();
        out += s.mid(last, m.capturedStart() - last);
        const QString name = m.captured(1);
        if (name == QLatin1String("gamedir"))
            out += ph.gamedir;
        else if (name == QLatin1String("root"))
            out += ph.root;
        else if (name == QLatin1String("version"))
            out += ph.version;
        else if (name == QLatin1String("profile"))
            out += ph.profile;
        else if (name == QLatin1String("data")) {
            if (!ph.archive && usedData)
                *usedData = true;
            out += ph.data;
        } else {
            bool known = false;
            const QString disc = name.startsWith(QLatin1String("disc")) ? discPlaceholder(name, ph, &known, problems)
                                                                        : QString();
            if (known) {
                out += disc;
            } else {
                if (unknown && !unknown->contains(name))
                    unknown->append(name);
                out += m.captured(0);
            }
        }
        last = m.capturedEnd();
    }
    out += s.mid(last);
    return out;
}

QString mapRunner(const QString &program)
{
    if (program.isEmpty() || program.contains(QLatin1Char('/')))
        return program;
    const QString mapped = runner(program);
    return mapped.isEmpty() ? program : expandTilde(mapped);
}

QString wineRunnerName(const QString &asWritten)
{
    if (asWritten.isEmpty())
        return QStringLiteral("wine");
    return asWritten.contains(QLatin1Char('/')) ? QString() : asWritten;
}

QString resolveWineBinary(const QString &asWritten)
{
    QString b = expandTilde(mapRunner(asWritten.isEmpty() ? QStringLiteral("wine") : asWritten));
    if (QFileInfo(b).isDir()) {
        for (const char *cand : {"bin/wine", "files/bin/wine", "dist/bin/wine", "wine"}) {
            const QString p = b + QLatin1Char('/') + QLatin1String(cand);
            if (QFileInfo(p).isFile())
                return p;
        }
        return b + QStringLiteral("/bin/wine");
    }
    const QString found = findExecutable(b);
    return found.isEmpty() ? b : found;
}

static QString programProblem(const QString &program)
{
    if (program.isEmpty() || program.contains(QLatin1Char('/')) || program.contains(QLatin1Char('{')))
        return {};
    const QString mapped = mapRunner(program);
    if (!mapped.contains(QLatin1Char('/'))) {
        if (findExecutable(mapped).isEmpty())
            return QStringLiteral("'%1' not found; set it as a runner in Settings or with "
                                  "`trebucket config runner %1 PATH`").arg(program);
        return {};
    }
    const QFileInfo fi(mapped);
    if (!fi.isFile() || !fi.isExecutable())
        return QStringLiteral("runner '%1' is %2, which is not an executable file").arg(program, mapped);
    return {};
}

QString runnerProblem(const Version &v)
{
    if (v.isWine()) {
        const QString wine = resolveWineBinary(v.wine.binary);
        const QFileInfo fi(wine);
        if (!fi.isFile() || !fi.isExecutable()) {
            const QString name = wineRunnerName(v.wine.binary);
            return name.isEmpty() ? QStringLiteral("Wine not found: %1").arg(wine)
                                  : QStringLiteral("Wine not found; set the runner '%1' in Settings or with "
                                                   "`trebucket config runner %1 PATH`").arg(name);
        }
    } else {
        const QString e = programProblem(v.executable);
        if (!e.isEmpty())
            return e;
    }
    for (const QList<QStringList> *cmds : {&v.pre, &v.post})
        for (const QStringList &c : *cmds) {
            const QString e = programProblem(c.value(0));
            if (!e.isEmpty())
                return e;
        }
    return {};
}

QString wineserverFor(const QString &wineBinary)
{
    const QFileInfo fi(wineBinary);
    if (fi.isAbsolute()) {
        const QString sibling = fi.absolutePath() + QStringLiteral("/wineserver");
        if (QFileInfo(sibling).isFile())
            return sibling;
    }
    const QString found = findExecutable(QStringLiteral("wineserver"));
    return found.isEmpty() ? QStringLiteral("wineserver") : found;
}

static void setEnv(EnvList &env, const QString &k, const QString &v)
{
    for (auto &p : env)
        if (p.first == k) {
            p.second = v;
            return;
        }
    env.append({k, v});
}

static QString getEnv(const EnvList &env, const QString &k, bool *found = nullptr)
{
    for (const auto &p : env)
        if (p.first == k) {
            if (found)
                *found = true;
            return p.second;
        }
    if (found)
        *found = false;
    return QString();
}

LaunchSpec buildLaunchSpec(const Game &g, const Version &v, const QString &root, const QList<Player> &players)
{
    LaunchSpec s;
    s.ph.gamedir = g.folder;
    s.ph.root = root;
    s.ph.archive = v.isArchive();
    s.ph.data = v.isArchive() ? g.dataDir(v) : QString();
    s.ph.version = v.id;
    s.ph.profile = currentProfile();
    for (const DiscSlot &d : discSlots(g, v))
        s.ph.discImages << d.image;
    s.ph.discDrives = discDrives(v);

    QStringList unknown, problems;
    bool usedData = false;
    auto ex = [&](const QString &x) { return expandPlaceholders(x, s.ph, &unknown, &usedData, &problems); };

    s.workingDir = ex(v.workingDir.isEmpty() ? QStringLiteral("{root}") : v.workingDir);
    if (QFileInfo(s.workingDir).isRelative())
        s.workingDir = resolvePath(root, s.workingDir);

    s.env.append({QStringLiteral("TREBUCKET_ROOT"), s.ph.root});
    s.env.append({QStringLiteral("TREBUCKET_GAMEDIR"), s.ph.gamedir});
    if (v.isArchive())
        s.env.append({QStringLiteral("TREBUCKET_DATA"), s.ph.data});
    s.env.append({QStringLiteral("TREBUCKET_VERSION"), s.ph.version});
    if (!s.ph.profile.isEmpty())
        s.env.append({QStringLiteral("TREBUCKET_PROFILE"), s.ph.profile});
    if (v.redirectsHome()) {
        const QString home = root + QLatin1Char('/') + QLatin1String(Version::kHomeDir);
        if (v.home == QLatin1String("full")) {
            setEnv(s.env, QStringLiteral("HOME"), home);
            // The cache and the X cookie stay where they are.
            setEnv(s.env, QStringLiteral("XDG_CACHE_HOME"), xdgCacheHome());
            const QString xauth = QDir::homePath() + QStringLiteral("/.Xauthority");
            if (qEnvironmentVariableIsEmpty("XAUTHORITY") && QFileInfo::exists(xauth))
                setEnv(s.env, QStringLiteral("XAUTHORITY"), xauth);
        }
        setEnv(s.env, QStringLiteral("XDG_CONFIG_HOME"), home + QStringLiteral("/.config"));
        setEnv(s.env, QStringLiteral("XDG_DATA_HOME"), home + QStringLiteral("/.local/share"));
        setEnv(s.env, QStringLiteral("XDG_STATE_HOME"), home + QStringLiteral("/.local/state"));
    }
    for (const auto &e : v.env)
        setEnv(s.env, e.first, ex(e.second));

    // A mapped pad is hidden from the game (the `__padmap` helper grabs its
    // evdev devices): SDL games are kept off hidraw, where a grab does not
    // reach, and Wine's own HID bus is turned off below.
    QString padErr;
    const QJsonObject padDefaults = pad::loadDefaults(&padErr);
    if (!padErr.isEmpty())
        s.warnings << QStringLiteral("gamepad defaults: %1").arg(padErr);
    const bool split = multiplayerOf(g.doc, v.id).split();
    s.gamepad = split ? pad::resolvePlayer(g.doc, v, padDefaults, 1) : pad::resolve(g.doc, v, padDefaults);
    if (split && !players.isEmpty()) {
        s.gamepad.reset();
        for (int i = 0; i < players.size(); ++i) {
            s.playerMappings << pad::resolvePlayer(g.doc, v, padDefaults, i + 1);
            if (!s.gamepad)
                s.gamepad = s.playerMappings.last();
        }
    }
    // Every mapping in use: a real pad stays hidden if any wants it hidden,
    // and a virtual pad has to reach the game.
    QList<QJsonObject> mappings;
    if (s.playerMappings.isEmpty() && s.gamepad)
        mappings << *s.gamepad;
    for (const std::optional<QJsonObject> &m : std::as_const(s.playerMappings))
        if (m)
            mappings << *m;
    bool hidePad = false, virtualPad = false;
    for (const QJsonObject &m : std::as_const(mappings)) {
        hidePad = hidePad || !m.value(QLatin1String("passthrough")).toBool();
        virtualPad = virtualPad || m.value(QLatin1String("virtualPad")).toBool();
    }
    const auto envDefault = [&s](const QString &name, const QString &value) {
        bool has = false;
        getEnv(s.env, name, &has);
        if (!has)
            setEnv(s.env, name, value);
    };
    if (hidePad)
        envDefault(QStringLiteral("SDL_JOYSTICK_HIDAPI"), QStringLiteral("0"));
    // A virtual pad is the only one an SDL game (Wine's bus included) sees.
    if (virtualPad)
        envDefault(QStringLiteral("SDL_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT"), pad::virtualPadSdlId());

    QString exe = ex(v.executable);
    if (exe.isEmpty())
        s.errors << QStringLiteral("executable is empty");

    if (v.isWine()) {
        s.winePrefix = g.winePrefix(v);
        s.wineBinary = resolveWineBinary(v.wine.binary);
        s.wineserver = wineserverFor(s.wineBinary);
        bool has = false;
        getEnv(s.env, QStringLiteral("WINEPREFIX"), &has);
        if (has)
            s.winePrefix = expandTilde(getEnv(s.env, QStringLiteral("WINEPREFIX")));
        else
            setEnv(s.env, QStringLiteral("WINEPREFIX"), s.winePrefix);
        getEnv(s.env, QStringLiteral("WINEDEBUG"), &has);
        if (!has)
            setEnv(s.env, QStringLiteral("WINEDEBUG"), v.wine.debug.isEmpty() ? QStringLiteral("fixme-all") : v.wine.debug);
        QStringList overrides = mergedDllOverrides(v);
        const QString userOv = getEnv(s.env, QStringLiteral("WINEDLLOVERRIDES"));
        if (!userOv.isEmpty())
            overrides << userOv.split(QLatin1Char(';'), Qt::SkipEmptyParts);
        bool menu = false;
        for (const QString &o : overrides)
            menu = menu || o.startsWith(QLatin1String("winemenubuilder"), Qt::CaseInsensitive);
        if (!menu)
            overrides << QStringLiteral("winemenubuilder.exe=d");
        bool bus = false;
        for (const QString &o : overrides)
            bus = bus || o.startsWith(QLatin1String("winebus"), Qt::CaseInsensitive);
        if (hidePad && !virtualPad && !bus)
            overrides << QStringLiteral("winebus.sys=d");
        setEnv(s.env, QStringLiteral("WINEDLLOVERRIDES"), overrides.join(QLatin1Char(';')));
        s.argv << s.wineBinary << exe;
    } else {
        exe = mapRunner(exe);
        if (exe.contains(QLatin1Char('/')) && QFileInfo(exe).isRelative())
            exe = resolvePath(s.workingDir, exe);
        s.argv << exe;
    }
    for (const QString &a : v.arguments)
        s.argv << ex(a);
    for (const QStringList &c : v.pre) {
        QStringList x;
        for (const QString &a : c)
            x << ex(a);
        if (!x.isEmpty())
            x[0] = mapRunner(x[0]);
        s.pre << x;
    }
    for (const QStringList &c : v.post) {
        QStringList x;
        for (const QString &a : c)
            x << ex(a);
        if (!x.isEmpty())
            x[0] = mapRunner(x[0]);
        s.post << x;
    }
    for (const QString &u : unknown)
        s.errors << QStringLiteral("unknown placeholder {%1}").arg(u);
    if (usedData)
        s.errors << QStringLiteral("{data} is only available in archive mode");
    s.errors << problems;
    return s;
}

QStringList mergedEnvironment(const EnvList &changes)
{
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    for (const auto &p : changes)
        env.insert(p.first, p.second);
    return env.toStringList();
}

} // namespace tb
