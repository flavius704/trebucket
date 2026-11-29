# SPDX-License-Identifier: EUPL-1.2
add_executable(test_core test_core.cpp)
target_link_libraries(test_core PRIVATE trebucket_core Qt6::Test PkgConfig::LIBARCHIVE)
add_test(NAME core COMMAND test_core)

# The projectile language and its runs, with a stand-in person and network.
add_executable(test_projectile test_projectile.cpp)
target_include_directories(test_projectile PRIVATE ../src)
target_link_libraries(test_projectile PRIVATE trebucket_core Qt6::Test PkgConfig::LIBARCHIVE)
add_test(NAME projectile COMMAND test_projectile)

# A version's discs: cache, placeholders, Wine drive, checks.
add_executable(test_discs test_discs.cpp)
target_include_directories(test_discs PRIVATE ../src)
target_link_libraries(test_discs PRIVATE trebucket_core Qt6::Test PkgConfig::LIBARCHIVE)
if(TREBUCKET_CDAUDIO)
  # trbcda.dll from the build tree, and mcicheck.exe for the run under Wine.
  target_compile_definitions(test_discs PRIVATE TREBUCKET_HAVE_CDAUDIO)
  add_dependencies(test_discs trebucket_cdaudio)
endif()
add_test(NAME discs COMMAND test_discs)

add_executable(test_rip test_rip.cpp)
target_include_directories(test_rip PRIVATE ../src)
target_link_libraries(test_rip PRIVATE trebucket_core Qt6::Test PkgConfig::LIBARCHIVE)
add_test(NAME rip COMMAND test_rip)
set_tests_properties(discs PROPERTIES TIMEOUT 300)

# Shared libraries: install, lookup, overrides, validation, remote mirror.
add_executable(test_libs test_libs.cpp)
target_include_directories(test_libs PRIVATE ../src)
target_link_libraries(test_libs PRIVATE trebucket_core Qt6::Test)
add_test(NAME libs COMMAND test_libs)

# The gamepad mapping: names, levels, the mapper's output.
add_executable(test_padmap test_padmap.cpp)
target_include_directories(test_padmap PRIVATE ../src)
target_link_libraries(test_padmap PRIVATE trebucket_core Qt6::Test)
add_test(NAME padmap COMMAND test_padmap)

# Runs the real binary with private XDG dirs.
add_executable(test_cli test_cli.cpp)
target_link_libraries(test_cli PRIVATE Qt6::Core Qt6::Network Qt6::Test PkgConfig::LIBARCHIVE)
target_compile_definitions(test_cli PRIVATE TREBUCKET_BIN="$<TARGET_FILE:trebucket>")
add_dependencies(test_cli trebucket)
if(TREBUCKET_MCP)
  target_compile_definitions(test_cli PRIVATE TREBUCKET_HAVE_MCP)
endif()
if(TREBUCKET_KIOSK)
  target_compile_definitions(test_cli PRIVATE TREBUCKET_HAVE_KIOSK)
endif()
add_test(NAME cli COMMAND test_cli)
set_tests_properties(cli PROPERTIES TIMEOUT 300)

# Gallery and thumbnails on the offscreen platform.
if(TREBUCKET_GUI)
  add_executable(test_gui test_gui.cpp ../src/gui/thumbnails.cpp ../src/gui/screenshotgallery.cpp)
  target_include_directories(test_gui PRIVATE ../src)
  target_link_libraries(test_gui PRIVATE trebucket_front Qt6::Widgets Qt6::Test)
  add_test(NAME gui COMMAND test_gui)
  set_tests_properties(gui PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen;XDG_CONFIG_HOME=${CMAKE_CURRENT_BINARY_DIR}/gui-config")

  # The main window and settings dialog; sets its own private XDG dirs.
  add_executable(test_window test_window.cpp
    ../src/gui/gamemodel.cpp ../src/gui/mainwindow.cpp ../src/gui/detailspane.cpp ../src/gui/editdialog.cpp
    ../src/gui/settingsdialog.cpp ../src/gui/thumbnails.cpp ../src/gui/screenshotgallery.cpp
    ../src/gui/remotedialog.cpp ../src/gui/padleveleditor.cpp ../src/gui/whoplaysdialog.cpp
    ../src/gui/projectiledialog.cpp)
  target_include_directories(test_window PRIVATE ../src)
  target_link_libraries(test_window PRIVATE trebucket_front Qt6::Widgets Qt6::Test)
  target_compile_definitions(test_window PRIVATE TREBUCKET_BIN="$<TARGET_FILE:trebucket>")
  add_dependencies(test_window trebucket)
  add_test(NAME window COMMAND test_window)
  set_tests_properties(window PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

# The kiosk's model, QML and keys on the offscreen platform. Sets its own
# private XDG dirs; launches re-run test_kiosk as the supervisor.
if(TREBUCKET_KIOSK)
  add_executable(test_kiosk test_kiosk.cpp)
  target_include_directories(test_kiosk PRIVATE ../src)
  target_link_libraries(test_kiosk PRIVATE trebucket_kiosk Qt6::Test)
  target_compile_definitions(test_kiosk PRIVATE TREBUCKET_BIN="$<TARGET_FILE:trebucket>")
  add_dependencies(test_kiosk trebucket)
  add_test(NAME kiosk COMMAND test_kiosk)
  set_tests_properties(kiosk PROPERTIES TIMEOUT 120)
endif()
