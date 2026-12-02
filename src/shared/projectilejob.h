// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QStringList>

class QProcess;

namespace tb {

// One `trebucket projectile apply --events` in a child process, for the
// window and the kiosk: the run blocks on the network and on archives, and
// each front end only has to show what comes out and answer what it is asked.
class ProjectileJob : public QObject {
    Q_OBJECT
public:
    explicit ProjectileJob(QObject *parent = nullptr);
    ~ProjectileJob() override;

    // The binary to run; by default this one (tests point it at theirs).
    void setProgram(const QString &program) { m_program = program; }

    // What is in the package, from `projectile inspect`; ends in inspected().
    void inspect(const QString &file);
    // fget(..., "local") looks beside the projectile.
    void start(const QString &file, const QString &collection, bool network);
    bool running() const;

    void answer(bool yes);
    void answerFile(const QString &path);   // "" cancels
    // Stops the run; what is already in the folder stays, so applying again
    // goes on from there.
    void cancel();

Q_SIGNALS:
    // `preview` is the JSON of `projectile inspect`, empty with `error` set.
    void inspected(const QJsonObject &preview, const QString &error);
    void line(const QString &text, bool fromScript);
    void progress(const QString &what, qint64 done, qint64 total);
    // kind: "question", "mismatch" or "nohash". Answered with answer().
    // kind: question, mismatch, nohash or config (the game entry).
    void asked(const QString &kind, const QString &text, const QString &file);
    // Answered with answerFile().
    void fileAsked(const QString &text);
    // dask(): a folder, answered with answerFile() too.
    void folderAsked(const QString &text);
    // fdsc(): an image's path or a drive's device; answered with
    // answerFile(). drives: [{device, name, note}].
    // media: "disc" or "floppy"
    void discAsked(const QString &text, const QJsonArray &drives, const QString &media);
    // Always the last signal. outcome: done, failed, stopped, needs_answer,
    // or cancelled; failed with an empty report if the child died.
    void finished(const QString &outcome, const QString &message, const QJsonObject &report);

private:
    void readEvents();
    void handle(const QJsonObject &event);
    void finishRun(int code, bool crashed);
    void reply(const QJsonObject &o);

    QProcess *m_process = nullptr;
    QString m_program;
    QByteArray m_buffer;
    QJsonObject m_report;
    bool m_cancelled = false;
    bool m_ended = false;
};

// What a window or the kiosk says at the end of a run: the failures that did
// not stop it, and every file taken without a verified hash.
QStringList projectileSummary(const QJsonObject &report);
// Its last line: what became of the game, or why it did not get there.
QString projectileEnding(const QString &outcome, const QString &message, const QJsonObject &report);

// A preview's facts as lines, for either front end.
QStringList projectileFacts(const QJsonObject &preview, const QString &collection);
// Does it want the network at all?
bool projectileWantsNetwork(const QJsonObject &preview);

} // namespace tb
