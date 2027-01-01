#pragma once

#include "emboss/types.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace emboss {

struct TerminalEvent {
    enum class Kind { Input, Quit, FocusIn, FocusOut };
    Kind kind = Kind::Input;
    InputEvent input{};
};

// Parses the subset of terminal input produced by a kitty-protocol terminal:
// CSI u key events (with event types and text), SGR-Pixels mouse reports,
// focus reports, and the common legacy forms as a fallback.
class InputDecoder {
public:
    void set_viewport(int width, int height);
    std::vector<TerminalEvent> feed(const uint8_t* data, size_t length);

private:
    std::vector<TerminalEvent> parse();
    void add_key(std::vector<TerminalEvent>& out, uint32_t keycode, uint32_t baseLayoutKey,
                 const std::string& text, uint8_t mods, KeyPhase phase);
    void add_mouse(std::vector<TerminalEvent>& out, const std::string& params, bool press);
    void add_legacy_csi(std::vector<TerminalEvent>& out, const std::string& params, char final);

    std::vector<uint8_t> buffer_;
    int viewportW_ = 0;
    int viewportH_ = 0;
    uint8_t buttons_ = 0;
    int lastDownButton_ = -1;
    int lastDownX_ = 0;
    int lastDownY_ = 0;
    double lastDownTime_ = 0.0;
    int clickCount_ = 1;
    int downClickCount_ = 1;
    int lastSeenButton_ = 0;
};

}  // namespace emboss
