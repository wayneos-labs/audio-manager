cmake_minimum_required(VERSION 3.20)
project(audio-manager VERSION 0.1.0 LANGUAGES C)
set(APP_VERSION "${PROJECT_VERSION}-alpha")

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(DEPS REQUIRED IMPORTED_TARGET gio-2.0 gio-unix-2.0 notcurses-core
                  libpulse libpulse-mainloop-glib)

add_executable(audio-manager
  src/main.c
  src/ui.c
  src/audio.c
  src/pw.c
  src/smart.c
  src/preset.c
  src/tray.c
  src/wp.c
  src/eq.c
  src/config.c)
target_link_libraries(audio-manager PRIVATE PkgConfig::DEPS m)
target_compile_definitions(audio-manager PRIVATE APP_VERSION="${APP_VERSION}")
target_compile_options(audio-manager PRIVATE -Wall -Wextra)

include(GNUInstallDirs)
install(TARGETS audio-manager)

install(DIRECTORY data/icons/ DESTINATION ${CMAKE_INSTALL_DATADIR}/icons)
install(DIRECTORY gnome-shell-extension/
        DESTINATION ${CMAKE_INSTALL_DATADIR}/gnome-shell/extensions/audio-manager@wayneos-labs.github.io)

# GTK only sees new icons once the theme cache is refreshed (skipped for
# staged installs: packaging triggers do it there)
install(CODE "
  find_program(GTK_ICON_CACHE gtk-update-icon-cache)
  set(icons \"\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_DATADIR}/icons/hicolor\")
  if(GTK_ICON_CACHE AND \"\$ENV{DESTDIR}\" STREQUAL \"\")
    message(STATUS \"Updating icon cache: \${icons}\")
    execute_process(COMMAND \${GTK_ICON_CACHE} -q -t -f \${icons})
  endif()
")

# App-drawer entry; Exec gets the install-time prefix (works with --prefix)
install(CODE "
  file(READ \"${CMAKE_CURRENT_SOURCE_DIR}/data/audio-manager.desktop.in\" desktop)
  string(REPLACE \"@BINDIR@\" \"\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_BINDIR}\" desktop \"\${desktop}\")
  set(dest \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_DATADIR}/applications\")
  message(STATUS \"Installing: \${dest}/audio-manager.desktop\")
  file(WRITE \"\${dest}/audio-manager.desktop\" \"\${desktop}\")
")
