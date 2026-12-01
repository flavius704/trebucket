# SPDX-License-Identifier: EUPL-1.2
cmake_minimum_required(VERSION 3.21)
project(trebucket VERSION 0.1.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_AUTOMOC ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()

# Feature switches (USE flags in an ebuild). The CLI and the session
# supervisor are always built: they are the core of the program.
option(TREBUCKET_GUI "Build the Qt Widgets window (without it, `trebucket` with no command prints help)" ON)
option(TREBUCKET_MCP "Build the Model Context Protocol server (trebucket mcp, and in the window)" ON)
option(TREBUCKET_KIOSK "Build `trebucket kiosk`, a full-screen Qt Quick front end for a TV (independent of TREBUCKET_GUI)" ON)
option(TREBUCKET_SDL "Gamepads, read with SDL3: in the kiosk, and mapped to keyboard and mouse for games" ON)
option(TREBUCKET_PDF "PDF manuals in the kiosk, with Qt PDF (QtQuick.Pdf) when it is found" ON)
option(TREBUCKET_CDAUDIO "Wine helpers for disc images, built with mingw-w64: trbcda.dll (CD audio tracks) and trbdisc.exe (disc change)" ON)
option(TREBUCKET_TESTS "Build tests" ON)

# QLocalServer/QLocalSocket (GUI <-> CLI launch hand-off) live in QtNetwork.
set(TREBUCKET_QT_COMPONENTS Core Network)
if(TREBUCKET_GUI OR TREBUCKET_KIOSK)
  # DBus: power through logind, for the window and the kiosk (shared/power.h).
  list(APPEND TREBUCKET_QT_COMPONENTS Gui DBus)
endif()
if(TREBUCKET_GUI)
  list(APPEND TREBUCKET_QT_COMPONENTS Widgets)
endif()
if(TREBUCKET_KIOSK)
  # DBus: asking KWin to bring the kiosk over a game (kiosk/activate.h).
  list(APPEND TREBUCKET_QT_COMPONENTS Qml Quick DBus)
endif()
find_package(Qt6 6.4 REQUIRED COMPONENTS ${TREBUCKET_QT_COMPONENTS})
find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBARCHIVE REQUIRED IMPORTED_TARGET libarchive)
pkg_check_modules(XXHASH REQUIRED IMPORTED_TARGET libxxhash)
find_package(ZLIB REQUIRED)
if(TREBUCKET_SDL)
  find_package(SDL3 3.2 CONFIG COMPONENTS SDL3)
  if(NOT SDL3_FOUND)
    message(FATAL_ERROR "SDL3 not found: install it, or configure with -DTREBUCKET_SDL=OFF (no gamepads in the kiosk, no gamepad mapping)")
  endif()
endif()

add_compile_options(-Wall -Wextra -Wno-unused-parameter)
add_compile_definitions(QT_NO_KEYWORDS)

# Off for a sanitizer build (FORTIFY and ASan do not mix).
option(TREBUCKET_HARDEN "Build with the toolchain's memory-safety hardening" ON)
if(TREBUCKET_HARDEN)
  add_compile_options(-fstack-protector-strong -fstack-clash-protection
                      "$<$<NOT:$<CONFIG:Debug>>:-U_FORTIFY_SOURCE;-D_FORTIFY_SOURCE=3>")
  add_compile_definitions(_GLIBCXX_ASSERTIONS)
  add_link_options(-Wl,-z,relro,-z,now)
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
  include(CheckPIESupported)
  check_pie_supported()
endif()

add_subdirectory(src)
if(TREBUCKET_CDAUDIO)
  add_subdirectory(src/wine)
endif()

message(STATUS "trebucket: GUI=${TREBUCKET_GUI} KIOSK=${TREBUCKET_KIOSK} SDL=${TREBUCKET_SDL} MCP=${TREBUCKET_MCP} CDAUDIO=${TREBUCKET_CDAUDIO} TESTS=${TREBUCKET_TESTS}")
if(TREBUCKET_TESTS)
  find_package(Qt6 REQUIRED COMPONENTS Test)
  enable_testing()
  add_subdirectory(tests)
endif()

include(GNUInstallDirs)
install(TARGETS trebucket RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

# Projectiles that come with trebucket (dist/projectiles/<name>/, zipped into
# <name>.projectile). `trebucket projectile apply <name>` finds them in
# share/trebucket/projectiles beside the program, in the build tree as well.
set(TREBUCKET_PROJECTILES cnc-ddraw)
set(_projectile_out ${CMAKE_BINARY_DIR}/share/trebucket/projectiles)
set(_projectile_zips)
foreach(p IN LISTS TREBUCKET_PROJECTILES)
  file(GLOB _projectile_src CONFIGURE_DEPENDS RELATIVE ${CMAKE_SOURCE_DIR}/dist/projectiles/${p}
       ${CMAKE_SOURCE_DIR}/dist/projectiles/${p}/*)
  list(TRANSFORM _projectile_src PREPEND ${CMAKE_SOURCE_DIR}/dist/projectiles/${p}/ OUTPUT_VARIABLE _projectile_deps)
  add_custom_command(
    OUTPUT ${_projectile_out}/${p}.projectile
    COMMAND ${CMAKE_COMMAND} -E make_directory ${_projectile_out}
    COMMAND ${CMAKE_COMMAND} -E rm -f ${_projectile_out}/${p}.projectile
    COMMAND ${CMAKE_COMMAND} -E tar cf ${_projectile_out}/${p}.projectile --format=zip "--mtime=2000-01-01 00:00:00Z" ${_projectile_src}
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}/dist/projectiles/${p}
    DEPENDS ${_projectile_deps}
    COMMENT "Packing projectile ${p}"
    VERBATIM)
  list(APPEND _projectile_zips ${_projectile_out}/${p}.projectile)
endforeach()
add_custom_target(projectiles ALL DEPENDS ${_projectile_zips})
install(FILES ${_projectile_zips} DESTINATION ${CMAKE_INSTALL_DATADIR}/trebucket/projectiles)

# `trebucket serve` service files (see dist/). The OpenRC script and its
# conf.d are left to the distribution's packaging (paths under /etc).
install(FILES dist/trebucket-serve.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/trebucket)
configure_file(dist/systemd/trebucket-serve.service.in trebucket-serve.service @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/trebucket-serve.service DESTINATION lib/systemd/user)
install(FILES dist/openrc/trebucket-serve.initd dist/openrc/trebucket-serve.confd
        DESTINATION ${CMAKE_INSTALL_DATADIR}/trebucket/openrc)
# The udev rule for gamepads (hidraw access for Sony pads, uinput for the
# gamepad mapping) and its installer.
if(TREBUCKET_SDL)
  install(FILES dist/udev/70-trebucket-gamepads.rules DESTINATION ${CMAKE_INSTALL_DATADIR}/trebucket/udev)
  install(PROGRAMS dist/udev/install-gamepad-rules.sh DESTINATION ${CMAKE_INSTALL_DATADIR}/trebucket/udev)
endif()
