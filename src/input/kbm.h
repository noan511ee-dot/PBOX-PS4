// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RafaelNGP
// USB keyboards and mice on the PS5, for the games that take native mouse
// and keyboard in the cloud (Fortnite and others). The console's keyboard
// library (libSceKeyboard) and mouse library (libSceMouse, loaded at run
// time) are read each frame; keys come out as Windows virtual-key codes,
// which is what the xbox.com client sends.
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace xc::input {

// A key that went down or up since the last poll.
struct KeyEvent {
    uint8_t vk = 0;  // Windows virtual-key code
    bool pressed = false;
};

struct KbmInput {
    bool keyboard = false, mouse = false;  // connected
    std::vector<KeyEvent> keys;  // went down / up since the last poll
    std::vector<uint8_t> held;   // held now, sorted
    int32_t dx = 0, dy = 0, wheel = 0;  // mouse movement and wheel steps since the last poll
    uint8_t buttons = 0;                // 1 left, 2 right, 4 middle, 8 back, 16 forward
    bool moved = false;                 // anything to send for the mouse (movement, wheel or buttons changed)
};

// Turn printable ASCII from the PS4 OSK into ordinary Windows virtual-key
// taps. One stroke per character lets the caller pace reports and preserves
// modifier ordering (e.g. Shift+2 for @) on the cloud keyboard channel.
// Non-ASCII text is rejected as a whole; it must use the title's text request.
inline bool asciiTextToKeyStrokes(const std::string& text, std::vector<std::vector<KeyEvent>>& out) {
    std::vector<std::vector<KeyEvent>> strokes;
    strokes.reserve(text.size());
    for (unsigned char ch : text) {
        uint8_t vk = 0;
        bool shift = false;
        if (ch >= 'a' && ch <= 'z') vk = static_cast<uint8_t>(ch - 'a' + 'A');
        else if (ch >= 'A' && ch <= 'Z') vk = ch, shift = true;
        else if (ch >= '0' && ch <= '9') vk = ch;
        else switch (ch) {
        case ' ': vk = 0x20; break;
        case '\t': vk = 0x09; break;
        case '\r':
        case '\n': vk = 0x0D; break;
        case '!': vk = '1'; shift = true; break;
        case '@': vk = '2'; shift = true; break;
        case '#': vk = '3'; shift = true; break;
        case '$': vk = '4'; shift = true; break;
        case '%': vk = '5'; shift = true; break;
        case '^': vk = '6'; shift = true; break;
        case '&': vk = '7'; shift = true; break;
        case '*': vk = '8'; shift = true; break;
        case '(': vk = '9'; shift = true; break;
        case ')': vk = '0'; shift = true; break;
        case '_': vk = 0xBD; shift = true; break;
        case '-': vk = 0xBD; break;
        case '+': vk = 0xBB; shift = true; break;
        case '=': vk = 0xBB; break;
        case '{': vk = 0xDB; shift = true; break;
        case '[': vk = 0xDB; break;
        case '}': vk = 0xDD; shift = true; break;
        case ']': vk = 0xDD; break;
        case '|': vk = 0xDC; shift = true; break;
        case '\\': vk = 0xDC; break;
        case ':': vk = 0xBA; shift = true; break;
        case ';': vk = 0xBA; break;
        case '"': vk = 0xDE; shift = true; break;
        case '\'': vk = 0xDE; break;
        case '~': vk = 0xC0; shift = true; break;
        case '`': vk = 0xC0; break;
        case '<': vk = 0xBC; shift = true; break;
        case ',': vk = 0xBC; break;
        case '>': vk = 0xBE; shift = true; break;
        case '.': vk = 0xBE; break;
        case '?': vk = 0xBF; shift = true; break;
        case '/': vk = 0xBF; break;
        default: out.clear(); return false;
        }
        std::vector<KeyEvent> stroke;
        if (shift) stroke.push_back({0x10, true});  // VK_SHIFT
        stroke.push_back({vk, true});
        stroke.push_back({vk, false});
        if (shift) stroke.push_back({0x10, false});
        strokes.push_back(std::move(stroke));
    }
    out = std::move(strokes);
    return true;
}

// USB HID usage (keyboard page) -> Windows virtual-key code; 0 for none.
uint8_t hidToVk(uint16_t usage);
// The HID modifier bits (left ctrl 0x01 ... right GUI 0x80) -> virtual keys:
// the eight modifier keys as the web client reports them (shift 0x10,
// ctrl 0x11, alt 0x12 for both sides; the Windows keys 0x5B / 0x5C).
uint8_t modifierVk(int bit);

// Loads the libraries; false when neither can be used (it isn't fatal).
bool kbmInit(int32_t userId);
// What happened since the last call. Rescans for devices every few seconds.
KbmInput kbmPoll();

}  // namespace xc::input
