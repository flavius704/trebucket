// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QObject>
#include <QString>
#include <QVariantMap>

#include <functional>

namespace tb {

// Suspend, reboot and power off through logind (or elogind) on the system
// bus, for the kiosk and the window. What the seat may do is asked once:
// "yes" counts, "challenge" (polkit would ask) does not, as nobody is
// there to answer at a TV or over the network. Whether a game runs is the
// caller's to check.
class Power : public QObject {
    Q_OBJECT
public:
    explicit Power(QObject *parent = nullptr);

    static bool isAction(const QString &action);
    // {suspend, reboot, poweroff} → bool, filled in as logind answers.
    QVariantMap actions() const { return m_actions; }
    void query();
    // `done` gets an empty string, or why not.
    void run(const QString &action, std::function<void(const QString &)> done = {});

Q_SIGNALS:
    void changed();

private:
    QVariantMap m_actions;
};

} // namespace tb
