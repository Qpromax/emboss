#include "core/terminal.hpp"

#include "core/base64.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace emboss {
namespace {

using Clock = std::chrono::steady_clock;

bool has_da1(const std::string& s) {
    const size_t p = s.find("\x1b[?");
    if (p == std::string::npos) return false;
    return s.find('c', p + 3) != std::string::npos;
}

bool has_kgp_ok(const std::string& s, int id) {
    const std::string needle = "\x1b_Gi=" + std::to_string(id) + ";OK";
    return s.find(needle) != std::string::npos;
}

// CSI 16 t / CSI 14 t replies: ESC [ <code> ; <height> ; <width> t.
bool parse_csi_wh(const std::string& replies, int code, int& height, int& width) {
    const std::string prefix = "\x1b[" + std::to_string(code) + ";";
    size_t p = replies.find(prefix);
    while (p != std::string::npos) {
        const char* begin = replies.c_str() + p + prefix.size();
        char* end = nullptr;
        const long h = std::strtol(begin, &end, 10);
        if (end && *end == ';') {
            char* end2 = nullptr;
            const long w = std::strtol(end + 1, &end2, 10);
            if (end2 && *end2 == 't' && h > 0 && w > 0) {
                height = int(h);
                width = int(w);
                return true;
            }
        }
        p = replies.find(prefix, p + 1);
    }
    return false;
}

bool has_kkp_reply(const std::string& s) {
    size_t p = s.find("\x1b[?");
    while (p != std::string::npos) {
        size_t i = p + 3;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
        if (i < s.size() && s[i] == 'u' && i > p + 3) return true;
        p = s.find("\x1b[?", p + 1);
    }
    return false;
}

}  // namespace

Terminal::Terminal() = default;

Terminal::~Terminal() {
    restore();
}

bool Terminal::open(std::string& error) {
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        error = "stdin and stdout must be a terminal";
        return false;
    }
    if (tcgetattr(STDIN_FILENO, &saved_) != 0) {
        error = std::string("tcgetattr: ") + std::strerror(errno);
        return false;
    }
    termios raw = saved_;
    cfmakeraw(&raw);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) {
        error = std::string("tcsetattr: ") + std::strerror(errno);
        return false;
    }
    raw_ = true;
    return true;
}

void Terminal::restore() {
    if (raw_) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved_);
        raw_ = false;
    }
}

