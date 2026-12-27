# -----------------------------------------------------------------------------
# obs-kwin-capture - Direct KWin screen capture source for OBS Studio
#
# Captures monitors and windows by talking to KWin's private Wayland protocols
# directly (no xdg-desktop-portal round-trip), then receives frames over
# PipeWire.
# -----------------------------------------------------------------------------

cmake_minimum_required(VERSION 3.28)

project(
  obs-kwin-capture
  VERSION 0.4.0
  DESCRIPTION "Direct KWin screen capture source for OBS Studio on Wayland"
  LANGUAGES C CXX)

include(CTest)

set(PROJECT_FQDN "org.codeberg.marvin1099.obskwin")

option(OBSKWIN_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)

# ---------------------------------------------------------------------------
# Global compiler settings
# ---------------------------------------------------------------------------
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

add_compile_options(-Wall -Wextra)

if(OBSKWIN_WARNINGS_AS_ERRORS)
  add_compile_options(-Werror)
endif()

find_package(PkgConfig REQUIRED)

# ---------------------------------------------------------------------------
# Dependencies
#
# libobs is consumed manually rather than as an imported target: some
# distributions' libobs.pc leak compiler options (-Werror, -std=gnu17) that
# must not propagate into plugin sources, and omit the actual header
# subdirectory (/usr/include/obs) because it resolves relative to the default
# system include path on the packaging machine.
# ---------------------------------------------------------------------------
pkg_check_modules(LIBOBS REQUIRED libobs>=28.0.0)
find_path(
  LIBOBS_MODULE_INCLUDE_DIR
  NAMES obs-module.h
  HINTS ${LIBOBS_INCLUDE_DIRS}
  PATH_SUFFIXES obs libobs
  REQUIRED)

pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3>=0.3.49)
pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client>=1.20)
pkg_check_modules(WAYLAND_PROTOCOLS REQUIRED wayland-protocols)
find_package(Qt6 6.9 REQUIRED COMPONENTS DBus Widgets)

find_program(WAYLAND_SCANNER_EXE NAMES wayland-scanner REQUIRED)
message(STATUS "wayland-scanner: ${WAYLAND_SCANNER_EXE}")

