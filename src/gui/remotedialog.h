// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QDialog>

class QLabel;
class QTableWidget;
class QToolButton;

namespace tb {

// The library of the server this machine plays from (`trebucket remote
// list`), with Add (`remote add`). The window picks the new game up from
// remote.json.
class RemoteLibraryDialog : public QDialog {
    Q_OBJECT
public:
    explicit RemoteLibraryDialog(QWidget *parent = nullptr);

Q_SIGNALS:
    void added(const QString &folder);
    // The server is not set, or nobody is signed in: the settings' Remote tab.
    void settingsWanted();

private:
    void refresh();
    void addSelected();
    void updateButtons();
    void setBusy(bool busy);

    QLabel *m_status;
    QTableWidget *m_table;
    QToolButton *m_add, *m_refresh, *m_settings;
    bool m_busy = false;
};

// Signs the profile playing here in to the server (`remote login`): a modal
// dialog; true once signed in.
bool remoteSignInDialog(QWidget *parent);

} // namespace tb
