// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "projectile.h"

#include <QList>

#include <QJsonObject>
#include <QMap>
#include <QSet>
#include <QString>
#include <QStringList>
#include <functional>
#include <optional>

// Running a checked projectile. The script reaches the outside world only
// through a Host (what the person sees and answers, so the CLI, the window
// and the kiosk differ only there) and a Fetcher (the network; core has no
// QtNetwork, and without one nothing is downloaded).
namespace tb {
class DriveAccess;
class FloppyAccess;
}

namespace tb::projectile {

// A package opened and checked; nothing written.
struct Package {
    QString path;
    QString sha256;          // of the whole file: what "the same projectile" means
    QByteArray source;
    QStringList files;       // bundled files, the script not among them
    Script script;
    // The optional <base>.bundle next to the package: a zip of freely
    // redistributable extras that fbnd() reads and fget() looks in first.
    // A named bundle, <base>-<name>.bundle, is read by fbnd(path, name)
    // only. Each is used only when its hash is one the script pins.
    struct Bundle {
        QString name;        // "" for the main bundle
        QString path;        // where it would be; it may not exist
        bool found = false;
        QString sha256;      // found: of the whole file
        bool trusted = false;
        QStringList files;   // trusted: its files
        QString note;        // a sentence saying what became of it
    };
    // By name: "" always, and each name the script pins.
    QMap<QString, Bundle> bundles;
    // The bundle by that name; an empty, untrusted one if there is none.
    const Bundle &bundle(const QString &name = QString()) const;
};
// <dir>/<base>.bundle for <dir>/<base>.projectile (any extension), or
// <dir>/<base>-<name>.bundle for a named one.
QString bundleFileFor(const QString &packagePath, const QString &name = QString());
// share/trebucket/projectiles next to the program; "" if there is none.
QString bundledProjectilesDir();
// What `projectile apply NAME` opens: NAME itself when it is a file, else
// the bundled NAME.projectile when NAME is a bare name and there is one.
QString projectileFile(const QString &arg);
// False with *issues (or *error if there is no script to speak of).
bool openPackage(const QString &path, Package *out, QList<Issue> *issues, QString *error);

// What a run would touch, read from the script alone.
struct Preview {
    struct Get {
        QString strategy, resource;
        QString inBundle;    // preview(Package): the bundle's file a run takes instead
    };
    QList<Get> gets;
    QStringList hashes, questions, filePrompts;
    // What the game could run, every branch of the script included.
    QStringList runs;
    // Shared libraries flib() may install, by name.
    QStringList libs;
    // fdsc() prompts: a disc image or a drive to rip.
    QStringList discs;
    // fflp() prompts: a floppy image or a drive to rip.
    QStringList floppies;
    // dask() names: the folders the person is asked to copy in.
    QStringList folders;
    // fbnd() paths by bundle name ("" = main), read from it when it is there.
    QMap<QString, QStringList> bundleReads;
};
Preview preview(const Script &s);
// The same, with what a trusted bundle has instead of fetching.
Preview preview(const Package &p);
QJsonObject previewJson(const Package &p);
// The line an apply shows above the summary.
QString trustNotice();

struct Prompt {
    // Config: build_config() showing what goes into the library.
    // Library: flib() showing the shared library it installs.
    enum Kind { Question, Mismatch, NoHash, Config, Library };
    Kind kind = Question;
    QString text;            // the whole prompt, ending in the question
    QString file;            // Mismatch, NoHash: the file's path in the folder
    QString received;        // Mismatch, NoHash, Config, Library: "sha256:..."
    QStringList known;       // Mismatch
};

enum class Answer { Yes, No, Nobody };   // Nobody: there is no one to ask

// A drive fdsc() or fflp() could rip from.
struct DriveChoice {
    QString device;          // /dev/sr0: the answer that rips it
    QString name;            // "MATSHITA DVD-RAM UJ890AS (/dev/sr0)"
    QString note;            // how it would be ripped, a sentence
};

class Host {
public:
    virtual ~Host();
    // One line of trebucket's own, or (fromScript) one of the script's.
    virtual void say(const QString &line, bool fromScript) = 0;
    virtual void progress(const QString &what, qint64 done, qint64 total) = 0;
    virtual Answer ask(const Prompt &p) = 0;
    // A path, "" if cancelled, nullopt if there is no one to ask.
    virtual std::optional<QString> askFile(const QString &text) = 0;
    // fdsc() and fflp(): an image's path or a drive's device, "" if
    // cancelled, nullopt if there is no one to ask. `media` is "disc" or
    // "floppy". By default the same as askFile().
    virtual std::optional<QString> askDisc(const QString &text, const QList<DriveChoice> &drives,
                                           const QString &media);
    // dask(): a folder's path, "" if cancelled, nullopt if there is no one
    // to ask. By default the same as askFile().
    virtual std::optional<QString> askFolder(const QString &text);
};

class Fetcher {
public:
    virtual ~Fetcher();
    // Downloads to `dest`, giving up past maxSize. False with *why, a sentence
    // saying what went wrong.
    virtual bool get(const QString &url, const QString &dest, qint64 maxSize,
                     const std::function<void(qint64, qint64)> &progress, QString *why) = 0;
};

struct RunOptions {
    QString collection;              // where the working folder goes
    bool network = false;
    Fetcher *fetcher = nullptr;
    QStringList fromDirs;            // fget(..., "local")
    QSet<QString> accept;            // "sha256:..." approved ahead of time
    QMap<QString, bool> answers;     // ask(), by question
    QMap<QString, QString> files;    // fask(), fdsc() and fflp() by its text, dask() by its folder
    DriveAccess *drives = nullptr;   // fdsc(); nullptr: the system's drives
    FloppyAccess *floppies = nullptr; // fflp(); nullptr: the system's drives
};

enum class Outcome {
    Done,         // ran to the end
    Failed,       // a hard failure
    Stopped,      // the script's stop()
    NeedsAnswer   // a prompt nobody was there for; see `need`
};

struct Report {
    Outcome outcome = Outcome::Failed;
    QString message;                 // why it did not finish
    QString folder;
    QStringList soft;                // soft failures, in order
    struct FileNote {
        QString path, sha256, state;
    };
    QList<FileNote> unverified;      // never verified, or declined
    QList<FileNote> accepted;        // taken at the person's own risk
    // NeedsAnswer: "ask" (question), "file" (fask text), "accept" (file),
    // "config" (the game entry; needHash is what --accept takes), "library"
    // (a shared library flib() installs; answered the same way), "runner"
    // (where needRunner, innoextract or cdrdao, is; answered like a fask, by
    // its text), "disc" (fdsc text: an image, or a drive of needDrives) or
    // "floppy" (fflp text, the same way) or "folder" (dask's folder name:
    // a folder to copy into it).
    QString needKind, needText, needFile, needHash, needRunner;
    QStringList needKnown;
    QList<DriveChoice> needDrives;
    // Done with build_config(): what went into the library.
    QString gameId, gameTitle;
    QJsonObject json() const;
};

Report run(const Package &p, const RunOptions &opts, Host &host);

// The prompts a run may show for a helper program it cannot find
// (innoextract, cdrdao); RunOptions::files answers them by their text.
QStringList runnerPrompts();

} // namespace tb::projectile
