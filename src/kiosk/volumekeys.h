// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QAbstractNativeEventFilter>
#include <QDBusConnection>
#include <QHash>
#include <QList>
#include <QObject>
#include <QString>
#include <QVariantMap>

#include <functional>

class QDBusMessage;
class QFileSystemWatcher;
class QSocketNotifier;
class QTimer;

namespace tb {

// Ctrl+Alt+Up, Ctrl+Alt+Down and Ctrl+Alt+M for the volume while a game
// is in front, under any window manager or desktop. The first way that
// works:
//
//   "x11"     X11: the keys grabbed on the root window (the game does not
//             see them)
//   "portal"  Wayland: the GlobalShortcuts desktop portal (KDE, GNOME 48+,
//             Hyprland...), once the desktop has given the keys (KDE
//             takes them only as suggestions: they are assigned once in
//             its shortcut settings, under trebucket)
//   "evdev"   Wayland without the portal, or with the keys not given yet:
//             the keyboards read from /dev/input, which needs read access
//             to them (the input group); the game sees the keys as well
//   ""        none: the kiosk's own window handles them while in front
class VolumeKeys : public QObject, public QAbstractNativeEventFilter {
    Q_OBJECT
public:
    explicit VolumeKeys(QObject *parent = nullptr);
    ~VolumeKeys() override;

    // Tries the ways above for the platform Qt runs on (xcb or wayland;
    // nothing for others). The portal answers later: modeChanged().
    void start();
    QString mode() const { return m_mode; }
    // Why there is no way, or what is missing (the portal has not given
    // the keys yet), for a hint; empty when all is well.
    QString problem() const { return m_problem; }

    bool nativeEventFilter(const QByteArray &type, void *message, qintptr *result) override;

    // An evdev key event (tests): updates the modifiers and may emit.
    void evdevKey(int device, int code, int value);

Q_SIGNALS:
    // "up", "down" or "mute".
    void pressed(const QString &what);
    void modeChanged();

private:
    void setMode(const QString &mode, const QString &problem = {});
    bool startX11();
    void stopX11();
    void startPortal();
    void portalCall(const QString &method, const QList<QVariant> &args, const QString &token,
                    std::function<void(uint response, const QVariantMap &results)> done);
    void portalFailed(const QString &why);
    void bindShortcuts();
    // The portal's answer: which shortcuts have a key.
    void portalAssigned(const QVariant &shortcuts);
    bool startEvdev();
    void scanEvdev();
    void readEvdev(int fd);
    void closeEvdev(int fd);

    QString m_mode;
    QString m_problem;

    // x11
    bool m_x11 = false;
    QList<unsigned> m_x11Codes;    // keycodes of Up, Down, M
    unsigned m_x11Root = 0;

    // portal
    QDBusConnection m_bus;
    QString m_session;
    int m_token = 0;
    QHash<QString, std::function<void(uint, const QVariantMap &)>> m_requests;   // request path → done

    // evdev
    struct Device {
        QString path;
        QSocketNotifier *notifier = nullptr;
        bool ctrl[2] = {}, alt[2] = {};
    };
    QHash<int, Device> m_devices;   // by fd
    QFileSystemWatcher *m_watcher = nullptr;
    QTimer *m_rescan = nullptr;

private Q_SLOTS:
    void onPortalResponse(const QDBusMessage &msg);
    void onPortalActivated(const QDBusMessage &msg);
    void onPortalShortcutsChanged(const QDBusMessage &msg);
};

} // namespace tb
