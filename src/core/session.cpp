#include "core/session.hpp"

#include "core/input.hpp"
#include "core/kitty.hpp"
#include "core/log.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace emboss {
namespace {

std::atomic<bool> g_stop{false};
std::atomic<bool> g_closed{false};
volatile sig_atomic_t g_winch = 0;
volatile sig_atomic_t g_signal_stop = 0;

void handle_signal(int signal) {
    if (signal == SIGWINCH) g_winch = 1;
    else g_signal_stop = 1;
}

struct Mailbox {
    std::mutex mutex;
    std::condition_variable cv;
    std::optional<Frame> frame;
    std::optional<Geometry> geometry;
    bool stopped = false;

    void push_frame(Frame&& value) {
        std::lock_guard<std::mutex> lock(mutex);
        frame = std::move(value);  // latest frame wins
        cv.notify_one();
    }
    void push_geometry(const Geometry& value) {
        std::lock_guard<std::mutex> lock(mutex);
        geometry = value;
        cv.notify_one();
    }
    void stop() {
        std::lock_guard<std::mutex> lock(mutex);
        stopped = true;
        cv.notify_all();
    }
};

struct InputQueue {
    std::mutex mutex;
    std::vector<InputEvent> events;

    void push(InputEvent event) {
        std::lock_guard<std::mutex> lock(mutex);
        events.push_back(std::move(event));
    }
    std::vector<InputEvent> take() {
        std::lock_guard<std::mutex> lock(mutex);
        std::vector<InputEvent> out;
        out.swap(events);
        return out;
    }
};

bool same_geometry(const Geometry& a, const Geometry& b) {
    return a.cols == b.cols && a.rows == b.rows && a.cellW == b.cellW &&
           a.cellH == b.cellH && a.pxW == b.pxW && a.pxH == b.pxH;
}

}  // namespace

