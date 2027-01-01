#include "emboss/backend.hpp"

namespace emboss {
namespace {

// Reserved seam for a future Wayland backend. The shared core (kitty graphics,
// tile cache, input decoding, session loop) already compiles on Linux.
class WaylandBackend final : public IBackend {
public:
    const char* name() const override { return "wayland (not implemented)"; }
    std::unique_ptr<IAppSession> open(const AppSpec&, SessionCallbacks) override {
        return nullptr;
    }
};

}  // namespace

std::unique_ptr<IBackend> make_wayland_backend() {
    return std::make_unique<WaylandBackend>();
}

int platform_helper_main(int, char**) {
    return -1;
}

}  // namespace emboss
