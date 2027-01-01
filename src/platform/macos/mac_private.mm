#include "platform/macos/mac_private.hpp"

#include "emboss/backend.hpp"

#include "platform/macos/mac_shared_display.hpp"

#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <dlfcn.h>
#include <string>
#include <unistd.h>

namespace emboss::mac {
namespace {

using PostToPidFn = void (*)(pid_t, CGEventRef);
using SetWindowLocationFn = void (*)(CGEventRef, CGPoint);
using MainConnectionIdFn = int32_t (*)();
using GetDisplayBoundsFn = CGError (*)(CGDirectDisplayID, CGRect*);
using GetWindowBoundsFn = CGError (*)(int32_t, uint32_t, CGRect*);
using AxWindowIdFn = AXError (*)(AXUIElementRef, CGWindowID*);

struct Api {
    void* skylight = nullptr;
    void* applicationServices = nullptr;
    PostToPidFn postToPid = nullptr;
    SetWindowLocationFn setWindowLocation = nullptr;
    MainConnectionIdFn mainConnectionID = nullptr;
    GetDisplayBoundsFn getDisplayBounds = nullptr;
    GetWindowBoundsFn getWindowBounds = nullptr;
    AxWindowIdFn axWindowID = nullptr;

    Api() {
        skylight = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight",
                          RTLD_LAZY);
        applicationServices =
            dlopen("/System/Library/Frameworks/ApplicationServices.framework/ApplicationServices",
                   RTLD_LAZY);
        if (skylight) {
            postToPid = reinterpret_cast<PostToPidFn>(dlsym(skylight, "SLEventPostToPid"));
            setWindowLocation =
                reinterpret_cast<SetWindowLocationFn>(dlsym(skylight, "SLEventSetWindowLocation"));
            mainConnectionID =
                reinterpret_cast<MainConnectionIdFn>(dlsym(skylight, "SLSMainConnectionID"));
            getDisplayBounds =
                reinterpret_cast<GetDisplayBoundsFn>(dlsym(skylight, "SLSGetDisplayBounds"));
            getWindowBounds =
                reinterpret_cast<GetWindowBoundsFn>(dlsym(skylight, "SLSGetWindowBounds"));
        }
        if (applicationServices) {
            axWindowID = reinterpret_cast<AxWindowIdFn>(
                dlsym(applicationServices, "_AXUIElementGetWindow"));
        }
    }
};

Api& api() {
    static Api instance;
    return instance;
}

}  // namespace

bool accessibility_trusted() {
    return AXIsProcessTrusted();
}

bool screen_capture_allowed() {
    return CGPreflightScreenCaptureAccess();
}

CGRect display_bounds(uint32_t displayID) {
    Api& a = api();
    if (a.getDisplayBounds) {
        CGRect r = CGRectZero;
        if (a.getDisplayBounds(CGDirectDisplayID(displayID), &r) == kCGErrorSuccess &&
            r.size.width > 0) {
            return r;
        }
    }
    return CGDisplayBounds(CGDirectDisplayID(displayID));
}

CGRect window_bounds(uint32_t windowID) {
    Api& a = api();
    if (a.getWindowBounds && a.mainConnectionID) {
        CGRect r = CGRectZero;
        if (a.getWindowBounds(a.mainConnectionID(), windowID, &r) == kCGErrorSuccess &&
            r.size.width > 0) {
            return r;
        }
    }
    return CGRectZero;
}

void set_event_window(CGEventRef event, uint32_t windowID) {
    if (!event || windowID == 0) return;
    // 51 = NSEvent.windowNumber. The mouse-under-pointer fields stop the app from
    // hit-testing against the terminal's window, which is the real window under the pointer.
    CGEventSetIntegerValueField(event, CGEventField(51), int64_t(windowID));
    CGEventSetIntegerValueField(event, kCGMouseEventWindowUnderMousePointer, int64_t(windowID));
    CGEventSetIntegerValueField(event,
                                kCGMouseEventWindowUnderMousePointerThatCanHandleThisEvent,
                                int64_t(windowID));
}

void set_window_location(CGEventRef event, CGPoint windowPoint) {
    Api& a = api();
    if (a.setWindowLocation) a.setWindowLocation(event, windowPoint);
}

bool post_event_to_pid(int pid, CGEventRef event) {
    if (!event || pid <= 0) return false;
    Api& a = api();
    if (a.postToPid) {
        a.postToPid(pid, event);
        return true;
    }
    CGEventPostToPid(pid, event);
    return true;
}

void mark_active(int pid, uint32_t windowID) {
    NSEvent* activation = [NSEvent otherEventWithType:NSEventTypeAppKitDefined
                                            location:NSZeroPoint
                                       modifierFlags:0
                                           timestamp:NSProcessInfo.processInfo.systemUptime
                                        windowNumber:NSInteger(windowID)
                                             context:nil
                                             subtype:1  // NSApplicationActivatedEventType
                                               data1:0
                                               data2:0];
    if (!activation) return;
    CGEventRef cg = activation.CGEvent;
    set_event_window(cg, windowID);
    post_event_to_pid(pid, cg);
}

