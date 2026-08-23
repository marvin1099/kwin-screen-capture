# -----------------------------------------------------------------------------
# obs-kwin-capture - Direct KWin screen capture source for OBS Studio
#
# Captures monitors by talking to KWin's private zkde-screencast-unstable-v1
# Wayland protocol directly (no xdg-desktop-portal round-trip), then receives
# frames over PipeWire.
# -----------------------------------------------------------------------------

cmake_minimum_required(VERSION 3.28)

project(
  obs-kwin-capture
  VERSION 0.1.0
  DESCRIPTION "Direct KWin screen capture source for OBS Studio on Wayland"
  LANGUAGES C CXX)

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

find_program(WAYLAND_SCANNER_EXE NAMES wayland-scanner REQUIRED)
message(STATUS "wayland-scanner: ${WAYLAND_SCANNER_EXE}")

# ---------------------------------------------------------------------------
# Wayland protocol code generation
#
# The KDE protocol XMLs are vendored under src/wayland/protocols (see
# src/wayland/protocols/COPYING.LIB-vendored-protocols for their license).
# ---------------------------------------------------------------------------
set(PROTOCOL_XML_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/wayland/protocols")
set(PROTOCOL_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated/wayland")
file(MAKE_DIRECTORY "${PROTOCOL_GENERATED_DIR}")

set(PROTOCOL_SOURCES "")
set(PROTOCOL_HEADERS "")

foreach(_proto IN ITEMS kde-output-order-v1 zkde-screencast-unstable-v1)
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

add_custom_target(
  generate-wayland-protocols
  DEPENDS ${PROTOCOL_SOURCES} ${PROTOCOL_HEADERS}
  COMMENT "Generating Wayland protocol marshalling code")

# ---------------------------------------------------------------------------
# Plugin target
# ---------------------------------------------------------------------------
configure_file(src/plugin-support.c.in plugin-support.c @ONLY)

set(PLUGIN_SOURCES
    # module entry point and libobs boilerplate
    src/plugin-main.c
    "${CMAKE_CURRENT_BINARY_DIR}/plugin-support.c"
    # engine: KWin Wayland interface permission management
    src/engine/kwin/permission.cpp
    # engine: direct KWin screencast over Wayland
    src/engine/kwin/screencast-session.cpp
    # engine: PipeWire frame consumption
    src/engine/pipewire/consumer.cpp
    # engine: capture orchestration
    src/engine/capture-session.cpp
    # OBS source integration
    src/source/kwin-source.cpp
    # wayland protocol marshalling (generated)
    ${PROTOCOL_SOURCES})

add_library(${PROJECT_NAME} MODULE ${PLUGIN_SOURCES})
add_dependencies(${PROJECT_NAME} generate-wayland-protocols)

target_include_directories(
  ${PROJECT_NAME}
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}/src/engine"
          "${PROTOCOL_GENERATED_DIR}"
  SYSTEM PRIVATE "${LIBOBS_MODULE_INCLUDE_DIR}")

target_compile_definitions(${PROJECT_NAME} PRIVATE PLUGIN_FQDN="${PROJECT_FQDN}")

target_link_directories(${PROJECT_NAME} PRIVATE ${LIBOBS_LIBRARY_DIRS})
target_link_libraries(
  ${PROJECT_NAME}
  PRIVATE ${LIBOBS_LIBRARIES} PkgConfig::PIPEWIRE
          PkgConfig::WAYLAND_CLIENT)

set_target_properties(
  ${PROJECT_NAME} PROPERTIES PREFIX "" OUTPUT_NAME ${PROJECT_NAME}
                             C_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)

# ---------------------------------------------------------------------------
# Install layout matching OBS' user-plugin directory structure:
#   <prefix>/bin/64bit/obs-kwin-capture.so
#   <prefix>/data/locale/*.ini
# For a per-user install run:
#   cmake --install cmake-build-linux --prefix ~/.config/obs-studio/plugins/obs-kwin-capture
# or simply: cmake --build cmake-build-linux --target install-user
# ---------------------------------------------------------------------------
install(TARGETS ${PROJECT_NAME} LIBRARY DESTINATION bin/64bit)
install(DIRECTORY data/ DESTINATION data)

add_custom_target(
  install-user
  COMMAND "${CMAKE_COMMAND}" --install "${CMAKE_BINARY_DIR}" --prefix
          "$ENV{HOME}/.config/obs-studio/plugins/${PROJECT_NAME}"
  DEPENDS ${PROJECT_NAME}
  COMMENT "Installing plugin to ~/.config/obs-studio/plugins/${PROJECT_NAME}")
