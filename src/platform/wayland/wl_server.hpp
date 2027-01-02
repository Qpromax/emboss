#pragma once

#include "emboss/types.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <string>

namespace emboss {
namespace wayland {

// A private headless Wayland compositor that acts as the session's invisible
// virtual display. It serves a single output whose size follows the terminal
// pane, hosts xdg-shell client windows inside it (resizable windows fill the
// output, fixed-size windows stay centred), snapshots wl_shm buffers into
// canonical RGBA frames, and injects pointer/keyboard/text input through a
// virtual wl_seat.
//
// init() and start() are called from the session (main) thread. Once started,
// all Wayland protocol work happens on the compositor thread; resize(),
// pointer_event() and key_event() may be called from any thread and are queued
// to that thread. on_frame is invoked on the compositor thread.
class WlServer {
public:
    WlServer();
    ~WlServer();
    WlServer(const WlServer&) = delete;
    WlServer& operator=(const WlServer&) = delete;

    // Creates the display, globals, output and listening socket. The socket is
    // created inside $XDG_RUNTIME_DIR, so the caller must have set that
    // environment variable to a usable directory first.
    bool init(int width, int height, const std::string& socketName, std::string& error);
    const std::string& socket_name() const { return socketName_; }

    void start();
    void stop();

    void resize(int width, int height);
    void pointer_event(const PointerEvent& event);
    void key_event(const KeyEvent& event);

    // True once any toplevel has been mapped.
    bool has_window() const { return hasWindow_.load(std::memory_order_acquire); }
    // True once the primary (first) toplevel has been unmapped or destroyed.
    bool window_closed() const { return windowClosed_.load(std::memory_order_acquire); }
    int window_count() const { return windowCount_.load(std::memory_order_acquire); }

    std::function<void(Frame&&)> on_frame;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::string socketName_;
    std::atomic<bool> hasWindow_{false};
    std::atomic<bool> windowClosed_{false};
    std::atomic<int> windowCount_{0};

    friend struct Impl;
};

}  // namespace wayland
}  // namespace emboss
