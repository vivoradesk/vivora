# SPDX-FileCopyrightText: 2026 Andrii Myronov
# SPDX-License-Identifier: AGPL-3.0-or-later

# Tests are split into two groups:
#   1. Cross-platform unit tests — exercise only `vivora_common` (protocol,
#      codec, FEC, crypto, jitter, STUN client).  Build and run on every
#      target.
#   2. Windows-only integration tests — pull in DXGI capture, AMF encoder,
#      Media Foundation decoder, etc.  Gated on WIN32 until equivalent
#      Linux/macOS backends ship.

# --- Cross-platform unit tests -----------------------------------------------

add_executable(scancode_test scancode_test.cpp)
target_link_libraries(scancode_test PRIVATE vivora_common)
target_include_directories(scancode_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME scancode_test COMMAND scancode_test)

# Input State report (VIV-97), header-only protocol.
add_executable(input_state_test input_state_test.cpp)
target_include_directories(input_state_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME input_state_test COMMAND input_state_test)

# LAN candidate ranking (VIV-102), header-only.
add_executable(lan_rank_test lan_rank_test.cpp)
target_include_directories(lan_rank_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME lan_rank_test COMMAND lan_rank_test)
# Touch viewer input (VIV-37/38): pure C++, runs on every desktop platform.
add_executable(touch_input_test touch_input_test.cpp
    ${CMAKE_SOURCE_DIR}/src/client/input/touch_input.cpp)
target_link_libraries(touch_input_test PRIVATE vivora_common)
target_include_directories(touch_input_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME touch_input_test COMMAND touch_input_test)

# The phone viewers' special-keys bar (VIV-168).
# Layout settings, indicator labels and UTF-8 behind the Linux host's text
# typing (VIV-202).  Plain parsing, so it runs everywhere.
add_executable(text_layouts_test text_layouts_test.cpp
    ${CMAKE_SOURCE_DIR}/src/host/input/text_layouts.cpp
)
target_include_directories(text_layouts_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME text_layouts_test COMMAND text_layouts_test)

