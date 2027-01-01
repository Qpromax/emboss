#pragma once

#include "types.hpp"

#include <memory>

namespace emboss {

// One application hosted by one terminal pane. The backend owns the display,
// window policy and input injection; the core only sees canonical frames and
// neutral input events.
class IAppSession {
public:
    virtual ~IAppSession() = default;

    virtual void start() = 0;
    virtual void set_viewport(Viewport viewport) = 0;
    virtual void dispatch(const InputEvent& event) = 0;
    virtual void stop() = 0;
};

class IBackend {
public:
    virtual ~IBackend() = default;
    virtual const char* name() const = 0;
    virtual std::unique_ptr<IAppSession> open(const AppSpec& spec,
                                               SessionCallbacks callbacks) = 0;
};

// Exactly one backend is compiled in. macOS: platform/macos; Linux: platform/wayland.
std::unique_ptr<IBackend> make_native_backend();

// Hidden helper entry used by the macOS backend in a fresh child process.
// Returns -1 when argv is not a platform helper invocation.
int platform_helper_main(int argc, char** argv);

}  // namespace emboss
