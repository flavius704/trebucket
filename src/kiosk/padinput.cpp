// SPDX-License-Identifier: EUPL-1.2
#include "padinput.h"

#include <QGuiApplication>
#include <QKeyEvent>
#include <QTimer>
#include <QWindow>

#include <algorithm>
#include <cmath>

namespace tb {

namespace {

// The stick counts as pushed past kPress and as back once under kRelease,
// so a stick resting near the edge does not flicker.
constexpr double kPress = 0.5;
constexpr double kRelease = 0.3;

} // namespace

PadInput::PadInput(QObject *parent) : QObject(parent)
{
    m_repeat = new QTimer(this);
    connect(m_repeat, &QTimer::timeout, this, [this] {
        m_repeat->setInterval(kRepeatMs);
        if (m_dirKey)
            sendKey(m_dirKey, true);
    });
    m_volumeRepeat = new QTimer(this);
    connect(m_volumeRepeat, &QTimer::timeout, this, [this] {
        m_volumeRepeat->setInterval(kVolumeRepeatMs);
        if (!m_volumeStep.isEmpty())
            Q_EMIT volumeAsked(m_volumeStep);
    });
}

int PadInput::keyFor(Button b)
{
    switch (b) {
    case South: return Qt::Key_Return;
    case East: return Qt::Key_Escape;
    case West: return Qt::Key_S;
    case North: return Qt::Key_F;
    case Start: return Qt::Key_Menu;
    case Back: return Qt::Key_Search;
    case LeftShoulder: return Qt::Key_Back;
    case RightShoulder: return Qt::Key_Forward;
    case LeftTrigger: return Qt::Key_ZoomOut;
    case RightTrigger: return Qt::Key_ZoomIn;
    case DpadUp: return Qt::Key_Up;
    case DpadDown: return Qt::Key_Down;
    case DpadLeft: return Qt::Key_Left;
    case DpadRight: return Qt::Key_Right;
    case Guide: case ButtonCount: break;
    }
    return 0;
}

void PadInput::button(Button b, bool down)
{
    if (b < 0 || b >= ButtonCount || m_down[b] == down)
        return;
    m_down[b] = down;
    if (b == Guide) {
        // Alone it is the home button, on release: held, it may be the
        // volume's.
        if (down) {
            m_guideCombo = false;
        } else {
            stopVolume();
            if (!m_guideCombo)
                Q_EMIT homePressed();
            m_guideCombo = false;
        }
        return;
    }
    if (b >= DpadUp && b <= DpadRight) {
        if (down && m_down[Guide]) {
            m_withGuide[b] = true;
            m_guideCombo = true;
            if (b == DpadLeft) {
                Q_EMIT volumeAsked(QStringLiteral("mute"));
            } else if (b == DpadUp || b == DpadDown) {
                m_volumeStep = b == DpadUp ? QStringLiteral("up") : QStringLiteral("down");
                Q_EMIT volumeAsked(m_volumeStep);
                m_volumeRepeat->setInterval(kRepeatDelayMs);
                m_volumeRepeat->start();
            }
            return;
        }
        if (!down && m_withGuide[b]) {
            m_withGuide[b] = false;
            if ((b == DpadUp && m_volumeStep == QLatin1String("up")) || (b == DpadDown && m_volumeStep == QLatin1String("down")))
                stopVolume();
            return;
        }
        updateDirection();
        return;
    }
    if (down)
        if (const int key = keyFor(b))
            sendKey(key, false);
}

void PadInput::stick(double x, double y)
{
    const double ax = std::fabs(x), ay = std::fabs(y);
    const double reach = std::max(ax, ay);
    int key = m_stickKey;
    if (reach < kRelease)
        key = 0;
    else if (reach >= kPress || m_stickKey)
        key = ax > ay ? (x < 0 ? Qt::Key_Left : Qt::Key_Right) : (y < 0 ? Qt::Key_Up : Qt::Key_Down);
    if (key == m_stickKey)
        return;
    m_stickKey = key;
    updateDirection();
}

void PadInput::stopVolume()
{
    m_volumeStep.clear();
    m_volumeRepeat->stop();
}

void PadInput::reset()
{
    for (bool &d : m_down)
        d = false;
    for (bool &d : m_withGuide)
        d = false;
    m_guideCombo = false;
    stopVolume();
    m_stickKey = 0;
    m_dirKey = 0;
    m_repeat->stop();
}

// One arrow at a time: the d-pad wins over the stick. A new arrow is sent at
// once and repeats after kRepeatDelayMs; letting go stops it.
void PadInput::updateDirection()
{
    int key = 0;
    for (Button b : {DpadUp, DpadDown, DpadLeft, DpadRight})
        if (m_down[b] && !m_withGuide[b]) {
            key = keyFor(b);
            break;
        }
    if (!key)
        key = m_stickKey;
    if (key == m_dirKey)
        return;
    m_dirKey = key;
    m_repeat->stop();
    if (!key)
        return;
    sendKey(key, false);
    m_repeat->setInterval(kRepeatDelayMs);
    m_repeat->start();
}

void PadInput::sendKey(int key, bool autoRepeat)
{
    if (!m_target || (m_requireActive && !m_target->isActive()))
        return;
    QKeyEvent press(QEvent::KeyPress, key, Qt::NoModifier, QString(), autoRepeat);
    QGuiApplication::sendEvent(m_target, &press);
    QKeyEvent release(QEvent::KeyRelease, key, Qt::NoModifier, QString(), autoRepeat);
    QGuiApplication::sendEvent(m_target, &release);
}

} // namespace tb
