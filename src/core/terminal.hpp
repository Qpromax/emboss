#pragma once

#include "emboss/types.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <termios.h>

namespace emboss {

struct Geometry {
    int cols = 0;
    int rows = 0;
    int cellW = 0;
    int cellH = 0;
    int pxW = 0;
    int pxH = 0;
};

struct TerminalProbe {
    bool graphics = false;
    bool shm = false;
    bool keyboard = false;
};

class Terminal {
public:
    Terminal();
    ~Terminal();
    Terminal(const Terminal&) = delete;
    Terminal& operator=(const Terminal&) = delete;

    // Checks that stdin/stdout are a tty and switches stdin to raw mode.
    bool open(std::string& error);
    // Queries graphics/keyboard capability and pixel geometry. Call after open().
    TerminalProbe probe(std::string& error);
    Geometry geometry() const;

    void enter_session();
    void leave_session();
    void restore();

    void write(std::string_view bytes);
    // Returns >0 bytes read, 0 on timeout, -1 on EOF/error.
    long read_some(uint8_t* buffer, size_t capacity, int timeoutMs);

private:
    bool raw_ = false;
    termios saved_{};
    int cellW_ = 0;
    int cellH_ = 0;
    int pixelW_ = 0;
    int pixelH_ = 0;
    bool sessionEntered_ = false;
};

}  // namespace emboss
