#include "platform/wayland/wl_input.hpp"

#include <linux/input-event-codes.h>

namespace emboss {
namespace wayland {
namespace {

int map_hid_usage(uint32_t hid) {
    // Letters a..z: HID 0x04..0x1D, in alphabetical order. evdev orders them on a QWERTY row.
    if (hid >= 0x04 && hid <= 0x1D) {
        static constexpr int kLetters[26] = {
            KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I, KEY_J, KEY_K, KEY_L,
            KEY_M, KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X,
            KEY_Y, KEY_Z,
        };
        return kLetters[hid - 0x04];
    }
    // Digits 1..9, 0: HID 0x1E..0x27.
    if (hid >= 0x1E && hid <= 0x27) {
        static constexpr int kDigits[10] = {
            KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9, KEY_0,
        };
        return kDigits[hid - 0x1E];
    }
    // F1..F12: HID 0x3A..0x45.
    if (hid >= 0x3A && hid <= 0x45) {
        static constexpr int kFunctionKeys[12] = {
            KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6,
            KEY_F7, KEY_F8, KEY_F9, KEY_F10, KEY_F11, KEY_F12,
        };
        return kFunctionKeys[hid - 0x3A];
    }
    // F13..F24: HID 0x68..0x73.
    if (hid >= 0x68 && hid <= 0x73) {
        static constexpr int kFunctionKeysHigh[12] = {
            KEY_F13, KEY_F14, KEY_F15, KEY_F16, KEY_F17, KEY_F18,
            KEY_F19, KEY_F20, KEY_F21, KEY_F22, KEY_F23, KEY_F24,
        };
        return kFunctionKeysHigh[hid - 0x68];
    }
    // Keypad 1..9: HID 0x59..0x61.
    if (hid >= 0x59 && hid <= 0x61) {
        static constexpr int kKeypad[9] = {
            KEY_KP1, KEY_KP2, KEY_KP3, KEY_KP4, KEY_KP5,
            KEY_KP6, KEY_KP7, KEY_KP8, KEY_KP9,
        };
        return kKeypad[hid - 0x59];
    }
    switch (hid) {
        case 0x28: return KEY_ENTER;
        case 0x29: return KEY_ESC;
        case 0x2A: return KEY_BACKSPACE;
        case 0x2B: return KEY_TAB;
        case 0x2C: return KEY_SPACE;
        case 0x2D: return KEY_MINUS;
        case 0x2E: return KEY_EQUAL;
        case 0x2F: return KEY_LEFTBRACE;
        case 0x30: return KEY_RIGHTBRACE;
        case 0x31: return KEY_BACKSLASH;
        case 0x33: return KEY_SEMICOLON;
        case 0x34: return KEY_APOSTROPHE;
        case 0x35: return KEY_GRAVE;
        case 0x36: return KEY_COMMA;
        case 0x37: return KEY_DOT;
        case 0x38: return KEY_SLASH;
        case 0x39: return KEY_CAPSLOCK;
        case 0x46: return KEY_SYSRQ;
        case 0x47: return KEY_SCROLLLOCK;
        case 0x48: return KEY_PAUSE;
        case 0x49: return KEY_INSERT;
        case 0x4A: return KEY_HOME;
        case 0x4B: return KEY_PAGEUP;
        case 0x4C: return KEY_DELETE;
        case 0x4D: return KEY_END;
        case 0x4E: return KEY_PAGEDOWN;
        case 0x4F: return KEY_RIGHT;
        case 0x50: return KEY_LEFT;
        case 0x51: return KEY_DOWN;
        case 0x52: return KEY_UP;
        case 0x53: return KEY_NUMLOCK;
        case 0x54: return KEY_KPSLASH;
        case 0x55: return KEY_KPASTERISK;
        case 0x56: return KEY_KPMINUS;
        case 0x57: return KEY_KPPLUS;
        case 0x58: return KEY_KPENTER;
        case 0x62: return KEY_KP0;
        case 0x63: return KEY_KPDOT;
        case 0x64: return KEY_102ND;
        case 0x65: return KEY_COMPOSE;
        case 0x66: return KEY_POWER;
        case 0x67: return KEY_KPEQUAL;
        case 0xE0: return KEY_LEFTCTRL;
        case 0xE1: return KEY_LEFTSHIFT;
        case 0xE2: return KEY_LEFTALT;
        case 0xE3: return KEY_LEFTMETA;
        case 0xE4: return KEY_RIGHTCTRL;
        case 0xE5: return KEY_RIGHTSHIFT;
        case 0xE6: return KEY_RIGHTALT;
        case 0xE7: return KEY_RIGHTMETA;
        default: return -1;
    }
}

}  // namespace

int evdev_from_hid(uint32_t hid) { return map_hid_usage(hid); }

bool is_modifier_evdev(int evdev) {
    switch (evdev) {
        case KEY_LEFTCTRL:
        case KEY_RIGHTCTRL:
        case KEY_LEFTSHIFT:
        case KEY_RIGHTSHIFT:
        case KEY_LEFTALT:
        case KEY_RIGHTALT:
        case KEY_LEFTMETA:
        case KEY_RIGHTMETA:
            return true;
        default:
            return false;
    }
}

}  // namespace wayland
}  // namespace emboss
