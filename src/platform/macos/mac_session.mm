#include "emboss/backend.hpp"

#include "core/log.hpp"
#include "platform/macos/mac_capture.hpp"
#include "platform/macos/mac_private.hpp"
#include "platform/macos/mac_shared_display.hpp"
#include "platform/macos/mac_util.hpp"
#include "platform/macos/mac_virtual_display.hpp"

#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <CoreFoundation/CoreFoundation.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <unistd.h>
#include <vector>

using namespace emboss;

namespace {

void prompt_accessibility() {
    const void* keys[] = {kAXTrustedCheckOptionPrompt};
    const void* values[] = {kCFBooleanTrue};
    CFDictionaryRef options = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 1,
                                                 &kCFTypeDictionaryKeyCallBacks,
                                                 &kCFTypeDictionaryValueCallBacks);
    if (options) {
        (void)AXIsProcessTrustedWithOptions(options);
        CFRelease(options);
    }
}


int mac_vk_for_hid(uint32_t hid) {
    static constexpr int letters[26] = {
        0x00, 0x0B, 0x08, 0x02, 0x0E, 0x03, 0x05, 0x04, 0x22, 0x26, 0x28, 0x25, 0x2E,
        0x2D, 0x1F, 0x23, 0x0C, 0x0F, 0x01, 0x11, 0x20, 0x09, 0x0D, 0x07, 0x10, 0x06,
    };
    // Indexed by hid - 0x1E, i.e. the HID order 1,2,3,4,5,6,7,8,9,0
    // (the macOS table itself is kVK_ANSI_1 ... kVK_ANSI_9, kVK_ANSI_0).
    static constexpr int digits[10] = {
        0x12, 0x13, 0x14, 0x15, 0x17, 0x16, 0x1A, 0x1C, 0x19, 0x1D,
    };
    if (hid >= 0x04 && hid <= 0x1D) return letters[hid - 0x04];
    if (hid >= 0x1E && hid <= 0x27) return digits[hid - 0x1E];
    switch (hid) {
        case 0x28: return 0x24;  // return
        case 0x29: return 0x35;  // escape
        case 0x2A: return 0x33;  // backspace
        case 0x2B: return 0x30;  // tab
        case 0x2C: return 0x31;  // space
        case 0x2D: return 0x1B;  // -
        case 0x2E: return 0x18;  // =
        case 0x2F: return 0x21;  // [
        case 0x30: return 0x1E;  // ]
        case 0x31: return 0x2A;  // backslash
        case 0x33: return 0x29;  // ;
        case 0x34: return 0x27;  // '
        case 0x35: return 0x32;  // `
        case 0x36: return 0x2B;  // ,
        case 0x37: return 0x2F;  // .
        case 0x38: return 0x2C;  // /
        case 0x39: return 0x39;  // caps lock
        case 0x3A: return 0x7A;  // F1
        case 0x3B: return 0x78;  // F2
        case 0x3C: return 0x63;  // F3
        case 0x3D: return 0x76;  // F4
        case 0x3E: return 0x60;  // F5
        case 0x3F: return 0x61;  // F6
        case 0x40: return 0x62;  // F7
        case 0x41: return 0x64;  // F8
        case 0x42: return 0x65;  // F9
        case 0x43: return 0x6D;  // F10
        case 0x44: return 0x67;  // F11
        case 0x45: return 0x6F;  // F12
        case 0x46: return 0x69;  // F13
        case 0x47: return 0x6B;  // F14
        case 0x48: return 0x71;  // F15
        case 0x49: return 0x72;  // help / insert
        case 0x4A: return 0x73;  // home
        case 0x4B: return 0x74;  // page up
        case 0x4C: return 0x75;  // forward delete
        case 0x4D: return 0x77;  // end
        case 0x4E: return 0x79;  // page down
        case 0x4F: return 0x7C;  // right
        case 0x50: return 0x7B;  // left
        case 0x51: return 0x7D;  // down
        case 0x52: return 0x7E;  // up
        case 0x53: return 0x47;  // num lock / clear
        case 0x54: return 0x4B;  // keypad /
        case 0x55: return 0x43;  // keypad *
        case 0x56: return 0x4E;  // keypad -
        case 0x57: return 0x45;  // keypad +
        case 0x58: return 0x4C;  // keypad enter
        case 0x59: return 0x53;  // keypad 1
        case 0x5A: return 0x54;
        case 0x5B: return 0x55;
        case 0x5C: return 0x56;
        case 0x5D: return 0x57;
        case 0x5E: return 0x58;
        case 0x5F: return 0x59;
        case 0x60: return 0x5B;
        case 0x61: return 0x5C;
        case 0x62: return 0x52;  // keypad 0
        case 0x63: return 0x41;  // keypad .
        case 0x64: return 0x0A;  // ISO section
        case 0x67: return 0x51;  // keypad =
        case 0x68: return 0x69;  // F13
        case 0x69: return 0x6B;  // F14
        case 0x6A: return 0x71;  // F15
        case 0x6B: return 0x6A;  // F16
        case 0x6C: return 0x40;  // F17
        case 0x6D: return 0x4F;  // F18
        case 0x6E: return 0x50;  // F19
        case 0x6F: return 0x5A;  // F20
        case 0xE0: return 0x3B;  // left control
        case 0xE1: return 0x38;  // left shift
        case 0xE2: return 0x3A;  // left option
        case 0xE3: return 0x37;  // left command
        case 0xE4: return 0x3E;  // right control
        case 0xE5: return 0x3C;  // right shift
        case 0xE6: return 0x3D;  // right option
        case 0xE7: return 0x36;  // right command
        default: return -1;
    }
}

bool is_modifier_hid(uint32_t hid) { return hid >= 0xE0 && hid <= 0xE7; }

CGEventFlags flags_for(uint8_t mods) {
    CGEventFlags flags = 0;
    if (mods & emboss::ModShift) flags |= kCGEventFlagMaskShift;
    if (mods & emboss::ModCtrl) flags |= kCGEventFlagMaskControl;
    if (mods & emboss::ModAlt) flags |= kCGEventFlagMaskAlternate;
    if (mods & emboss::ModSuper) flags |= kCGEventFlagMaskCommand;
    return flags;
}

int host_scale() {
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(CGMainDisplayID());
    if (!mode) return 1;
    const int points = int(CGDisplayModeGetWidth(mode));
    const int pixels = int(CGDisplayModeGetPixelWidth(mode));
    CFRelease(mode);
    return (points > 0 && pixels > points) ? 2 : 1;
}