void Terminal::write(std::string_view bytes) {
    const char* p = bytes.data();
    size_t left = bytes.size();
    int stalled_retries = 0;
    while (left > 0) {
        const ssize_t n = ::write(STDOUT_FILENO, p, left);
        if (n > 0) {
            p += n;
            left -= size_t(n);
            stalled_retries = 0;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            // Output is (rarely) non-blocking and the terminal is behind. Wait for
            // writability, but do not spin forever: after ~2s without progress give up.
            if (++stalled_retries > 20) break;
            struct pollfd pfd{STDOUT_FILENO, POLLOUT, 0};
            const int ready = ::poll(&pfd, 1, 100);
            if (ready < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (ready > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) break;
            continue;
        } else {
            break;
        }
    }
}

long Terminal::read_some(uint8_t* buffer, size_t capacity, int timeoutMs) {
    struct pollfd pfd{STDIN_FILENO, POLLIN, 0};
    const int pr = ::poll(&pfd, 1, timeoutMs);
    if (pr < 0) {
        if (errno == EINTR) return 0;
        return -1;
    }
    if (pr == 0) return 0;
    if (pfd.revents & (POLLERR | POLLNVAL)) return -1;
    const ssize_t n = ::read(STDIN_FILENO, buffer, capacity);
    if (n > 0) return long(n);
    if (n == 0) return (pfd.revents & POLLHUP) ? -1 : 0;
    if (errno == EINTR || errno == EAGAIN) return 0;
    return -1;
}

TerminalProbe Terminal::probe(std::string& error) {
    TerminalProbe result;
    if (!raw_) {
        error = "terminal is not in raw mode";
        return result;
    }
    cellW_ = cellH_ = 0;
    pixelW_ = pixelH_ = 0;

    static constexpr char kProbe[] =
        "\x1b_Gi=31,s=1,v=1,a=q,t=d,f=24;AAAA\x1b\\"
        "\x1b[?u"
        "\x1b[16t"
        "\x1b[14t"
        "\x1b[c";
    write(kProbe);

    std::string replies;
    uint8_t buf[4096];
    const auto deadline = Clock::now() + std::chrono::milliseconds(450);
    while (Clock::now() < deadline) {
        const long n = read_some(buf, sizeof(buf), 40);
        if (n > 0) {
            replies.append(reinterpret_cast<const char*>(buf), size_t(n));
            if (has_da1(replies)) break;
        } else if (n < 0) {
            break;
        }
    }

    result.graphics = has_kgp_ok(replies, 31);
    result.keyboard = has_kkp_reply(replies);
    // A "CSI 16 t" request is answered with "CSI 6 ; height ; width t" (cell
    // size in pixels). "CSI 14 t" is answered with "CSI 4 ; height ; width t"
    // (text area in pixels), which is used only as a fallback viewport source.
    int cellHeight = 0;
    int cellWidth = 0;
    if (parse_csi_wh(replies, 6, cellHeight, cellWidth)) {
        cellW_ = cellWidth;
        cellH_ = cellHeight;
    }
    int pixelHeight = 0;
    int pixelWidth = 0;
    if (parse_csi_wh(replies, 4, pixelHeight, pixelWidth)) {
        pixelW_ = pixelWidth;
        pixelH_ = pixelHeight;
    }
    if (!result.graphics) {
        error = "terminal does not support the kitty graphics protocol";
        return result;
    }

    // Probe whether the terminal accepts the local POSIX shm transport.
    const std::string name = "/emboss_probe_" + std::to_string(getpid());
    ::shm_unlink(name.c_str());
    const int fd = ::shm_open(name.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd >= 0) {
        // On macOS a POSIX shm object cannot be written with write(2) (ENXIO);
        // clients map it with mmap. ftruncate is all the probe needs.
        const bool ok = ::ftruncate(fd, 4) == 0;
        ::close(fd);
        if (ok) {
            const std::string b64 = base64_encode(std::string_view(name));
            write("\x1b_Gi=32,s=1,v=1,a=q,t=s,f=32,S=4;" + b64 + "\x1b\\\x1b[c");
            std::string shmReplies;
            const auto shmDeadline = Clock::now() + std::chrono::milliseconds(350);
            while (Clock::now() < shmDeadline) {
                const long n = read_some(buf, sizeof(buf), 40);
                if (n > 0) {
                    shmReplies.append(reinterpret_cast<const char*>(buf), size_t(n));
                    if (has_da1(shmReplies)) break;
                } else if (n < 0) {
                    break;
                }
            }
            // Only an explicit OK means the terminal accepted the shm object; any error
            // response must fall back to inline data or the image would silently vanish.
            result.shm = has_kgp_ok(shmReplies, 32);
        }
        // If the terminal read it, it has already unlinked the object.
        ::shm_unlink(name.c_str());
    }
    return result;
}

Geometry Terminal::geometry() const {
    Geometry g;
    struct winsize ws {};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0) return g;
    g.cols = ws.ws_col;
    g.rows = ws.ws_row;
    if (g.cols <= 0 || g.rows <= 0) return g;

    int cw = cellW_;
    int ch = cellH_;
    // Prefer the terminal's current pixel size so a font-size change is picked up on resize.
    if (ws.ws_xpixel > 0 && ws.ws_ypixel > 0) {
        cw = ws.ws_xpixel / g.cols;
        ch = ws.ws_ypixel / g.rows;
    }
    if ((cw <= 0 || ch <= 0) && pixelW_ > 0 && pixelH_ > 0) {
        cw = pixelW_ / g.cols;
        ch = pixelH_ / g.rows;
    }
    if (cw <= 0 || ch <= 0) return g;
    g.cellW = cw;
    g.cellH = ch;
    g.pxW = g.cols * cw;
    g.pxH = g.rows * ch;
    return g;
}

void Terminal::enter_session() {
    if (sessionEntered_) return;
    // Alternate screen, hide cursor, clear, any-motion + SGR-Pixels mouse, focus,
    // then push keyboard flags: disambiguate | event-types | alternates | all-keys | text.
    write("\x1b[?1049h\x1b[?25l\x1b[2J"
          "\x1b[?1003h\x1b[?1006h\x1b[?1016h\x1b[?1004h"
          "\x1b[>31u");
    sessionEntered_ = true;
}

void Terminal::leave_session() {
    if (!sessionEntered_) return;
    sessionEntered_ = false;
    write("\x1b[<1u"
          "\x1b_Ga=d,d=A,q=2\x1b\\"
          "\x1b[?1004l\x1b[?1016l\x1b[?1006l\x1b[?1003l"
          "\x1b[?25h\x1b[?1049l");
}

}  // namespace emboss
