#pragma once

#include <cstdint>
#include <string>

namespace emboss {

// A lease on the per-user shared CGVirtualDisplay. The daemon owns the display;
// closing this client's socket releases the lease. The display stays alive while
// any lease exists and for a warm idle period after the last release.
class SharedDisplayClient {
public:
    SharedDisplayClient() = default;
    ~SharedDisplayClient();
    SharedDisplayClient(const SharedDisplayClient&) = delete;
    SharedDisplayClient& operator=(const SharedDisplayClient&) = delete;

    bool acquire(int scale, int paneWidthPoints, int paneHeightPoints, std::string& error);
    void release();

    bool valid() const { return fd_ >= 0 && displayID_ != 0; }
    uint32_t display_id() const { return displayID_; }

private:
    int fd_ = -1;
    uint32_t displayID_ = 0;
};

namespace mac {
// Hidden helper entry ("--display-daemon") that owns the shared display.
int run_display_daemon();
}  // namespace mac

}  // namespace emboss