bool get_ax_frame(AXUIElementRef window, CGRect& out) {
    CFTypeRef posValue = nullptr;
    CFTypeRef sizeValue = nullptr;
    if (AXUIElementCopyAttributeValue(window, kAXPositionAttribute, &posValue) != kAXErrorSuccess ||
        AXUIElementCopyAttributeValue(window, kAXSizeAttribute, &sizeValue) != kAXErrorSuccess) {
        if (posValue) CFRelease(posValue);
        if (sizeValue) CFRelease(sizeValue);
        return false;
    }
    CGPoint position{};
    CGSize size{};
    const bool ok =
        AXValueGetValue((AXValueRef)posValue, (AXValueType)kAXValueCGPointType, &position) &&
        AXValueGetValue((AXValueRef)sizeValue, (AXValueType)kAXValueCGSizeType, &size);
    CFRelease(posValue);
    CFRelease(sizeValue);
    if (!ok) return false;
    out = CGRectMake(position.x, position.y, size.width, size.height);
    return true;
}

bool set_ax_size(AXUIElementRef window, CGSize size) {
    AXValueRef sizeValue = AXValueCreate((AXValueType)kAXValueCGSizeType, &size);
    if (!sizeValue) return false;
    const AXError result = AXUIElementSetAttributeValue(window, kAXSizeAttribute, sizeValue);
    CFRelease(sizeValue);
    return result == kAXErrorSuccess;
}

bool set_ax_position(AXUIElementRef window, CGPoint position) {
    AXValueRef posValue = AXValueCreate((AXValueType)kAXValueCGPointType, &position);
    if (!posValue) return false;
    const AXError result = AXUIElementSetAttributeValue(window, kAXPositionAttribute, posValue);
    CFRelease(posValue);
    return result == kAXErrorSuccess;
}

bool set_ax_frame(AXUIElementRef window, CGRect frame) {
    return set_ax_size(window, frame.size) && set_ax_position(window, frame.origin);
}

struct WindowCandidate {
    uint32_t windowID = 0;
    pid_t pid = 0;
    CGRect frame = CGRectZero;
    double area = 0;
    bool onScreen = false;
};

bool candidate_precedes(const WindowCandidate& a, const WindowCandidate& b) {
    const bool aMain = a.frame.size.width >= 200 && a.frame.size.height >= 150;
    const bool bMain = b.frame.size.width >= 200 && b.frame.size.height >= 150;
    if (aMain != bMain) return aMain;
    if (a.onScreen != b.onScreen) return a.onScreen;
    return a.area > b.area;
}

void sort_window_candidates(std::vector<WindowCandidate>& candidates) {
    std::stable_sort(candidates.begin(), candidates.end(), candidate_precedes);
}

std::unordered_set<uint32_t> snapshot_window_ids() {
    std::unordered_set<uint32_t> ids;
    NSArray* windows = CFBridgingRelease(
        CGWindowListCopyWindowInfo(kCGWindowListOptionAll, kCGNullWindowID));
    for (NSDictionary* info in windows) {
        ids.insert(uint32_t([info[(id)kCGWindowNumber] unsignedIntValue]));
    }
    return ids;
}

bool owner_matches_app(pid_t ownerPid, pid_t launchedPid, NSString* bundleID, NSString* appName) {
    if (ownerPid == launchedPid) return true;
    NSRunningApplication* app =
        [NSRunningApplication runningApplicationWithProcessIdentifier:ownerPid];
    if (!app) return false;
    if (bundleID.length > 0 && [app.bundleIdentifier isEqualToString:bundleID]) return true;
    if (appName.length > 0 && [app.localizedName isEqualToString:appName]) return true;
    return false;
}

std::unordered_set<pid_t> running_pids_for_bundle(NSString* bundleID) {
    std::unordered_set<pid_t> pids;
    if (bundleID.length == 0) return pids;
    for (NSRunningApplication* app in [[NSWorkspace sharedWorkspace] runningApplications]) {
        if ([app.bundleIdentifier isEqualToString:bundleID]) pids.insert(app.processIdentifier);
    }
    return pids;
}

// Some apps (Chrome, Firefox, Electron single-instance apps) hand a launch to an
// already-running process and exit. The returned windows then belong to that older
// PID. Collect new windows of the target app instead of assuming they belong to the
// process NSWorkspace returned. Chrome also creates several small internal windows;
// the caller filters them out by asking Accessibility which one is a real AX window.
void collect_new_windows(pid_t launchedPid, NSString* bundleID, NSString* appName,
                         const std::unordered_set<uint32_t>& before,
                         std::vector<WindowCandidate>& out) {
    NSArray* windows = CFBridgingRelease(
        CGWindowListCopyWindowInfo(kCGWindowListOptionAll, kCGNullWindowID));
    out.clear();
    for (NSDictionary* info in windows) {
        if ([info[(id)kCGWindowLayer] intValue] != 0) continue;
        if ([info[(id)kCGWindowAlpha] doubleValue] < 0.01) continue;
        const uint32_t windowID = uint32_t([info[(id)kCGWindowNumber] unsignedIntValue]);
        if (before.count(windowID)) continue;
        CGRect bounds = CGRectZero;
        if (!CGRectMakeWithDictionaryRepresentation(
                (__bridge CFDictionaryRef)info[(id)kCGWindowBounds], &bounds)) {
            continue;
        }
        if (bounds.size.width < 60 || bounds.size.height < 40) continue;
        const pid_t ownerPid = pid_t([info[(id)kCGWindowOwnerPID] intValue]);
        if (!owner_matches_app(ownerPid, launchedPid, bundleID, appName)) continue;
        WindowCandidate candidate;
        candidate.windowID = windowID;
        candidate.pid = ownerPid;
        candidate.frame = bounds;
        candidate.area = bounds.size.width * bounds.size.height;
        candidate.onScreen = [info[(id)kCGWindowIsOnscreen] boolValue];
        out.push_back(candidate);
    }
    sort_window_candidates(out);
}

bool close_ax_window(AXUIElementRef window) {
    if (!window) return false;
    CFTypeRef closeButton = nullptr;
    if (AXUIElementCopyAttributeValue(window, kAXCloseButtonAttribute, &closeButton) !=
            kAXErrorSuccess ||
        !closeButton) {
        return false;
    }
    const AXError result = AXUIElementPerformAction((AXUIElementRef)closeButton, kAXPressAction);
    CFRelease(closeButton);
    return result == kAXErrorSuccess;
}

bool window_is_on_screen(uint32_t windowID) {
    NSArray* windows = CFBridgingRelease(
        CGWindowListCopyWindowInfo(kCGWindowListOptionIncludingWindow, windowID));
    for (NSDictionary* info in windows) {
        if (uint32_t([info[(id)kCGWindowNumber] unsignedIntValue]) == windowID) {
            return [info[(id)kCGWindowIsOnscreen] boolValue];
        }
    }
    return false;
}

