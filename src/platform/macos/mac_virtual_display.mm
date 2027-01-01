#include "platform/macos/mac_virtual_display.hpp"

#include "core/log.hpp"
#include "platform/macos/mac_private.hpp"
#include "platform/macos/mac_util.hpp"

#import <Foundation/Foundation.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <spawn.h>
#include <string>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

extern char** environ;

namespace emboss {
namespace {

constexpr uint32_t kVirtualDisplaySlots = 8;

std::unordered_set<uint32_t> online_virtual_serials() {
    std::unordered_set<uint32_t> serials;
    CGDirectDisplayID ids[32];
    uint32_t count = 0;
    if (CGGetOnlineDisplayList(32, ids, &count) != kCGErrorSuccess) return serials;
    for (uint32_t i = 0; i < count; ++i) {
        if (CGDisplayVendorNumber(ids[i]) == kVirtualDisplayVendorID &&
            CGDisplayModelNumber(ids[i]) == kVirtualDisplayProductID) {
            serials.insert(CGDisplaySerialNumber(ids[i]));
        }
    }
    return serials;
}

bool run_configure_helper(uint32_t displayID, int width, int height, int scale) {
    const std::string path = executable_path();
    if (path.empty()) return false;
    std::string id = std::to_string(displayID);
    std::string w = std::to_string(width);
    std::string h = std::to_string(height);
    std::string s = std::to_string(scale);
    std::string hz = std::to_string(kRefreshHz);
    char arg0[] = "--configure-display";
    std::vector<char*> argv = {
        const_cast<char*>(path.c_str()), arg0, id.data(), w.data(), h.data(), s.data(),
        hz.data(), nullptr,
    };
    pid_t child = 0;
    if (posix_spawn(&child, path.c_str(), nullptr, nullptr, argv.data(), environ) != 0) {
        return false;
    }
    int status = 0;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

}  // namespace

VirtualDisplay::VirtualDisplay() = default;

VirtualDisplay::~VirtualDisplay() {
    destroy();
}

bool VirtualDisplay::acquire_slot(std::string& error) {
    const std::unordered_set<uint32_t> online = online_virtual_serials();
    const std::string dir = emboss_cache_dir();
    bool opened_lock_file = false;
    for (uint32_t slot = 1; slot <= kVirtualDisplaySlots; ++slot) {
        const std::string path = dir + "/display-" + std::to_string(slot) + ".lock";
        const int fd = ::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (fd < 0) continue;
        opened_lock_file = true;
        if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
            ::close(fd);
            continue;
        }
        if (online.count(slot) != 0) {
            // A previous process released the slot but WindowServer is still tearing
            // its display down. The lock is released by close().
            ::close(fd);
            continue;
        }
        serial_ = slot;
        slotLockFd_ = fd;
        return true;
    }
    if (!opened_lock_file) {
        error = "could not create virtual display lock files in " + dir;
    } else {
        error = "all " + std::to_string(kVirtualDisplaySlots) +
                " virtual display slots are in use; close another emboss session or "
                "wait for its display to be removed";
    }
    return false;
}

bool VirtualDisplay::create(int logicalWidth, int logicalHeight, int scale,
                            std::string& error) {
    if (!acquire_slot(error)) return false;
    if (!create_with_serial(serial_, logicalWidth, logicalHeight, scale, error)) {
        destroy();
        return false;
    }
    return true;
}

bool VirtualDisplay::create_with_serial(uint32_t serial, int logicalWidth, int logicalHeight,
                                        int scale, std::string& error) {
    scale_ = scale;
    serial_ = serial;
    CGVirtualDisplayDescriptor* descriptor = [CGVirtualDisplayDescriptor new];
    descriptor.queue = dispatch_queue_create("emboss.virtual-display", DISPATCH_QUEUE_SERIAL);
    descriptor.name = @"Emboss Pane";
    descriptor.maxPixelsWide = 15360;
    descriptor.maxPixelsHigh = 8640;
    descriptor.sizeInMillimeters = CGSizeMake(600, 340);
    descriptor.serialNum = serial;
    descriptor.productID = kVirtualDisplayProductID;
    descriptor.vendorID = kVirtualDisplayVendorID;
    display_ = [[CGVirtualDisplay alloc] initWithDescriptor:descriptor];
    if (!display_) {
        error = "could not create the virtual display";
        destroy();
        return false;
    }
    displayID_ = display_.displayID;
    logicalWidth_ = logicalWidth;
    logicalHeight_ = logicalHeight;
    if (!apply_mode(logicalWidth, logicalHeight, scale)) {
        error = "could not apply the virtual display mode";
        destroy();
        return false;
    }
    if (!wait_bounds()) {
        error = "virtual display did not become ready";
        destroy();
        return false;
    }
    if (!run_configure_helper(displayID_, logicalWidth, logicalHeight, scale)) {
        error = "could not configure the virtual display mode";
        destroy();
        return false;
    }
    if (!wait_bounds()) {
        error = "virtual display mode did not take effect";
        destroy();
        return false;
    }
    const CGRect displayBounds = mac::display_bounds(displayID_);
    log_line("virtual display id=%u logical=%dx%d scale=%d bounds=%.0f,%.0f %.0fx%.0f",
             displayID_, logicalWidth, logicalHeight, scale, displayBounds.origin.x,
             displayBounds.origin.y, displayBounds.size.width, displayBounds.size.height);
    return true;
}

bool VirtualDisplay::reconfigure(int logicalWidth, int logicalHeight, int scale) {
    if (!display_) return false;
    if (logicalWidth == logicalWidth_ && logicalHeight == logicalHeight_ && scale == scale_) {
        return true;
    }
    if (!apply_mode(logicalWidth, logicalHeight, scale)) return false;
    if (!wait_bounds()) return false;
    if (!run_configure_helper(displayID_, logicalWidth, logicalHeight, scale)) return false;
    if (!wait_bounds()) return false;
    logicalWidth_ = logicalWidth;
    logicalHeight_ = logicalHeight;
    scale_ = scale;
    const CGRect displayBounds = mac::display_bounds(displayID_);
    log_line("virtual display reconfigured id=%u logical=%dx%d scale=%d bounds=%.0f,%.0f "
             "%.0fx%.0f",
             displayID_, logicalWidth, logicalHeight, scale, displayBounds.origin.x,
             displayBounds.origin.y, displayBounds.size.width, displayBounds.size.height);
    return true;
}

void VirtualDisplay::destroy() {
    display_ = nil;
    displayID_ = 0;
    logicalWidth_ = 0;
    logicalHeight_ = 0;
    if (slotLockFd_ >= 0) {
        ::close(slotLockFd_);
        slotLockFd_ = -1;
    }
    serial_ = 0;
}

bool VirtualDisplay::valid() const {
    return display_ != nil && displayID_ != 0;
}

uint32_t VirtualDisplay::display_id() const {
    return displayID_;
}

int VirtualDisplay::width() const {
    return logicalWidth_;
}

int VirtualDisplay::height() const {
    return logicalHeight_;
}

CGRect VirtualDisplay::bounds() const {
    return mac::display_bounds(displayID_);
}

bool VirtualDisplay::apply_mode(int logicalWidth, int logicalHeight, int scale) {
    CGVirtualDisplaySettings* settings = [CGVirtualDisplaySettings new];
    settings.hiDPI = (scale == 2) ? 1 : 0;
    settings.modes = @[
        [[CGVirtualDisplayMode alloc] initWithWidth:unsigned(logicalWidth)
                                              height:unsigned(logicalHeight)
                                         refreshRate:double(kRefreshHz)]
    ];
    return [display_ applySettings:settings] == YES;
}

bool VirtualDisplay::wait_bounds() const {
    for (int i = 0; i < 200; ++i) {
        if (mac::display_bounds(displayID_).size.width > 0) return true;
        usleep(20 * 1000);
    }
    return false;
}

}  // namespace emboss
