#include "emboss/backend.hpp"

#ifdef __APPLE__
namespace emboss {
std::unique_ptr<IBackend> make_mac_backend();
}
#else
namespace emboss {
std::unique_ptr<IBackend> make_wayland_backend();
}
#endif

namespace emboss {

std::unique_ptr<IBackend> make_native_backend() {
#ifdef __APPLE__
    return make_mac_backend();
#else
    return make_wayland_backend();
#endif
}

}  // namespace emboss
