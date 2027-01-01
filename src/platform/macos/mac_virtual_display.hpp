#pragma once

#include "platform/macos/cg_virtual_display.h"

#include <CoreGraphics/CoreGraphics.h>

#include <cstdint>
#include <string>

namespace emboss {

// A process-private, invisible CGVirtualDisplay whose mode exactly covers the
// terminal pane (plus a small top pad). Display mode changes are applied in a
// fresh helper process because a process that has read display modes never sees
// modes added afterwards.
class VirtualDisplay {
public:
    VirtualDisplay();
    ~VirtualDisplay();
    VirtualDisplay(const VirtualDisplay&) = delete;
    VirtualDisplay& operator=(const VirtualDisplay&) = delete;

    bool create(int logicalWidth, int logicalHeight, int scale, std::string& error);
    bool reconfigure(int logicalWidth, int logicalHeight, int scale);
    void destroy();

    bool valid() const;
    uint32_t display_id() const;
    int width() const;
    int height() const;
    CGRect bounds() const;

private:
    bool apply_mode(int logicalWidth, int logicalHeight, int scale);
    bool wait_bounds() const;

    CGVirtualDisplay* display_ = nil;
    uint32_t displayID_ = 0;
    int logicalWidth_ = 0;
    int logicalHeight_ = 0;
    int scale_ = 1;
};

}  // namespace emboss
