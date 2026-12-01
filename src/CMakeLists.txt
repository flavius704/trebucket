# SPDX-License-Identifier: EUPL-1.2
add_library(trebucket_core STATIC
  core/util.cpp
  core/glob.cpp
  core/hash.cpp
  core/jsonpath.cpp
  core/schema.cpp
  core/migrate.cpp
  core/game.cpp
  core/libs.cpp
  core/library.cpp
  core/validate.cpp
  core/launchspec.cpp
  core/lock.cpp
  core/archive.cpp
  core/disc.cpp
  core/discstrip.cpp
  core/floppy.cpp
  core/discs.cpp
  core/rip.cpp
  core/manifest.cpp
  core/datastore.cpp
  core/wineprefix.cpp
  core/process.cpp
  core/supervisor.cpp
  core/build.cpp
  core/inotify.cpp
  core/convert.cpp
  core/projectile.cpp
  core/projectilerun.cpp
  core/patch.cpp
  core/bps.cpp
  core/rtpatch.cpp
  core/iscab.cpp
  core/bukadat.cpp
  core/settings.cpp
  core/profiles.cpp
  core/display.cpp
  core/registry.cpp
  core/localcopy.cpp
  core/remote.cpp
  core/padmap.cpp
  core/padmapper.cpp
  core/padmerge.cpp
  core/quitkeys.cpp
  core/savestates.cpp
  core/players.cpp
  core/gamenetwork.cpp
)
target_include_directories(trebucket_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(trebucket_core PUBLIC Qt6::Core PkgConfig::LIBARCHIVE PkgConfig::XXHASH ZLIB::ZLIB)
target_compile_definitions(trebucket_core PUBLIC TREBUCKET_VERSION="${PROJECT_VERSION}")

# Gamepads with SDL3: the reader the kiosk, the editor and `trebucket pad`
# use, and the `__padmap` helper (uinput) a session starts for a mapping.
if(TREBUCKET_SDL)
  add_library(trebucket_pad STATIC
    pad/sdlreader.cpp
    pad/uinput.cpp
    pad/helper.cpp
    pad/padmonitor.cpp
  )
  target_link_libraries(trebucket_pad PUBLIC trebucket_core PRIVATE SDL3::SDL3)
  target_compile_definitions(trebucket_pad PUBLIC TREBUCKET_HAVE_SDL)
  # The supervisor starts `trebucket __padmap` only when it exists.
  target_compile_definitions(trebucket_core PRIVATE TREBUCKET_HAVE_PAD_HELPER)
endif()

# The CLI and `trebucket serve` (with the sessions, the sync runner and the
# quit signals it shares with the window and the kiosk): QtCore and
# QtNetwork only, so a headless build (-DTREBUCKET_GUI=OFF
# -DTREBUCKET_KIOSK=OFF) is a library server.
add_library(trebucket_cli STATIC
  cli/cli.cpp
  cli/help.cpp
  cli/projectilehost.cpp
  $<IF:$<BOOL:${TREBUCKET_MCP}>,cli/mcp.cpp,cli/mcp_off.cpp>
  serve/http.cpp
  serve/serve.cpp
  serve/servecontrol.cpp
  serve/serveremote.cpp
  remote/client.cpp
  remote/remote.cpp
  shared/sessionmanager.cpp
  shared/syncrunner.cpp
  shared/quitsignals.cpp
  shared/frontcontrol.cpp
)
target_link_libraries(trebucket_cli PUBLIC trebucket_core Qt6::Network)
if(TREBUCKET_SDL)
  target_link_libraries(trebucket_cli PUBLIC trebucket_pad)
endif()
if(TREBUCKET_MCP)
  target_compile_definitions(trebucket_cli PUBLIC TREBUCKET_HAVE_MCP)
endif()

# What the window and the kiosk share beyond that: cover/screenshot
# listing (QtGui's QImageReader), the volume and sound outputs, the keys
# typed into a game, power through logind, and the control socket that
# `trebucket serve` (and so Home Assistant) drives the front end through.
if(TREBUCKET_GUI OR TREBUCKET_KIOSK)
  add_library(trebucket_front STATIC
    shared/images.cpp
    shared/remotejob.cpp
    shared/projectilejob.cpp
    shared/doclinks.cpp
    shared/volume.cpp
    shared/audiooutputs.cpp
    shared/gamekeys.cpp
    shared/power.cpp
    shared/frontbridge.cpp
  )
  target_link_libraries(trebucket_front PUBLIC trebucket_cli Qt6::Gui Qt6::Network Qt6::DBus)
endif()

# The kiosk: Qt Quick without Qt Quick Controls, so it needs QtQml and
# QtQuick only. The QML is compiled into the binary as a resource.
if(TREBUCKET_KIOSK)
  add_library(trebucket_kiosk STATIC
    kiosk/kiosk.cpp
    kiosk/gamelist.cpp
    kiosk/gamefilter.cpp
    kiosk/kioskprefs.cpp
    kiosk/padinput.cpp
    kiosk/activate.cpp
    kiosk/bluetooth.cpp
    kiosk/network.cpp
    kiosk/volumekeys.cpp
    kiosk/volumeoverlay.cpp
  )
  target_link_libraries(trebucket_kiosk PUBLIC trebucket_front Qt6::Qml Qt6::Quick Qt6::DBus)
  target_compile_definitions(trebucket_kiosk PUBLIC TREBUCKET_HAVE_KIOSK)
  # The volume keys while a game is in front: grabbed on X11 (Xlib), and
  # the volume bar over the game: a layer-shell surface on Wayland
  # (LayerShellQt, wayland-client to ask the compositor first). Both are
  # optional: without them the keys and the bar work only in the kiosk.
  find_package(X11 QUIET)
  if(X11_FOUND AND X11_xcb_INCLUDE_PATH)
    target_link_libraries(trebucket_kiosk PRIVATE X11::X11)
    target_compile_definitions(trebucket_kiosk PRIVATE TREBUCKET_HAVE_X11)
    message(STATUS "kiosk: volume keys grabbed on X11")
  else()
    message(STATUS "kiosk: no Xlib/xcb headers, no X11 volume keys while a game is in front")
  endif()
  find_package(LayerShellQt 6.6 CONFIG QUIET)
  pkg_check_modules(WAYLAND_CLIENT QUIET IMPORTED_TARGET wayland-client)
  if(LayerShellQt_FOUND AND WAYLAND_CLIENT_FOUND)
    target_link_libraries(trebucket_kiosk PRIVATE LayerShellQt::Interface PkgConfig::WAYLAND_CLIENT)
    target_compile_definitions(trebucket_kiosk PRIVATE TREBUCKET_HAVE_LAYERSHELL)
    message(STATUS "kiosk: volume bar over Wayland games with LayerShellQt")
  else()
    message(STATUS "kiosk: no LayerShellQt (>= 6.6) or wayland-client, no volume bar over Wayland games")
  endif()
  if(TREBUCKET_SDL)
    target_sources(trebucket_kiosk PRIVATE kiosk/sdlpad.cpp)
  endif()
  qt_add_resources(trebucket_kiosk kiosk_qml
    PREFIX /kiosk
    BASE kiosk/qml
    FILES
      kiosk/qml/qmldir
      kiosk/qml/Main.qml
      kiosk/qml/Theme.qml
      kiosk/qml/Tile.qml
      kiosk/qml/Details.qml
      kiosk/qml/DialogKeys.qml
      kiosk/qml/SideMenu.qml
      kiosk/qml/Settings.qml
      kiosk/qml/Keyboard.qml
      kiosk/qml/Viewer.qml
      kiosk/qml/Choice.qml
      kiosk/qml/Terminal.qml
      kiosk/qml/FilePicker.qml
      kiosk/qml/WhoPlays.qml
      kiosk/qml/KeyHint.qml
      kiosk/qml/Glyph.qml
      kiosk/qml/RowList.qml
      kiosk/qml/Bluetooth.qml
      kiosk/qml/Network.qml
      kiosk/qml/VolumeBar.qml
      kiosk/qml/VolumeOverlay.qml
  )
  # Manuals as PDF, shown in the kiosk: with Qt PDF (QtQuick.Pdf) only.
  # Without it the details page lists them and says to open them elsewhere.
  if(TREBUCKET_PDF)
    find_package(Qt6 QUIET COMPONENTS PdfQuick)
  endif()
  if(TREBUCKET_PDF AND Qt6PdfQuick_FOUND)
    target_link_libraries(trebucket_kiosk PUBLIC Qt6::PdfQuick)
    target_compile_definitions(trebucket_kiosk PUBLIC TREBUCKET_HAVE_PDF)
    qt_add_resources(trebucket_kiosk kiosk_pdf_qml
      PREFIX /kiosk
      BASE kiosk/qml
      FILES kiosk/qml/PdfPage.qml
    )
    message(STATUS "kiosk: PDF manuals with Qt PDF")
  else()
    message(STATUS "kiosk: no Qt PDF (QtQuick.Pdf), PDF manuals are not shown")
  endif()
endif()

add_executable(trebucket main.cpp)
target_link_libraries(trebucket PRIVATE trebucket_cli Qt6::Network)
if(TREBUCKET_GUI)
  target_sources(trebucket PRIVATE
    gui/gamemodel.cpp
    gui/mainwindow.cpp
    gui/detailspane.cpp
    gui/editdialog.cpp
    gui/settingsdialog.cpp
    gui/thumbnails.cpp
    gui/screenshotgallery.cpp
    gui/remotedialog.cpp
    gui/projectiledialog.cpp
    gui/padleveleditor.cpp
    gui/whoplaysdialog.cpp
  )
  target_compile_definitions(trebucket PRIVATE TREBUCKET_HAVE_GUI)
  target_link_libraries(trebucket PRIVATE trebucket_front Qt6::Widgets)
endif()
if(TREBUCKET_KIOSK)
  target_link_libraries(trebucket PRIVATE trebucket_kiosk)
endif()
