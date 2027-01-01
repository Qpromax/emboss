#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace emboss {

struct Viewport {
    int width = 0;
    int height = 0;
};

struct Rect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

// A canonical frame: tightly packed RGBA8 (sRGB), top row first, stride = width * 4.
// The buffer is shared with the backend's pool through its deleter.
struct Frame {
    std::shared_ptr<const std::vector<uint8_t>> rgba;
    int width = 0;
    int height = 0;
    // Damage rectangles in frame pixels. Empty means "unknown, diff the whole frame".
    std::vector<Rect> damage;
    uint64_t seq = 0;
};

enum class KeyPhase : uint8_t { Down, Repeat, Up };

enum Mods : uint8_t {
    ModShift = 1u << 0,
    ModCtrl = 1u << 1,
    ModAlt = 1u << 2,
    ModSuper = 1u << 3,
    ModHyper = 1u << 4,
    ModMeta = 1u << 5,
    ModCapsLock = 1u << 6,
    ModNumLock = 1u << 7,
};

// code is a USB HID usage on the keyboard/keypad page (0x07), or 0 for a text-only event.
struct KeyEvent {
    uint32_t code = 0;
    KeyPhase phase = KeyPhase::Down;
    uint8_t mods = 0;
    std::string text;
};

struct PointerEvent {
    enum class Type : uint8_t { Move, Down, Up, Scroll };
    Type type = Type::Move;
    int button = 0;  // 0 = left, 1 = middle, 2 = right
    int x = 0;       // frame pixels
    int y = 0;
    float dx = 0;    // scroll delta, positive = right/up
    float dy = 0;
    uint8_t mods = 0;
    uint8_t buttons = 0;  // bitmask: 1 << button
    int clickCount = 1;
};

using InputEvent = std::variant<KeyEvent, PointerEvent>;

struct AppSpec {
    std::string target;
    std::vector<std::string> args;
};

struct SessionCallbacks {
    // Backend thread, serialized per session. Must not block.
    std::function<void(Frame&&)> on_frame;
    std::function<void()> on_closed;
    std::function<void(std::string)> on_error;
};

}  // namespace emboss
