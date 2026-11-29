// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QHash>
#include <QObject>
#include <QPointer>
#include <QVariantList>
#include <QVariantMap>
#include <QWindow>

namespace tb {

class PadInput;
namespace pad {
class SdlReader;
}

// The kiosk's gamepads: pad/sdlreader.h read into a PadInput, pumped every
// kFastMs while the kiosk is in front and kSlowMs while a game is (for the
// PS button only). Pads left alone in front are pumped every kIdleMs, so an
// idle kiosk does not wake 60 times a second; the first press after that
// comes at most kIdleMs late, and the rest at kFastMs again.
class SdlPad : public QObject {
    Q_OBJECT
public:
    static constexpr int kFastMs = 16;
    static constexpr int kSlowMs = 100;
    static constexpr int kIdleMs = 50;

    SdlPad(PadInput *input, QObject *parent = nullptr);

    // Starts SDL's gamepad subsystem; false (with why) when it cannot.
    bool start(QString *err);
    // The kiosk window: pumping is fast while it is active.
    void setWindow(QWindow *w);

    bool connected() const;
    // What the buttons are called on the pad used last (SdlReader::labels()).
    QVariantMap labels() const;
    // The pads connected: {key, name}.
    QVariantList pads() const;
    // PadDevice::key() of the pad that last pressed PS.
    QString homePad() const { return m_homePad; }
    // While on, the pads answer for themselves through pressed() and only PS
    // still reaches the PadInput: "who is playing" needs to know which is which.
    void setRaw(bool on);

Q_SIGNALS:
    void connectedChanged();
    void labelsChanged();
    void padsChanged();
    // `what`: ok, back, left, right, start or alone.
    void pressed(const QString &key, const QString &name, const QString &what);

private:
    void schedule();
    void button(int b, bool down);
    void axis(int a, double value);
    void rawButton(quint32 id, int b, bool down);
    void rawAxis(quint32 id, int a, double value);
    void say(quint32 id, const QString &what);

    PadInput *m_input;
    pad::SdlReader *m_reader;
    QPointer<QWindow> m_window;
    double m_x = 0, m_y = 0;
    bool m_l2 = false, m_r2 = false;   // triggers past half way
    bool m_raw = false;
    QString m_homePad;
    QHash<quint32, int> m_stick;       // while raw: which way each pad's stick is
};

} // namespace tb