// Chromium/Electron only expose the full tree when this private-ish attribute is set,
// and a window can appear in kAXMainWindow/kAXFocusedWindow before it is listed in
// kAXWindows. Check all three, like the reference macOS implementation does.
void collect_ax_window_refs(AXUIElementRef app, std::vector<AXUIElementRef>& out) {
    CFStringRef attributes[] = {
        kAXWindowsAttribute,
        kAXMainWindowAttribute,
        kAXFocusedWindowAttribute,
    };
    for (CFStringRef attribute : attributes) {
        CFTypeRef value = nullptr;
        if (AXUIElementCopyAttributeValue(app, attribute, &value) != kAXErrorSuccess || !value) {
            continue;
        }
        if (CFGetTypeID(value) == CFArrayGetTypeID()) {
            CFArrayRef array = (CFArrayRef)value;
            for (CFIndex i = 0; i < CFArrayGetCount(array); ++i) {
                CFTypeRef item = CFArrayGetValueAtIndex(array, i);
                if (CFGetTypeID(item) == AXUIElementGetTypeID()) {
                    AXUIElementRef window = (AXUIElementRef)item;
                    CFRetain(window);
                    out.push_back(window);
                }
            }
        } else if (CFGetTypeID(value) == AXUIElementGetTypeID()) {
            AXUIElementRef window = (AXUIElementRef)value;
            CFRetain(window);
            out.push_back(window);
        }
        CFRelease(value);
    }
}

AXUIElementRef find_ax_window(pid_t pid, uint32_t windowID) {
    AXUIElementRef app = AXUIElementCreateApplication(pid);
    if (!app) return nullptr;
    (void)AXUIElementSetMessagingTimeout(app, 0.5f);
    (void)AXUIElementSetAttributeValue(app, CFSTR("AXManualAccessibility"), kCFBooleanTrue);
    std::vector<AXUIElementRef> windows;
    collect_ax_window_refs(app, windows);
    AXUIElementRef found = nullptr;
    for (AXUIElementRef window : windows) {
        if (!found && emboss::mac::ax_window_id((void*)window) == windowID) {
            // Transfer the reference held by collect_ax_window_refs() to the caller.
            found = window;
        } else {
            CFRelease(window);
        }
    }
    CFRelease(app);
    if (found) (void)AXUIElementSetMessagingTimeout(found, 0.25f);
    return found;
}

// Fallback discovery for apps whose real browser window is not among the CGWindow
// candidates (or appears later): ask Accessibility for new windows of the candidate
// processes. A window is only accepted if its CGWindowID was not present before launch.
void collect_ax_new_windows(pid_t pid, const std::unordered_set<uint32_t>& before,
                            std::vector<WindowCandidate>& out) {
    AXUIElementRef app = AXUIElementCreateApplication(pid);
    if (!app) return;
    (void)AXUIElementSetMessagingTimeout(app, 0.5f);
    (void)AXUIElementSetAttributeValue(app, CFSTR("AXManualAccessibility"), kCFBooleanTrue);
    std::vector<AXUIElementRef> windows;
    collect_ax_window_refs(app, windows);
    for (AXUIElementRef window : windows) {
        const uint32_t windowID = emboss::mac::ax_window_id((void*)window);
        if (windowID == 0 || before.count(windowID)) {
            CFRelease(window);
            continue;
        }
        bool duplicate = false;
        for (const WindowCandidate& candidate : out) {
            if (candidate.windowID == windowID && candidate.pid == pid) {
                duplicate = true;
                break;
            }
        }
        CGRect frame = CGRectZero;
        if (!duplicate && get_ax_frame(window, frame) && frame.size.width >= 60 &&
            frame.size.height >= 40) {
            WindowCandidate candidate;
            candidate.windowID = windowID;
            candidate.pid = pid;
            candidate.frame = frame;
            candidate.area = frame.size.width * frame.size.height;
            out.push_back(candidate);
        }
        CFRelease(window);
    }
    CFRelease(app);
    sort_window_candidates(out);
}

SCShareableContent* fetch_shareable_content(std::string& error) {
    dispatch_semaphore_t semaphore = dispatch_semaphore_create(0);
    __block SCShareableContent* content = nil;
    __block NSError* failure = nil;
    [SCShareableContent
        getShareableContentExcludingDesktopWindows:NO
                               onScreenWindowsOnly:NO
                                 completionHandler:^(SCShareableContent* value, NSError* err) {
                                     content = value;
                                     failure = err;
                                     dispatch_semaphore_signal(semaphore);
                                 }];
    if (!wait_semaphore(semaphore, 10.0)) {
        error = "timed out waiting for ScreenCaptureKit shareable content";
        return nil;
    }
    if (failure || !content) {
        error = "ScreenCaptureKit: " + ns_error(failure);
        return nil;
    }
    return content;
}


}  // namespace

namespace emboss {
namespace {

// ---------------------------------------------------------------------------
// Session
// ---------------------------------------------------------------------------

class MacSession final : public IAppSession {
public:
    MacSession(AppSpec spec, SessionCallbacks callbacks)
        : spec_(std::move(spec)), callbacks_(std::move(callbacks)) {}

    ~MacSession() override { stop(); }

