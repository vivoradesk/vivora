// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace vivora::protocol {

// Input event types
enum class InputEventType : uint8_t {
    MouseMove         = 0x01,
    MouseButton       = 0x02,
    MouseScroll       = 0x03,
    KeyDown           = 0x04,
    KeyUp             = 0x05,
    MouseMoveRelative = 0x06,
    Text              = 0x07,   // VIV-161: characters, not keys
    State             = 0x08,   // VIV-97: what the viewer is holding down
};

enum class MouseButton : uint8_t {
    Left   = 0x01,
    Right  = 0x02,
    Middle = 0x03,
    X1     = 0x04,
    X2     = 0x05,
};

// Wire format for input events:
//
// MouseMove:         type(1) | x_norm(4 float) | y_norm(4 float)        = 9 bytes
//                    x_norm, y_norm: 0.0..1.0 relative to host screen
//
// MouseMoveRelative: type(1) | dx(4 int32 LE) | dy(4 int32 LE)          = 9 bytes
//                    raw pixel deltas, used when host cursor is hidden
//
// MouseButton: type(1) | button(1) | pressed(1)                         = 3 bytes
//
// MouseScroll: type(1) | dx(2 int16) | dy(2 int16)                      = 5 bytes
//              dy > 0 = scroll up, dy < 0 = scroll down
//
// KeyDown/Up:  type(1) | scan_code(2 uint16) | vk_code(2 uint16)        = 5 bytes
//
// State:       type(1) | buttons(1) | count(1) | count x key_id(2 LE)
//              Every key and mouse button the viewer holds right now (VIV-97).
//              Input is fire-and-forget UDP, so a lost key-up or button-up
//              used to leave Ctrl or the left button held on the host for
//              good.  The viewer repeats this while anything is held and a
//              few times after everything is released; the host releases
//              whatever it injected that is no longer listed.  It never
//              presses anything, so a stale State can only release.
//              buttons: bit (MouseButton - 1).  key_id: see input_key_id().
// Text:        type(1) | len(2 uint16 LE) | UTF-8 bytes (len <= MAX_TEXT)
//              [ | lang_len(1) | lang ASCII (lang_len <= MAX_TEXT_LANG) ]
//              Characters from an IME or a phone's on-screen keyboard (VIV-161).
//              The host types them as characters, whatever its keyboard layout,
//              where a KeyDown would mean "this physical key" and come out as
//              whatever that key produces on the host's layout.  Only sent to
//              hosts that advertise HOST_FEATURE_TEXT_INPUT; an older host's
//              deserialize() rejects the unknown type and drops it.
//              The optional trailer is the language of the keyboard that
//              typed it, a BCP 47 tag such as "ru-RU" (VIV-202).  A host
//              that must pick a keyboard layout to type with (Linux) uses it
//              where the characters alone can't tell: "привет" fits a
//              Russian and a Ukrainian layout alike.  Hosts that predate it
//              read len and ignore what follows.

// Bits of the host-features byte that follows the codec byte in HELLO_ACK.
constexpr uint8_t HOST_FEATURE_TEXT_INPUT = 0x01;
// The host honours HELLO_FLAG_SMALL_PACKETS (VIV-118).  Without it a viewer
// that sees no video has no reason to ask again with small packets.
constexpr uint8_t HOST_FEATURE_SMALL_PACKETS = 0x02;

struct InputEvent {
    InputEventType type;

    // MouseMove
    float x_norm = 0.0f;  // 0.0 .. 1.0
    float y_norm = 0.0f;

    // MouseMoveRelative
    int32_t dx = 0;
    int32_t dy = 0;

    // MouseButton
    MouseButton button = MouseButton::Left;
    bool pressed = false;

    // MouseScroll
    int16_t scroll_dx = 0;
    int16_t scroll_dy = 0;

    // State (VIV-97)
    static constexpr size_t MAX_HELD_KEYS = 32;
    uint8_t buttons_held = 0;
    std::vector<uint16_t> keys_held;