# Character -> key on real layouts, through libxkbcommon (VIV-202).
if(UNIX AND NOT APPLE)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(XKBCOMMON_TEST REQUIRED IMPORTED_TARGET xkbcommon)
    add_executable(xkb_text_map_test xkb_text_map_test.cpp
        ${CMAKE_SOURCE_DIR}/src/host/input/xkb_text_map.cpp
    )
    target_include_directories(xkb_text_map_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(xkb_text_map_test PRIVATE PkgConfig::XKBCOMMON_TEST)
    add_test(NAME xkb_text_map_test COMMAND xkb_text_map_test)
    set_tests_properties(xkb_text_map_test PROPERTIES SKIP_RETURN_CODE 77)
endif()

add_executable(modifier_keys_test modifier_keys_test.cpp
    ${CMAKE_SOURCE_DIR}/src/client/input/modifier_keys.cpp
    ${CMAKE_SOURCE_DIR}/src/client/input/touch_input.cpp)
target_link_libraries(modifier_keys_test PRIVATE vivora_common)
target_include_directories(modifier_keys_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME modifier_keys_test COMMAND modifier_keys_test)

# The QR / deep link a host shows to phones (VIV-169).
add_executable(connect_link_test connect_link_test.cpp)
target_link_libraries(connect_link_test PRIVATE vivora_common)
target_include_directories(connect_link_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME connect_link_test COMMAND connect_link_test)

add_executable(log_test log_test.cpp)
target_link_libraries(log_test PRIVATE vivora_common)
target_include_directories(log_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME log_test COMMAND log_test)

add_executable(fragment_test fragment_test.cpp)
target_link_libraries(fragment_test PRIVATE vivora_common)
target_include_directories(fragment_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME fragment_test COMMAND fragment_test)

add_executable(fec_test fec_test.cpp)
target_link_libraries(fec_test PRIVATE vivora_common)
target_include_directories(fec_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME fec_test COMMAND fec_test)

# H.264 SPS no-reorder rewrite (VIV-190).
add_executable(h264_sps_test h264_sps_test.cpp)
target_link_libraries(h264_sps_test PRIVATE vivora_common)
target_include_directories(h264_sps_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME h264_sps_test COMMAND h264_sps_test)

# Disconnect control packet + reason enum (VIV-52).
add_executable(disconnect_test disconnect_test.cpp)
target_link_libraries(disconnect_test PRIVATE vivora_common)
target_include_directories(disconnect_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME disconnect_test COMMAND disconnect_test)

# Wake-on-LAN magic packet + MAC parsing (VIV-153).
add_executable(wake_on_lan_test wake_on_lan_test.cpp)
target_link_libraries(wake_on_lan_test PRIVATE vivora_common)
target_include_directories(wake_on_lan_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME wake_on_lan_test COMMAND wake_on_lan_test)

# Text chat channel: ack, resend, dedup (VIV-153).
add_executable(chat_channel_test chat_channel_test.cpp)
target_link_libraries(chat_channel_test PRIVATE vivora_common)
target_include_directories(chat_channel_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME chat_channel_test COMMAND chat_channel_test)
# File transfer engine over a simulated lossy link (VIV-39).
add_executable(file_transfer_test file_transfer_test.cpp)
target_link_libraries(file_transfer_test PRIVATE vivora_common)
target_include_directories(file_transfer_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME file_transfer_test COMMAND file_transfer_test)

# Service <-> window pipe protocol (VIV-195), header-only.
add_executable(service_link_protocol_test service_link_protocol_test.cpp)
target_include_directories(service_link_protocol_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME service_link_protocol_test COMMAND service_link_protocol_test)

# Service agent's clipboard rules (VIV-201): refusal, newlines, echo guard.
add_executable(service_clipboard_rules_test service_clipboard_rules_test.cpp)
target_include_directories(service_clipboard_rules_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME service_clipboard_rules_test COMMAND service_clipboard_rules_test)

# Monitor-selection wire messages (VIV-50) — header-only protocol structs.
add_executable(monitor_info_test monitor_info_test.cpp)
target_link_libraries(monitor_info_test PRIVATE vivora_common)
target_include_directories(monitor_info_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME monitor_info_test COMMAND monitor_info_test)

# Codec negotiation (VIV-112) — capability bitmask + choose_codec, header-only.
add_executable(codec_negotiation_test codec_negotiation_test.cpp)
target_link_libraries(codec_negotiation_test PRIVATE vivora_common)
target_include_directories(codec_negotiation_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME codec_negotiation_test COMMAND codec_negotiation_test)

# Clipboard wire message + fragmentation/reassembly (VIV-22).
add_executable(clipboard_test clipboard_test.cpp)
target_link_libraries(clipboard_test PRIVATE vivora_common)
target_include_directories(clipboard_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME clipboard_test COMMAND clipboard_test)

add_executable(audio_test audio_test.cpp)
target_link_libraries(audio_test PRIVATE vivora_common)
target_include_directories(audio_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME audio_test COMMAND audio_test)

add_executable(stun_test stun_test.cpp)
target_link_libraries(stun_test PRIVATE vivora_common)
target_include_directories(stun_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME stun_test COMMAND stun_test)

# Rendezvous wire protocol + VIV-92 anti-spoofing nonce round-trip.
add_executable(rendezvous_test rendezvous_test.cpp)
target_link_libraries(rendezvous_test PRIVATE vivora_common)
target_include_directories(rendezvous_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME rendezvous_test COMMAND rendezvous_test)

# TOFU peer pinning + trust UX helpers (VIV-23).
add_executable(peer_pin_test peer_pin_test.cpp)
target_link_libraries(peer_pin_test PRIVATE vivora_common)
target_include_directories(peer_pin_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME peer_pin_test COMMAND peer_pin_test)

add_executable(noise_test noise_test.cpp)
target_link_libraries(noise_test PRIVATE vivora_common)
target_include_directories(noise_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME noise_test COMMAND noise_test)

add_executable(access_password_test access_password_test.cpp)
target_link_libraries(access_password_test PRIVATE vivora_common)
target_include_directories(access_password_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME access_password_test COMMAND access_password_test)

add_executable(policy_test policy_test.cpp)
target_link_libraries(policy_test PRIVATE vivora_common)
target_include_directories(policy_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME policy_test COMMAND policy_test)

# Lock-free pipeline primitives (VIV-81): header-only, so the test only needs
# a threading library.  Threads::Threads keeps it correct on Linux/macOS too.
find_package(Threads REQUIRED)
add_executable(lockfree_test lockfree_test.cpp)
target_link_libraries(lockfree_test PRIVATE Threads::Threads)
target_include_directories(lockfree_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME lockfree_test COMMAND lockfree_test)

# Smoke test for vivora-relay — must be run manually with the relay
# server running on localhost:7100.  Not registered with ctest because the
# server isn't auto-started here; the test fails fast on missing server.
add_executable(relay_test relay_test.cpp)
target_link_libraries(relay_test PRIVATE vivora_common)
target_include_directories(relay_test PRIVATE ${CMAKE_SOURCE_DIR}/src)

# --- Windows-only integration tests ------------------------------------------

if(WIN32)
    add_executable(capture_test
        capture_test.cpp
        ${CMAKE_SOURCE_DIR}/src/host/capture/dxgi_capture.cpp
    )
    target_link_libraries(capture_test PRIVATE vivora_common d3d11 dxgi)
    target_include_directories(capture_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
    add_test(NAME capture_test COMMAND capture_test)

    # The encoder factory pulls in every Windows backend (AMF/NVENC/QSV +
    # the fallback wrapper), so tests using IVideoEncoder::create need all of
    # them — the source list rotted when the factory grew (VIV-84 drive-by).
    set(WIN_ENCODER_SOURCES
        ${CMAKE_SOURCE_DIR}/src/host/encode/amf_encoder.cpp
        ${CMAKE_SOURCE_DIR}/src/host/encode/nvenc_encoder.cpp
        ${CMAKE_SOURCE_DIR}/src/host/encode/qsv_encoder.cpp
        ${CMAKE_SOURCE_DIR}/src/host/encode/encoder_factory.cpp
        ${CMAKE_SOURCE_DIR}/src/host/encode/fallback_encoder.cpp
    )
    set(WIN_ENCODER_INCLUDES
        ${CMAKE_SOURCE_DIR}/third_party/amf
        ${CMAKE_SOURCE_DIR}/third_party/nvenc
        ${CMAKE_SOURCE_DIR}/third_party/onevpl/api
    )

    add_executable(encode_test
        encode_test.cpp
        ${CMAKE_SOURCE_DIR}/src/host/capture/dxgi_capture.cpp
        ${WIN_ENCODER_SOURCES}
    )
    target_link_libraries(encode_test PRIVATE vivora_common d3d11 dxgi)
    target_include_directories(encode_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${WIN_ENCODER_INCLUDES}
    )
    add_test(NAME encode_test COMMAND encode_test)

    add_executable(sdr_white_test sdr_white_test.cpp)
    target_include_directories(sdr_white_test PRIVATE ${CMAKE_SOURCE_DIR}/src)

    add_executable(capture_diag
        capture_diag.cpp
        ${CMAKE_SOURCE_DIR}/src/host/capture/dxgi_capture.cpp
    )
    target_link_libraries(capture_diag PRIVATE vivora_common d3d11 dxgi)
    target_include_directories(capture_diag PRIVATE ${CMAKE_SOURCE_DIR}/src)

    add_executable(transport_test
        transport_test.cpp
        ${CMAKE_SOURCE_DIR}/src/host/capture/dxgi_capture.cpp
        ${CMAKE_SOURCE_DIR}/src/host/session/video_sender.cpp
        ${CMAKE_SOURCE_DIR}/src/host/session/paced_sender.cpp
        ${CMAKE_SOURCE_DIR}/src/client/net/video_receiver.cpp
        ${WIN_ENCODER_SOURCES}
    )
    target_link_libraries(transport_test PRIVATE vivora_common d3d11 dxgi)
    target_include_directories(transport_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${WIN_ENCODER_INCLUDES}
    )
    add_test(NAME transport_test COMMAND transport_test)
    # 77 = the desktop gave no frames (locked/RDP session): skipped, not failed (VIV-105).
    set_tests_properties(transport_test PROPERTIES SKIP_RETURN_CODE 77)

    add_executable(decode_test
        decode_test.cpp
        ${CMAKE_SOURCE_DIR}/src/client/decode/mf_decoder.cpp
    )
    target_link_libraries(decode_test PRIVATE vivora_common d3d11)
    target_include_directories(decode_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
    add_test(NAME decode_test COMMAND decode_test)
endif()

# Long-term-reference loss recovery bookkeeping, host and viewer (VIV-119).
add_executable(ltr_test ltr_test.cpp
    ${CMAKE_SOURCE_DIR}/src/host/session/ltr_scheduler.cpp
    ${CMAKE_SOURCE_DIR}/src/client/net/ltr_receiver.cpp)
target_link_libraries(ltr_test PRIVATE vivora_common)
target_include_directories(ltr_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME ltr_test COMMAND ltr_test)