    void start() override {
        auto fail = [this](std::string message) {
            if (!stopping_) {
                log_line("backend start failed: %s", message.c_str());
                if (callbacks_.on_error) callbacks_.on_error(std::move(message));
            }
        };
        if (running_) return;
        running_ = true;
        std::string error;

        if (viewport_.width <= 0 || viewport_.height <= 0) {
            fail("invalid viewport");
            return;
        }
        if (!mac::accessibility_trusted()) {
            prompt_accessibility();
            fail("Accessibility permission is required: enable emboss or its host terminal in "
                 "System Settings > Privacy & Security > Accessibility, then run emboss again");
            return;
        }
        if (!mac::screen_capture_allowed()) {
            (void)CGRequestScreenCaptureAccess();
            if (!mac::screen_capture_allowed()) {
                fail("Screen Recording permission is required: enable emboss or its host terminal "
                     "in System Settings > Privacy & Security > Screen Recording, then run emboss "
                     "again");
                return;
            }
        }

        @autoreleasepool {
            (void)[NSApplication sharedApplication];
            [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        }
        scale_ = host_scale();
        log_line("backend start viewport=%dx%d px scale=%d", viewport_.width, viewport_.height,
                 scale_);
        if (!create_display(std::string(), error) || !launch_app(error) || !pin_window(error) ||
            !start_capture(error)) {
            fail(error);
            return;
        }
        monitor_ = std::thread([this]() { monitor_loop(); });
    }

    void set_viewport(Viewport viewport) override {
        if (viewport.width <= 0 || viewport.height <= 0) return;
        viewport_ = viewport;
        if (!running_ || stopping_ || !has_display()) return;
        std::string error;
        if (!resize_session(error)) {
            if (callbacks_.on_error) callbacks_.on_error(std::move(error));
        }
    }

    void dispatch(const InputEvent& event) override {
        if (stopping_ || !running_ || windowID_ == 0) return;
        std::lock_guard<std::mutex> lock(inputMutex_);
        if (std::holds_alternative<KeyEvent>(event)) {
            dispatch_key(std::get<KeyEvent>(event));
        } else {
            dispatch_pointer(std::get<PointerEvent>(event));
        }
    }

    void stop() override {
        if (stopped_) return;
        stopped_ = true;
        stopping_ = true;
        if (monitor_.joinable()) monitor_.join();
        if (capture_) {
            [capture_ stop];
            capture_ = nil;
        }
        if (app_ || launchedApp_ || adopted_) {
            // An adopted window belongs to an already-running app. Do not terminate
            // that app (it may own other windows); close only the window this launch
            // caused to appear.
            if (adopted_) {
                if (!axWindow_ && pid_ > 0 && windowID_ != 0) {
                    axWindow_ = find_ax_window(pid_, windowID_);
                }
                if (axWindow_) (void)close_ax_window(axWindow_);
            }
            // Only terminate a process this launch actually created. A single-instance
            // app can return a pre-existing NSRunningApplication; terminating that would
            // close the user's other windows.
            if (launchedApp_ && preExistingPids_.count(launchedPid_) == 0) {
                [launchedApp_ terminate];
            }
            app_ = nil;
            launchedApp_ = nil;
        }
        if (axWindow_) {
            CFRelease(axWindow_);
            axWindow_ = nullptr;
        }
        if (axApp_) {
            CFRelease(axApp_);
            axApp_ = nullptr;
        }
        if (sharedDisplay_) {
            sharedDisplay_->release();
            sharedDisplay_.reset();
        }
        useSharedDisplay_ = false;
        display_.destroy();
        running_ = false;
    }

private:
    bool has_display() const {
        return useSharedDisplay_ ? (sharedDisplay_ && sharedDisplay_->valid()) : display_.valid();
    }

    uint32_t current_display_id() const {
        if (useSharedDisplay_) return sharedDisplay_ ? sharedDisplay_->display_id() : 0;
        return display_.display_id();
    }

    CGRect current_display_bounds() const {
        if (useSharedDisplay_) {
            return sharedDisplay_ ? mac::display_bounds(sharedDisplay_->display_id()) : CGRectZero;
        }
        return display_.bounds();
    }

    bool create_display(const std::string&, std::string& error) {
        const int paneW = int(std::ceil(double(viewport_.width) / scale_));
        const int paneH = int(std::ceil(double(viewport_.height) / scale_));

        std::string sharedError;
        auto shared = std::make_unique<SharedDisplayClient>();
        if (shared->acquire(scale_, paneW, paneH, sharedError)) {
            sharedDisplay_ = std::move(shared);
            useSharedDisplay_ = true;
            const CGRect bounds = current_display_bounds();
            log_line("shared display ready id=%u panePoints=%dx%d displayBounds=%.0f,%.0f "
                     "%.0fx%.0f",
                     current_display_id(), paneW, paneH, bounds.origin.x, bounds.origin.y,
                     bounds.size.width, bounds.size.height);
            return true;
        }
        log_line("shared display unavailable (%s); falling back to a dedicated display",
                 sharedError.c_str());

        // Dedicated fallback: used when the shared service is unavailable or the
        // pane is larger than the shared display. CGVirtualDisplay rejects modes
        // smaller than 800x600 logical at 2x and 320x240 at 1x.
        const int minW = scale_ == 2 ? 800 : 320;
        const int minH = scale_ == 2 ? 600 : 240;
        const int displayW = std::max(paneW, minW);
        const int displayH = std::max(paneH + kTopPad, minH);
        if (!display_.create(displayW, displayH, scale_, error)) return false;
        sharedDisplay_.reset();
        useSharedDisplay_ = false;
        const CGRect bounds = display_.bounds();
        log_line("dedicated display ready id=%u panePoints=%dx%d displayBounds=%.0f,%.0f "
                 "%.0fx%.0f",
                 display_.display_id(), paneW, paneH, bounds.origin.x, bounds.origin.y,
                 bounds.size.width, bounds.size.height);
        return true;
    }

    bool launch_app(std::string& error) {
        NSURL* url = nil;
        NSString* target = ns_string(spec_.target);
        if (target.length == 0) {
            error = "empty application name";
            return false;
        }
        if ([target hasPrefix:@"/"] || [target containsString:@".app"]) {
            url = [NSURL fileURLWithPath:target];
        } else {
            url = [[NSWorkspace sharedWorkspace] URLForApplicationWithBundleIdentifier:target];
            if (!url) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
                NSString* path = [[NSWorkspace sharedWorkspace] fullPathForApplication:target];
#pragma clang diagnostic pop
                if (path) url = [NSURL fileURLWithPath:path];
            }
        }
        if (!url || ![[NSFileManager defaultManager] fileExistsAtPath:url.path]) {
            error = "application not found: " + spec_.target;
            return false;
        }
        NSBundle* bundle = [NSBundle bundleWithURL:url];
        NSString* targetBundleID = bundle.bundleIdentifier;
        NSString* targetName = bundle.localizedInfoDictionary[@"CFBundleName"];
        if (targetName.length == 0) targetName = bundle.infoDictionary[@"CFBundleName"];
        if (targetName.length == 0) {
            targetName = url.lastPathComponent.stringByDeletingPathExtension;
        }
        preExistingPids_ = running_pids_for_bundle(targetBundleID);
        log_line("launch target='%s' bundle=%s name=%s existingPids=%zu", spec_.target.c_str(),
                 targetBundleID ? targetBundleID.UTF8String : "(nil)",
                 targetName ? targetName.UTF8String : "(nil)", preExistingPids_.size());
        // Record every window before launch. Apps that are single-instance delegate
        // the open request to an existing process and exit, so the window is new but
        // its PID is not the PID returned by NSWorkspace.
        windowsBefore_ = snapshot_window_ids();
        NSMutableArray<NSString*>* arguments = [NSMutableArray array];
        for (const std::string& arg : spec_.args) [arguments addObject:ns_string(arg)];
        if (arguments.count == 0 && targetBundleID.length > 0) {
            // Chromium-family browsers enforce a per-profile single instance. With no
            // arguments a launch can merely focus an existing window; ask for a new
            // window so the handoff still produces something we can adopt.
            static NSArray<NSString*>* const kNewWindowOnLaunch = @[
                @"com.google.Chrome", @"com.google.Chrome.beta", @"com.google.Chrome.dev",
                @"com.google.Chrome.canary", @"org.chromium.Chromium",
                @"com.microsoft.edgemac", @"com.brave.Browser"
            ];
            if ([kNewWindowOnLaunch containsObject:targetBundleID]) {
                [arguments addObject:@"--new-window"];
            }
        }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        NSDictionary* configuration = @{
            NSWorkspaceLaunchConfigurationArguments : arguments
        };
        NSError* launchError = nil;
        NSRunningApplication* launched =
            [[NSWorkspace sharedWorkspace] launchApplicationAtURL:url
                                                           options:NSWorkspaceLaunchNewInstance |
                                                                   NSWorkspaceLaunchWithoutActivation
                                                     configuration:configuration
                                                             error:&launchError];
#pragma clang diagnostic pop
        if (!launched) {
            error = "could not launch " + spec_.target + ": " + ns_error(launchError);
            return false;
        }
        launchedApp_ = launched;
        app_ = launched;
        pid_ = launched.processIdentifier;
        launchedPid_ = launched.processIdentifier;
        log_line("launched pid=%d args=%lu", int(launchedPid_),
                 (unsigned long)arguments.count);
        if (pid_ <= 0) {
            error = "launched application has no process";
            return false;
        }

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        bool sawCandidate = false;
        auto settleDeadline = deadline;
        std::vector<WindowCandidate> windows;
        while (std::chrono::steady_clock::now() < deadline) {
            collect_new_windows(launchedPid_, targetBundleID, targetName, windowsBefore_,
                                windows);
            const auto now = std::chrono::steady_clock::now();
            if (!windows.empty()) {
                if (!sawCandidate) {
                    sawCandidate = true;
                    settleDeadline = std::min(deadline, now + std::chrono::milliseconds(2000));
                }
                bool looksLikeMainWindow = false;
                for (const WindowCandidate& candidate : windows) {
                    if (candidate.frame.size.width >= 200 && candidate.frame.size.height >= 150) {
                        looksLikeMainWindow = true;
                        break;
                    }
                }
                if (looksLikeMainWindow || now >= settleDeadline) break;
            }
            usleep(50 * 1000);
        }
        if (windows.empty()) {
            error = "the application did not open a new window";
            if (launched.terminated) {
                error += " (the launched process exited; it may have handed the request to an "
                         "already-running instance that did not open a new window)";
            }
            return false;
        }
        candidates_ = std::move(windows);
        log_line("launch candidates=%zu first pid=%d wid=%u frame=%.0f,%.0f %.0fx%.0f adopted=%d",
                 candidates_.size(), int(candidates_.front().pid),
                 candidates_.front().windowID, candidates_.front().frame.origin.x,
                 candidates_.front().frame.origin.y, candidates_.front().frame.size.width,
                 candidates_.front().frame.size.height,
                 ((candidates_.front().pid != launchedPid_) ||
                  preExistingPids_.count(candidates_.front().pid) > 0)
                     ? 1
                     : 0);
        // Provisional target for cleanup; pin_window() verifies each candidate through
        // Accessibility and may select another one (Chrome creates internal windows too).
        windowID_ = candidates_.front().windowID;
        windowFrame_ = candidates_.front().frame;
        pid_ = candidates_.front().pid;
        adopted_ = (pid_ != launchedPid_) || preExistingPids_.count(pid_) > 0;
        if (adopted_) {
            app_ = [NSRunningApplication runningApplicationWithProcessIdentifier:pid_];
        }
        return true;
    }