    // Key
    uint16_t scan_code = 0;
    uint16_t vk_code = 0;

    // Text (UTF-8).  Longer text goes as several events, split on character
    // boundaries (split_text below), so one fits a datagram comfortably.
    static constexpr size_t MAX_TEXT = 512;
    std::string text;
    // The typing keyboard's language, BCP 47 ("ru-RU", "uk", "en-US"); may
    // be empty.  Letters, digits, '-' and '_' only; anything else is dropped.
    static constexpr size_t MAX_TEXT_LANG = 35;
    std::string text_lang;

    static bool valid_text_lang(const std::string& s) {
        if (s.empty() || s.size() > MAX_TEXT_LANG) return false;
        for (char c : s) {
            const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                         || (c >= '0' && c <= '9') || c == '-' || c == '_';
            if (!ok) return false;
        }
        return true;
    }

    // Serialize to bytes (compact wire format)
    std::vector<uint8_t> serialize() const {
        std::vector<uint8_t> buf;
        buf.push_back(static_cast<uint8_t>(type));

        switch (type) {
        case InputEventType::MouseMove:
            buf.resize(1 + 8);
            std::memcpy(buf.data() + 1, &x_norm, 4);
            std::memcpy(buf.data() + 5, &y_norm, 4);
            break;
        case InputEventType::MouseMoveRelative:
            buf.resize(1 + 8);
            std::memcpy(buf.data() + 1, &dx, 4);
            std::memcpy(buf.data() + 5, &dy, 4);
            break;
        case InputEventType::MouseButton:
            buf.push_back(static_cast<uint8_t>(button));
            buf.push_back(pressed ? 1 : 0);
            break;
        case InputEventType::MouseScroll:
            buf.resize(1 + 4);
            buf[1] = static_cast<uint8_t>(scroll_dx & 0xFF);
            buf[2] = static_cast<uint8_t>((scroll_dx >> 8) & 0xFF);
            buf[3] = static_cast<uint8_t>(scroll_dy & 0xFF);
            buf[4] = static_cast<uint8_t>((scroll_dy >> 8) & 0xFF);
            break;
        case InputEventType::State: {
            const size_t n = keys_held.size() < MAX_HELD_KEYS ? keys_held.size() : MAX_HELD_KEYS;
            buf.push_back(buttons_held);
            buf.push_back(static_cast<uint8_t>(n));
            for (size_t i = 0; i < n; ++i) {
                buf.push_back(static_cast<uint8_t>(keys_held[i] & 0xFF));
                buf.push_back(static_cast<uint8_t>((keys_held[i] >> 8) & 0xFF));
            }
            break;
        }
        case InputEventType::KeyDown:
        case InputEventType::KeyUp:
            buf.resize(1 + 4);
            buf[1] = static_cast<uint8_t>(scan_code & 0xFF);
            buf[2] = static_cast<uint8_t>((scan_code >> 8) & 0xFF);
            buf[3] = static_cast<uint8_t>(vk_code & 0xFF);
            buf[4] = static_cast<uint8_t>((vk_code >> 8) & 0xFF);
            break;
        case InputEventType::Text: {
            const size_t n = text.size() < MAX_TEXT ? text.size() : MAX_TEXT;
            buf.resize(1 + 2 + n);
            buf[1] = static_cast<uint8_t>(n & 0xFF);
            buf[2] = static_cast<uint8_t>((n >> 8) & 0xFF);
            std::memcpy(buf.data() + 3, text.data(), n);
            if (valid_text_lang(text_lang)) {
                buf.push_back(static_cast<uint8_t>(text_lang.size()));
                buf.insert(buf.end(), text_lang.begin(), text_lang.end());
            }
            break;
        }
        }
        return buf;
    }

