// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "core/padmap.h"

#include <QObject>
#include <functional>
#include <memory>
#include <optional>

class QTimer;

namespace tb::pad {

class SdlReader;
class Mapper;
class PrintSink;

// `trebucket pad test`: prints what the pads do, and with a mapping what
// it would type and move instead (nothing is sent anywhere).
class PadMonitor : public QObject {
    Q_OBJECT
public:
    using Out = std::function<void(const QString &)>;
    PadMonitor(Out out, const std::optional<Mapping> &mapping, QObject *parent = nullptr);
    ~PadMonitor() override;

    bool start(QString *err);

private:
    void button(int b, bool down);
    void axis(int a, double v);
    void updateTicks();

    Out m_out;
    SdlReader *m_reader;
    std::unique_ptr<PrintSink> m_sink;
    std::unique_ptr<Mapper> m_mapper;
    QTimer *m_tick = nullptr;
    QString m_layer;
    int m_shown[AxisCount] = {};   // axis values shown, in quarters
};

} // namespace tb::pad