    // Fits the window into the pane. Resizable windows are enlarged to fill it;
    // fixed-size windows (Calculator, dialogs, etc.) keep their size and are centred.
    // Only position is required to succeed, so a window that refuses AXSize still works.
    bool place_window(AXUIElementRef axWindow, uint32_t windowID, CGRect& actualOut,
                      std::string& error) const {
        const double paneW = double(viewport_.width) / scale_;
        const double paneH = double(viewport_.height) / scale_;
        const CGRect displayBounds = current_display_bounds();
        if (displayBounds.size.width <= 0 || displayBounds.size.height <= 0) {
            error = "the virtual display has no usable bounds";
            return false;
        }
        CGRect current = CGRectZero;
        if (!get_ax_frame(axWindow, current) || current.size.width <= 0 ||
            current.size.height <= 0) {
            error = "could not read the window frame through Accessibility";
            return false;
        }
        const auto closeEnough = [](double a, double b) { return std::abs(a - b) <= 3.0; };
        bool fullSize =
            closeEnough(current.size.width, paneW) && closeEnough(current.size.height, paneH);
        if (!fullSize) {
            if (set_ax_size(axWindow, CGSizeMake(paneW, paneH))) {
                const auto sizeDeadline =
                    std::chrono::steady_clock::now() + std::chrono::milliseconds(350);
                while (std::chrono::steady_clock::now() < sizeDeadline) {
                    usleep(10 * 1000);
                    CGRect test = CGRectZero;
                    if (!get_ax_frame(axWindow, test)) break;
                    if (closeEnough(test.size.width, paneW) &&
                        closeEnough(test.size.height, paneH)) {
                        current = test;
                        fullSize = true;
                        break;
                    }
                }
            }
            if (!fullSize) {
                // The app refused AXSize (or constrained it): use its real size, centred.
                CGRect test = CGRectZero;
                if (get_ax_frame(axWindow, test) && test.size.width > 0 &&
                    test.size.height > 0) {
                    current = test;
                }
            }
        }
        const double winW = current.size.width;
        const double winH = current.size.height;
        const double x = displayBounds.origin.x + std::max(0.0, (paneW - winW) / 2.0);
        const double y =
            displayBounds.origin.y + kTopPad + std::max(0.0, (paneH - winH) / 2.0);
        if (!set_ax_position(axWindow, CGPointMake(x, y))) {
            error = "the window refused to move to the private display";
            return false;
        }
        CGRect actual = CGRectZero;
        bool onDisplay = false;
        bool atTarget = false;
        for (int i = 0; i < 40; ++i) {
            actual = mac::window_bounds(windowID);
            onDisplay =
                actual.size.width > 0 && actual.origin.x >= displayBounds.origin.x - 2 &&
                actual.origin.y >= displayBounds.origin.y - 2 &&
                actual.origin.x < displayBounds.origin.x + displayBounds.size.width &&
                actual.origin.y < displayBounds.origin.y + displayBounds.size.height;
            atTarget = onDisplay && std::abs(actual.origin.x - x) <= 2.0 &&
                       std::abs(actual.origin.y - y) <= 2.0;
            if (atTarget) break;
            usleep(15 * 1000);
        }
        if (!onDisplay) {
            error = "the window did not move to the private display";
            return false;
        }
        actualOut = actual;
        return true;
    }