void silent_activate(int pid, uint32_t windowID, CGRect windowFrame) {
    mark_active(pid, windowID);
    if (windowFrame.size.width <= 0 || windowFrame.size.height <= 0) return;
    const NSTimeInterval now = NSProcessInfo.processInfo.systemUptime;
    for (int i = 0; i < 2; ++i) {
        const NSEventType type = i == 0 ? NSEventTypeLeftMouseDown : NSEventTypeLeftMouseUp;
        NSEvent* ev = [NSEvent mouseEventWithType:type
                                         location:NSMakePoint(1, windowFrame.size.height - 1)
                                    modifierFlags:0
                                        timestamp:now
                                     windowNumber:NSInteger(windowID)
                                          context:nil
                                      eventNumber:0
                                       clickCount:1
                                         pressure:(i == 0 ? 1.0f : 0.0f)];
        if (!ev) continue;
        CGEventRef cg = ev.CGEvent;
        CGEventSetLocation(cg, CGPointMake(windowFrame.origin.x + 1, windowFrame.origin.y + 1));
        set_event_window(cg, windowID);
        set_window_location(cg, CGPointMake(1, 1));
        post_event_to_pid(pid, cg);
    }
}

uint32_t ax_window_id(void* axWindow) {
    Api& a = api();
    if (!a.axWindowID || !axWindow) return 0;
    CGWindowID id = 0;
    if (a.axWindowID(static_cast<AXUIElementRef>(axWindow), &id) != kAXErrorSuccess) return 0;
    return uint32_t(id);
}

}  // namespace emboss::mac

namespace emboss {
namespace {

bool configure_display_mode(uint32_t displayID, int width, int height, int scale, int hz) {
    using namespace std::chrono;
    const auto deadline = steady_clock::now() + seconds(3);
    do {
        CGDisplayModeRef current = CGDisplayCopyDisplayMode(CGDirectDisplayID(displayID));
        const bool currentMatches =
            current && int(CGDisplayModeGetWidth(current)) == width &&
            int(CGDisplayModeGetHeight(current)) == height &&
            int(CGDisplayModeGetPixelWidth(current)) == width * scale;

        CGDisplayModeRef chosen = nullptr;
        CFArrayRef modes = nullptr;
        if (currentMatches) {
            chosen = current;
        } else {
            CFDictionaryRef options = (__bridge CFDictionaryRef) @{
                (__bridge NSString*)kCGDisplayShowDuplicateLowResolutionModes : @YES
            };
            modes = CGDisplayCopyAllDisplayModes(CGDirectDisplayID(displayID), options);
            if (modes) {
                const CFIndex count = CFArrayGetCount(modes);
                for (CFIndex i = 0; i < count; ++i) {
                    CGDisplayModeRef mode =
                        (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
                    if (int(CGDisplayModeGetWidth(mode)) != width ||
                        int(CGDisplayModeGetHeight(mode)) != height ||
                        int(CGDisplayModeGetPixelWidth(mode)) != width * scale ||
                        !CGDisplayModeIsUsableForDesktopGUI(mode)) {
                        continue;
                    }
                    const double rate = CGDisplayModeGetRefreshRate(mode);
                    if (!chosen || (rate >= hz && CGDisplayModeGetRefreshRate(chosen) < hz)) {
                        if (chosen) CFRelease(chosen);
                        chosen = mode;
                        CFRetain(chosen);
                    }
                }
            }
        }

        if (chosen) {
            CGDirectDisplayID ids[32];
            uint32_t count = 0;
            CGGetActiveDisplayList(32, ids, &count);
            double maxX = 0, maxY = 0;
            for (uint32_t i = 0; i < count; ++i) {
                if (ids[i] == displayID) continue;
                const CGRect bounds = mac::display_bounds(ids[i]);
                if (bounds.size.width > 0) {
                    maxX = std::max(maxX, double(bounds.origin.x + bounds.size.width));
                    maxY = std::max(maxY, double(bounds.origin.y + bounds.size.height));
                }
            }
            CGDisplayConfigRef config = nullptr;
            if (CGBeginDisplayConfiguration(&config) == kCGErrorSuccess) {
                CGConfigureDisplayWithDisplayMode(config, displayID, chosen, nullptr);
                CGConfigureDisplayOrigin(config, displayID, int32_t(maxX), int32_t(maxY));
                const CGError result = CGCompleteDisplayConfiguration(config, kCGConfigureForSession);
                if (chosen != current) CFRelease(chosen);
                if (modes) CFRelease(modes);
                if (current) CFRelease(current);
                return result == kCGErrorSuccess;
            }
        }
        if (chosen && chosen != current) CFRelease(chosen);
        if (modes) CFRelease(modes);
        if (current) CFRelease(current);
        usleep(25 * 1000);
    } while (steady_clock::now() < deadline);
    return false;
}

}  // namespace

int platform_helper_main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--display-daemon") == 0) {
        return mac::run_display_daemon();
    }
    if (argc != 7 || std::strcmp(argv[1], "--configure-display") != 0) return -1;
    const uint32_t displayID = uint32_t(std::strtoul(argv[2], nullptr, 10));
    const int width = std::atoi(argv[3]);
    const int height = std::atoi(argv[4]);
    const int scale = std::atoi(argv[5]);
    const int hz = std::atoi(argv[6]);
    if (displayID == 0 || width <= 0 || height <= 0 || (scale != 1 && scale != 2) || hz <= 0) {
        return 1;
    }
    return configure_display_mode(displayID, width, height, scale, hz) ? 0 : 1;
}

}  // namespace emboss
