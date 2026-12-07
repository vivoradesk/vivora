# SPDX-FileCopyrightText: 2026 Andrii Myronov
# SPDX-License-Identifier: AGPL-3.0-or-later

cmake_minimum_required(VERSION 3.20)

# macOS floor.  Must be set before project().  14 because the viewer renders
# through AVSampleBufferVideoRenderer, which macOS 13 does not have; keep
# LSMinimumSystemVersion in packaging/macos/Info.plist.in in step.
#
# iOS (VIV-37, viewer only): 17 for the same reason -- the layer's
# sampleBufferRenderer is iOS 17+.  Configure with -DCMAKE_SYSTEM_NAME=iOS;
# everything but the shared viewer core is left out there.
# Android (VIV-38, viewer only) is configured through the NDK toolchain; only
# the shared viewer core is built.  The phone apps themselves are not in this
# repository (see VIVORA_MOBILE_APP_DIR below).
if(CMAKE_SYSTEM_NAME STREQUAL "Android")
    set(VIVORA_ANDROID ON)
else()
    set(VIVORA_ANDROID OFF)
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(VIVORA_IOS ON)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "17.0" CACHE STRING "Minimum iOS version")
else()
    set(VIVORA_IOS OFF)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "14.0" CACHE STRING "Minimum macOS version")
endif()

project(Vivora VERSION 0.1.1 LANGUAGES C CXX)

# Distribution artefact naming.  The build produces vivora.exe / vivora /
# Vivora.app at build/bin/ regardless of platform — these strings drive
# the *packaging* artefact names (installer / .dmg / .AppImage / .zip)
# once the packaging targets land.  Bumping VIVORA_VERSION_SUFFIX (e.g.
# "-beta1", "-rc1") on a release branch yields names like
# Vivora-0.1.0-beta1-windows-x64.msi without touching the project()
# version, which is what feeds the in-app About dialog.
set(VIVORA_VERSION_SUFFIX "" CACHE STRING
    "Optional suffix appended to release artefact filenames (e.g. -beta1)")
if(WIN32)
    set(VIVORA_PLATFORM_TAG "windows-x64")
elseif(VIVORA_IOS)
    set(VIVORA_PLATFORM_TAG "ios")
elseif(VIVORA_ANDROID)
    set(VIVORA_PLATFORM_TAG "android")
elseif(APPLE)
    set(VIVORA_PLATFORM_TAG "macos-universal")
elseif(UNIX)
    set(VIVORA_PLATFORM_TAG "linux-x64")
else()
    set(VIVORA_PLATFORM_TAG "unknown")
endif()
# Deliberately NOT a cache variable: a cached value would survive a
# project(VERSION) bump in an existing build directory and happily name
# 0.1.1 binaries "Vivora-0.1.0-...".  VIVORA_VERSION_SUFFIX above stays
# cached because it is a user-facing knob, not derived state.
set(VIVORA_ARTEFACT_BASENAME
    "Vivora-${PROJECT_VERSION}${VIVORA_VERSION_SUFFIX}-${VIVORA_PLATFORM_TAG}")

if(APPLE)
    enable_language(OBJCXX)
endif()
if(MSVC)
    # Needed for the VERSIONINFO / icon resource in src/app.  The Visual Studio
    # generator infers RC on its own; Ninja does not.
    enable_language(RC)
endif()

include(GNUInstallDirs)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Static CRT to match static Qt build (Windows only)
if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    # Read sources as UTF-8 and emit UTF-8 (VIV-124).  The tree is UTF-8
    # without a BOM, and without this MSVC reads narrow literals in whatever
    # the build machine's ANSI codepage happens to be and re-encodes them into
    # it -- so every em dash in a log message, and the separators in the
    # monitor panel, compiled to something that depended on who built it.
    add_compile_options(/utf-8)
endif()

# Global output directories
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

# Options
option(VIVORA_BUILD_TESTS "Build tests" ON)
# The servers and the cross-platform test suite depend on nothing but
# vivora_common, so they can be built without Qt, ffmpeg or PipeWire present.
# CI leans on this: the fast gate needs one apt package instead of a Qt build.
option(VIVORA_BUILD_APP   "Build the Qt GUI/CLI application" ON)
# Opt-in crash reporting (VIV-155): sentry-native with the in-process breakpad
# backend, fetched at configure time (see third_party/CMakeLists.txt).  Off
# builds compile the same app with every crash hook a no-op.
option(VIVORA_CRASH_REPORTING "Build opt-in crash reporting (sentry-native)" ON)
# Where crash reports go by default.  Empty means the build ships with no
# endpoint: nothing can be sent until a policy file or VIVORA_CRASH_DSN names
# one.  A Sentry DSN is a public routing key, not a secret.
set(VIVORA_CRASH_DSN "" CACHE STRING "Default crash-report endpoint (Sentry DSN)")

# Platform detection
if(WIN32)
    add_compile_definitions(VIVORA_WINDOWS)
elseif(VIVORA_ANDROID)
    add_compile_definitions(VIVORA_ANDROID)
elseif(UNIX AND NOT APPLE)
    add_compile_definitions(VIVORA_LINUX)
elseif(VIVORA_IOS)
    add_compile_definitions(VIVORA_IOS)
elseif(APPLE)
    add_compile_definitions(VIVORA_MACOS)
endif()

# iOS builds the viewer app and nothing else: no Qt GUI, no servers, and
# the tests are run on the desktop platforms.
if(VIVORA_IOS OR VIVORA_ANDROID)
    set(VIVORA_BUILD_APP OFF CACHE BOOL "" FORCE)
    set(VIVORA_BUILD_TESTS OFF CACHE BOOL "" FORCE)
endif()

# App version string exposed to C++ (e.g. the update check, VIV-69).
add_compile_definitions(VIVORA_VERSION="${PROJECT_VERSION}")

# Packaging scripts read this instead of re-deriving the version themselves,
# so CMake stays the single source of truth for what an artefact is called.
configure_file(${CMAKE_SOURCE_DIR}/packaging/artefact.env.in
               ${CMAKE_BINARY_DIR}/artefact.env @ONLY)

# Third-party dependencies (audio: libopus + speex resampler)
add_subdirectory(third_party)

# Common library
add_subdirectory(src/common)

# Main application (single binary: host + client)
if(VIVORA_BUILD_APP)
    add_subdirectory(src/app)
endif()

# Standalone rendezvous + relay servers (no Qt, no media — just signalling).
if(NOT VIVORA_IOS AND NOT VIVORA_ANDROID)
    add_subdirectory(src/relay)
endif()

# The iOS and Android apps are separate, proprietary products and live in
# their own repository.  They build against this tree by pointing
# VIVORA_MOBILE_APP_DIR at their CMake directory, which is then added here so
# it sees the same options and definitions as the rest of the core.  Without
# it a mobile configure builds the shared libraries only.
set(VIVORA_MOBILE_APP_DIR "" CACHE PATH "CMake directory of a phone app built on this core")
if((VIVORA_IOS OR VIVORA_ANDROID) AND VIVORA_MOBILE_APP_DIR)
    add_subdirectory(${VIVORA_MOBILE_APP_DIR} mobile_app)
endif()

# Legacy targets (kept for test compilation that references sources directly)
# add_subdirectory(src/host)   # sources used directly by src/app and tests
# add_subdirectory(src/client) # sources used directly by src/app and tests

if(VIVORA_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
