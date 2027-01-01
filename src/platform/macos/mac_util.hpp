#pragma once

#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <mach-o/dyld.h>
#include <string>
#include <unistd.h>

namespace emboss {

inline constexpr int kRefreshHz = 60;
inline constexpr int kTopPad = 40;  // room for a possible menu bar on the private display
inline constexpr uint32_t kVirtualDisplayVendorID = 0x3758;
inline constexpr uint32_t kVirtualDisplayProductID = 0x7466;

inline NSString* ns_string(const std::string& value) {
    return [NSString stringWithUTF8String:value.c_str()] ?: @"";
}

inline std::string ns_error(NSError* error) {
    if (!error) return {};
    const char* utf8 = error.localizedDescription.UTF8String;
    return utf8 ? std::string(utf8) : std::string("unknown error");
}

inline std::string emboss_cache_dir() {
    const char* home = std::getenv("HOME");
    std::string dir = (home && *home) ? std::string(home) + "/Library/Caches/emboss"
                                      : "/tmp/emboss-" + std::to_string(getuid());
    std::error_code ignored;
    std::filesystem::create_directories(dir, ignored);
    return dir;
}

inline std::string executable_path() {
    char path[4096];
    uint32_t size = sizeof(path);
    if (_NSGetExecutablePath(path, &size) != 0) return {};
    char resolved[4096];
    if (realpath(path, resolved)) return resolved;
    return path;
}

// Wait for a completion handler, also pumping the main run loop in case the
// framework delivers the callback on the main queue (this CLI has no NSApp.run()).
inline bool wait_semaphore(dispatch_semaphore_t semaphore, double seconds) {
    using namespace std::chrono;
    const auto deadline = steady_clock::now() + duration<double>(seconds);
    while (true) {
        if (dispatch_semaphore_wait(semaphore, DISPATCH_TIME_NOW) == 0) return true;
        if (steady_clock::now() >= deadline) return false;
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
    }
}

}  // namespace emboss
