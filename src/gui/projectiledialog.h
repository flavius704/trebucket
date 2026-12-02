// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QDialog>
#include <QJsonObject>
#include <QPointer>

class QCheckBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QStackedWidget;

namespace tb {

class ProjectileJob;

// A projectile from the window: first what it would do, then its run in a
// terminal box, with a dialog over it for each question.
class ProjectileDialog : public QDialog {
    Q_OBJECT
public:
    // `program`: the trebucket to run, if not this one (tests).
    explicit ProjectileDialog(const QString &file, QWidget *parent = nullptr, const QString &program = {});

    void reject() override;

Q_SIGNALS:
    void gameAdded();

private:
    void showPreview(const QJsonObject &preview, const QString &error);
    void updateFacts();
    void startRun();
    void say(const QString &text);
    void showProgress(const QString &what, qint64 done, qint64 total);
    void askYesNo(const QString &kind, const QString &text);
    void askForFile(const QString &text);
    void askForFolder(const QString &text);
    void askForDisc(const QString &text, const QJsonArray &drives, const QString &media);
    void chooseImage(const QString &text, bool floppy);
    void runEnded(const QString &outcome, const QString &message, const QJsonObject &report);

    ProjectileJob *m_job;
    QString m_file;
    QJsonObject m_preview;
    QStackedWidget *m_pages;
    QPlainTextEdit *m_facts, *m_script, *m_terminal;
    QLineEdit *m_collection;
    QCheckBox *m_network;
    QPushButton *m_apply, *m_cancel, *m_openFolder, *m_stop;
    QLabel *m_what;
    QProgressBar *m_bar;
    QPointer<QDialog> m_prompt;   // the open question, if any
    QString m_folder;
};

} // namespace tb
