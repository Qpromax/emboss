#include "core/input.hpp"
#include "core/kitty.hpp"
#include "core/terminal.hpp"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace emboss;

namespace {

std::string base64_decode(const std::string& input) {
    auto value = [](char c) {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return 0;
    };
    std::string out;
    int accumulated = 0;
    int bits = -8;
    for (char c : input) {
        if (c == '=') break;
        accumulated = (accumulated << 6) + value(c);
        bits += 6;
        if (bits >= 0) {
            out.push_back(char((accumulated >> bits) & 0xFF));
            bits -= 8;
        }
    }
    return out;
}

int header_int(const std::string& header, const char* key) {
    const size_t at = header.find(key);
    assert(at != std::string::npos);
    int value = 0;
    for (size_t i = at + std::strlen(key); i < header.size() && header[i] >= '0' &&
                                             header[i] <= '9';
         ++i) {
        value = value * 10 + (header[i] - '0');
    }
    return value;
}

void test_input() {
    InputDecoder decoder;
    decoder.set_viewport(800, 600);
    auto feed = [&](const char* text) {
        return decoder.feed(reinterpret_cast<const uint8_t*>(text), std::strlen(text));
    };

    auto events = feed("\x1b[97;1;97u");
    assert(events.size() == 1 && std::holds_alternative<KeyEvent>(events[0].input));
    auto key = std::get<KeyEvent>(events[0].input);
    assert(key.code == 0x04 && key.phase == KeyPhase::Down && key.text == "a");

    events = feed("\x1b[97;2;65u");
    key = std::get<KeyEvent>(events[0].input);
    assert(key.code == 0x04 && key.mods == ModShift && key.text == "A");

    events = feed("\x1b[13;1:3u");
    key = std::get<KeyEvent>(events[0].input);
    assert(key.code == 0x28 && key.phase == KeyPhase::Up);

    events = feed("\x1b[113;5u");
    assert(events.size() == 1 && events[0].kind == TerminalEvent::Kind::Quit);

    events = feed("\x1b[<0;101;51M");
    auto pointer = std::get<PointerEvent>(events[0].input);
    assert(pointer.type == PointerEvent::Type::Down && pointer.button == 0 &&
           pointer.x == 100 && pointer.y == 50);

    events = feed("\x1b[<0;101;51m");
    pointer = std::get<PointerEvent>(events[0].input);
    assert(pointer.type == PointerEvent::Type::Up && pointer.buttons == 0);

    events = feed("\x1b[<64;10;10M");
    pointer = std::get<PointerEvent>(events[0].input);
    assert(pointer.type == PointerEvent::Type::Scroll && pointer.dy == 1.0f);

    events = feed("hello");
    assert(events.size() == 5);
    for (const TerminalEvent& event : events) {
        assert(std::get<KeyEvent>(event.input).code == 0);
    }
    std::fprintf(stderr, "input decoder: ok\n");
}

void test_multitile_presenter() {
    int pipe_fds[2];
    assert(::pipe(pipe_fds) == 0);
    const int saved_stdout = ::dup(STDOUT_FILENO);
    assert(saved_stdout >= 0);
    assert(::dup2(pipe_fds[1], STDOUT_FILENO) >= 0);
    ::close(pipe_fds[1]);

    Geometry geometry;
    geometry.cols = 20;
    geometry.rows = 4;
    geometry.cellW = 8;
    geometry.cellH = 16;
    geometry.pxW = 160;
    geometry.pxH = 64;

    Terminal terminal;
    KittyPresenter presenter(terminal, true);
    presenter.reset(geometry);
    auto pixels = std::make_shared<std::vector<uint8_t>>(160 * 64 * 4);
    for (int y = 0; y < 64; ++y) {
        for (int x = 0; x < 160; ++x) {
            const size_t offset = (size_t(y) * 160 + x) * 4;
            (*pixels)[offset] = uint8_t(x);
            (*pixels)[offset + 1] = uint8_t(y);
            (*pixels)[offset + 2] = uint8_t(x + y);
            (*pixels)[offset + 3] = 255;
        }
    }
    Frame frame;
    frame.width = 160;
    frame.height = 64;
    frame.rgba = pixels;
    frame.seq = 1;
    presenter.render(frame);
    frame.seq = 2;  // unchanged frame: must not emit another image
    presenter.render(frame);
    presenter.shutdown();

    std::fflush(stdout);
    assert(::dup2(saved_stdout, STDOUT_FILENO) >= 0);
    ::close(saved_stdout);

    std::string output;
    char buffer[8192];
    ssize_t count;
    while ((count = ::read(pipe_fds[0], buffer, sizeof(buffer))) > 0) {
        output.append(buffer, size_t(count));
    }
    ::close(pipe_fds[0]);

    size_t position = 0;
    int tile_count = 0;
    while ((position = output.find("\x1b_Ga=T,", position)) != std::string::npos) {
        const size_t semicolon = output.find(';', position);
        const size_t end = output.find("\x1b\\", semicolon);
        assert(semicolon != std::string::npos && end != std::string::npos);
        const std::string header = output.substr(position + 3, semicolon - position - 3);
        const std::string name =
            base64_decode(output.substr(semicolon + 1, end - semicolon - 1));
        const int width = header_int(header, "s=");
        const int height = header_int(header, "v=");
        const int id = header_int(header, "i=");
        const int expected_width = id == 1 ? 128 : 32;
        const int x0 = id == 1 ? 0 : 128;
        assert(width == expected_width && height == 64);

        const int fd = ::shm_open(name.c_str(), O_RDONLY, 0);
        assert(fd >= 0);
        struct stat info {};
        assert(::fstat(fd, &info) == 0);
        assert(info.st_size >= off_t(width) * height * 4);
        void* mapped = ::mmap(nullptr, size_t(width) * height * 4, PROT_READ, MAP_SHARED, fd, 0);
        assert(mapped != MAP_FAILED);
        const auto* source = static_cast<const uint8_t*>(mapped);
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                const size_t src = (size_t(y) * width + x) * 4;
                const size_t dst = (size_t(y) * 160 + (x0 + x)) * 4;
                assert(source[src] == (*pixels)[dst] && source[src + 1] == (*pixels)[dst + 1] &&
                       source[src + 2] == (*pixels)[dst + 2]);
            }
        }
        ::munmap(mapped, size_t(width) * height * 4);
        ::close(fd);
        ::shm_unlink(name.c_str());
        ++tile_count;
        position = end + 2;
    }
    // The unchanged second frame must not have added another two tile commands.
    assert(tile_count == 2);
    std::fprintf(stderr, "multi-tile presenter: ok\n");
}

}  // namespace

int main() {
    test_input();
    test_multitile_presenter();
    std::fprintf(stderr, "core tests passed\n");
    return 0;
}