int run_session(Terminal& terminal, const TerminalProbe& probe, Geometry geometry,
                IBackend& backend, const AppSpec& spec) {
    g_stop = false;
    g_closed = false;
    g_winch = 0;
    g_signal_stop = 0;
    ::signal(SIGPIPE, SIG_IGN);

    struct sigaction action {};
    action.sa_handler = handle_signal;
    sigemptyset(&action.sa_mask);
    action.sa_flags = 0;
    struct sigaction oldWinch {}, oldInt {}, oldTerm {}, oldHup {}, oldQuit {};
    sigaction(SIGWINCH, &action, &oldWinch);
    sigaction(SIGINT, &action, &oldInt);
    sigaction(SIGTERM, &action, &oldTerm);
    sigaction(SIGHUP, &action, &oldHup);
    sigaction(SIGQUIT, &action, &oldQuit);

    auto restore_signals = [&]() {
        sigaction(SIGWINCH, &oldWinch, nullptr);
        sigaction(SIGINT, &oldInt, nullptr);
        sigaction(SIGTERM, &oldTerm, nullptr);
        sigaction(SIGHUP, &oldHup, nullptr);
        sigaction(SIGQUIT, &oldQuit, nullptr);
    };

    terminal.enter_session();
    KittyPresenter presenter(terminal, probe.shm);
    presenter.reset(geometry);
    log_line("session start presenter=%s geometry=%dx%d px, cells=%dx%d, cell=%dx%d",
             probe.shm ? "shm" : "inline", geometry.pxW, geometry.pxH, geometry.cols,
             geometry.rows, geometry.cellW, geometry.cellH);
    Mailbox mailbox;
    InputQueue inputQueue;
    std::mutex errorMutex;
    std::string backendError;
    std::atomic<bool> inputStop{false};
    std::atomic<int> inputViewportW{geometry.pxW};
    std::atomic<int> inputViewportH{geometry.pxH};

    SessionCallbacks callbacks;
    callbacks.on_frame = [&](Frame&& frame) { mailbox.push_frame(std::move(frame)); };
    callbacks.on_closed = [&]() {
        g_closed = true;
        g_stop = true;
    };
    callbacks.on_error = [&](std::string message) {
        {
            std::lock_guard<std::mutex> lock(errorMutex);
            backendError = std::move(message);
        }
        log_line("backend error: %s", message.c_str());
        g_stop = true;
    };

    std::unique_ptr<IAppSession> session = backend.open(spec, std::move(callbacks));
    if (!session) {
        restore_signals();
        terminal.leave_session();
        terminal.restore();
        std::fprintf(stderr, "emboss: backend '%s' is not available\n", backend.name());
        return 1;
    }
    session->set_viewport(Viewport{geometry.pxW, geometry.pxH});
    session->start();

    std::thread renderThread([&]() {
        Geometry current = geometry;
        bool sawFrame = false;
        bool loggedMismatch = false;
        while (true) {
            Frame frame;
            bool haveFrame = false;
            {
                std::unique_lock<std::mutex> lock(mailbox.mutex);
                mailbox.cv.wait(lock, [&]() {
                    return mailbox.stopped || mailbox.frame.has_value() ||
                           mailbox.geometry.has_value();
                });
                if (mailbox.geometry.has_value()) {
                    current = *mailbox.geometry;
                    mailbox.geometry.reset();
                    lock.unlock();
                    presenter.reset(current);
                    continue;
                }
                if (mailbox.frame.has_value()) {
                    frame = std::move(*mailbox.frame);
                    mailbox.frame.reset();
                    haveFrame = true;
                } else if (mailbox.stopped) {
                    break;
                }
            }
            if (!haveFrame) continue;
            if (frame.width != current.pxW || frame.height != current.pxH) {
                if (!loggedMismatch) {
                    loggedMismatch = true;
                    log_line("frame size %dx%d does not match viewport %dx%d; dropping",
                             frame.width, frame.height, current.pxW, current.pxH);
                }
                continue;
            }
            if (!sawFrame) {
                sawFrame = true;
                log_line("first frame %dx%d damageRects=%zu", frame.width, frame.height,
                         frame.damage.size());
            }
            presenter.render(frame);
        }
    });

    std::thread inputThread([&]() {
        InputDecoder decoder;
        decoder.set_viewport(inputViewportW.load(), inputViewportH.load());
        uint8_t buffer[4096];
        while (!inputStop.load() && !g_stop.load()) {
            decoder.set_viewport(inputViewportW.load(), inputViewportH.load());
            const long n = terminal.read_some(buffer, sizeof(buffer), 50);
            if (n < 0) {
                g_stop = true;
                break;
            }
            if (n == 0) continue;
            for (TerminalEvent& event : decoder.feed(buffer, size_t(n))) {
                if (event.kind == TerminalEvent::Kind::Quit) {
                    g_stop = true;
                } else if (event.kind == TerminalEvent::Kind::Input) {
                    inputQueue.push(event.input);
                }
            }
        }
    });

    while (!g_stop.load()) {
        if (g_signal_stop) {
            g_signal_stop = 0;
            g_stop = true;
            break;
        }
        if (g_winch) {
            g_winch = 0;
            Geometry next = terminal.geometry();
            if (next.cols > 0 && next.rows > 0 && next.pxW > 0 && next.pxH > 0 &&
                !same_geometry(next, geometry)) {
                geometry = next;
                inputViewportW.store(next.pxW);
                inputViewportH.store(next.pxH);
                log_line("terminal resize cells=%dx%d cell=%dx%d px=%dx%d", next.cols, next.rows,
                         next.cellW, next.cellH, next.pxW, next.pxH);
                mailbox.push_geometry(next);
                session->set_viewport(Viewport{next.pxW, next.pxH});
            }
        }
        for (InputEvent& event : inputQueue.take()) {
            session->dispatch(event);
        }
        ::usleep(8 * 1000);
    }

    inputStop = true;
    mailbox.stop();
    if (renderThread.joinable()) renderThread.join();
    if (inputThread.joinable()) inputThread.join();
    session->stop();
    presenter.shutdown();
    terminal.leave_session();
    terminal.restore();
    restore_signals();

    std::string error;
    {
        std::lock_guard<std::mutex> lock(errorMutex);
        error = backendError;
    }
    if (!error.empty()) {
        log_line("session ending with error");
        std::fprintf(stderr, "emboss: %s\n", error.c_str());
        return 1;
    }
    log_line("session ended normally");
    return 0;
}

}  // namespace emboss