    // The window is supposed to stay exactly at windowFrame_. Synthetic mouse events
    // can still start an AppKit window drag on the title bar or a resize on an edge.
    // Undo that after every pointer event so the window cannot escape the pane.
    void enforce_window_frame() {
        if (!axWindow_ || windowID_ == 0) return;
        const CGRect actual = mac::window_bounds(windowID_);
        if (actual.size.width <= 0 || actual.size.height <= 0) return;
        constexpr double eps = 1.5;
        const bool moved = std::abs(actual.origin.x - windowFrame_.origin.x) > eps ||
                           std::abs(actual.origin.y - windowFrame_.origin.y) > eps;
        const bool resized = std::abs(actual.size.width - windowFrame_.size.width) > eps ||
                             std::abs(actual.size.height - windowFrame_.size.height) > eps;
        if (!moved && !resized) return;
        if (resized) (void)set_ax_size(axWindow_, windowFrame_.size);
        (void)set_ax_position(axWindow_, windowFrame_.origin);
        if (!repin_logged_) {
            repin_logged_ = true;
            log_line("window escaped pane (%.0f,%.0f %.0fx%.0f); restored to %.0f,%.0f %.0fx%.0f",
                     actual.origin.x, actual.origin.y, actual.size.width, actual.size.height,
                     windowFrame_.origin.x, windowFrame_.origin.y, windowFrame_.size.width,
                     windowFrame_.size.height);
        }
    }

    void update_capture_geometry() {
        const CGRect displayBounds = current_display_bounds();
        const double paneW = double(viewport_.width) / scale_;
        const double paneH = double(viewport_.height) / scale_;
        captureOriginGlobal_ =
            CGPointMake(displayBounds.origin.x, displayBounds.origin.y + kTopPad);
        captureSizePoints_ = CGSizeMake(paneW, paneH);
    }

    bool pin_window(std::string& error) {
        if (!mac::accessibility_trusted()) {
            // Ask macOS to show its standard prompt (and add the responsible app to the list).
            prompt_accessibility();
            error = "Accessibility permission is required: enable emboss or its host terminal in "
                    "System Settings > Privacy & Security > Accessibility, then run emboss again";
            return false;
        }
        std::string lastError;
        bool sawAxCandidate = false;
        for (int attempt = 0; attempt < 40; ++attempt) {
            std::vector<WindowCandidate> all = candidates_;
            std::unordered_set<pid_t> candidatePids;
            for (const WindowCandidate& candidate : candidates_) {
                candidatePids.insert(candidate.pid);
            }
            candidatePids.insert(launchedPid_);
            for (pid_t pid : candidatePids) {
                collect_ax_new_windows(pid, windowsBefore_, all);
            }
            sort_window_candidates(all);

            for (const WindowCandidate& candidate : all) {
                AXUIElementRef axWindow = find_ax_window(candidate.pid, candidate.windowID);
                if (!axWindow) continue;
                sawAxCandidate = true;
                CGRect actual = CGRectZero;
                std::string placementError;
                if (!place_window(axWindow, candidate.windowID, actual, placementError)) {
                    lastError = placementError;
                    CFRelease(axWindow);
                    continue;
                }
                AXUIElementRef axApp = AXUIElementCreateApplication(candidate.pid);
                if (!axApp) {
                    CFRelease(axWindow);
                    continue;
                }
                (void)AXUIElementSetMessagingTimeout(axApp, 0.5f);
                (void)AXUIElementSetAttributeValue(axApp, CFSTR("AXManualAccessibility"),
                                                   kCFBooleanTrue);
                if (axWindow_) CFRelease(axWindow_);
                if (axApp_) CFRelease(axApp_);
                axApp_ = axApp;
                axWindow_ = axWindow;
                windowID_ = candidate.windowID;
                windowFrame_ = actual;
                pid_ = candidate.pid;
                adopted_ = (pid_ != launchedPid_) || preExistingPids_.count(pid_) > 0;
                if (adopted_) {
                    app_ = [NSRunningApplication runningApplicationWithProcessIdentifier:pid_];
                } else {
                    app_ = launchedApp_;
                }
                update_capture_geometry();
                log_line("pinned attempt=%d pid=%d wid=%u window=%.0f,%.0f %.0fx%.0f adopted=%d",
                         attempt, int(pid_), windowID_, windowFrame_.origin.x,
                         windowFrame_.origin.y, windowFrame_.size.width,
                         windowFrame_.size.height, adopted_ ? 1 : 0);
                // A window created by a hidden/single-instance app may not be on screen
                // until the app is unhidden. This does not activate it (the terminal stays
                // the foreground app); it only makes the window renderable on our display.
                if (app_) [app_ unhide];
                bool onScreen = false;
                for (int i = 0; i < 50; ++i) {
                    onScreen = window_is_on_screen(windowID_);
                    if (onScreen) break;
                    usleep(20 * 1000);
                }
                log_line("window onscreen after unhide=%d", onScreen ? 1 : 0);
                mac::silent_activate(pid_, windowID_, windowFrame_);
                return true;
            }
            usleep(150 * 1000);  // give a starting app time to make its Accessibility windows ready
        }
        error = "could not find a controllable application window";
        error += " (" + std::to_string(candidates_.size()) + " CG candidate" +
                 (candidates_.size() == 1 ? "" : "s") +
                 (sawAxCandidate ? ", Accessibility windows appeared but none could be moved"
                                 : ", no matching Accessibility window") +
                 ")";
        if (!lastError.empty()) error += ": " + lastError;
        return false;
    }

