// Regression tests for the Wayland backend. They exercise the real backend
// (headless wlroots-free compositor + app launch + input injection + capture)
// without needing a terminal or a host Wayland session.

#include "emboss/backend.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#ifndef EMBOSS_WL_TEST_CLIENT
#error "EMBOSS_WL_TEST_CLIENT must be defined to the test client binary path"
#endif

namespace {

using namespace emboss;

struct FrameSnap {
    int width = 0;
    int height = 0;
    std::shared_ptr<const std::vector<uint8_t>> rgba;
    std::vector<Rect> damage;
    uint64_t seq = 0;
};

bool pixel_rgb(const FrameSnap& f, int x, int y, uint8_t& r, uint8_t& g, uint8_t& b) {
    if (!f.rgba || x < 0 || y < 0 || x >= f.width || y >= f.height) return false;
    const std::vector<uint8_t>& v = *f.rgba;
    if (v.size() < size_t(f.width) * size_t(f.height) * 4) return false;
    const size_t idx = (size_t(y) * size_t(f.width) + size_t(x)) * 4;
    r = v[idx + 0];
    g = v[idx + 1];
    b = v[idx + 2];
    return v[idx + 3] == 255;
}

bool is_color(const FrameSnap& f, int x, int y, uint8_t r, uint8_t g, uint8_t b) {
    uint8_t pr = 0, pg = 0, pb = 0;
    if (!pixel_rgb(f, x, y, pr, pg, pb)) return false;
    return pr == r && pg == g && pb == b;
}

bool damage_contains(const FrameSnap& f, int x, int y) {
    for (const Rect& d : f.damage) {
        if (x >= d.x && y >= d.y && x < d.x + d.w && y < d.y + d.h) return true;
    }
    return false;
}

struct Harness {
    std::mutex mutex;
    std::condition_variable cv;
    FrameSnap frame;
    int frameCount = 0;
    bool closed = false;
    bool errored = false;
    std::string error;
    std::unique_ptr<IBackend> backend;
    std::unique_ptr<IAppSession> session;
    std::string backendName;

    bool open(const std::string& target, std::vector<std::string> args = {}) {
        backend = make_native_backend();
        if (!backend) return false;
        backendName = backend->name();
        SessionCallbacks cb;
        cb.on_frame = [this](Frame&& f) {
            std::lock_guard<std::mutex> lock(mutex);
            frame.width = f.width;
            frame.height = f.height;
            frame.rgba = std::move(f.rgba);
            frame.damage = std::move(f.damage);
            frame.seq = f.seq;
            ++frameCount;
            cv.notify_all();
        };
        cb.on_closed = [this]() {
            std::lock_guard<std::mutex> lock(mutex);
            closed = true;
            cv.notify_all();
        };
        cb.on_error = [this](std::string message) {
            std::lock_guard<std::mutex> lock(mutex);
            error = std::move(message);
            errored = true;
            cv.notify_all();
        };
        session = backend->open(AppSpec{target, std::move(args)}, std::move(cb));
        return session != nullptr;
    }

    bool wait_for(const std::function<bool()>& pred, int timeoutMs) {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), pred);
    }

    bool wait_frame(const std::function<bool(const FrameSnap&)>& pred, int timeoutMs) {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&]() {
            return frameCount > 0 && frame.rgba && pred(frame);
        });
    }

    FrameSnap snapshot() {
        std::lock_guard<std::mutex> lock(mutex);
        return frame;
    }
};

int gFailures = 0;

bool check_impl(bool ok, const char* what, const char* file, int line) {
    if (!ok) {
        std::fprintf(stderr, "FAIL %s:%d: %s\n", file, line, what);
        ++gFailures;
    }
    return ok;
}

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!check_impl((cond), #cond, __FILE__, __LINE__)) return false; \
    } while (0)

