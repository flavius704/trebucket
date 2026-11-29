// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QJsonObject>
#include <QVariantMap>
#include <QWidget>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QGroupBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QTableWidget;

namespace tb {

namespace pad {
class SdlReader;
}

// Edits one level of a gamepad mapping ("gamepad" of a game or a version,
// or a runner's default in gamepad.json; see core/padmap.h) as written:
// what a field leaves out comes from the level below. A layer picker
// switches the buttons table, d-pad and sticks between the base mapping
// and its layers; the JSON box below shows the level and takes edits too.
//
// Keys are typed ("ctrl+s") or recorded with the ⌨ button. With a build
// that reads gamepads, pressing a pad button selects its row.
class PadLevelEditor : public QWidget {
    Q_OBJECT
public:
    explicit PadLevelEditor(QWidget *parent = nullptr);
    ~PadLevelEditor() override;

    void setValue(const QJsonObject &level);
    QJsonObject value() const { return m_level; }
    // Layers other levels define, offered for layer buttons.
    void setOtherLayers(const QStringList &layers);

Q_SIGNALS:
    void changed();

protected:
    void showEvent(QShowEvent *e) override;
    void hideEvent(QHideEvent *e) override;
    bool eventFilter(QObject *obj, QEvent *e) override;

private:
    QString layer() const;   // empty: the base mapping
    QJsonObject layerObject() const;
    void setLayerObject(const QJsonObject &o);
    void rebuildLayers(const QString &select);
    void loadPage();
    void storeButton(int row);
    void storeDpad();
    void storeStick(int s);
    void storePassthrough();
    void commit();          // m_level changed: JSON box, signal
    void updateJsonBox();
    void jsonEdited();
    void recordKey(int row);
    void recordStickKey(int s, int dir);
    void padButton(int b, bool down);
    void updateLabels();
    void addLayer();
    void removeLayer();
    QStringList layerChoices() const;

    QJsonObject m_level;
    QStringList m_otherLayers;
    bool m_loading = false;
    QVariantMap m_labels;

    QComboBox *m_passthrough, *m_layer, *m_dpad;
    QPushButton *m_addLayer, *m_removeLayer;
    QTableWidget *m_buttons;
    struct StickUi {
        QGroupBox *box;
        QComboBox *mode;
        QDoubleSpinBox *speed, *deadzone, *threshold;
        QLineEdit *dir[4];   // up down left right
        QWidget *keysRow;
    } m_stick[2];
    QPlainTextEdit *m_json;
    QLabel *m_jsonError, *m_padNote;
    pad::SdlReader *m_reader = nullptr;
};

// What a merged mapping does, one line per input ("base  south  enter").
QString mappingSummary(const QJsonObject &merged);

// "ctrl+s"-style name of keys pressed in a small modal dialog; empty when
// cancelled.
QString recordKeyCombo(QWidget *parent, const QString &what);

} // namespace tb