    bool start_capture(std::string& error) {
        if (!mac::screen_capture_allowed()) {
            // Trigger the system consent prompt/onboarding if it has not been shown yet.
            (void)CGRequestScreenCaptureAccess();
        }
        SCShareableContent* content = fetch_shareable_content(error);
        if (!content) {
            if (!mac::screen_capture_allowed()) {
                error += ": grant Screen Recording permission to emboss or its host terminal "
                         "(System Settings > Privacy & Security > Screen Recording)";
            }
            return false;
        }
        SCDisplay* targetDisplay = nil;
        for (SCDisplay* display in content.displays) {
            if (display.displayID == current_display_id()) {
                targetDisplay = display;
                break;
            }
        }
        if (!targetDisplay) {
            error = "ScreenCaptureKit did not expose the virtual display";
            return false;
        }
        // Allow-list only this session's application. On the shared display several
        // apps' windows overlap at the same origin; including only our own windows
        // gives each session its own view without a region allocator.
        NSMutableArray<SCRunningApplication*>* included = [NSMutableArray array];
        SCRunningApplication* targetApp = nil;
        for (SCRunningApplication* application in content.applications) {
            if (application.processID == pid_) {
                targetApp = application;
                [included addObject:application];
            } else if (!useSharedDisplay_ &&
                       ([application.applicationName
                            isEqualToString:@"Open and Save Panel Service"] ||
                        [application.bundleIdentifier
                            isEqualToString:@"com.apple.appkit.xpc.openAndSavePanelService"])) {
                // On a dedicated display only this app exists, so system panels are
                // safe to include. On the shared display they cannot be attributed
                // to one session and are left out.
                [included addObject:application];
            }
        }
        if (!targetApp) {
            error = "ScreenCaptureKit did not expose the target application";
            return false;
        }
        SCContentFilter* filter = [[SCContentFilter alloc] initWithDisplay:targetDisplay
                                                      includingApplications:included
                                                         exceptingWindows:@[]];
        const CGRect rect = capture_rect();
        log_line("capture start display=%u sourceRect=%.1f,%.1f %.1fx%.1f output=%dx%d "
                 "includedApps=%lu mode=%s fps=%d",
                 current_display_id(), rect.origin.x, rect.origin.y, rect.size.width,
                 rect.size.height, viewport_.width, viewport_.height,
                 (unsigned long)included.count, useSharedDisplay_ ? "shared" : "dedicated",
                 kRefreshHz);
        auto frameCallback = [this](Frame&& frame) {
            if (!stopping_ && callbacks_.on_frame) callbacks_.on_frame(std::move(frame));
        };
        auto errorCallback = [this](std::string message) {
            if (!stopping_ && callbacks_.on_error) callbacks_.on_error(std::move(message));
        };
        capture_ = [[EmbossCapture alloc] initWithFrameCallback:std::move(frameCallback)
                                                errorCallback:std::move(errorCallback)];
        NSString* captureError = nil;
        if (![capture_ startWithFilter:filter
                            sourceRect:capture_rect()
                                 width:viewport_.width
                                height:viewport_.height
                                   fps:kRefreshHz
                                 error:&captureError]) {
            error = "ScreenCaptureKit: " +
                    std::string(captureError ? captureError.UTF8String : "start failed");
            if (!mac::screen_capture_allowed()) {
                error += ": grant Screen Recording permission to emboss or its host terminal "
                         "(System Settings > Privacy & Security > Screen Recording)";
            }
            return false;
        }
        log_line("capture started");
        return true;
    }

    CGRect capture_rect() const {
        const double paneW = double(viewport_.width) / scale_;
        const double paneH = double(viewport_.height) / scale_;
        return CGRectMake(0, kTopPad, paneW, paneH);
    }

    bool resize_session(std::string& error) {
        if (!axWindow_) {
            error = "there is no application window to resize";
            return false;
        }
        if (useSharedDisplay_) {
            const CGRect displayBounds = current_display_bounds();
            const double neededWidth = std::ceil(double(viewport_.width) / scale_);
            const double neededHeight = std::ceil(double(viewport_.height) / scale_) + kTopPad;
            if (neededWidth > displayBounds.size.width + 1 ||
                neededHeight > displayBounds.size.height + 1) {
                error = "terminal pane is larger than the shared virtual display";
                return false;
            }
        } else {
            const int minW = scale_ == 2 ? 800 : 320;
            const int minH = scale_ == 2 ? 600 : 240;
            const int displayW =
                std::max(int(std::ceil(double(viewport_.width) / scale_)), minW);
            const int displayH =
                std::max(int(std::ceil(double(viewport_.height) / scale_)) + kTopPad, minH);
            if (!display_.reconfigure(displayW, displayH, scale_)) {
                error = "could not resize the virtual display";
                return false;
            }
        }
        CGRect actual = CGRectZero;
        std::string placementError;
        if (!place_window(axWindow_, windowID_, actual, placementError)) {
            error = "could not resize/move the application window";
            if (!placementError.empty()) error += ": " + placementError;
            return false;
        }
        windowFrame_ = actual;
        update_capture_geometry();
        NSString* captureError = nil;
        if (capture_ && ![capture_ updateWithSourceRect:capture_rect()
                                                   width:viewport_.width
                                                  height:viewport_.height
                                                     fps:kRefreshHz
                                                   error:&captureError]) {
            error = "ScreenCaptureKit: " +
                    std::string(captureError ? captureError.UTF8String : "update failed");
            return false;
        }
        log_line("resized to viewport=%dx%d px, window=%.0fx%.0f at %.0f,%.0f",
                 viewport_.width, viewport_.height, windowFrame_.size.width,
                 windowFrame_.size.height, windowFrame_.origin.x, windowFrame_.origin.y);
        return true;
    }

    void monitor_loop() {
        while (!stopping_) {
            usleep(250 * 1000);
            if (stopping_) break;
            if (useSharedDisplay_ && current_display_bounds().size.width <= 0) {
                log_line("shared display disappeared");
                if (callbacks_.on_error) {
                    callbacks_.on_error("the shared virtual display disappeared");
                }
                break;
            }
            bool terminated = false;
            @autoreleasepool {
                terminated = app_ && app_.terminated;
            }
            const CGRect bounds = mac::window_bounds(windowID_);
            if (terminated || bounds.size.width <= 0 || bounds.size.height <= 0) {
                log_line("window/app ended (terminated=%d bounds=%.0fx%.0f)", terminated ? 1 : 0,
                         bounds.size.width, bounds.size.height);
                if (!stopping_ && callbacks_.on_closed) callbacks_.on_closed();
                break;
            }
        }
    }

    CGPoint frame_to_global(const PointerEvent& event) const {
        const double sx = captureSizePoints_.width > 0
                              ? captureSizePoints_.width / double(viewport_.width)
                              : 1.0 / scale_;
        const double sy = captureSizePoints_.height > 0
                              ? captureSizePoints_.height / double(viewport_.height)
                              : 1.0 / scale_;
        return CGPointMake(captureOriginGlobal_.x + event.x * sx,
                           captureOriginGlobal_.y + event.y * sy);
    }