# ---------------------------------------------------------------------------
# Wayland protocol code generation
#
# The KDE protocol XMLs are vendored under src/wayland/protocols; the XMLs
# carry LGPL-2.1-or-later and MIT-CMU notices.
# ---------------------------------------------------------------------------
set(PROTOCOL_XML_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/wayland/protocols")
set(PROTOCOL_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated/wayland")
file(MAKE_DIRECTORY "${PROTOCOL_GENERATED_DIR}")
pkg_get_variable(WAYLAND_PROTOCOLS_DATA_DIR wayland-protocols pkgdatadir)
set(XDG_OUTPUT_PROTOCOL_XML
    "${WAYLAND_PROTOCOLS_DATA_DIR}/unstable/xdg-output/xdg-output-unstable-v1.xml")
if(NOT EXISTS "${XDG_OUTPUT_PROTOCOL_XML}")
  message(FATAL_ERROR "wayland-protocols does not provide xdg-output-unstable-v1.xml")
endif()

set(PROTOCOL_SOURCES "")
set(PROTOCOL_HEADERS "")

foreach(
  _proto
  IN ITEMS
    kde-output-order-v1
    plasma-window-management
    zkde-screencast-unstable-v1)
  set(_xml "${PROTOCOL_XML_DIR}/${_proto}.xml")
  set(_header "${PROTOCOL_GENERATED_DIR}/${_proto}.h")
  set(_code "${PROTOCOL_GENERATED_DIR}/${_proto}-protocol.c")

  add_custom_command(
    OUTPUT "${_header}"
    COMMAND "${WAYLAND_SCANNER_EXE}" client-header "${_xml}" "${_header}"
    DEPENDS "${_xml}"
    VERBATIM)

  add_custom_command(
    OUTPUT "${_code}"
    COMMAND "${WAYLAND_SCANNER_EXE}" private-code "${_xml}" "${_code}"
    DEPENDS "${_xml}"
    VERBATIM)

  list(APPEND PROTOCOL_HEADERS "${_header}")
  list(APPEND PROTOCOL_SOURCES "${_code}")
endforeach()

set(XDG_OUTPUT_PROTOCOL_HEADER "${PROTOCOL_GENERATED_DIR}/xdg-output-unstable-v1.h")
set(XDG_OUTPUT_PROTOCOL_SOURCE
    "${PROTOCOL_GENERATED_DIR}/xdg-output-unstable-v1-protocol.c")
add_custom_command(
  OUTPUT "${XDG_OUTPUT_PROTOCOL_HEADER}"
  COMMAND "${WAYLAND_SCANNER_EXE}" client-header "${XDG_OUTPUT_PROTOCOL_XML}"
          "${XDG_OUTPUT_PROTOCOL_HEADER}"
  DEPENDS "${XDG_OUTPUT_PROTOCOL_XML}"
  VERBATIM)
add_custom_command(
  OUTPUT "${XDG_OUTPUT_PROTOCOL_SOURCE}"
  COMMAND "${WAYLAND_SCANNER_EXE}" private-code "${XDG_OUTPUT_PROTOCOL_XML}"
          "${XDG_OUTPUT_PROTOCOL_SOURCE}"
  DEPENDS "${XDG_OUTPUT_PROTOCOL_XML}"
  VERBATIM)
list(APPEND PROTOCOL_HEADERS "${XDG_OUTPUT_PROTOCOL_HEADER}")
list(APPEND PROTOCOL_SOURCES "${XDG_OUTPUT_PROTOCOL_SOURCE}")

add_custom_target(
  generate-wayland-protocols
  DEPENDS ${PROTOCOL_SOURCES} ${PROTOCOL_HEADERS}
  COMMENT "Generating Wayland protocol marshalling code")

# ---------------------------------------------------------------------------
# Capture engine
#
# Everything below the OBS integration layer, shared verbatim by the plugin
# module and the helper executable. The engine never links libobs; host
# services (logging) reach it through seams set at startup.
# ---------------------------------------------------------------------------
set(ENGINE_SOURCES
    # engine: KWin Wayland interface permission management
    src/engine/kwin/permission.cpp
    # engine: direct KWin screencast over Wayland
    src/engine/kwin/screencast-session.cpp
    # engine: PipeWire frame consumption
    src/engine/pipewire/consumer.cpp
    # engine: capture orchestration
    src/engine/capture-session.cpp
    # engine: helper process transport (plugin side)
    src/engine/ipc/helper-client.cpp
    # wayland protocol marshalling (generated)
    ${PROTOCOL_SOURCES})

add_library(obskwin_engine STATIC ${ENGINE_SOURCES})
add_dependencies(obskwin_engine generate-wayland-protocols)

target_include_directories(
  obskwin_engine
  PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}/src/engine"
         "${PROTOCOL_GENERATED_DIR}")
target_compile_definitions(obskwin_engine PRIVATE PLUGIN_FQDN="${PROJECT_FQDN}")
target_link_libraries(obskwin_engine PUBLIC PkgConfig::PIPEWIRE PkgConfig::WAYLAND_CLIENT)
set_target_properties(obskwin_engine PROPERTIES C_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)

# ---------------------------------------------------------------------------
# Plugin target
# ---------------------------------------------------------------------------
configure_file(src/plugin-support.c.in plugin-support.c @ONLY)

set(PLUGIN_SOURCES
    # module entry point and libobs boilerplate
    src/plugin-main.c
    "${CMAKE_CURRENT_BINARY_DIR}/plugin-support.c"
    # engine log routing into blog()
    src/source/log-host.cpp
    # OBS source integration
    src/source/kwin-source.cpp
    src/source/region-selector.cpp)

add_library(${PROJECT_NAME} MODULE ${PLUGIN_SOURCES})
target_link_libraries(${PROJECT_NAME} PRIVATE obskwin_engine Qt6::DBus Qt6::Widgets ${LIBOBS_LIBRARIES})

target_compile_definitions(${PROJECT_NAME} PRIVATE PLUGIN_FQDN="${PROJECT_FQDN}")

target_link_directories(${PROJECT_NAME} PRIVATE ${LIBOBS_LIBRARY_DIRS})
target_include_directories(${PROJECT_NAME} SYSTEM PRIVATE "${LIBOBS_MODULE_INCLUDE_DIR}")

set_target_properties(
  ${PROJECT_NAME} PROPERTIES PREFIX "" OUTPUT_NAME ${PROJECT_NAME}
                             C_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)

# ---------------------------------------------------------------------------
# Helper executable
#
# Runs the capture as a child process of OBS so that KWin's pid-based
# screencast filter hides the helper instead of OBS, letting OBS appear in
# its own recordings when the corresponding source option is enabled.
# ---------------------------------------------------------------------------
add_executable(obs-kwin-capture-helper src/helper/helper-main.cpp)
target_link_libraries(obs-kwin-capture-helper PRIVATE obskwin_engine)
set_target_properties(obs-kwin-capture-helper PROPERTIES C_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)

if(BUILD_TESTING)
  add_executable(obskwin-frame-memory-test tests/frame-memory-test.cpp)
  target_include_directories(
    obskwin-frame-memory-test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
                                     "${CMAKE_CURRENT_SOURCE_DIR}/src/engine")
  add_test(NAME frame-memory COMMAND obskwin-frame-memory-test)

  add_executable(obskwin-ipc-boundaries-test tests/ipc-boundaries-test.cpp)
  target_include_directories(
    obskwin-ipc-boundaries-test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
                                        "${CMAKE_CURRENT_SOURCE_DIR}/src/engine")
  add_test(NAME ipc-boundaries COMMAND obskwin-ipc-boundaries-test)

  add_executable(obskwin-permission-test
                 tests/permission-test.cpp
                 src/engine/kwin/permission.cpp)
  target_include_directories(
    obskwin-permission-test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
                                    "${CMAKE_CURRENT_SOURCE_DIR}/src/engine")
  target_compile_definitions(obskwin-permission-test PRIVATE PLUGIN_FQDN="${PROJECT_FQDN}")
  add_test(NAME kwin-permission COMMAND obskwin-permission-test)
endif()

# ---------------------------------------------------------------------------
# Install layout matching OBS' user-plugin directory structure:
#   <prefix>/bin/64bit/obs-kwin-capture.so
#   <prefix>/data/locale/*.ini
# For a per-user install run:
#   cmake --install cmake-build-linux --prefix ~/.config/obs-studio/plugins/obs-kwin-capture
# or simply: cmake --build cmake-build-linux --target install-user
# ---------------------------------------------------------------------------
install(TARGETS ${PROJECT_NAME} LIBRARY DESTINATION bin/64bit)
install(TARGETS obs-kwin-capture-helper RUNTIME DESTINATION bin/64bit)
install(DIRECTORY data/ DESTINATION data)
install(
  FILES
    LICENSE
    COPYING.GPL-2.0-or-later
    src/wayland/protocols/COPYING.LIB-vendored-protocols
    src/wayland/protocols/COPYING.MIT-CMU-vendored-protocols
  DESTINATION "share/licenses/${PROJECT_NAME}")

add_custom_target(
  install-user
  COMMAND "${CMAKE_COMMAND}" --install "${CMAKE_BINARY_DIR}" --prefix
          "$ENV{HOME}/.config/obs-studio/plugins/${PROJECT_NAME}"
  DEPENDS ${PROJECT_NAME} obs-kwin-capture-helper
  COMMENT "Installing plugin to ~/.config/obs-studio/plugins/${PROJECT_NAME}")

# ---------------------------------------------------------------------------
# Release archive
#
# Packages the install layout into dist/kwin-screen-capture-<version>-linux-
# <arch>.tar.gz with the plugin directory as the single top-level entry, so
# the archive extracts straight into ~/.config/obs-studio/plugins/; writes a
# matching .sha256 checksum file next to it.
# ---------------------------------------------------------------------------
string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" OBSKWIN_ARCH)
set(OBSKWIN_ARCHIVE_NAME kwin-screen-capture-${PROJECT_VERSION}-linux-${OBSKWIN_ARCH})
add_custom_target(
  archive
  COMMAND "${CMAKE_COMMAND}" -E rm -rf "${CMAKE_BINARY_DIR}/dist"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/dist"
  COMMAND "${CMAKE_COMMAND}" --install "${CMAKE_BINARY_DIR}" --prefix
          "${CMAKE_BINARY_DIR}/dist/${PROJECT_NAME}"
  COMMAND
    /bin/sh -c
    "cd '${CMAKE_BINARY_DIR}/dist' && '${CMAKE_COMMAND}' -E tar czf '${OBSKWIN_ARCHIVE_NAME}.tar.gz' '${PROJECT_NAME}' && sha256sum '${OBSKWIN_ARCHIVE_NAME}.tar.gz' > '${OBSKWIN_ARCHIVE_NAME}.tar.gz.sha256'"
  DEPENDS ${PROJECT_NAME} obs-kwin-capture-helper
  COMMENT "Packaging ${OBSKWIN_ARCHIVE_NAME}.tar.gz"
  VERBATIM)
