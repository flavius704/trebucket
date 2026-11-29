// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "core/game.h"

#include <QDialog>
#include <QHash>
#include <QJsonObject>
#include <QJsonValue>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QPlainTextEdit;
class QSpinBox;
class QTabWidget;
class QTableWidget;
class QTimer;

namespace tb {

class PadLevelEditor;
class VersionEditor;

// Edits trebucket.json (or creates it for "New game…"). Common fields have
// form widgets; everything else of a version is kept in its "Advanced
// (JSON)" box, so no key is ever lost.
class EditDialog : public QDialog {
    Q_OBJECT
public:
    EditDialog(const QString &folder, bool isNew, QWidget *parent = nullptr);
    QString folder() const { return m_folder; }

    // Called by the main window when trebucket.json changed on disk.
    void fileChangedOnDisk();

    void accept() override;

private:
    void load(const QJsonObject &doc);
    QJsonObject collect() const;
    void scheduleRefresh();
    void refresh();
    void addVersion(const QString &tmpl);
    void removeVersion();
    void makeDefault();
    void reloadFromDisk();
    void updateTabTitles();
    // The Gamepad tab: which level it edits (game, or one version), how
    // that level is set (mapped or not; for a version: inherit, off, own),
    // and what the version picked ends up with.
    void updatePadLevels();
    void loadPadLevel();
    void padModeChanged();
    void padEdited();
    void updatePadResult();
    QJsonValue padLevel() const;
    void setPadLevel(const QJsonValue &v);

    QString m_folder;
    bool m_new;
    QJsonObject m_original;     // as loaded (for keys this dialog does not show)
    QByteArray m_diskContent;   // file content when loaded
    QString m_defaultVersion;
    bool m_idTouched = false;
    QStringList m_otherIds;

    QLabel *m_banner;
    QTabWidget *m_tabs;
    QLineEdit *m_id, *m_title, *m_developer, *m_publisher, *m_genre, *m_platform, *m_status;
    QSpinBox *m_year;
    QCheckBox *m_favourite;
    QPlainTextEdit *m_notes, *m_links;
    QComboBox *m_notesFormat, *m_network;
    QTableWidget *m_custom;
    QList<VersionEditor *> m_versions;
    QJsonValue m_padGame;                     // "gamepad" of the game as edited
    VersionEditor *m_padVersion = nullptr;    // the level edited; null: the game
    QHash<const void *, QJsonObject> m_padStash;   // a level's mapping while it is off
    QJsonObject m_padDefaults;
    bool m_padLoading = false;
    QComboBox *m_padLevelBox, *m_padMode;
    QLabel *m_padModeNote;
    PadLevelEditor *m_pad;
    QLabel *m_padResultTitle;
    QPlainTextEdit *m_padResult;
    QListWidget *m_issues;
    QTimer *m_refresh;
};

} // namespace tb
