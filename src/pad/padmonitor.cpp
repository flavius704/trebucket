// SPDX-License-Identifier: EUPL-1.2
#include "padmonitor.h"

#include "core/padmapper.h"
#include "sdlreader.h"

#include <QElapsedTimer>
#include <QTimer>

#include <cmath>

namespace tb::pad {

// Prints a mapper's output; mouse and wheel motion is summed up and shown
// every kFlushMs.
class PrintSink : public Sink {
public:
    static constexpr int kFlushMs = 250;
    explicit PrintSink(PadMonitor::Out out) : m_out(std::move(out)) {}
    void key(int code, bool down) override
    {
        flush();
        m_out(QStringLiteral("  → %1 %2").arg(keyName(code), down ? QStringLiteral("down") : QStringLiteral("up")));
    }
    void move(int dx, int dy) override
    {
        m_dx += dx;
        m_dy += dy;
    }
    void wheel(int v, int h) override
    {
        m_v += v;
        m_h += h;
    }
    void disc(const QString &target, const QString &drive) override
    {
        flush();
        m_out(QStringLiteral("  → disc %1%2").arg(target, drive.isEmpty() ? QString() : QStringLiteral(" in %1:").arg(drive.toUpper())));
    }
    void sync() override
    {
        if (!m_since.isValid() && (m_dx || m_dy || m_v || m_h))
            m_since.start();
        if (m_since.isValid() && m_since.elapsed() >= kFlushMs)
            flush();
    }
    void flush()
    {
        if (m_dx || m_dy)
            m_out(QStringLiteral("  → mouse %1%2, %3%4")
                      .arg(m_dx >= 0 ? QStringLiteral("+") : QString()).arg(m_dx)
                      .arg(m_dy >= 0 ? QStringLiteral("+") : QString()).arg(m_dy));
        if (m_v)
            m_out(QStringLiteral("  → wheel %1 ×%2").arg(m_v > 0 ? QStringLiteral("up") : QStringLiteral("down")).arg(std::abs(m_v)));
        if (m_h)
            m_out(QStringLiteral("  → wheel %1 ×%2").arg(m_h > 0 ? QStringLiteral("right") : QStringLiteral("left")).arg(std::abs(m_h)));
        m_dx = m_dy = m_v = m_h = 0;
        m_since.invalidate();
    }

private:
    PadMonitor::Out m_out;
    int m_dx = 0, m_dy = 0, m_v = 0, m_h = 0;
    QElapsedTimer m_since;
};

namespace {

QElapsedTimer &clock()
{
    static QElapsedTimer t;
    if (!t.isValid())
        t.start();
    return t;
}

QString axisName(int a)
{
    switch (a) {
    case LeftX: case LeftY: return QStringLiteral("left stick");
    case RightX: case RightY: return QStringLiteral("right stick");
    case TriggerL: return QStringLiteral("l2");
    case TriggerR: return QStringLiteral("r2");
    default: return QString();
    }
}

} // namespace

PadMonitor::PadMonitor(Out out, const std::optional<Mapping> &mapping, QObject *parent)
    : QObject(parent), m_out(std::move(out)), m_reader(new SdlReader(this))
{
    if (mapping) {
        m_sink = std::make_unique<PrintSink>(m_out);
        m_mapper = std::make_unique<Mapper>(*mapping, m_sink.get());
        m_tick = new QTimer(this);
        m_tick->setTimerType(Qt::PreciseTimer);
        m_tick->setInterval(8);
        connect(m_tick, &QTimer::timeout, this, [this] {
            m_mapper->tick(clock().elapsed());
            updateTicks();
        });
    }
    connect(m_reader, &SdlReader::button, this, &PadMonitor::button);
    connect(m_reader, &SdlReader::axis, this, &PadMonitor::axis);
    connect(m_reader, &SdlReader::added, this, [this](const PadDevice &d) {
        m_out(QStringLiteral("pad: %1 (%2:%3) on %4")
                  .arg(d.name)
                  .arg(d.vendor, 4, 16, QLatin1Char('0'))
                  .arg(d.product, 4, 16, QLatin1Char('0'))
                  .arg(d.path));
    });
    connect(m_reader, &SdlReader::removed, this, [this] { m_out(QStringLiteral("pad gone")); });
    connect(m_reader, &SdlReader::reset, this, [this] {
        if (m_mapper)
            m_mapper->releaseAll();
        std::fill(std::begin(m_shown), std::end(m_shown), 0);
        updateTicks();
    });
}

PadMonitor::~PadMonitor() = default;

bool PadMonitor::start(QString *err)
{
    if (!m_reader->start(err))
        return false;
    m_reader->setInterval(8);
    return true;
}

void PadMonitor::button(int b, bool down)
{
    const QString name = buttonName(Button(b));
    const QString label = m_reader->labels().value(b == Guide ? QStringLiteral("home") : name).toString();
    m_out(QStringLiteral("%1%2 %3")
              .arg(name, label.isEmpty() || label.compare(name, Qt::CaseInsensitive) == 0 ? QString()
                                                                                          : QStringLiteral(" (%1)").arg(label),
                   down ? QStringLiteral("down") : QStringLiteral("up")));
    if (!m_mapper)
        return;
    if (b == Guide) {
        if (down)
            m_out(QStringLiteral("  (the PS / Guide button is the kiosk's: never mapped)"));
        return;
    }
    m_mapper->button(Button(b), down, clock().elapsed());
    m_sink->flush();   // a wheel step from a button shows at once
    if (m_mapper->activeLayer() != m_layer) {
        m_layer = m_mapper->activeLayer();
        m_out(QStringLiteral("  layer: %1").arg(m_layer.isEmpty() ? QStringLiteral("base") : m_layer));
    }
    updateTicks();
}

void PadMonitor::axis(int a, double v)
{
    // Shown in quarters, nothing inside 0.15 of the middle.
    const int q = std::abs(v) < 0.15 ? 0 : int(std::lround(v * 4));
    if (q != m_shown[a]) {
        m_shown[a] = q;
        if (a == TriggerL || a == TriggerR) {
            m_out(QStringLiteral("%1 %2").arg(axisName(a)).arg(q / 4.0));
        } else {
            const int x = a == LeftX || a == LeftY ? LeftX : RightX;
            m_out(QStringLiteral("%1 %2, %3").arg(axisName(a)).arg(m_shown[x] / 4.0).arg(m_shown[x + 1] / 4.0));
        }
    }
    if (!m_mapper)
        return;
    m_mapper->axis(Axis(a), v, clock().elapsed());
    updateTicks();
}

void PadMonitor::updateTicks()
{
    if (!m_tick)
        return;
    if (m_mapper->wantsTicks()) {
        if (!m_tick->isActive())
            m_tick->start();
    } else if (m_tick->isActive()) {
        m_tick->stop();
        m_sink->flush();
    }
}

} // namespace tb::pad
