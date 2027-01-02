#pragma once

#include <cstdint>

namespace emboss {
namespace wayland {

// Maps a USB HID keyboard usage (page 0x07, as carried by emboss::KeyEvent::code)
// to a Linux evdev keycode, or returns -1 when the key is not mapped.
int evdev_from_hid(uint32_t hid);

// True for the eight modifier usages (left/right ctrl/shift/alt/meta).
bool is_modifier_evdev(int evdev);

}  // namespace wayland
}  // namespace emboss