    // Deserialize from bytes. Returns false if invalid.
    static bool deserialize(const uint8_t* data, size_t len, InputEvent& out) {
        if (len < 1) return false;
        out.type = static_cast<InputEventType>(data[0]);

        switch (out.type) {
        case InputEventType::MouseMove:
            if (len < 9) return false;
            std::memcpy(&out.x_norm, data + 1, 4);
            std::memcpy(&out.y_norm, data + 5, 4);
            return true;
        case InputEventType::MouseMoveRelative:
            if (len < 9) return false;
            std::memcpy(&out.dx, data + 1, 4);
            std::memcpy(&out.dy, data + 5, 4);
            return true;
        case InputEventType::MouseButton:
            if (len < 3) return false;
            out.button = static_cast<MouseButton>(data[1]);
            out.pressed = data[2] != 0;
            return true;
        case InputEventType::MouseScroll:
            if (len < 5) return false;
            out.scroll_dx = static_cast<int16_t>(data[1] | (data[2] << 8));
            out.scroll_dy = static_cast<int16_t>(data[3] | (data[4] << 8));
            return true;
        case InputEventType::State: {
            if (len < 3) return false;
            const size_t n = data[2];
            if (n > MAX_HELD_KEYS || len < 3 + 2 * n) return false;
            out.buttons_held = data[1];
            out.keys_held.clear();
            for (size_t i = 0; i < n; ++i)
                out.keys_held.push_back(static_cast<uint16_t>(data[3 + 2 * i] | (data[4 + 2 * i] << 8)));
            return true;
        }
        case InputEventType::KeyDown:
        case InputEventType::KeyUp:
            if (len < 5) return false;
            out.scan_code = static_cast<uint16_t>(data[1] | (data[2] << 8));
            out.vk_code = static_cast<uint16_t>(data[3] | (data[4] << 8));
            return true;
        case InputEventType::Text: {
            if (len < 3) return false;
            const size_t n = static_cast<size_t>(data[1] | (data[2] << 8));
            if (n == 0 || n > MAX_TEXT || len < 3 + n) return false;
            out.text.assign(reinterpret_cast<const char*>(data + 3), n);
            out.text_lang.clear();
            // The language trailer is a hint: a bad one is ignored, never a
            // reason to drop the text.
            if (len > 3 + n) {
                const size_t ln = data[3 + n];
                if (len >= 3 + n + 1 + ln) {
                    std::string lang(reinterpret_cast<const char*>(data + 4 + n), ln);
                    if (valid_text_lang(lang)) out.text_lang = std::move(lang);
                }
            }
            return true;
        }
        }
        return false;
    }
};

// One number per physical key for State (VIV-97): the scancode when there is
// one, else the virtual-key code with the top bit set (peers that send only
// a vk).  Both ends compute it from the same KeyDown/KeyUp fields.
inline uint16_t input_key_id(const InputEvent& ev) {
    return ev.scan_code ? ev.scan_code : static_cast<uint16_t>(0x8000u | (ev.vk_code & 0x7FFFu));
}

inline uint8_t mouse_button_bit(MouseButton b) {
    const int i = static_cast<int>(b) - 1;
    return (i >= 0 && i < 8) ? static_cast<uint8_t>(1u << i) : 0;
}

// Split UTF-8 text into pieces of at most `max_bytes`, never inside a
// multi-byte character (VIV-161).
inline std::vector<std::string> split_text(const std::string& utf8,
                                           size_t max_bytes = InputEvent::MAX_TEXT) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < utf8.size()) {
        size_t end = i + max_bytes < utf8.size() ? i + max_bytes : utf8.size();
        // Back off continuation bytes (10xxxxxx) so the cut lands on a lead byte.
        while (end < utf8.size() && end > i
               && (static_cast<unsigned char>(utf8[end]) & 0xC0) == 0x80)
            --end;
        if (end == i) end = i + 1;   // malformed run; never loop forever
        out.push_back(utf8.substr(i, end - i));
        i = end;
    }
    return out;
}

} // namespace vivora::protocol
