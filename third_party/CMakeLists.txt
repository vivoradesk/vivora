# Third-party audio dependencies: libopus + speexdsp resampler.

# --- libopus ------------------------------------------------------------------
set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_TESTING        OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_PROGRAMS       OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_PKG_CONFIG_MODULE   OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
if(MSVC)
    # Match our /MT static CRT.
    set(OPUS_STATIC_RUNTIME ON CACHE BOOL "" FORCE)
endif()
add_subdirectory(opus EXCLUDE_FROM_ALL)

# --- speexdsp resampler (vendored minimal build) ------------------------------
# Upstream speexdsp uses autotools; we only need the resampler.
set(SPEEXDSP_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/speexdsp_src)

# Generate speexdsp_config_types.h from template.
set(INCLUDE_STDINT "#include <stdint.h>")
set(SIZE16  "int16_t")
set(USIZE16 "uint16_t")
set(SIZE32  "int32_t")
set(USIZE32 "uint32_t")
configure_file(
    ${SPEEXDSP_SRC_DIR}/include/speex/speexdsp_config_types.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/speex_generated/speex/speexdsp_config_types.h
    @ONLY
)

add_library(speex_resampler STATIC
    ${SPEEXDSP_SRC_DIR}/libspeexdsp/resample.c
)
target_include_directories(speex_resampler PUBLIC
    ${SPEEXDSP_SRC_DIR}/include
    ${CMAKE_CURRENT_BINARY_DIR}/speex_generated
    # Inner path so `#include "speexdsp_config_types.h"` (no prefix) from
    # speexdsp_types.h resolves on GCC.  MSVC happens to find it via the
    # outer path due to its `"foo.h"` search heuristics, but GCC needs it
    # explicitly listed.
    ${CMAKE_CURRENT_BINARY_DIR}/speex_generated/speex
)
target_include_directories(speex_resampler PRIVATE
    ${SPEEXDSP_SRC_DIR}/libspeexdsp
)
target_compile_definitions(speex_resampler PRIVATE
    FLOATING_POINT
    EXPORT=
)
if(MSVC)
    target_compile_options(speex_resampler PRIVATE /wd4244 /wd4267 /wd4305)
endif()

# --- Monocypher (crypto primitives for Noise_NK) ------------------------------
# Single-file public-domain implementation of Curve25519, ChaCha20-Poly1305
# (IETF 12-byte nonce variant via crypto_aead_lock), and BLAKE2b.  We pick
# Monocypher over libsodium for build economy — two source files vs ~500,
# no autoconf / feature-detection, same cryptographic properties.
add_library(monocypher STATIC
    monocypher/monocypher.c
)
target_include_directories(monocypher PUBLIC monocypher)

# --- QR Code generator (Project Nayuki, MIT) ----------------------------------
# Draws the vivora://connect QR a phone scans to add this computer (VIV-169).
# One source file; only the GUI links it.
add_library(qrcodegen STATIC EXCLUDE_FROM_ALL
    qrcodegen/qrcodegen.cpp
)
target_include_directories(qrcodegen PUBLIC qrcodegen)

# --- sentry-native (opt-in crash reporting, VIV-155) --------------------------
# MIT; its breakpad backend is BSD 3-Clause.  Fetched rather than vendored: the
# release archive is ~3,400 files, and pinning it by SHA-256 gives the same
# reproducibility.  Offline builds point FETCHCONTENT_SOURCE_DIR_SENTRY at an
# unpacked copy of the same archive, or turn VIVORA_CRASH_REPORTING off.
#
# breakpad, not crashpad: breakpad writes the minidump from inside the crashing
# process, so Vivora stays one self-contained executable.  crashpad would add a
# crashpad_handler binary that has to ship, be signed and be notarised beside
# it, and run as a second process for every user.  The report is uploaded on
# the next launch instead of straight away, which is fine for this purpose.
#
# No HTTP transport is built in (SENTRY_TRANSPORT none).  Uploads go through Qt
# Network (src/app/gui/crash_uploader.cpp), so Linux needs no libcurl and every
# platform shares one TLS stack, one proxy setting and one code path.
if(VIVORA_BUILD_APP AND VIVORA_CRASH_REPORTING)
    include(FetchContent)
    set(SENTRY_BACKEND           breakpad CACHE STRING "" FORCE)
    set(SENTRY_TRANSPORT         none     CACHE STRING "" FORCE)
    set(SENTRY_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(SENTRY_BUILD_TESTS       OFF CACHE BOOL "" FORCE)
    set(SENTRY_BUILD_EXAMPLES    OFF CACHE BOOL "" FORCE)
    set(SENTRY_ENABLE_INSTALL    OFF CACHE BOOL "" FORCE)
    # The Qt integration would turn qWarning() output into breadcrumbs, and our
    # log lines carry peer codes and addresses.  Keep it off.
    set(SENTRY_INTEGRATION_QT    OFF CACHE BOOL "" FORCE)
    if(MSVC)
        set(SENTRY_BUILD_RUNTIMESTATIC ON CACHE BOOL "" FORCE)   # our /MT CRT
    endif()
    # DOWNLOAD_EXTRACT_TIMESTAMP only exists from CMake 3.24; older CMake (3.22
    # on Ubuntu 22.04) reads it as part of URL_HASH and fails to configure.
    # The policy gives the same behaviour where it exists.
    if(POLICY CMP0135)
        cmake_policy(SET CMP0135 NEW)
    endif()
    FetchContent_Declare(sentry
        URL      https://github.com/getsentry/sentry-native/releases/download/0.17.6/sentry-native.zip
        URL_HASH SHA256=40B4B70CBADA5BFAE5B73F8267831DD023EC676D9676FB0D890878F31D2B5055
    )
    FetchContent_MakeAvailable(sentry)
endif()
