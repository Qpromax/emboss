#pragma once

#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>

#include <chrono>
#include <string>

namespace emboss {

inline constexpr int kRefreshHz = 60;
inline constexpr int kTopPad = 40;  // room for a possible menu bar on the private display

inline NSString* ns_string(const std::string& value) {
    return [NSString stringWithUTF8String:value.c_str()] ?: @"";
}

inline std::string ns_error(NSError* error) {
    if (!error) return {};
    const char* utf8 = error.localizedDescription.UTF8String;
    return utf8 ? std::string(utf8) : std::string("unknown error");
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
