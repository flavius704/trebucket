// SPDX-License-Identifier: EUPL-1.2
#include "cli/cli.h"
#include "core/supervisor.h"
#ifdef TREBUCKET_HAVE_SDL
#include "pad/helper.h"
#endif
#ifdef TREBUCKET_HAVE_GUI
#include "gui/mainwindow.h"
#include "shared/quitsignals.h"

#include <QApplication>
#include <QIcon>
#endif
#ifdef TREBUCKET_HAVE_KIOSK
#include "kiosk/kiosk.h"
#endif

#include <QCoreApplication>
#include <QFileInfo>

#include <cstring>

// --config-dir DIR (anywhere before "--") is taken out of argv in every
// mode and becomes $TREBUCKET_CONFIG_DIR, absolute, so the supervisors and
// tools this process starts use the same config.
// --config-dir and --profile become environment variables, so every part
// (and every child process: supervisors, hand-overs) sees them.
static void takeConfigDir(int &argc, char **argv)
{
    const auto setDir = [](const char *v) {
        qputenv("TREBUCKET_CONFIG_DIR", QFileInfo(QString::fromLocal8Bit(v)).absoluteFilePath().toLocal8Bit());
    };
    const auto setProfile = [](const char *v) { qputenv("TREBUCKET_PROFILE", QByteArray(v)); };
    const struct {
        const char *name;
        void (*set)(const char *);
    } opts[] = {{"--config-dir", setDir}, {"--profile", setProfile}};
    int out = 1;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--") == 0) {
            while (i < argc)
                argv[out++] = argv[i++];
            break;
        }
        bool taken = false;
        for (const auto &o : opts) {
            const size_t n = std::strlen(o.name);
            if (std::strcmp(argv[i], o.name) == 0 && i + 1 < argc) {
                o.set(argv[++i]);
                taken = true;
            } else if (std::strncmp(argv[i], o.name, n) == 0 && argv[i][n] == '=' && argv[i][n + 1]) {
                o.set(argv[i] + n + 1);
                taken = true;
            }
            if (taken)
                break;
        }
        if (!taken)
            argv[out++] = argv[i];
    }
    argc = out;
    argv[argc] = nullptr;
}

int main(int argc, char **argv)
{
    takeConfigDir(argc, argv);
    // The session supervisor runs without any Qt application object: its
    // signals must be blocked before any thread exists.
    if (argc >= 3 && std::strcmp(argv[1], "__supervise") == 0) {
        tb::prepareSupervisorProcess();
        const QString folder = QString::fromLocal8Bit(argv[2]);
        const QString version = argc >= 4 ? QString::fromLocal8Bit(argv[3]) : QString();
        bool buildOnly = false, update = false;
        QStringList players;
        std::optional<bool> network;
        for (int i = 4; i < argc; ++i) {
            if (std::strcmp(argv[i], "--network=on") == 0)
                network = true;
            else if (std::strcmp(argv[i], "--network=off") == 0)
                network = false;
            buildOnly = buildOnly || std::strcmp(argv[i], "--build-only") == 0;
            update = update || std::strcmp(argv[i], "--update") == 0;
            if (std::strncmp(argv[i], "--players=", 10) == 0)
                players = QString::fromLocal8Bit(argv[i] + 10).split(QLatin1Char(','), Qt::SkipEmptyParts);
        }
        return tb::runSupervisor(folder, version, 1, buildOnly, update, players, network);
    }

#ifdef TREBUCKET_HAVE_SDL
    // A session's gamepad mapping (pad/helper.h): signals blocked before
    // any thread, like the supervisor.
    if (argc >= 2 && std::strcmp(argv[1], "__padmap") == 0)
        return tb::pad::runPadHelper(argc, argv);
#endif

#ifdef TREBUCKET_HAVE_KIOSK
    // `trebucket kiosk --help` is the CLI's help text.
    if (argc >= 2 && std::strcmp(argv[1], "kiosk") == 0) {
        // `trebucket kiosk volume ...` talks to a running kiosk: the CLI's.
        bool help = argc >= 3 && std::strcmp(argv[2], "volume") == 0;
        for (int i = 2; i < argc && std::strcmp(argv[i], "--") != 0; ++i)
            help = help || std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0;
        if (!help)
            return tb::runKiosk(argc, argv);
    }
#endif

#ifdef TREBUCKET_HAVE_GUI
    const bool cli = argc > 1;
#else
    const bool cli = true;  // no window: no command means help
#endif
    if (cli) {
        QCoreApplication app(argc, argv);
        QCoreApplication::setOrganizationName(QStringLiteral("trebucket"));
        QCoreApplication::setApplicationName(QStringLiteral("trebucket"));
        QCoreApplication::setApplicationVersion(QStringLiteral(TREBUCKET_VERSION));
        QStringList args = QCoreApplication::arguments();
        args.removeFirst();
        return tb::cli::run(args);
    }

#ifdef TREBUCKET_HAVE_GUI
    QApplication app(argc, argv);
    QApplication::setOrganizationName(QStringLiteral("trebucket"));
    QApplication::setApplicationName(QStringLiteral("trebucket"));
    QApplication::setApplicationDisplayName(QStringLiteral("trebucket"));
    QApplication::setApplicationVersion(QStringLiteral(TREBUCKET_VERSION));
    QApplication::setDesktopFileName(QStringLiteral("trebucket"));
    QApplication::setWindowIcon(QIcon::fromTheme(QStringLiteral("applications-games")));
    tb::MainWindow w;
    // SIGTERM (logout), SIGINT, SIGHUP: save the window state and quit.
    tb::onQuitSignals(&w, [&w] { w.shutdown(); });
    w.show();
    return app.exec();
#endif
}
