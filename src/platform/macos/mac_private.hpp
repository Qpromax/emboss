#pragma once

#include <CoreGraphics/CoreGraphics.h>

#include <cstdint>

namespace emboss::mac {

bool accessibility_trusted();
bool screen_capture_allowed();

// Fresh WindowServer values (CoreGraphics caches display/geometry data per process).
CGRect display_bounds(uint32_t displayID);
CGRect window_bounds(uint32_t windowID);

void set_event_window(CGEventRef event, uint32_t windowID);
void set_window_location(CGEventRef event, CGPoint windowPoint);
bool post_event_to_pid(int pid, CGEventRef event);

// Make the app believe it is active/key without changing the real foreground app.
void mark_active(int pid, uint32_t windowID);
void silent_activate(int pid, uint32_t windowID, CGRect windowFrame);

uint32_t ax_window_id(void* axWindow);

}  // namespace emboss::mac
