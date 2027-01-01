#include "core/input.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

namespace emboss {
namespace {

uint32_t hid_ascii(int c) {
    if (c >= 'a' && c <= 'z') return 0x04u + uint32_t(c - 'a');
    if (c >= 'A' && c <= 'Z') return 0x04u + uint32_t(c - 'A');
    if (c >= '1' && c <= '9') return 0x1Eu + uint32_t(c - '1');
    if (c == '0') return 0x27u;
    switch (c) {
        case '\r': case '\n': return 0x28u;
        case 27: return 0x29u;
        case 127: case 8: return 0x2Au;
        case '\t': return 0x2Bu;
        case ' ': return 0x2Cu;
        case '-': return 0x2Du;
        case '=': return 0x2Eu;
        case '[': return 0x2Fu;
        case ']': return 0x30u;
        case '\\': return 0x31u;
        case ';': return 0x33u;
        case '\'': return 0x34u;
        case '`': return 0x35u;
        case ',': return 0x36u;
        case '.': return 0x37u;
        case '/': return 0x38u;
        default: return 0;
    }
}

uint32_t hid_kitty(uint32_t code) {
    switch (code) {
        case 57358: return 0x39u;  // caps lock
        case 57359: return 0x47u;  // scroll lock
        case 57360: return 0x53u;  // num lock
        case 57361: return 0x46u;  // print screen
        case 57362: return 0x48u;  // pause
        case 57363: return 0x65u;  // menu
        case 57409: return 0x63u;  // kp decimal
        case 57410: return 0x54u;  // kp divide
        case 57411: return 0x55u;  // kp multiply
        case 57412: return 0x56u;  // kp subtract
        case 57413: return 0x57u;  // kp add
        case 57414: return 0x58u;  // kp enter
        case 57415: return 0x67u;  // kp equal
        case 57417: return 0x50u;  // kp left
        case 57418: return 0x4Fu;  // kp right
        case 57419: return 0x52u;  // kp up
        case 57420: return 0x51u;  // kp down
        case 57421: return 0x4Bu;  // kp page up
        case 57422: return 0x4Eu;  // kp page down
        case 57423: return 0x4Au;  // kp home
        case 57424: return 0x4Du;  // kp end
        case 57425: return 0x49u;  // kp insert
        case 57426: return 0x4Cu;  // kp delete
        case 57427: return 0x5Cu;  // kp begin
        case 57441: return 0xE1u;  // left shift
        case 57442: return 0xE0u;  // left control
        case 57443: return 0xE2u;  // left alt
        case 57444: return 0xE3u;  // left super
        case 57447: return 0xE5u;  // right shift
        case 57448: return 0xE4u;  // right control
        case 57449: return 0xE6u;  // right alt
        case 57450: return 0xE7u;  // right super
        default: break;
    }
    if (code >= 57376u && code <= 57387u) return 0x68u + (code - 57376u);  // F13..F24
    if (code == 57399u) return 0x62u;                                      // kp 0
    if (code >= 57400u && code <= 57408u) return 0x59u + (code - 57400u);  // kp 1..9
    if (code < 128u) return hid_ascii(int(code));
    return 0;
}

uint32_t tilde_key(int code) {
    switch (code) {
        case 2: return 0x49u;   // insert
        case 3: return 0x4Cu;   // delete
        case 5: return 0x4Bu;   // page up
        case 6: return 0x4Eu;   // page down
        case 7: return 0x4Au;   // home
        case 8: return 0x4Du;   // end
        case 11: return 0x3Au;  // F1
        case 12: return 0x3Bu;
        case 13: return 0x3Cu;
        case 14: return 0x3Du;
        case 15: return 0x3Eu;
        case 17: return 0x3Fu;
        case 18: return 0x40u;
        case 19: return 0x41u;
        case 20: return 0x42u;
        case 21: return 0x43u;
        case 23: return 0x44u;
        case 24: return 0x45u;
        case 57427: return 0x5Cu;  // kp begin
        default: return 0;
    }
}

uint8_t kitty_mods(int bits) {
    uint8_t mods = 0;
    if (bits & 1) mods |= ModShift;
    if (bits & 2) mods |= ModAlt;
    if (bits & 4) mods |= ModCtrl;
    if (bits & 8) mods |= ModSuper;
    if (bits & 16) mods |= ModHyper;
    if (bits & 32) mods |= ModMeta;
    if (bits & 64) mods |= ModCapsLock;
    if (bits & 128) mods |= ModNumLock;
    return mods;
}

uint8_t sgr_mods(int bits) {
    uint8_t mods = 0;
    if (bits & 4) mods |= ModShift;
    if (bits & 8) mods |= ModAlt;
    if (bits & 16) mods |= ModCtrl;
    return mods;
}

std::vector<std::string_view> split(std::string_view s, char delim) {
    std::vector<std::string_view> out;
    size_t start = 0;
    while (true) {
        const size_t p = s.find(delim, start);
        out.push_back(s.substr(start, p == std::string_view::npos ? s.size() - start : p - start));
        if (p == std::string_view::npos) break;
        start = p + 1;
    }
    return out;
}

int to_int(std::string_view s, int fallback = 0) {
    if (s.empty()) return fallback;
    int value = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return fallback;
        value = value * 10 + (c - '0');
    }
    return value;
}

void append_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(char(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(char(0xC0 | (cp >> 6)));
        out.push_back(char(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(char(0xE0 | (cp >> 12)));
        out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(char(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(char(0xF0 | (cp >> 18)));
        out.push_back(char(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(char(0x80 | (cp & 0x3F)));
    }
}

double now_seconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

}  // namespace

void InputDecoder::set_viewport(int width, int height) {
    viewportW_ = width;
    viewportH_ = height;
}

std::vector<TerminalEvent> InputDecoder::feed(const uint8_t* data, size_t length) {
    if (data && length) buffer_.insert(buffer_.end(), data, data + length);
    return parse();
}

void InputDecoder::add_key(std::vector<TerminalEvent>& out, uint32_t keycode,
                           uint32_t baseLayoutKey, const std::string& text, uint8_t mods,
                           KeyPhase phase) {
    uint32_t hid = 0;
    if (baseLayoutKey != 0) hid = hid_kitty(baseLayoutKey);
    if (hid == 0) hid = hid_kitty(keycode);
    if (hid == 0 && text.empty()) return;

    TerminalEvent ev;
    ev.kind = TerminalEvent::Kind::Input;
    KeyEvent key;
    key.code = hid;
    key.phase = phase;
    key.mods = mods;
    key.text = text;
    ev.input = std::move(key);
    out.push_back(std::move(ev));
}

void InputDecoder::add_mouse(std::vector<TerminalEvent>& out, const std::string& params,
                             bool press) {
    if (params.size() < 2 || params[0] != '<') return;
    const std::vector<std::string_view> fields = split(std::string_view(params).substr(1), ';');
    if (fields.size() < 3) return;
    const int b = to_int(fields[0]);
    int x = to_int(fields[1], 1) - 1;
    int y = to_int(fields[2], 1) - 1;
    if (viewportW_ > 0) x = std::clamp(x, 0, viewportW_ - 1);
    if (viewportH_ > 0) y = std::clamp(y, 0, viewportH_ - 1);
    if (x < 0 || y < 0) return;
    const uint8_t mods = sgr_mods(b);

    auto emit = [&](PointerEvent pointer) {
        TerminalEvent ev;
        ev.kind = TerminalEvent::Kind::Input;
        ev.input = pointer;
        out.push_back(std::move(ev));
    };

    if (b & 64) {  // wheel: press only
        if (!press) return;
        const int dir = b & 3;
        if (dir > 3) return;
        PointerEvent pe;
        pe.type = PointerEvent::Type::Scroll;
        pe.x = x;
        pe.y = y;
        pe.mods = mods;
        pe.buttons = buttons_;
        if (dir == 0) pe.dy = 1.0f;
        else if (dir == 1) pe.dy = -1.0f;
        else if (dir == 2) pe.dx = -1.0f;
        else pe.dx = 1.0f;
        emit(pe);
        return;
    }

    if (b & 32) {  // motion, possibly with a button held
        const int low = b & 3;
        PointerEvent pe;
        pe.type = PointerEvent::Type::Move;
        pe.x = x;
        pe.y = y;
        pe.mods = mods;
        pe.button = low == 3 ? -1 : low;
        pe.buttons = low == 3 ? 0 : uint8_t(1u << low);
        pe.clickCount = 1;
        emit(pe);
        return;
    }

    const int low = b & 3;
    if (!press || low == 3) {
        const int button = low == 3 ? lastSeenButton_ : low;
        if (button < 0 || button > 2) return;
        buttons_ &= uint8_t(~(1u << button));
        PointerEvent pe;
        pe.type = PointerEvent::Type::Up;
        pe.button = button;
        pe.x = x;
        pe.y = y;
        pe.mods = mods;
        pe.buttons = buttons_;
        pe.clickCount = downClickCount_;
        emit(pe);
        return;
    }

    if (low > 2) return;
    const double now = now_seconds();
    if (low == lastDownButton_ && now - lastDownTime_ < 0.35 &&
        std::abs(x - lastDownX_) < 5 && std::abs(y - lastDownY_) < 5) {
        clickCount_ = std::min(clickCount_ + 1, 3);
    } else {
        clickCount_ = 1;
    }
    lastDownButton_ = low;
    lastDownX_ = x;
    lastDownY_ = y;
    lastDownTime_ = now;
    downClickCount_ = clickCount_;
    lastSeenButton_ = low;
    buttons_ |= uint8_t(1u << low);

    PointerEvent pe;
    pe.type = PointerEvent::Type::Down;
    pe.button = low;
    pe.x = x;
    pe.y = y;
    pe.mods = mods;
    pe.buttons = buttons_;
    pe.clickCount = clickCount_;
    emit(pe);
}

void InputDecoder::add_legacy_csi(std::vector<TerminalEvent>& out, const std::string& params,
                                  char final) {
    const std::vector<std::string_view> fields = split(params, ';');
    const int first = fields.empty() ? 0 : to_int(fields[0]);
    const int modValue = fields.size() > 1 ? to_int(fields[1], 1) : 1;
    const uint8_t mods = kitty_mods(std::max(0, modValue - 1));
    uint32_t hid = 0;
    if (final >= 'A' && final <= 'Z') {
        switch (final) {
            case 'A': hid = 0x52u; break;
            case 'B': hid = 0x51u; break;
            case 'C': hid = 0x4Fu; break;
            case 'D': hid = 0x50u; break;
            case 'E': hid = 0x5Cu; break;
            case 'F': hid = 0x4Du; break;
            case 'H': hid = 0x4Au; break;
            case 'P': hid = 0x3Au; break;
            case 'Q': hid = 0x3Bu; break;
            case 'R': hid = 0x3Cu; break;
            case 'S': hid = 0x3Du; break;
            default: break;
        }
    } else if (final == '~') {
        hid = tilde_key(first);
    }
    if (hid != 0) {
        TerminalEvent ev;
        ev.kind = TerminalEvent::Kind::Input;
        KeyEvent key;
        key.code = hid;
        key.mods = mods;
        key.phase = KeyPhase::Down;
        ev.input = key;
        out.push_back(std::move(ev));
    }
}

std::vector<TerminalEvent> InputDecoder::parse() {
    std::vector<TerminalEvent> out;
    size_t i = 0;
    const size_t n = buffer_.size();
    auto emit_quit = [&]() {
        TerminalEvent ev;
        ev.kind = TerminalEvent::Kind::Quit;
        out.push_back(ev);
    };

    while (i < n) {
        const uint8_t b = buffer_[i];
        if (b == 0x1b) {  // ESC
            if (i + 1 >= n) break;
            const uint8_t next = buffer_[i + 1];
            if (next == '[') {
                size_t j = i + 2;
                while (j < n && buffer_[j] >= 0x20 && buffer_[j] <= 0x3f) ++j;
                if (j >= n) break;
                if (buffer_[j] < 0x40 || buffer_[j] > 0x7e) {
                    i = j;
                    continue;
                }
                const char final = char(buffer_[j]);
                const std::string params(reinterpret_cast<const char*>(buffer_.data() + i + 2),
                                         j - (i + 2));
                i = j + 1;

                if (final == 'M' || final == 'm') {
                    if (!params.empty() && params[0] == '<') add_mouse(out, params, final == 'M');
                } else if (final == 'I' && params.empty()) {
                    TerminalEvent ev;
                    ev.kind = TerminalEvent::Kind::FocusIn;
                    out.push_back(ev);
                } else if (final == 'O' && params.empty()) {
                    TerminalEvent ev;
                    ev.kind = TerminalEvent::Kind::FocusOut;
                    out.push_back(ev);
                } else if (final == 'u' && !params.empty() && params[0] != '?') {
                    const std::vector<std::string_view> fields = split(params, ';');
                    const std::vector<std::string_view> keyParts = split(fields[0], ':');
                    const int keycode = keyParts.empty() ? 0 : to_int(keyParts[0]);
                    const int baseCode = keyParts.size() > 2 ? to_int(keyParts[2]) : 0;
                    int modValue = 1;
                    int eventType = 1;
                    if (fields.size() > 1) {
                        const std::vector<std::string_view> modParts = split(fields[1], ':');
                        if (!modParts.empty()) modValue = to_int(modParts[0], 1);
                        if (modParts.size() > 1) eventType = to_int(modParts[1], 1);
                    }
                    const int bits = std::max(0, modValue - 1);
                    const uint8_t mods = kitty_mods(bits);
                    KeyPhase phase = KeyPhase::Down;
                    if (eventType == 2) phase = KeyPhase::Repeat;
                    else if (eventType == 3) phase = KeyPhase::Up;
                    std::string text;
                    if (fields.size() > 2) {
                        for (std::string_view cp : split(fields[2], ':')) {
                            const int value = to_int(cp);
                            if (value > 0) append_utf8(text, uint32_t(value));
                        }
                    }
                    if (keycode == 113 && (bits & 4) && (bits & (1 | 2 | 8 | 16 | 32)) == 0) {
                        if (phase != KeyPhase::Up) emit_quit();
                        continue;
                    }
                    add_key(out, uint32_t(keycode), uint32_t(baseCode), text, mods, phase);
                } else if (final == '~' || (final >= 'A' && final <= 'Z')) {
                    // Legacy fallback. DA/CPR replies end in 'c'/'R'/'n' and are not keys; 'R' is
                    // only treated as F3 when it actually carries no params (kitty does not use it).
                    if (final == 'R' && params.empty()) continue;
                    add_legacy_csi(out, params, final);
                }
                continue;
            }
            if (next == ']' || next == '_' || next == 'P' || next == '^') {  // string sequences
                size_t j = i + 2;
                bool found = false;
                while (j < n) {
                    if (next == ']' && buffer_[j] == 0x07) {
                        j += 1;
                        found = true;
                        break;
                    }
                    if (buffer_[j] == 0x1b && j + 1 < n && buffer_[j + 1] == '\\') {
                        j += 2;
                        found = true;
                        break;
                    }
                    ++j;
                }
                if (!found) break;  // wait for the rest
                i = j;
                continue;
            }
            if (next == 'O') {  // SS3 functional keys
                if (i + 2 >= n) break;
                const uint8_t third = buffer_[i + 2];
                i += 3;
                switch (third) {
                    case 'A': add_legacy_csi(out, "", 'A'); break;
                    case 'B': add_legacy_csi(out, "", 'B'); break;
                    case 'C': add_legacy_csi(out, "", 'C'); break;
                    case 'D': add_legacy_csi(out, "", 'D'); break;
                    case 'P': add_legacy_csi(out, "", 'P'); break;
                    case 'Q': add_legacy_csi(out, "", 'Q'); break;
                    case 'R': add_legacy_csi(out, "", 'R'); break;
                    case 'S': add_legacy_csi(out, "", 'S'); break;
                    default: break;
                }
                continue;
            }
            // Alt+key in legacy mode.
            if (next >= 0x20 && next < 0x7f) {
                const uint32_t hid = hid_ascii(next);
                if (hid != 0) {
                    TerminalEvent ev;
                    ev.kind = TerminalEvent::Kind::Input;
                    KeyEvent key;
                    key.code = hid;
                    key.mods = ModAlt;
                    key.phase = KeyPhase::Down;
                    ev.input = key;
                    out.push_back(std::move(ev));
                }
                i += 2;
                continue;
            }
            ++i;  // drop a lone ESC
            continue;
        }

        if (b == 0x11) {  // legacy Ctrl+Q
            emit_quit();
            ++i;
            continue;
        }

        if (b < 0x20 || b == 0x7f) {
            uint32_t hid = 0;
            uint8_t mods = 0;
            if (b == '\r' || b == '\n') hid = hid_ascii('\r');
            else if (b == '\t') hid = hid_ascii('\t');
            else if (b == 0x7f || b == 0x08) hid = hid_ascii(0x7f);
            else if (b >= 0x01 && b <= 0x1a) {
                hid = hid_ascii('a' + (b - 1));
                mods = ModCtrl;
            }
            if (hid != 0) {
                TerminalEvent ev;
                ev.kind = TerminalEvent::Kind::Input;
                KeyEvent key;
                key.code = hid;
                key.mods = mods;
                key.phase = KeyPhase::Down;
                ev.input = key;
                out.push_back(std::move(ev));
            }
            ++i;
            continue;
        }

        // Plain UTF-8 text (IME output, paste, or a terminal in legacy mode). Deliver one
        // text-only event per code point.
        size_t length = 1;
        if (b >= 0xC0 && b < 0xE0) length = 2;
        else if (b >= 0xE0 && b < 0xF0) length = 3;
        else if (b >= 0xF0) length = 4;
        if (i + length > n) break;
        bool valid = length == 1;
        if (length > 1) {
            valid = true;
            for (size_t k = 1; k < length; ++k) {
                if ((buffer_[i + k] & 0xC0) != 0x80) {
                    valid = false;
                    break;
                }
            }
        }
        if (!valid) {
            ++i;
            continue;
        }
        TerminalEvent ev;
        ev.kind = TerminalEvent::Kind::Input;
        KeyEvent key;
        key.code = 0;
        key.phase = KeyPhase::Down;
        key.text.assign(reinterpret_cast<const char*>(buffer_.data() + i), length);
        ev.input = key;
        out.push_back(std::move(ev));
        i += length;
    }

    buffer_.erase(buffer_.begin(), buffer_.begin() + std::ptrdiff_t(i));
    return out;
}

}  // namespace emboss