    void dispatch_pointer(const PointerEvent& event) {
        if (event.type == PointerEvent::Type::Scroll) {
            const int dy = int(std::llround(event.dy));
            const int dx = int(std::llround(event.dx));
            if (dx == 0 && dy == 0) return;
            CGEventRef scroll = CGEventCreateScrollWheelEvent(nullptr, kCGScrollEventUnitLine, 2,
                                                              int32_t(dy), int32_t(dx));
            if (!scroll) return;
            CGEventSetFlags(scroll, flags_for(event.mods));
            const CGPoint location = frame_to_global(event);
            CGEventSetLocation(scroll, location);
            mac::set_window_location(scroll, frame_to_local(event));
            mac::set_event_window(scroll, windowID_);
            mac::post_event_to_pid(pid_, scroll);
            CFRelease(scroll);
            return;
        }

        using Type = PointerEvent::Type;
        CGEventType type = kCGEventMouseMoved;
        CGMouseButton cgButton = kCGMouseButtonLeft;
        if (event.type == Type::Move) {
            if (buttons_ & 0x01) {
                type = kCGEventLeftMouseDragged;
                cgButton = kCGMouseButtonLeft;
            } else if (buttons_ & 0x04) {
                type = kCGEventRightMouseDragged;
                cgButton = kCGMouseButtonRight;
            } else if (buttons_ & 0x02) {
                type = kCGEventOtherMouseDragged;
                cgButton = kCGMouseButtonCenter;
            } else {
                type = kCGEventMouseMoved;
            }
        } else if (event.type == Type::Down) {
            if (event.button == 0) {
                type = kCGEventLeftMouseDown;
                cgButton = kCGMouseButtonLeft;
            } else if (event.button == 1) {
                type = kCGEventOtherMouseDown;
                cgButton = kCGMouseButtonCenter;
            } else {
                type = kCGEventRightMouseDown;
                cgButton = kCGMouseButtonRight;
            }
            buttons_ |= uint8_t(1u << event.button);
            repin_logged_ = false;
            mac::mark_active(pid_, windowID_);
        } else {
            if (event.button == 0) {
                type = kCGEventLeftMouseUp;
                cgButton = kCGMouseButtonLeft;
            } else if (event.button == 1) {
                type = kCGEventOtherMouseUp;
                cgButton = kCGMouseButtonCenter;
            } else {
                type = kCGEventRightMouseUp;
                cgButton = kCGMouseButtonRight;
            }
            buttons_ &= uint8_t(~(1u << event.button));
        }

        const CGPoint location = frame_to_global(event);
        CGEventRef mouse = CGEventCreateMouseEvent(nullptr, type, location, cgButton);
        if (!mouse) return;
        CGEventSetFlags(mouse, flags_for(event.mods));
        CGEventSetIntegerValueField(mouse, kCGMouseEventClickState, event.clickCount);
        mac::set_window_location(mouse, frame_to_local(event));
        mac::set_event_window(mouse, windowID_);
        mac::post_event_to_pid(pid_, mouse);
        CFRelease(mouse);
        lastPointerX_ = event.x;
        lastPointerY_ = event.y;
        if (event.type != Type::Move || buttons_ != 0) enforce_window_frame();
    }

    CGPoint frame_to_local(const PointerEvent& event) const {
        const CGPoint global = frame_to_global(event);
        return CGPointMake(global.x - windowFrame_.origin.x, global.y - windowFrame_.origin.y);
    }

    void dispatch_key(const KeyEvent& event) {
        if (event.code == 0) {
            if (event.phase != KeyPhase::Up && !event.text.empty()) {
                post_text(event.text);
            }
            return;
        }
        const int virtualKey = mac_vk_for_hid(event.code);
        if (virtualKey < 0) return;
        const bool down = event.phase != KeyPhase::Up;
        if (down) mac::mark_active(pid_, windowID_);
        CGEventRef key = CGEventCreateKeyboardEvent(nullptr, CGKeyCode(virtualKey), down);
        if (!key) return;
        CGEventSetFlags(key, flags_for(event.mods));
        if (is_modifier_hid(event.code)) CGEventSetType(key, kCGEventFlagsChanged);
        mac::set_event_window(key, windowID_);
        mac::post_event_to_pid(pid_, key);
        CFRelease(key);
    }

    void post_text(const std::string& text) {
        NSString* string = ns_string(text);
        const NSUInteger length = string.length;
        if (length == 0) return;
        std::vector<UniChar> characters(length);
        [string getCharacters:characters.data() range:NSMakeRange(0, length)];
        mac::mark_active(pid_, windowID_);
        for (int i = 0; i < 2; ++i) {
            const bool down = i == 0;
            CGEventRef key = CGEventCreateKeyboardEvent(nullptr, 0, down);
            if (!key) continue;
            CGEventKeyboardSetUnicodeString(key, length, characters.data());
            mac::set_event_window(key, windowID_);
            mac::post_event_to_pid(pid_, key);
            CFRelease(key);
        }
    }

    AppSpec spec_;
    SessionCallbacks callbacks_;
    VirtualDisplay display_;
    std::unique_ptr<SharedDisplayClient> sharedDisplay_;
    bool useSharedDisplay_ = false;
    Viewport viewport_;
    int scale_ = 1;
    NSRunningApplication* app_ = nil;
    NSRunningApplication* launchedApp_ = nil;
    pid_t pid_ = 0;
    pid_t launchedPid_ = 0;
    uint32_t windowID_ = 0;
    CGRect windowFrame_ = CGRectZero;
    CGPoint captureOriginGlobal_ = CGPointZero;
    CGSize captureSizePoints_ = CGSizeZero;
    AXUIElementRef axApp_ = nullptr;
    AXUIElementRef axWindow_ = nullptr;
    EmbossCapture* capture_ = nil;
    std::thread monitor_;
    std::mutex inputMutex_;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> stopped_{false};
    bool running_ = false;
    bool adopted_ = false;
    bool repin_logged_ = false;
    std::vector<WindowCandidate> candidates_;
    std::unordered_set<uint32_t> windowsBefore_;
    std::unordered_set<pid_t> preExistingPids_;
    uint8_t buttons_ = 0;
    int lastPointerX_ = 0;
    int lastPointerY_ = 0;
};

class MacBackend final : public IBackend {
public:
    const char* name() const override { return "macos"; }
    std::unique_ptr<IAppSession> open(const AppSpec& spec,
                                       SessionCallbacks callbacks) override {
        return std::make_unique<MacSession>(spec, std::move(callbacks));
    }
};

}  // namespace

std::unique_ptr<IBackend> make_mac_backend() {
    return std::make_unique<MacBackend>();
}

}  // namespace emboss