bool test_interactive_session(const char* clientPath) {
    Harness h;
    CHECK(h.open(clientPath));
    CHECK(h.backendName == "wayland");
    h.session->set_viewport(Viewport{400, 300});
    h.session->start();

    // 1. First frame fills the pane with the client's initial blue.
    CHECK(h.wait_frame(
        [](const FrameSnap& f) {
            return f.width == 400 && f.height == 300 && is_color(f, 200, 150, 30, 60, 200);
        },
        5000));
    {
        FrameSnap first = h.snapshot();
        CHECK(is_color(first, 2, 2, 30, 60, 200));
        CHECK(is_color(first, 397, 297, 30, 60, 200));
        CHECK(damage_contains(first, 200, 150));
    }

    // 2. Pointer left click -> client turns green; damage covers the clicked point.
    {
        PointerEvent move;
        move.type = PointerEvent::Type::Move;
        move.x = 120;
        move.y = 90;
        h.session->dispatch(move);
        PointerEvent down;
        down.type = PointerEvent::Type::Down;
        down.button = 0;
        down.x = 120;
        down.y = 90;
        h.session->dispatch(down);
        PointerEvent up;
        up.type = PointerEvent::Type::Up;
        up.button = 0;
        up.x = 120;
        up.y = 90;
        h.session->dispatch(up);
    }
    CHECK(h.wait_frame(
        [](const FrameSnap& f) {
            return is_color(f, 200, 150, 30, 180, 60) && damage_contains(f, 120, 90);
        },
        3000));

    // 3. Mouse wheel -> orange.
    {
        PointerEvent scroll;
        scroll.type = PointerEvent::Type::Scroll;
        scroll.x = 120;
        scroll.y = 90;
        scroll.dy = 1.0f;
        h.session->dispatch(scroll);
    }
    CHECK(h.wait_frame(
        [](const FrameSnap& f) { return is_color(f, 200, 150, 240, 120, 20); }, 3000));

    // 4. Keyboard 'a' (HID 0x04) -> yellow.
    {
        KeyEvent down;
        down.code = 0x04;
        down.phase = KeyPhase::Down;
        h.session->dispatch(down);
        KeyEvent up;
        up.code = 0x04;
        up.phase = KeyPhase::Up;
        h.session->dispatch(up);
    }
    CHECK(h.wait_frame(
        [](const FrameSnap& f) { return is_color(f, 200, 150, 220, 200, 30); }, 3000));

    // 5. Text-only (IME) event goes through zwp_text_input_v3 -> magenta.
    {
        KeyEvent text;
        text.code = 0;
        text.phase = KeyPhase::Down;
        text.text = "中";
        h.session->dispatch(text);
    }
    CHECK(h.wait_frame(
        [](const FrameSnap& f) { return is_color(f, 200, 150, 200, 30, 200); }, 3000));

    // 6. Terminal resize propagates as a new output size + xdg_toplevel.configure;
    //    the client resizes its buffer and fills the larger pane.
    h.session->set_viewport(Viewport{640, 360});
    CHECK(h.wait_frame(
        [](const FrameSnap& f) {
            return f.width == 640 && f.height == 360 && is_color(f, 630, 350, 200, 30, 200) &&
                   is_color(f, 5, 5, 200, 30, 200);
        },
        5000));

    // 7. Key 'q' (HID 0x14) makes the client destroy its window and exit; the
    //    backend reports the session closed.
    {
        KeyEvent q;
        q.code = 0x14;
        q.phase = KeyPhase::Down;
        h.session->dispatch(q);
    }
    CHECK(h.wait_for([&h]() { return h.closed; }, 5000));
    h.session->stop();
    CHECK(!h.errored);
    return true;
}

bool test_fixed_size_centering(const char* clientPath) {
    setenv("EMBOSS_TEST_FIXED", "1", 1);
    bool ok = true;
    {
        Harness h;
        if (!check_impl(h.open(clientPath), "open fixed client", __FILE__, __LINE__)) {
            unsetenv("EMBOSS_TEST_FIXED");
            return false;
        }
        h.session->set_viewport(Viewport{400, 300});
        h.session->start();
        // 300x200 fixed window centred in 400x300: origin (50, 50).
        ok = h.wait_frame(
            [](const FrameSnap& f) {
                return f.width == 400 && f.height == 300 && is_color(f, 200, 150, 30, 60, 200) &&
                       is_color(f, 50, 50, 30, 60, 200) &&
                       is_color(f, 349, 249, 30, 60, 200) && is_color(f, 49, 50, 0, 0, 0) &&
                       is_color(f, 350, 249, 0, 0, 0) && is_color(f, 200, 49, 0, 0, 0) &&
                       is_color(f, 200, 250, 0, 0, 0);
            },
            5000);
        check_impl(ok, "fixed window centred in 400x300", __FILE__, __LINE__);
        if (ok) {
            // Resizing the pane keeps the fixed window at its original size,
            // re-centred: origin (100, 100) in 500x400.
            h.session->set_viewport(Viewport{500, 400});
            ok = h.wait_frame(
                [](const FrameSnap& f) {
                    return f.width == 500 && f.height == 400 &&
                           is_color(f, 100, 100, 30, 60, 200) &&
                           is_color(f, 399, 299, 30, 60, 200) &&
                           is_color(f, 99, 100, 0, 0, 0) &&
                           is_color(f, 400, 299, 0, 0, 0) &&
                           is_color(f, 100, 300, 0, 0, 0);
                },
                5000);
            check_impl(ok, "fixed window re-centred in 500x400", __FILE__, __LINE__);
        }
        h.session->stop();
    }
    unsetenv("EMBOSS_TEST_FIXED");
    return ok;
}

bool test_errors() {
    // Unknown target fails synchronously from start().
    {
        Harness h;
        CHECK(h.open("definitely-not-an-emboss-app-xyz"));
        h.session->set_viewport(Viewport{320, 240});
        h.session->start();
        CHECK(h.errored);
        CHECK(h.error.find("application not found") != std::string::npos);
        h.session->stop();
    }
    // A process that exits without ever creating a window is reported as an error.
    {
        Harness h;
        CHECK(h.open("true"));
        h.session->set_viewport(Viewport{320, 240});
        h.session->start();
        CHECK(h.wait_for([&h]() { return h.errored || h.closed; }, 6000));
        CHECK(h.errored);
        CHECK(!h.closed);
        CHECK(h.error.find("exited before opening a window") != std::string::npos);
        h.session->stop();
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    const char* clientPath = argc > 1 ? argv[1] : EMBOSS_WL_TEST_CLIENT;
    struct Case {
        const char* name;
        bool (*fn)();
    };
    bool ok = true;
    ok = test_errors() && ok;
    ok = test_interactive_session(clientPath) && ok;
    ok = test_fixed_size_centering(clientPath) && ok;
    if (ok && gFailures == 0) {
        std::printf("wayland backend tests: all passed\n");
        return 0;
    }
    std::fprintf(stderr, "wayland backend tests: %d failure(s)\n", gFailures);
    (void)clientPath;
    return 1;
}
