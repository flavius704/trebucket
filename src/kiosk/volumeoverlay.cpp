// SPDX-License-Identifier: EUPL-1.2
#include "volumeoverlay.h"

#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickWindow>
#include <QScreen>
#include <QSurfaceFormat>

#include <cmath>
#include <cstring>

#ifdef TREBUCKET_HAVE_LAYERSHELL
#include <LayerShellQt/Window>
#include <wayland-client.h>
#endif

namespace tb {

namespace {

// The bar's height in screen heights; it is kAspect times as wide.
constexpr double kHeight = 0.08;
constexpr double kAspect = 5.5;
constexpr double kTop = 0.05;

#ifdef TREBUCKET_HAVE_LAYERSHELL
// Whether the compositor offers wlr-layer-shell: asked on a connection of
// its own, so Qt's is left alone.
bool hasLayerShell()
{
    wl_display *dpy = wl_display_connect(nullptr);
    if (!dpy)
        return false;
    bool found = false;
    wl_registry *reg = wl_display_get_registry(dpy);
    static const wl_registry_listener listener{
        [](void *data, wl_registry *, uint32_t, const char *iface, uint32_t) {
            if (std::strcmp(iface, "zwlr_layer_shell_v1") == 0)
                *static_cast<bool *>(data) = true;
        },
        [](void *, wl_registry *, uint32_t) {},
    };
    wl_registry_add_listener(reg, &listener, &found);
    wl_display_roundtrip(dpy);
    wl_registry_destroy(reg);
    wl_display_disconnect(dpy);
    return found;
}
#endif

} // namespace

QQuickWindow *createVolumeOverlay(QQmlEngine *engine, QString *why)
{
    const QString platform = QGuiApplication::platformName();
    const bool x11 = platform == QLatin1String("xcb");
    const bool wayland = platform.startsWith(QLatin1String("wayland"));
    if (!x11 && !wayland) {
        if (why)
            *why = QStringLiteral("not on X11 or Wayland");
        return nullptr;
    }
#ifdef TREBUCKET_HAVE_LAYERSHELL
    if (wayland && !hasLayerShell()) {
        if (why)
            *why = QStringLiteral("the compositor has no layer shell (zwlr_layer_shell_v1)");
        return nullptr;
    }
#else
    if (wayland) {
        if (why)
            *why = QStringLiteral("built without LayerShellQt");
        return nullptr;
    }
#endif
    QQmlComponent c(engine, QUrl(QStringLiteral("qrc:/kiosk/VolumeOverlay.qml")));
    QObject *o = c.create();
    auto *w = qobject_cast<QQuickWindow *>(o);
    if (!w) {
        delete o;
        if (why)
            *why = c.errorString();
        return nullptr;
    }
    static_cast<QObject *>(w)->setParent(engine);   // goes with the QML
    QSurfaceFormat f = w->requestedFormat();
    f.setAlphaBufferSize(8);
    w->setFormat(f);
    // On Wayland the layer shell does the placing; a tool tip there would
    // want a parent window.
    const Qt::WindowFlags base = Qt::FramelessWindowHint | Qt::WindowTransparentForInput | Qt::WindowDoesNotAcceptFocus;
    w->setFlags(x11 ? base | Qt::ToolTip | Qt::WindowStaysOnTopHint | Qt::X11BypassWindowManagerHint : base);
#ifdef TREBUCKET_HAVE_LAYERSHELL
    if (wayland) {
        // Before the window is shown: the layer shell instead of xdg-shell.
        auto *ls = LayerShellQt::Window::get(w);
        ls->setLayer(LayerShellQt::Window::LayerOverlay);
        ls->setKeyboardInteractivity(LayerShellQt::Window::KeyboardInteractivityNone);
        ls->setAnchors(LayerShellQt::Window::AnchorTop);
        ls->setExclusiveZone(-1);
        ls->setScope(QStringLiteral("trebucket-volume"));
        ls->setWantsToBeOnActiveScreen(true);
    }
#endif
    return w;
}

void placeVolumeOverlay(QQuickWindow *overlay, QWindow *near)
{
    QScreen *screen = near && near->screen() ? near->screen() : QGuiApplication::primaryScreen();
    if (!screen)
        return;
    const QRect g = screen->geometry();
    const int h = int(std::lround(g.height() * kHeight));
    const int w = int(std::lround(h * kAspect));
    const int top = int(std::lround(g.height() * kTop));
#ifdef TREBUCKET_HAVE_LAYERSHELL
    if (auto *ls = QGuiApplication::platformName().startsWith(QLatin1String("wayland")) ? LayerShellQt::Window::get(overlay)
                                                                                        : nullptr) {
        ls->setMargins(QMargins(0, top, 0, 0));
        overlay->resize(w, h);
        return;
    }
#endif
    overlay->setScreen(screen);
    overlay->setGeometry(g.x() + (g.width() - w) / 2, g.y() + top, w, h);
}

} // namespace tb
