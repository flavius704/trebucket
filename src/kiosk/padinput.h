// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QObject>
#include <QPointer>
#include <QWindow>

class QTimer;

namespace tb {

// A gamepad in the kiosk, whatever reads it (sdlpad.h with SDL3): buttons
// become the keys the page already understands, so the QML has one key
// handler for both. Positional, like SDL: South is ✕ on a PlayStation pad
// and A on an Xbox one.
//
//   South  Enter       East   Esc        West  S (stop)   North  F (favourite)
//   D-pad and left stick: arrows, repeating while held
//   L1 / R1  Back / Forward (previous / next section, game or page)
//   L2 / R2  ZoomOut / ZoomIn (bigger or smaller covers; a manual's zoom)
//   Start  Menu (the side menu)    Select / Share  Search
//   Guide (PS) pressed and let go: homePressed(), even while a game is in
//   front; held, with the d-pad: volumeAsked() ↑ "up", ↓ "down" (both
//   repeat while held), ← "mute"; then PS does nothing on release
//
// Keys go to the target window only while it is active, so a button pressed
// in a game never reaches the kiosk behind it.
class PadInput : public QObject {
    Q_OBJECT
public:
    enum Button {
        South, East, West, North,
        Back, Guide, Start,
        LeftShoulder, RightShoulder,
        LeftTrigger, RightTrigger,
        DpadUp, DpadDown, DpadLeft, DpadRight,
        ButtonCount
    };
    static constexpr int kRepeatDelayMs = 400;
    static constexpr int kRepeatMs = 110;
    static constexpr int kVolumeRepeatMs = 160;

    explicit PadInput(QObject *parent = nullptr);

    void setTarget(QWindow *w) { m_target = w; }
    // Tests: deliver keys even when the window is not active.
    void setRequireActive(bool on) { m_requireActive = on; }

    void button(Button b, bool down);
    // The left stick, each axis -1..1 (down and right positive).
    void stick(double x, double y);
    // The pad went away: let go of everything without sending keys.
    void reset();

    // The key a button stands for, 0 for none (Guide).
    static int keyFor(Button b);

Q_SIGNALS:
    void homePressed();
    // "up", "down" or "mute".
    void volumeAsked(const QString &what);

private:
    void updateDirection();
    void stopVolume();
    void sendKey(int key, bool autoRepeat);

    QPointer<QWindow> m_target;
    bool m_requireActive = true;
    bool m_down[ButtonCount] = {};
    // D-pad buttons pressed with PS: not arrows, until let go.
    bool m_withGuide[ButtonCount] = {};
    bool m_guideCombo = false;   // since PS went down, the d-pad was used with it
    QString m_volumeStep;        // the step repeating while held
    QTimer *m_volumeRepeat = nullptr;
    int m_stickKey = 0;   // the arrow the stick points at, 0 in the middle
    int m_dirKey = 0;     // the arrow being held (d-pad first, then stick)
    QTimer *m_repeat = nullptr;
};

} // namespace tb
