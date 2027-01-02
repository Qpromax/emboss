#include "platform/wayland/wl_server.hpp"

#include "core/frame_pool.hpp"
#include "core/log.hpp"
#include "platform/wayland/wl_input.hpp"

#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <unistd.h>

#include "text-input-unstable-v3-server-protocol.h"
#include "xdg-shell-server-protocol.h"

namespace emboss {
namespace wayland {

namespace {

constexpr uint32_t kCompositorVersion = 4;       // wl_surface.damage_buffer
constexpr uint32_t kOutputVersion = 3;
constexpr uint32_t kSeatVersion = 5;             // pointer frame + axis_discrete, seat.release
constexpr uint32_t kPointerVersion = 5;
constexpr uint32_t kXdgWmBaseVersion = 4;        // xdg_toplevel.configure_bounds era
constexpr uint32_t kTextInputManagerVersion = 1;
constexpr int kRefreshMs = 16;                   // ~60 Hz frame tick
constexpr int kKeyRepeatRate = 25;
constexpr int kKeyRepeatDelay = 400;
constexpr uint32_t kXkbKeycodeOffset = 8;

uint32_t monotonic_ms() {
    using namespace std::chrono;
    return uint32_t(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

bool parse_utf8(const std::string& text, size_t& i, uint32_t& cp) {
    if (i >= text.size()) return false;
    const unsigned char b0 = static_cast<unsigned char>(text[i]);
    int len = 1;
    if (b0 < 0x80) {
        cp = b0;
    } else if ((b0 & 0xE0) == 0xC0) {
        cp = b0 & 0x1F;
        len = 2;
    } else if ((b0 & 0xF0) == 0xE0) {
        cp = b0 & 0x0F;
        len = 3;
    } else if ((b0 & 0xF8) == 0xF0) {
        cp = b0 & 0x07;
        len = 4;
    } else {
        ++i;
        return false;
    }
    if (i + size_t(len) > text.size()) {
        i = text.size();
        return false;
    }
    for (int k = 1; k < len; ++k) {
        const unsigned char b = static_cast<unsigned char>(text[i + size_t(k)]);
        if ((b & 0xC0) != 0x80) {
            ++i;
            return false;
        }
        cp = (cp << 6) | (b & 0x3F);
    }
    i += size_t(len);
    return true;
}

}  // namespace

struct WlServer::Impl {
    struct FrameCallback;
    struct Surface;
    struct XdgSurface;
    struct Toplevel;
    struct Popup;
    struct Positioner;
    struct SeatClient;
    struct PointerClient;
    struct KeyboardClient;
    struct TextInput;

    enum class CmdType { Resize, Pointer, Key, Quit };
    struct Command {
        CmdType type = CmdType::Quit;
        int w = 0;
        int h = 0;
        PointerEvent pointer{};
        KeyEvent key{};
    };

    struct FrameCallback {
        Surface* surface = nullptr;
        wl_resource* res = nullptr;
        bool committed = false;
    };

    struct Surface {
        Impl* srv = nullptr;
        wl_resource* res = nullptr;
        XdgSurface* xdg = nullptr;
        bool cursor = false;

        // Pending (double-buffered) surface state.
        wl_resource* pendingBuffer = nullptr;
        bool pendingAttach = false;
        int pendingScale = 1;
        std::vector<Rect> pendingDamage;  // surface-local, logical pixels

        // Committed snapshot of the last attached wl_shm buffer (RGBA8, premultiplied).
        std::vector<uint8_t> pixels;
        int bufW = 0;
        int bufH = 0;
        int bufScale = 1;
        bool hasContent = false;
        int outX = 0;
        int outY = 0;
        bool outputEntered = false;
        std::vector<FrameCallback*> callbacks;

        int logicalW() const { return bufW / (bufScale > 0 ? bufScale : 1); }
        int logicalH() const { return bufH / (bufScale > 0 ? bufScale : 1); }
    };

    struct Positioner {
        int w = 0;
        int h = 0;
        Rect anchor{0, 0, 0, 0};
        uint32_t anchorBits = 0;
        uint32_t gravity = 0;
        uint32_t constraint = 0;
        int offX = 0;
        int offY = 0;
    };

    struct XdgSurface {
        Impl* srv = nullptr;
        wl_resource* res = nullptr;
        Surface* surface = nullptr;
        enum class Kind { None, Toplevel, Popup } kind = Kind::None;
        Toplevel* toplevel = nullptr;
        Popup* popup = nullptr;
        bool initialConfigured = false;
        bool configureSent = false;
        uint32_t lastAckSerial = 0;
        Rect geometry{0, 0, 0, 0};
    };

    struct Toplevel {
        Impl* srv = nullptr;
        XdgSurface* xs = nullptr;
        wl_resource* res = nullptr;
        std::string title;
        std::string appId;
        int minW = 0;
        int minH = 0;
        int maxW = 0;
        int maxH = 0;
        bool maximized = false;
        bool fullscreen = false;
        bool minimized = false;
        bool mapped = false;
        int order = 0;
    };

    struct Popup {
        Impl* srv = nullptr;
        XdgSurface* xs = nullptr;
        wl_resource* res = nullptr;
        XdgSurface* parent = nullptr;
        Positioner positioner;
        bool mapped = false;
        bool grabbed = false;
        bool dismissed = false;
        int order = 0;
        int relX = 0;
        int relY = 0;
    };

    struct PointerClient {
        SeatClient* owner = nullptr;
        wl_resource* res = nullptr;
    };

    struct KeyboardClient {
        SeatClient* owner = nullptr;
        wl_resource* res = nullptr;
        xkb_state* state = nullptr;
    };

    struct SeatClient {
        Impl* srv = nullptr;
        wl_client* client = nullptr;
        wl_resource* res = nullptr;
        PointerClient* pointer = nullptr;
        KeyboardClient* keyboard = nullptr;
    };

    struct TextInput {
        Impl* srv = nullptr;
        wl_client* client = nullptr;
        wl_resource* res = nullptr;
        wl_resource* seat = nullptr;
        bool enabled = false;
        bool pendingEnabled = false;
        Surface* entered = nullptr;
    };

    // --- server state -------------------------------------------------------
    WlServer* owner = nullptr;
    wl_display* display = nullptr;
    wl_event_loop* loop = nullptr;
    wl_event_source* wakeSource = nullptr;
    wl_event_source* tickSource = nullptr;
    int wakeFd = -1;
    std::thread thread;
    bool started = false;
    bool stopRequested = false;

    std::mutex queueMutex;
    std::deque<Command> queue;

    int outputW = 0;
    int outputH = 0;
    uint64_t frameSeq = 0;
    std::shared_ptr<FrameBufferPool> pool;
    bool firstCompose = true;
    bool tickArmed = false;
    bool dirty = false;
    bool fullDamage = false;
    std::vector<Rect> pendingDamage;

    wl_global* compositorGlobal = nullptr;
    wl_global* outputGlobal = nullptr;
    wl_global* seatGlobal = nullptr;
    wl_global* wmBaseGlobal = nullptr;
    wl_global* textInputGlobal = nullptr;

    uint32_t serialCounter = 0;
    xkb_context* xkbCtx = nullptr;
    xkb_keymap* xkbKeymap = nullptr;
    std::string keymapString;

    std::vector<Surface*> surfaces;
    std::vector<wl_resource*> outputResources;
    std::vector<SeatClient*> seats;
    std::vector<TextInput*> textInputs;
    std::vector<Toplevel*> toplevels;  // mapped, bottom -> top
    std::vector<Popup*> popups;        // mapped, bottom -> top
    Toplevel* primaryToplevel = nullptr;
    Toplevel* activeToplevel = nullptr;
    Surface* keyboardFocus = nullptr;
    Surface* pointerFocus = nullptr;
    int pointerX = 0;
    int pointerY = 0;
    int toplevelOrder = 0;
    int popupOrder = 0;
    std::set<uint32_t> pressedKeys;  // evdev keycodes currently down

    // --- lifecycle ----------------------------------------------------------
    bool init(int width, int height, const std::string& socketName, std::string& error);
    void cleanup();
    void start_thread();
    void stop();
    void post(Command&& cmd);

    static int wake_cb(int fd, uint32_t mask, void* data);
    static int tick_cb(void* data);
    void drain_commands();
    void tick();
    void schedule_tick();
    void apply_resize(int w, int h);

    // --- core protocol ------------------------------------------------------
    void create_surface(wl_client* client, uint32_t id, uint32_t version);
    void attach(Surface* s, wl_resource* buffer, int32_t x, int32_t y);
    void damage(Surface* s, int32_t x, int32_t y, int32_t w, int32_t h);
    void add_frame_callback(Surface* s, wl_client* client, uint32_t id);
    void commit(Surface* s);
    static void surface_resource_destroyed(wl_resource* res);
    static void frame_callback_destroyed(wl_resource* res);
    FrameCallback* find_callback(FrameCallback* node);

    // --- output -------------------------------------------------------------
    void send_output_info(wl_resource* res);
    void send_surface_enter(Surface* s);
    void send_surface_leave(Surface* s);

    // --- xdg-shell ----------------------------------------------------------
    void configure_toplevel(Toplevel* tl);
    void configure_popup_initial(Popup* pop);
    void configure_popup_reposition(Popup* pop, uint32_t token);
    void compute_popup_relative(Popup* pop);
    void map_toplevel(Toplevel* tl);
    void unmap_toplevel(Toplevel* tl);
    void map_popup(Popup* pop);
    void unmap_popup(Popup* pop, bool notify_client);
    void dismiss_popups_until(Popup* target);
    static void xdg_surface_destroyed(wl_resource* res);
    static void toplevel_destroyed(wl_resource* res);
    static void popup_destroyed(wl_resource* res);
    static void positioner_destroyed(wl_resource* res);

    // --- seat / input -------------------------------------------------------
    SeatClient* find_seat_client(wl_client* client);
    PointerClient* find_pointer(Surface* s);
    KeyboardClient* find_keyboard(Surface* s);
    void send_keymap(KeyboardClient* kb);
    void send_modifiers(KeyboardClient* kb);
    void set_keyboard_focus(Surface* s);
    void update_keyboard_focus();
    Surface* desired_focus();
    void text_input_focus_change(Surface* oldSurface, Surface* newSurface);
    void surface_enter_send(KeyboardClient* kb, Surface* s);
    void inject_pointer(const PointerEvent& event);
    void inject_key(const KeyEvent& event);
    void inject_text(const std::string& text);
    void send_key(int evdev, bool pressed);
    void sync_modifiers(uint8_t mods);
    bool key_for_codepoint(uint32_t cp, int& evdev, bool& shift) const;
    Surface* surface_at(int x, int y) const;
    Toplevel* toplevel_for_surface(Surface* s) const;
    void change_pointer_focus(Surface* target, int x, int y);
    void pointer_frame(PointerClient* pc);
    bool popup_chain_contains(Popup* root, Surface* target) const;
    void dismiss_popup_on_outside_click();

    // --- text-input ---------------------------------------------------------
    static void text_input_destroyed(wl_resource* res);
    void text_input_commit(TextInput* ti);

    // --- rendering ----------------------------------------------------------
    void layout();
    void compose();
    void add_damage(const Rect& r);
    void mark_full_damage();
    static void draw_surface(uint8_t* dst, int outW, int outH, const Surface& s);
    void release_buffer(wl_resource* buffer);

    // --- generated protocol tables -----------------------------------------
    static const struct wl_compositor_interface compositorImpl;
    static const struct wl_region_interface regionImpl;
    static const struct wl_surface_interface surfaceImpl;
    static const struct wl_output_interface outputImpl;
    static const struct wl_seat_interface seatImpl;
    static const struct wl_pointer_interface pointerImpl;
    static const struct wl_keyboard_interface keyboardImpl;
    static const struct xdg_wm_base_interface xdgWmBaseImpl;
    static const struct xdg_positioner_interface positionerImpl;
    static const struct xdg_surface_interface xdgSurfaceImpl;
    static const struct xdg_toplevel_interface xdgToplevelImpl;
    static const struct xdg_popup_interface xdgPopupImpl;
    static const struct zwp_text_input_manager_v3_interface textInputManagerImpl;
    static const struct zwp_text_input_v3_interface textInputImpl;

    // --- C trampolines ------------------------------------------------------
    static void compositor_bind(wl_client* client, void* data, uint32_t version, uint32_t id);
    static void compositor_create_surface_cb(wl_client* client, wl_resource* res, uint32_t id);
    static void compositor_create_region_cb(wl_client* client, wl_resource* res, uint32_t id);
    static void compositor_release_cb(wl_client* client, wl_resource* res);

    static void region_destroy_cb(wl_client* client, wl_resource* res);
    static void region_add_cb(wl_client* client, wl_resource* res, int32_t x, int32_t y,
                              int32_t w, int32_t h);
    static void region_subtract_cb(wl_client* client, wl_resource* res, int32_t x, int32_t y,
                                   int32_t w, int32_t h);

    static void surface_destroy_cb(wl_client* client, wl_resource* res);
    static void surface_attach_cb(wl_client* client, wl_resource* res, wl_resource* buffer,
                                  int32_t x, int32_t y);
    static void surface_damage_cb(wl_client* client, wl_resource* res, int32_t x, int32_t y,
                                  int32_t w, int32_t h);
    static void surface_frame_cb(wl_client* client, wl_resource* res, uint32_t callback);
    static void surface_set_opaque_region_cb(wl_client* client, wl_resource* res,
                                             wl_resource* region);
    static void surface_set_input_region_cb(wl_client* client, wl_resource* res,
                                            wl_resource* region);
    static void surface_commit_cb(wl_client* client, wl_resource* res);
    static void surface_set_buffer_transform_cb(wl_client* client, wl_resource* res,
                                                int32_t transform);
    static void surface_set_buffer_scale_cb(wl_client* client, wl_resource* res, int32_t scale);
    static void surface_damage_buffer_cb(wl_client* client, wl_resource* res, int32_t x,
                                         int32_t y, int32_t w, int32_t h);
    static void surface_offset_cb(wl_client* client, wl_resource* res, int32_t x, int32_t y);

    static void output_bind(wl_client* client, void* data, uint32_t version, uint32_t id);
    static void output_release_cb(wl_client* client, wl_resource* res);
    static void output_resource_destroyed(wl_resource* res);

    static void seat_bind(wl_client* client, void* data, uint32_t version, uint32_t id);
    static void seat_get_pointer_cb(wl_client* client, wl_resource* res, uint32_t id);
    static void seat_get_keyboard_cb(wl_client* client, wl_resource* res, uint32_t id);
    static void seat_get_touch_cb(wl_client* client, wl_resource* res, uint32_t id);
    static void seat_release_cb(wl_client* client, wl_resource* res);
    static void seat_resource_destroyed(wl_resource* res);
    static void pointer_set_cursor_cb(wl_client* client, wl_resource* res, uint32_t serial,
                                      wl_resource* surface, int32_t hotspotX, int32_t hotspotY);
    static void pointer_release_cb(wl_client* client, wl_resource* res);
    static void pointer_resource_destroyed(wl_resource* res);
    static void keyboard_release_cb(wl_client* client, wl_resource* res);
    static void keyboard_resource_destroyed(wl_resource* res);

    static void wm_base_bind(wl_client* client, void* data, uint32_t version, uint32_t id);
    static void wm_base_destroy_cb(wl_client* client, wl_resource* res);
    static void wm_base_create_positioner_cb(wl_client* client, wl_resource* res, uint32_t id);
    static void wm_base_get_xdg_surface_cb(wl_client* client, wl_resource* res, uint32_t id,
                                           wl_resource* surface);
    static void wm_base_pong_cb(wl_client* client, wl_resource* res, uint32_t serial);

    static void positioner_destroy_cb(wl_client* client, wl_resource* res);
    static void positioner_set_size_cb(wl_client* client, wl_resource* res, int32_t w,
                                       int32_t h);
    static void positioner_set_anchor_rect_cb(wl_client* client, wl_resource* res, int32_t x,
                                              int32_t y, int32_t w, int32_t h);
    static void positioner_set_anchor_cb(wl_client* client, wl_resource* res, uint32_t anchor);
    static void positioner_set_gravity_cb(wl_client* client, wl_resource* res, uint32_t gravity);
    static void positioner_set_constraint_adjustment_cb(wl_client* client, wl_resource* res,
                                                        uint32_t adjustment);
    static void positioner_set_offset_cb(wl_client* client, wl_resource* res, int32_t x,
                                         int32_t y);
    static void positioner_set_reactive_cb(wl_client* client, wl_resource* res);
    static void positioner_set_parent_size_cb(wl_client* client, wl_resource* res, int32_t w,
                                              int32_t h);
    static void positioner_set_parent_configure_cb(wl_client* client, wl_resource* res,
                                                   uint32_t serial);

    static void xdg_surface_destroy_cb(wl_client* client, wl_resource* res);
    static void xdg_surface_get_toplevel_cb(wl_client* client, wl_resource* res, uint32_t id);
    static void xdg_surface_get_popup_cb(wl_client* client, wl_resource* res, uint32_t id,
                                         wl_resource* parent, wl_resource* positioner);
    static void xdg_surface_set_window_geometry_cb(wl_client* client, wl_resource* res,
                                                   int32_t x, int32_t y, int32_t w, int32_t h);
    static void xdg_surface_ack_configure_cb(wl_client* client, wl_resource* res,
                                             uint32_t serial);

    static void toplevel_destroy_cb(wl_client* client, wl_resource* res);
    static void toplevel_set_parent_cb(wl_client* client, wl_resource* res, wl_resource* parent);
    static void toplevel_set_title_cb(wl_client* client, wl_resource* res, const char* title);
    static void toplevel_set_app_id_cb(wl_client* client, wl_resource* res, const char* appId);
    static void toplevel_show_window_menu_cb(wl_client* client, wl_resource* res,
                                             wl_resource* seat, uint32_t serial, int32_t x,
                                             int32_t y);
    static void toplevel_move_cb(wl_client* client, wl_resource* res, wl_resource* seat,
                                 uint32_t serial);
    static void toplevel_resize_cb(wl_client* client, wl_resource* res, wl_resource* seat,
                                   uint32_t serial, uint32_t edges);
    static void toplevel_set_max_size_cb(wl_client* client, wl_resource* res, int32_t w,
                                         int32_t h);
    static void toplevel_set_min_size_cb(wl_client* client, wl_resource* res, int32_t w,
                                         int32_t h);
    static void toplevel_set_maximized_cb(wl_client* client, wl_resource* res);
    static void toplevel_unset_maximized_cb(wl_client* client, wl_resource* res);
    static void toplevel_set_fullscreen_cb(wl_client* client, wl_resource* res,
                                           wl_resource* output);
    static void toplevel_unset_fullscreen_cb(wl_client* client, wl_resource* res);
    static void toplevel_set_minimized_cb(wl_client* client, wl_resource* res);

    static void popup_destroy_cb(wl_client* client, wl_resource* res);
    static void popup_grab_cb(wl_client* client, wl_resource* res, wl_resource* seat,
                              uint32_t serial);
    static void popup_reposition_cb(wl_client* client, wl_resource* res,
                                    wl_resource* positioner, uint32_t token);

    static void text_input_manager_bind(wl_client* client, void* data, uint32_t version,
                                        uint32_t id);
    static void text_input_manager_destroy_cb(wl_client* client, wl_resource* res);
    static void text_input_manager_get_cb(wl_client* client, wl_resource* res, uint32_t id,
                                          wl_resource* seat);
    static void text_input_destroy_cb(wl_client* client, wl_resource* res);
    static void text_input_enable_cb(wl_client* client, wl_resource* res);
    static void text_input_disable_cb(wl_client* client, wl_resource* res);
    static void text_input_set_surrounding_cb(wl_client* client, wl_resource* res,
                                              const char* text, int32_t cursor, int32_t anchor);
    static void text_input_set_change_cause_cb(wl_client* client, wl_resource* res,
                                               uint32_t cause);
    static void text_input_set_content_type_cb(wl_client* client, wl_resource* res,
                                               uint32_t hint, uint32_t purpose);
    static void text_input_set_cursor_rect_cb(wl_client* client, wl_resource* res, int32_t x,
                                              int32_t y, int32_t w, int32_t h);
    static void text_input_commit_cb(wl_client* client, wl_resource* res);
};

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

bool WlServer::Impl::init(int width, int height, const std::string& socketName,
                          std::string& error) {
    outputW = width;
    outputH = height;
    pool = std::make_shared<FrameBufferPool>(size_t(width) * size_t(height) * 4);

    display = wl_display_create();
    if (!display) {
        error = "could not create Wayland display";
        return false;
    }
    loop = wl_display_get_event_loop(display);

    // libwayland-server ships the wl_shm implementation helper; advertise the
    // two formats every Wayland toolkit can render into.
    wl_display_add_shm_format(display, WL_SHM_FORMAT_ARGB8888);
    wl_display_add_shm_format(display, WL_SHM_FORMAT_XRGB8888);
    if (wl_display_init_shm(display) != 0) {
        error = "could not initialize wl_shm";
        cleanup();
        return false;
    }

    compositorGlobal = wl_global_create(display, &wl_compositor_interface,
                                        kCompositorVersion, this, compositor_bind);
    outputGlobal = wl_global_create(display, &wl_output_interface, kOutputVersion, this,
                                    output_bind);
    seatGlobal = wl_global_create(display, &wl_seat_interface, kSeatVersion, this, seat_bind);
    wmBaseGlobal = wl_global_create(display, &xdg_wm_base_interface, kXdgWmBaseVersion, this,
                                    wm_base_bind);
    textInputGlobal = wl_global_create(display, &zwp_text_input_manager_v3_interface,
                                       kTextInputManagerVersion, this,
                                       text_input_manager_bind);
    if (!compositorGlobal || !outputGlobal || !seatGlobal || !wmBaseGlobal ||
        !textInputGlobal) {
        error = "could not create Wayland globals";
        cleanup();
        return false;
    }

    xkbCtx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!xkbCtx) {
        error = "could not create xkb context";
        cleanup();
        return false;
    }
    const char* layoutEnv = std::getenv("EMBOSS_XKB_LAYOUT");
    xkb_rule_names names{};
    names.rules = "evdev";
    names.model = "pc105";
    names.layout = (layoutEnv && *layoutEnv) ? layoutEnv : "us";
    names.variant = "";
    names.options = "";
    xkbKeymap = xkb_keymap_new_from_names(xkbCtx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!xkbKeymap) {
        error = "could not compile xkb keymap";
        cleanup();
        return false;
    }
    char* mapText = xkb_keymap_get_as_string(xkbKeymap, XKB_KEYMAP_FORMAT_TEXT_V1);
    if (!mapText) {
        error = "could not serialize xkb keymap";
        cleanup();
        return false;
    }
    keymapString = mapText;
    std::free(mapText);

    wakeFd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (wakeFd < 0) {
        error = std::string("eventfd: ") + std::strerror(errno);
        cleanup();
        return false;
    }
    wakeSource = wl_event_loop_add_fd(loop, wakeFd, WL_EVENT_READABLE, wake_cb, this);
    tickSource = wl_event_loop_add_timer(loop, tick_cb, this);
    if (!wakeSource || !tickSource) {
        error = "could not register event loop sources";
        cleanup();
        return false;
    }
    if (wl_display_add_socket(display, socketName.c_str()) < 0) {
        error = std::string("could not create Wayland socket '") + socketName +
                "': " + std::strerror(errno);
        cleanup();
        return false;
    }
    log_line("wayland server init socket=%s output=%dx%d", socketName.c_str(), outputW,
             outputH);
    return true;
}

void WlServer::Impl::cleanup() {
    stopRequested = true;
    if (wakeSource) {
        wl_event_source_remove(wakeSource);
        wakeSource = nullptr;
    }
    if (tickSource) {
        wl_event_source_remove(tickSource);
        tickSource = nullptr;
    }
    if (wakeFd >= 0) {
        ::close(wakeFd);
        wakeFd = -1;
    }
    if (display) {
        wl_display_destroy_clients(display);
        wl_display_destroy(display);
        display = nullptr;
        loop = nullptr;
    }
    // Every client-owned object was released by wl_display_destroy_clients;
    // collect anything left over so repeated init/stop stays leak-free.
    for (Surface* s : surfaces) {
        if (s->xdg) {
            s->xdg->surface = nullptr;
        }
        delete s;
    }
    surfaces.clear();
    for (TextInput* ti : textInputs) delete ti;
    textInputs.clear();
    for (SeatClient* sc : seats) delete sc;
    seats.clear();
    outputResources.clear();
    toplevels.clear();
    popups.clear();
    primaryToplevel = nullptr;
    activeToplevel = nullptr;
    keyboardFocus = nullptr;
    pointerFocus = nullptr;
    pressedKeys.clear();
    if (xkbKeymap) {
        xkb_keymap_unref(xkbKeymap);
        xkbKeymap = nullptr;
    }
    if (xkbCtx) {
        xkb_context_unref(xkbCtx);
        xkbCtx = nullptr;
    }
    outputW = 0;
    outputH = 0;
}

void WlServer::Impl::start_thread() {
    if (started) return;
    started = true;
    thread = std::thread([this]() {
        log_line("wayland compositor loop entering");
        wl_display_run(display);
        log_line("wayland compositor loop exited");
    });
}

void WlServer::Impl::stop() {
    if (started && thread.joinable()) {
        stopRequested = true;
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            Command cmd;
            cmd.type = CmdType::Quit;
            queue.push_back(std::move(cmd));
        }
        if (wakeFd >= 0) {
            const uint64_t one = 1;
            ssize_t ignored = ::write(wakeFd, &one, sizeof(one));
            (void)ignored;
        }
        thread.join();
        started = false;
    }
    cleanup();
}

void WlServer::Impl::post(Command&& cmd) {
    if (stopRequested) return;
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        queue.push_back(std::move(cmd));
    }
    if (wakeFd >= 0) {
        const uint64_t one = 1;
        ssize_t ignored = ::write(wakeFd, &one, sizeof(one));
        (void)ignored;
    }
}

int WlServer::Impl::wake_cb(int fd, uint32_t, void* data) {
    Impl* s = static_cast<Impl*>(data);
    uint64_t counter = 0;
    while (::read(fd, &counter, sizeof(counter)) > 0) {
    }
    s->drain_commands();
    return 0;
}

void WlServer::Impl::drain_commands() {
    std::deque<Command> local;
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        local.swap(queue);
    }
    for (Command& cmd : local) {
        if (cmd.type == CmdType::Quit) {
            stopRequested = true;
            if (display) wl_display_terminate(display);
            continue;
        }
        if (stopRequested) continue;
        switch (cmd.type) {
            case CmdType::Resize:
                apply_resize(cmd.w, cmd.h);
                break;
            case CmdType::Pointer:
                inject_pointer(cmd.pointer);
                break;
            case CmdType::Key:
                inject_key(cmd.key);
                break;
            case CmdType::Quit:
                break;
        }
    }
}

int WlServer::Impl::tick_cb(void* data) {
    static_cast<Impl*>(data)->tick();
    return 0;
}

void WlServer::Impl::schedule_tick() {
    if (tickArmed || stopRequested) return;
    tickArmed = true;
    if (tickSource) wl_event_source_timer_update(tickSource, kRefreshMs);
}

void WlServer::Impl::tick() {
    tickArmed = false;
    if (stopRequested) return;
    if (dirty) {
        dirty = false;
        compose();
    }
    // Deliver wl_surface.frame callbacks for surfaces that committed since the
    // previous tick.
    const uint32_t time = monotonic_ms();
    std::vector<Surface*> snapshot = surfaces;
    for (Surface* s : snapshot) {
        std::vector<FrameCallback*> ready;
        for (FrameCallback* cb : s->callbacks) {
            if (cb->committed) ready.push_back(cb);
        }
        for (FrameCallback* cb : ready) {
            wl_resource* res = cb->res;
            if (!res) continue;
            wl_callback_send_done(res, time);
            wl_resource_destroy(res);  // triggers frame_callback_destroyed
        }
    }
}

void WlServer::Impl::apply_resize(int w, int h) {
    if (w <= 0 || h <= 0) return;
    if (w == outputW && h == outputH) return;
    outputW = w;
    outputH = h;
    pool = std::make_shared<FrameBufferPool>(size_t(w) * size_t(h) * 4);
    for (wl_resource* ores : outputResources) {
        if (!ores) continue;
        wl_output_send_mode(ores, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, w, h,
                            60000);
        if (wl_resource_get_version(ores) >= WL_OUTPUT_DONE_SINCE_VERSION) {
            wl_output_send_done(ores);
        }
    }
    for (Surface* s : surfaces) {
        if (s->xdg && s->xdg->toplevel && s->xdg->initialConfigured) {
            configure_toplevel(s->xdg->toplevel);
        }
    }
    log_line("wayland output resized to %dx%d", w, h);
    mark_full_damage();
    schedule_tick();
}

// ---------------------------------------------------------------------------
// Rendering / layout
// ---------------------------------------------------------------------------

void WlServer::Impl::add_damage(const Rect& r) {
    Rect clipped = r;
    const int x0 = std::max(0, clipped.x);
    const int y0 = std::max(0, clipped.y);
    const int x1 = std::min(outputW, clipped.x + clipped.w);
    const int y1 = std::min(outputH, clipped.y + clipped.h);
    if (x1 <= x0 || y1 <= y0) return;
    pendingDamage.push_back(Rect{x0, y0, x1 - x0, y1 - y0});
}

void WlServer::Impl::mark_full_damage() {
    fullDamage = true;
    dirty = true;
}

void WlServer::Impl::layout() {
    for (Toplevel* tl : toplevels) {
        Surface* s = (tl->xs && tl->xs->surface) ? tl->xs->surface : nullptr;
        if (!s) continue;
        s->outX = std::max(0, (outputW - s->logicalW()) / 2);
        s->outY = std::max(0, (outputH - s->logicalH()) / 2);
    }
    for (Popup* pop : popups) {
        Surface* s = (pop->xs && pop->xs->surface) ? pop->xs->surface : nullptr;
        if (!s) continue;
        Surface* parentSurf = pop->parent ? pop->parent->surface : nullptr;
        const int px = parentSurf ? parentSurf->outX : 0;
        const int py = parentSurf ? parentSurf->outY : 0;
        int x = px + pop->relX;
        int y = py + pop->relY;
        const int w = s->logicalW();
        const int h = s->logicalH();
        x = std::clamp(x, 0, std::max(0, outputW - w));
        y = std::clamp(y, 0, std::max(0, outputH - h));
        s->outX = x;
        s->outY = y;
    }
}

void WlServer::Impl::draw_surface(uint8_t* dst, int outW, int outH, const Surface& s) {
    if (!s.hasContent || s.bufW <= 0 || s.bufH <= 0) return;
    const int lw = s.logicalW();
    const int lh = s.logicalH();
    const int x0 = std::max(0, s.outX);
    const int y0 = std::max(0, s.outY);
    const int x1 = std::min(outW, s.outX + lw);
    const int y1 = std::min(outH, s.outY + lh);
    if (x0 >= x1 || y0 >= y1) return;
    const int scale = s.bufScale > 0 ? s.bufScale : 1;
    const uint8_t* src = s.pixels.data();
    const size_t srcStride = size_t(s.bufW) * 4;
    for (int y = y0; y < y1; ++y) {
        int sy = (y - s.outY) * scale;
        if (sy < 0) sy = 0;
        if (sy >= s.bufH) sy = s.bufH - 1;
        const uint8_t* srow = src + size_t(sy) * srcStride;
        uint8_t* drow = dst + (size_t(y) * size_t(outW) + size_t(x0)) * 4;
        for (int x = x0; x < x1; ++x) {
            int sx = (x - s.outX) * scale;
            if (sx < 0) sx = 0;
            if (sx >= s.bufW) sx = s.bufW - 1;
            const uint8_t* p = srow + size_t(sx) * 4;
            const uint32_t a = p[3];
            if (a == 255) {
                drow[0] = p[0];
                drow[1] = p[1];
                drow[2] = p[2];
                drow[3] = 255;
            } else if (a != 0) {
                // Source is premultiplied RGBA (Wayland wl_shm convention).
                const uint32_t inv = 255 - a;
                drow[0] = uint8_t(std::min<uint32_t>(255, uint32_t(p[0]) +
                                                               (uint32_t(drow[0]) * inv + 127) / 255));
                drow[1] = uint8_t(std::min<uint32_t>(255, uint32_t(p[1]) +
                                                               (uint32_t(drow[1]) * inv + 127) / 255));
                drow[2] = uint8_t(std::min<uint32_t>(255, uint32_t(p[2]) +
                                                               (uint32_t(drow[2]) * inv + 127) / 255));
                drow[3] = 255;
            }
            drow += 4;
        }
    }
}

void WlServer::Impl::compose() {
    if (!pool) return;
    const int w = outputW;
    const int h = outputH;
    auto pixels = pool->acquire();
    uint32_t* p32 = reinterpret_cast<uint32_t*>(pixels->data());
    const size_t count = size_t(w) * size_t(h);
    for (size_t i = 0; i < count; ++i) p32[i] = 0xFF000000u;  // opaque black background

    layout();
    for (Toplevel* tl : toplevels) {
        Surface* s = (tl->xs && tl->xs->surface) ? tl->xs->surface : nullptr;
        if (s) draw_surface(pixels->data(), w, h, *s);
    }
    for (Popup* pop : popups) {
        Surface* s = (pop->xs && pop->xs->surface) ? pop->xs->surface : nullptr;
        if (s) draw_surface(pixels->data(), w, h, *s);
    }

    Frame frame;
    frame.width = w;
    frame.height = h;
    if (fullDamage || firstCompose) {
        frame.damage.push_back(Rect{0, 0, w, h});
    } else {
        for (const Rect& r : pendingDamage) {
            const int x0 = std::max(0, r.x);
            const int y0 = std::max(0, r.y);
            const int x1 = std::min(w, r.x + r.w);
            const int y1 = std::min(h, r.y + r.h);
            if (x1 > x0 && y1 > y0) frame.damage.push_back(Rect{x0, y0, x1 - x0, y1 - y0});
        }
        if (frame.damage.empty()) frame.damage.push_back(Rect{0, 0, w, h});
    }
    frame.rgba = std::shared_ptr<const std::vector<uint8_t>>(pixels);
    frame.seq = ++frameSeq;
    fullDamage = false;
    firstCompose = false;
    pendingDamage.clear();

    if (!stopRequested && owner && owner->on_frame) owner->on_frame(std::move(frame));
}

// ---------------------------------------------------------------------------
// Surface state
// ---------------------------------------------------------------------------

void WlServer::Impl::release_buffer(wl_resource* buffer) {
    if (!buffer) return;
    wl_buffer_send_release(buffer);
}

void WlServer::Impl::create_surface(wl_client* client, uint32_t id, uint32_t version) {
    Surface* s = new Surface();
    s->srv = this;
    wl_resource* res = wl_resource_create(client, &wl_surface_interface,
                                          std::min(version, kCompositorVersion), id);
    if (!res) {
        delete s;
        return;
    }
    s->res = res;
    wl_resource_set_implementation(res, &surfaceImpl, s, surface_resource_destroyed);
    surfaces.push_back(s);
}

void WlServer::Impl::attach(Surface* s, wl_resource* buffer, int32_t x, int32_t y) {
    (void)x;
    (void)y;
    // A new attach replaces any pending attach that was not committed yet.
    if (s->pendingAttach && s->pendingBuffer && s->pendingBuffer != buffer) {
        release_buffer(s->pendingBuffer);
    }
    s->pendingBuffer = buffer;
    s->pendingAttach = true;
}

void WlServer::Impl::damage(Surface* s, int32_t x, int32_t y, int32_t w, int32_t h) {
    if (w <= 0 || h <= 0) return;
    s->pendingDamage.push_back(Rect{x, y, w, h});
}

void WlServer::Impl::add_frame_callback(Surface* s, wl_client* client, uint32_t id) {
    wl_resource* res = wl_resource_create(client, &wl_callback_interface, 1, id);
    if (!res) return;
    FrameCallback* node = new FrameCallback();
    node->surface = s;
    node->res = res;
    // wl_callback has no requests (the done event is its destructor), so no
    // implementation table is needed; only the destroy callback matters.
    wl_resource_set_implementation(res, nullptr, node, frame_callback_destroyed);
    s->callbacks.push_back(node);
}

void WlServer::Impl::frame_callback_destroyed(wl_resource* res) {
    FrameCallback* node = static_cast<FrameCallback*>(wl_resource_get_user_data(res));
    if (!node) return;
    if (node->surface) {
        auto& list = node->surface->callbacks;
        list.erase(std::remove(list.begin(), list.end(), node), list.end());
    }
    delete node;
}

WlServer::Impl::FrameCallback* WlServer::Impl::find_callback(FrameCallback* node) {
    for (Surface* s : surfaces) {
        for (FrameCallback* cb : s->callbacks) {
            if (cb == node) return cb;
        }
    }
    return nullptr;
}

void WlServer::Impl::commit(Surface* s) {
    if (!s) return;
    // Frame callbacks requested before this commit become committed and fire on
    // the next compositor tick.
    for (FrameCallback* cb : s->callbacks) cb->committed = true;

    wl_resource* newBuffer = s->pendingBuffer;
    const bool bufferAttached = s->pendingAttach;
    s->pendingBuffer = nullptr;
    s->pendingAttach = false;
    std::vector<Rect> damageList = std::move(s->pendingDamage);
    s->pendingDamage.clear();

    if (s->cursor || !s->xdg) {
        // Cursor surfaces are only used for the pointer image (we do not draw a
        // cursor); surfaces without a role are invisible. Release the buffer so
        // the client can reuse it.
        if (bufferAttached && newBuffer) release_buffer(newBuffer);
        if (!s->callbacks.empty()) schedule_tick();
        return;
    }

    XdgSurface* xs = s->xdg;
    bool contentChanged = false;
    bool sizeChanged = false;
    bool unmapRequested = false;

    if (bufferAttached) {
        if (!newBuffer) {
            unmapRequested = true;
        } else {
            wl_shm_buffer* shb = wl_shm_buffer_get(newBuffer);
            const int scale = s->pendingScale > 0 ? s->pendingScale : 1;
            if (shb) {
                const int bw = wl_shm_buffer_get_width(shb);
                const int bh = wl_shm_buffer_get_height(shb);
                const int stride = wl_shm_buffer_get_stride(shb);
                const uint32_t format = wl_shm_buffer_get_format(shb);
                const bool validFormat =
                    format == WL_SHM_FORMAT_ARGB8888 || format == WL_SHM_FORMAT_XRGB8888;
                if (bw > 0 && bh > 0 && stride >= bw * 4 && validFormat) {
                    if (s->bufW != bw || s->bufH != bh || s->bufScale != scale) {
                        sizeChanged = true;
                    }
                    s->pixels.resize(size_t(bw) * size_t(bh) * 4);
                    wl_shm_buffer_begin_access(shb);
                    const uint8_t* src =
                        static_cast<const uint8_t*>(wl_shm_buffer_get_data(shb));
                    const bool hasAlpha = format == WL_SHM_FORMAT_ARGB8888;
                    if (src) {
                        for (int y = 0; y < bh; ++y) {
                            const uint8_t* sp = src + size_t(y) * size_t(stride);
                            uint8_t* dp = s->pixels.data() + size_t(y) * size_t(bw) * 4;
                            if (hasAlpha) {
                                for (int x = 0; x < bw; ++x) {
                                    dp[0] = sp[2];
                                    dp[1] = sp[1];
                                    dp[2] = sp[0];
                                    dp[3] = sp[3];
                                    sp += 4;
                                    dp += 4;
                                }
                            } else {
                                for (int x = 0; x < bw; ++x) {
                                    dp[0] = sp[2];
                                    dp[1] = sp[1];
                                    dp[2] = sp[0];
                                    dp[3] = 255;
                                    sp += 4;
                                    dp += 4;
                                }
                            }
                        }
                    }
                    wl_shm_buffer_end_access(shb);
                    s->bufW = bw;
                    s->bufH = bh;
                    s->bufScale = scale;
                    s->hasContent = true;
                    contentChanged = true;
                }
            }
            // The compositor keeps its own snapshot, so the client buffer can be
            // released immediately and reused for the next frame.
            release_buffer(newBuffer);
        }
    }

    if (unmapRequested) {
        s->hasContent = false;
        s->pixels.clear();
        s->bufW = 0;
        s->bufH = 0;
        contentChanged = true;
        sizeChanged = true;
    }

    if (!xs->initialConfigured) {
        xs->initialConfigured = true;
        if (xs->toplevel) {
            configure_toplevel(xs->toplevel);
        } else if (xs->popup) {
            compute_popup_relative(xs->popup);
            configure_popup_initial(xs->popup);
        }
    }

    const bool shouldMap = s->hasContent && (xs->toplevel || xs->popup);
    if (xs->toplevel) {
        if (shouldMap && !xs->toplevel->mapped) {
            map_toplevel(xs->toplevel);
        } else if (!shouldMap && xs->toplevel->mapped) {
            unmap_toplevel(xs->toplevel);
        }
    } else if (xs->popup) {
        if (shouldMap && !xs->popup->mapped) {
            map_popup(xs->popup);
        } else if (!shouldMap && xs->popup->mapped) {
            unmap_popup(xs->popup, false);
        }
    }

    if (shouldMap) {
        if (sizeChanged) {
            mark_full_damage();
        } else if (contentChanged) {
            add_damage(Rect{s->outX, s->outY, s->logicalW(), s->logicalH()});
            for (const Rect& r : damageList) {
                add_damage(Rect{s->outX + r.x, s->outY + r.y, r.w, r.h});
            }
            dirty = true;
        } else if (!damageList.empty()) {
            for (const Rect& r : damageList) {
                add_damage(Rect{s->outX + r.x, s->outY + r.y, r.w, r.h});
            }
            dirty = true;
        }
    } else if (sizeChanged) {
        mark_full_damage();
    }

    if (dirty || !s->callbacks.empty()) schedule_tick();
}

void WlServer::Impl::surface_resource_destroyed(wl_resource* res) {
    Surface* s = static_cast<Surface*>(wl_resource_get_user_data(res));
    if (!s) return;
    Impl* srv = s->srv;
    if (!srv) {
        delete s;
        return;
    }
    s->res = nullptr;

    XdgSurface* xs = s->xdg;
    if (xs) {
        if (xs->toplevel && xs->toplevel->mapped) srv->unmap_toplevel(xs->toplevel);
        if (xs->popup && xs->popup->mapped) srv->unmap_popup(xs->popup, false);
    } else {
        if (s->pendingAttach && s->pendingBuffer) srv->release_buffer(s->pendingBuffer);
    }
    s->pendingAttach = false;
    s->pendingBuffer = nullptr;

    // Destroy pending frame callback resources; the destroy listener removes
    // the nodes from s->callbacks.
    std::vector<FrameCallback*> cbs = s->callbacks;
    for (FrameCallback* cb : cbs) {
        if (cb->res) {
            wl_resource* cbRes = cb->res;
            cb->res = nullptr;
            wl_resource_destroy(cbRes);
        }
    }
    s->callbacks.clear();

    srv->surfaces.erase(std::remove(srv->surfaces.begin(), srv->surfaces.end(), s), srv->surfaces.end());
    if (srv->pointerFocus == s) srv->pointerFocus = nullptr;
    if (srv->keyboardFocus == s) {
        srv->keyboardFocus = nullptr;
        srv->update_keyboard_focus();
    }
    if (xs) {
        // XdgSurface may outlive the wl_surface; it owns the allocation now and
        // deletes it in xdg_surface_destroyed().
        s->xdg = xs;
    } else {
        delete s;
    }
}

// ---------------------------------------------------------------------------
// Output
// ---------------------------------------------------------------------------

void WlServer::Impl::send_output_info(wl_resource* res) {
    wl_output_send_geometry(res, 0, 0, 270, 160, WL_OUTPUT_SUBPIXEL_UNKNOWN, "emboss",
                            "wayland-virtual", WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(res, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, outputW,
                        outputH, 60000);
    if (wl_resource_get_version(res) >= WL_OUTPUT_SCALE_SINCE_VERSION) {
        wl_output_send_scale(res, 1);
    }
    if (wl_resource_get_version(res) >= WL_OUTPUT_DONE_SINCE_VERSION) {
        wl_output_send_done(res);
    }
}

void WlServer::Impl::send_surface_enter(Surface* s) {
    if (!s || !s->res || s->outputEntered) return;
    wl_client* client = wl_resource_get_client(s->res);
    bool sent = false;
    for (wl_resource* ores : outputResources) {
        if (ores && wl_resource_get_client(ores) == client) {
            wl_surface_send_enter(s->res, ores);
            sent = true;
        }
    }
    s->outputEntered = sent;
}

void WlServer::Impl::send_surface_leave(Surface* s) {
    if (!s || !s->res || !s->outputEntered) return;
    wl_client* client = wl_resource_get_client(s->res);
    for (wl_resource* ores : outputResources) {
        if (ores && wl_resource_get_client(ores) == client) {
            wl_surface_send_leave(s->res, ores);
        }
    }
    s->outputEntered = false;
}

void WlServer::Impl::output_bind(wl_client* client, void* data, uint32_t version,
                                 uint32_t id) {
    Impl* s = static_cast<Impl*>(data);
    wl_resource* res = wl_resource_create(client, &wl_output_interface,
                                          std::min(version, kOutputVersion), id);
    if (!res) return;
    wl_resource_set_implementation(res, &outputImpl, s, output_resource_destroyed);
    s->outputResources.push_back(res);
    s->send_output_info(res);
}

void WlServer::Impl::output_resource_destroyed(wl_resource* res) {
    Impl* s = static_cast<Impl*>(wl_resource_get_user_data(res));
    if (!s) return;
    s->outputResources.erase(
        std::remove(s->outputResources.begin(), s->outputResources.end(), res),
        s->outputResources.end());
}

// ---------------------------------------------------------------------------
// xdg-shell
// ---------------------------------------------------------------------------

void WlServer::Impl::configure_toplevel(Toplevel* tl) {
    if (!tl || !tl->res || !tl->xs || !tl->xs->res) return;
    wl_array states;
    wl_array_init(&states);
    auto addState = [&states](uint32_t value) {
        uint32_t* p = static_cast<uint32_t*>(wl_array_add(&states, sizeof(uint32_t)));
        if (p) *p = value;
    };
    if (tl->maximized) addState(XDG_TOPLEVEL_STATE_MAXIMIZED);
    if (tl->fullscreen) addState(XDG_TOPLEVEL_STATE_FULLSCREEN);
    addState(XDG_TOPLEVEL_STATE_ACTIVATED);
    xdg_toplevel_send_configure(tl->res, outputW, outputH, &states);
    wl_array_release(&states);
    xdg_surface_send_configure(tl->xs->res, ++serialCounter);
    tl->xs->configureSent = true;
}

void WlServer::Impl::compute_popup_relative(Popup* pop) {
    if (!pop) return;
    const Positioner& pos = pop->positioner;
    const int pw = pos.w > 0 ? pos.w : (pop->xs && pop->xs->surface ? pop->xs->surface->logicalW() : 0);
    const int ph = pos.h > 0 ? pos.h : (pop->xs && pop->xs->surface ? pop->xs->surface->logicalH() : 0);
    // Anchor point inside the anchor rectangle, in parent surface coordinates.
    int ax = pos.anchor.x + pos.anchor.w / 2;
    if (pos.anchorBits & XDG_POSITIONER_ANCHOR_LEFT) ax = pos.anchor.x;
    else if (pos.anchorBits & XDG_POSITIONER_ANCHOR_RIGHT) ax = pos.anchor.x + pos.anchor.w;
    int ay = pos.anchor.y + pos.anchor.h / 2;
    if (pos.anchorBits & XDG_POSITIONER_ANCHOR_TOP) ay = pos.anchor.y;
    else if (pos.anchorBits & XDG_POSITIONER_ANCHOR_BOTTOM) ay = pos.anchor.y + pos.anchor.h;
    // Gravity selects which popup edge is placed at the anchor point.
    int x;
    if (pos.gravity & XDG_POSITIONER_GRAVITY_LEFT) x = ax;
    else if (pos.gravity & XDG_POSITIONER_GRAVITY_RIGHT) x = ax - pw;
    else x = ax - pw / 2;
    int y;
    if (pos.gravity & XDG_POSITIONER_GRAVITY_TOP) y = ay;
    else if (pos.gravity & XDG_POSITIONER_GRAVITY_BOTTOM) y = ay - ph;
    else y = ay - ph / 2;
    pop->relX = x + pos.offX;
    pop->relY = y + pos.offY;
}

void WlServer::Impl::configure_popup_initial(Popup* pop) {
    if (!pop || !pop->res || !pop->xs || !pop->xs->res) return;
    int w = pop->positioner.w;
    int h = pop->positioner.h;
    if ((w <= 0 || h <= 0) && pop->xs->surface) {
        w = pop->xs->surface->logicalW();
        h = pop->xs->surface->logicalH();
    }
    if (w <= 0) w = 1;
    if (h <= 0) h = 1;
    xdg_popup_send_configure(pop->res, pop->relX, pop->relY, w, h);
    xdg_surface_send_configure(pop->xs->res, ++serialCounter);
    pop->xs->configureSent = true;
}

void WlServer::Impl::configure_popup_reposition(Popup* pop, uint32_t token) {
    if (!pop) return;
    compute_popup_relative(pop);
    if (pop->res) xdg_popup_send_repositioned(pop->res, token);
    if (pop->res) {
        int w = pop->positioner.w > 0 ? pop->positioner.w
                                      : (pop->xs && pop->xs->surface ? pop->xs->surface->logicalW() : 1);
        int h = pop->positioner.h > 0 ? pop->positioner.h
                                      : (pop->xs && pop->xs->surface ? pop->xs->surface->logicalH() : 1);
        xdg_popup_send_configure(pop->res, pop->relX, pop->relY, std::max(1, w), std::max(1, h));
        if (pop->xs && pop->xs->res) xdg_surface_send_configure(pop->xs->res, ++serialCounter);
    }
    mark_full_damage();
    schedule_tick();
}

void WlServer::Impl::map_toplevel(Toplevel* tl) {
    if (tl->mapped || !tl->xs || !tl->xs->surface) return;
    Surface* s = tl->xs->surface;
    if (!s->res) return;
    tl->mapped = true;
    tl->order = ++toplevelOrder;
    toplevels.push_back(tl);
    owner->windowCount_.fetch_add(1);
    owner->hasWindow_.store(true, std::memory_order_release);
    if (!primaryToplevel) primaryToplevel = tl;
    activeToplevel = tl;
    send_surface_enter(s);
    mark_full_damage();
    update_keyboard_focus();
    schedule_tick();
    log_line("wayland toplevel mapped title='%s' app_id='%s' size=%dx%d", tl->title.c_str(),
             tl->appId.c_str(), s->logicalW(), s->logicalH());
}

void WlServer::Impl::dismiss_popups_until(Popup* target) {
    // Dismiss mapped popups from the top of the stack down to and including
    // target, notifying each client with xdg_popup.done.
    while (!popups.empty()) {
        Popup* top = popups.back();
        unmap_popup(top, true);
        if (top == target) break;
    }
}

void WlServer::Impl::unmap_toplevel(Toplevel* tl) {
    if (!tl->mapped) return;
    tl->mapped = false;
    toplevels.erase(std::remove(toplevels.begin(), toplevels.end(), tl), toplevels.end());
    owner->windowCount_.fetch_sub(1);

    // Popups belong to this window; dismiss them all (single-window host).
    std::vector<Popup*> openPopups = popups;
    for (Popup* p : openPopups) {
        unmap_popup(p, true);
    }

    Surface* s = (tl->xs) ? tl->xs->surface : nullptr;
    if (s) send_surface_leave(s);

    if (activeToplevel == tl) {
        activeToplevel = toplevels.empty() ? nullptr : toplevels.back();
    }
    if (primaryToplevel == tl) {
        primaryToplevel = nullptr;
        owner->windowClosed_.store(true, std::memory_order_release);
        log_line("wayland primary toplevel closed");
    }
    mark_full_damage();
    update_keyboard_focus();
    schedule_tick();
}

void WlServer::Impl::map_popup(Popup* pop) {
    if (pop->mapped || !pop->xs || !pop->xs->surface) return;
    Surface* s = pop->xs->surface;
    if (!s->res) return;
    pop->mapped = true;
    pop->order = ++popupOrder;
    popups.push_back(pop);
    send_surface_enter(s);
    mark_full_damage();
    update_keyboard_focus();
    schedule_tick();
}

void WlServer::Impl::unmap_popup(Popup* pop, bool notifyClient) {
    if (!pop->mapped) return;
    pop->mapped = false;
    pop->dismissed = true;
    popups.erase(std::remove(popups.begin(), popups.end(), pop), popups.end());
    if (notifyClient && pop->res) {
        xdg_popup_send_popup_done(pop->res);
    }
    Surface* s = (pop->xs) ? pop->xs->surface : nullptr;
    if (s) send_surface_leave(s);
    if (pointerFocus == s) {
        pointerFocus = nullptr;
        Surface* under = surface_at(pointerX, pointerY);
        if (under) change_pointer_focus(under, pointerX, pointerY);
    }
    mark_full_damage();
    update_keyboard_focus();
    schedule_tick();
}

void WlServer::Impl::positioner_destroyed(wl_resource* res) {
    Positioner* pos = static_cast<Positioner*>(wl_resource_get_user_data(res));
    delete pos;
}

void WlServer::Impl::xdg_surface_destroyed(wl_resource* res) {
    XdgSurface* xs = static_cast<XdgSurface*>(wl_resource_get_user_data(res));
    if (!xs) return;
    Impl* srv = xs->srv;
    if (xs->toplevel && xs->toplevel->mapped && srv) srv->unmap_toplevel(xs->toplevel);
    if (xs->popup && xs->popup->mapped && srv) srv->unmap_popup(xs->popup, false);
    if (xs->toplevel) {
        xs->toplevel->xs = nullptr;
        xs->toplevel = nullptr;
    }
    if (xs->popup) {
        xs->popup->xs = nullptr;
        xs->popup = nullptr;
    }
    Surface* s = xs->surface;
    if (s) {
        s->xdg = nullptr;
        if (!s->res) {
            delete s;
        }
    }
    delete xs;
}

void WlServer::Impl::toplevel_destroyed(wl_resource* res) {
    Toplevel* tl = static_cast<Toplevel*>(wl_resource_get_user_data(res));
    if (!tl) return;
    if (tl->mapped && tl->srv) tl->srv->unmap_toplevel(tl);
    XdgSurface* xs = tl->xs;
    if (xs) {
        if (xs->toplevel == tl) {
            xs->toplevel = nullptr;
            if (xs->kind == XdgSurface::Kind::Toplevel) xs->kind = XdgSurface::Kind::None;
        }
    }
    delete tl;
}

void WlServer::Impl::popup_destroyed(wl_resource* res) {
    Popup* pop = static_cast<Popup*>(wl_resource_get_user_data(res));
    if (!pop) return;
    if (pop->mapped && pop->srv) pop->srv->unmap_popup(pop, false);
    XdgSurface* xs = pop->xs;
    if (xs) {
        if (xs->popup == pop) {
            xs->popup = nullptr;
            if (xs->kind == XdgSurface::Kind::Popup) xs->kind = XdgSurface::Kind::None;
        }
    }
    delete pop;
}

void WlServer::Impl::wm_base_bind(wl_client* client, void* data, uint32_t version,
                                  uint32_t id) {
    Impl* s = static_cast<Impl*>(data);
    wl_resource* res = wl_resource_create(client, &xdg_wm_base_interface,
                                          std::min(version, kXdgWmBaseVersion), id);
    if (!res) return;
    wl_resource_set_implementation(res, &xdgWmBaseImpl, s, nullptr);
}

// ---------------------------------------------------------------------------
// Seat, pointer, keyboard
// ---------------------------------------------------------------------------

WlServer::Impl::SeatClient* WlServer::Impl::find_seat_client(wl_client* client) {
    for (SeatClient* sc : seats) {
        if (sc->client == client) return sc;
    }
    return nullptr;
}

WlServer::Impl::PointerClient* WlServer::Impl::find_pointer(Surface* s) {
    if (!s || !s->res) return nullptr;
    SeatClient* sc = find_seat_client(wl_resource_get_client(s->res));
    return (sc && sc->pointer && sc->pointer->res) ? sc->pointer : nullptr;
}

WlServer::Impl::KeyboardClient* WlServer::Impl::find_keyboard(Surface* s) {
    if (!s || !s->res) return nullptr;
    SeatClient* sc = find_seat_client(wl_resource_get_client(s->res));
    return (sc && sc->keyboard && sc->keyboard->res) ? sc->keyboard : nullptr;
}

void WlServer::Impl::send_keymap(KeyboardClient* kb) {
    if (!kb || !kb->res) return;
    const size_t size = keymapString.size();
    if (size == 0) return;
    int fd = memfd_create("emboss-keymap", MFD_CLOEXEC);
    if (fd < 0) return;
    if (ftruncate(fd, off_t(size)) != 0) {
        ::close(fd);
        return;
    }
    void* map = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        ::close(fd);
        return;
    }
    std::memcpy(map, keymapString.data(), size);
    munmap(map, size);
    wl_keyboard_send_keymap(kb->res, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, uint32_t(size));
    ::close(fd);
}

void WlServer::Impl::send_modifiers(KeyboardClient* kb) {
    if (!kb || !kb->res || !kb->state) return;
    const uint32_t depressed = xkb_state_serialize_mods(kb->state, XKB_STATE_MODS_DEPRESSED);
    const uint32_t latched = xkb_state_serialize_mods(kb->state, XKB_STATE_MODS_LATCHED);
    const uint32_t locked = xkb_state_serialize_mods(kb->state, XKB_STATE_MODS_LOCKED);
    const uint32_t group = xkb_state_serialize_layout(kb->state, XKB_STATE_LAYOUT_EFFECTIVE);
    wl_keyboard_send_modifiers(kb->res, ++serialCounter, depressed, latched, locked, group);
}

void WlServer::Impl::surface_enter_send(KeyboardClient* kb, Surface* s) {
    if (!kb || !kb->res || !s || !s->res) return;
    wl_array keys;
    wl_array_init(&keys);
    for (uint32_t code : pressedKeys) {
        uint32_t* p = static_cast<uint32_t*>(wl_array_add(&keys, sizeof(uint32_t)));
        if (p) *p = code;
    }
    wl_keyboard_send_enter(kb->res, ++serialCounter, s->res, &keys);
    wl_array_release(&keys);
    send_modifiers(kb);
}

void WlServer::Impl::text_input_focus_change(Surface* oldSurface, Surface* newSurface) {
    for (TextInput* ti : textInputs) {
        if (!ti || !ti->res) continue;
        if (ti->entered && ti->entered != newSurface) {
            if (ti->entered->res) zwp_text_input_v3_send_leave(ti->res, ti->entered->res);
            ti->entered = nullptr;
        }
        if (newSurface && newSurface->res && ti->enabled && ti->entered != newSurface &&
            wl_resource_get_client(ti->res) == wl_resource_get_client(newSurface->res)) {
            zwp_text_input_v3_send_enter(ti->res, newSurface->res);
            ti->entered = newSurface;
        }
    }
}

void WlServer::Impl::set_keyboard_focus(Surface* s) {
    if (s == keyboardFocus) return;
    Surface* old = keyboardFocus;
    keyboardFocus = s;
    if (old && old->res) {
        KeyboardClient* kb = find_keyboard(old);
        if (kb && kb->res) {
            wl_keyboard_send_leave(kb->res, ++serialCounter, old->res);
        }
    }
    text_input_focus_change(old, s);
    if (s && s->res) {
        KeyboardClient* kb = find_keyboard(s);
        if (kb) surface_enter_send(kb, s);
    }
}

WlServer::Impl::Surface* WlServer::Impl::desired_focus() {
    if (!popups.empty()) {
        Popup* top = popups.back();
        if (top->xs && top->xs->surface && top->xs->surface->res) return top->xs->surface;
    }
    if (activeToplevel && activeToplevel->mapped && activeToplevel->xs &&
        activeToplevel->xs->surface && activeToplevel->xs->surface->res) {
        return activeToplevel->xs->surface;
    }
    return nullptr;
}

void WlServer::Impl::update_keyboard_focus() { set_keyboard_focus(desired_focus()); }

void WlServer::Impl::send_key(int evdev, bool pressed) {
    KeyboardClient* kb = keyboardFocus ? find_keyboard(keyboardFocus) : nullptr;
    if (!kb || !kb->res || !kb->state) return;
    xkb_state_update_key(kb->state, xkb_keycode_t(evdev) + kXkbKeycodeOffset,
                         pressed ? XKB_KEY_DOWN : XKB_KEY_UP);
    if (pressed) pressedKeys.insert(uint32_t(evdev));
    else pressedKeys.erase(uint32_t(evdev));
    wl_keyboard_send_key(kb->res, ++serialCounter, monotonic_ms(), uint32_t(evdev),
                         pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
    send_modifiers(kb);
}

void WlServer::Impl::sync_modifiers(uint8_t mods) {
    KeyboardClient* kb = keyboardFocus ? find_keyboard(keyboardFocus) : nullptr;
    if (!kb || !kb->res || !kb->state) return;
    struct Entry {
        uint8_t bit;
        const char* name;
        int evdev;
    };
    static const Entry kEntries[] = {
        {ModShift, "Shift", KEY_LEFTSHIFT},
        {ModCtrl, "Control", KEY_LEFTCTRL},
        {ModAlt, "Mod1", KEY_LEFTALT},
        {ModSuper, "Mod4", KEY_LEFTMETA},
    };
    for (const Entry& entry : kEntries) {
        const bool want = (mods & entry.bit) != 0;
        const bool active =
            xkb_state_mod_name_is_active(kb->state, entry.name, XKB_STATE_MODS_EFFECTIVE) > 0;
        if (want != active) send_key(entry.evdev, want);
    }
}

bool WlServer::Impl::key_for_codepoint(uint32_t cp, int& evdev, bool& shift) const {
    if (!xkbKeymap) return false;
    const xkb_keysym_t target = xkb_utf32_to_keysym(cp);
    if (target == XKB_KEY_NoSymbol) return false;
    for (int keycode = 8; keycode < 256; ++keycode) {
        for (int level = 0; level < 2; ++level) {
            const xkb_keysym_t* syms = nullptr;
            const int count = xkb_keymap_key_get_syms_by_level(
                xkbKeymap, xkb_keycode_t(keycode), 0, level, &syms);
            for (int i = 0; i < count; ++i) {
                if (syms[i] == target) {
                    evdev = keycode - 8;
                    shift = level == 1;
                    return true;
                }
            }
        }
    }
    return false;
}

void WlServer::Impl::inject_text(const std::string& text) {
    if (text.empty()) return;
    // Prefer text-input-v3 (used by GTK/Qt/Electron; also the only path that can
    // deliver non-Latin text).
    for (TextInput* ti : textInputs) {
        if (ti && ti->res && ti->enabled && ti->entered && ti->entered == keyboardFocus) {
            zwp_text_input_v3_send_preedit_string(ti->res, "", 0, 0);
            zwp_text_input_v3_send_commit_string(ti->res, text.c_str());
            zwp_text_input_v3_send_done(ti->res, ++serialCounter);
            return;
        }
    }
    // Fallback: synthesize key events for characters the keymap can type.
    size_t pos = 0;
    while (pos < text.size()) {
        uint32_t cp = 0;
        if (!parse_utf8(text, pos, cp)) continue;
        int evdev = -1;
        bool shift = false;
        if (!key_for_codepoint(cp, evdev, shift)) continue;
        if (shift) send_key(KEY_LEFTSHIFT, true);
        send_key(evdev, true);
        send_key(evdev, false);
        if (shift) send_key(KEY_LEFTSHIFT, false);
    }
}

void WlServer::Impl::inject_key(const KeyEvent& event) {
    if (event.code == 0) {
        if (event.phase != KeyPhase::Up && !event.text.empty()) inject_text(event.text);
        return;
    }
    const int evdev = evdev_from_hid(event.code);
    if (evdev < 0) return;
    if (event.phase == KeyPhase::Repeat) return;  // clients auto-repeat from repeat_info
    if (!is_modifier_evdev(evdev)) {
        // Reconcile modifier state with the flags reported by the terminal. This
        // matters for terminals that encode Ctrl/Alt as flags on the key event
        // instead of sending separate modifier key events.
        sync_modifiers(event.mods);
    }
    send_key(evdev, event.phase == KeyPhase::Down);
}

WlServer::Impl::Surface* WlServer::Impl::surface_at(int x, int y) const {
    for (auto it = popups.rbegin(); it != popups.rend(); ++it) {
        Popup* pop = *it;
        Surface* s = (pop->xs && pop->xs->surface) ? pop->xs->surface : nullptr;
        if (s && s->hasContent && x >= s->outX && x < s->outX + s->logicalW() && y >= s->outY &&
            y < s->outY + s->logicalH()) {
            return s;
        }
    }
    for (auto it = toplevels.rbegin(); it != toplevels.rend(); ++it) {
        Toplevel* tl = *it;
        Surface* s = (tl->xs && tl->xs->surface) ? tl->xs->surface : nullptr;
        if (s && s->hasContent && x >= s->outX && x < s->outX + s->logicalW() && y >= s->outY &&
            y < s->outY + s->logicalH()) {
            return s;
        }
    }
    return nullptr;
}

WlServer::Impl::Toplevel* WlServer::Impl::toplevel_for_surface(Surface* s) const {
    if (!s) return nullptr;
    for (Toplevel* tl : toplevels) {
        if (tl->xs && tl->xs->surface == s) return tl;
    }
    return nullptr;
}

void WlServer::Impl::pointer_frame(PointerClient* pc) {
    if (pc && pc->res && wl_resource_get_version(pc->res) >= WL_POINTER_FRAME_SINCE_VERSION) {
        wl_pointer_send_frame(pc->res);
    }
}

void WlServer::Impl::change_pointer_focus(Surface* target, int x, int y) {
    if (target == pointerFocus) return;
    if (pointerFocus && pointerFocus->res) {
        PointerClient* old = find_pointer(pointerFocus);
        if (old && old->res) {
            wl_pointer_send_leave(old->res, ++serialCounter, pointerFocus->res);
            pointer_frame(old);
        }
    }
    pointerFocus = target;
    if (target && target->res) {
        PointerClient* pc = find_pointer(target);
        if (pc && pc->res) {
            wl_pointer_send_enter(pc->res, ++serialCounter, target->res,
                                  wl_fixed_from_int(x - target->outX),
                                  wl_fixed_from_int(y - target->outY));
            pointer_frame(pc);
        }
    }
}

bool WlServer::Impl::popup_chain_contains(Popup* root, Surface* target) const {
    if (!root || !target) return false;
    for (Popup* pop : popups) {
        if (pop == root) continue;
        if (pop->order < root->order) continue;
        Surface* s = (pop->xs) ? pop->xs->surface : nullptr;
        if (s == target) return true;
    }
    Surface* rs = (root->xs) ? root->xs->surface : nullptr;
    return rs == target;
}

void WlServer::Impl::dismiss_popup_on_outside_click() {
    if (popups.empty()) return;
    Popup* grab = nullptr;
    for (auto it = popups.rbegin(); it != popups.rend(); ++it) {
        if ((*it)->grabbed) {
            grab = *it;
            break;
        }
    }
    if (grab) dismiss_popups_until(grab);
}

void WlServer::Impl::inject_pointer(const PointerEvent& event) {
    using Type = PointerEvent::Type;
    if (event.type == Type::Scroll) {
        pointerX = event.x;
        pointerY = event.y;
        Surface* under = surface_at(event.x, event.y);
        if (under && under != pointerFocus) change_pointer_focus(under, event.x, event.y);
        Surface* target = under ? under : pointerFocus;
        if (!target || !target->res) return;
        PointerClient* pc = find_pointer(target);
        if (!pc || !pc->res) return;
        const uint32_t time = monotonic_ms();
        const double vertical = -double(event.dy) * 10.0;
        const double horizontal = double(event.dx) * 10.0;
        const bool v5 = wl_resource_get_version(pc->res) >= WL_POINTER_FRAME_SINCE_VERSION;
        if (vertical != 0.0) {
            wl_pointer_send_axis(pc->res, time, WL_POINTER_AXIS_VERTICAL_SCROLL,
                                 wl_fixed_from_double(vertical));
            if (v5) {
                wl_pointer_send_axis_source(pc->res, WL_POINTER_AXIS_SOURCE_WHEEL);
                wl_pointer_send_axis_discrete(pc->res, WL_POINTER_AXIS_VERTICAL_SCROLL,
                                              -int(std::lround(event.dy)));
            }
        }
        if (horizontal != 0.0) {
            wl_pointer_send_axis(pc->res, time, WL_POINTER_AXIS_HORIZONTAL_SCROLL,
                                 wl_fixed_from_double(horizontal));
            if (v5) {
                wl_pointer_send_axis_source(pc->res, WL_POINTER_AXIS_SOURCE_WHEEL);
                wl_pointer_send_axis_discrete(pc->res, WL_POINTER_AXIS_HORIZONTAL_SCROLL,
                                              int(std::lround(event.dx)));
            }
        }
        pointer_frame(pc);
        return;
    }

    pointerX = event.x;
    pointerY = event.y;
    Surface* target = surface_at(event.x, event.y);

    if (event.type == Type::Down && !popups.empty()) {
        Popup* grab = nullptr;
        for (auto it = popups.rbegin(); it != popups.rend(); ++it) {
            if ((*it)->grabbed) {
                grab = *it;
                break;
            }
        }
        if (grab && !popup_chain_contains(grab, target)) {
            dismiss_popups_until(grab);
            return;  // the click only dismisses the popup
        }
    }

    if (target != pointerFocus) change_pointer_focus(target, event.x, event.y);
    if (!target || !target->res) return;
    PointerClient* pc = find_pointer(target);
    if (!pc || !pc->res) return;

    const uint32_t time = monotonic_ms();
    const int localX = event.x - target->outX;
    const int localY = event.y - target->outY;
    wl_pointer_send_motion(pc->res, time, wl_fixed_from_int(localX),
                           wl_fixed_from_int(localY));
    if (event.type == Type::Down || event.type == Type::Up) {
        if (event.type == Type::Down) {
            Toplevel* tl = toplevel_for_surface(target);
            if (tl) {
                activeToplevel = tl;
                update_keyboard_focus();
            }
        }
        uint32_t button = 0;
        if (event.button == 0) button = BTN_LEFT;
        else if (event.button == 1) button = BTN_MIDDLE;
        else if (event.button == 2) button = BTN_RIGHT;
        if (button != 0) {
            wl_pointer_send_button(pc->res, ++serialCounter, time, button,
                                   event.type == Type::Down ? WL_POINTER_BUTTON_STATE_PRESSED
                                                            : WL_POINTER_BUTTON_STATE_RELEASED);
        }
    }
    pointer_frame(pc);
}

// ---------------------------------------------------------------------------
// Seat resources and trampolines
// ---------------------------------------------------------------------------

void WlServer::Impl::seat_bind(wl_client* client, void* data, uint32_t version, uint32_t id) {
    Impl* s = static_cast<Impl*>(data);
    const uint32_t v = std::min(version, kSeatVersion);
    wl_resource* res = wl_resource_create(client, &wl_seat_interface, v, id);
    if (!res) return;
    SeatClient* sc = new SeatClient();
    sc->srv = s;
    sc->client = client;
    sc->res = res;
    wl_resource_set_implementation(res, &seatImpl, sc, seat_resource_destroyed);
    s->seats.push_back(sc);
    wl_seat_send_capabilities(res, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
    if (v >= WL_SEAT_NAME_SINCE_VERSION) wl_seat_send_name(res, "seat0");
}

void WlServer::Impl::seat_get_pointer_cb(wl_client* client, wl_resource* res, uint32_t id) {
    SeatClient* sc = static_cast<SeatClient*>(wl_resource_get_user_data(res));
    if (!sc) return;
    Impl* s = sc->srv;
    const uint32_t v = std::min<uint32_t>(uint32_t(wl_resource_get_version(res)), kPointerVersion);
    wl_resource* pRes = wl_resource_create(client, &wl_pointer_interface, v, id);
    if (!pRes) return;
    PointerClient* pc = new PointerClient();
    pc->owner = sc;
    pc->res = pRes;
    wl_resource_set_implementation(pRes, &pointerImpl, pc, pointer_resource_destroyed);
    sc->pointer = pc;
    if (s->pointerFocus && s->pointerFocus->res &&
        wl_resource_get_client(s->pointerFocus->res) == client) {
        wl_pointer_send_enter(pRes, ++s->serialCounter, s->pointerFocus->res,
                              wl_fixed_from_int(s->pointerX - s->pointerFocus->outX),
                              wl_fixed_from_int(s->pointerY - s->pointerFocus->outY));
        s->pointer_frame(pc);
    }
}

void WlServer::Impl::seat_get_keyboard_cb(wl_client* client, wl_resource* res, uint32_t id) {
    SeatClient* sc = static_cast<SeatClient*>(wl_resource_get_user_data(res));
    if (!sc) return;
    Impl* s = sc->srv;
    const uint32_t v = std::min<uint32_t>(uint32_t(wl_resource_get_version(res)), kSeatVersion);
    wl_resource* kRes = wl_resource_create(client, &wl_keyboard_interface, v, id);
    if (!kRes) return;
    KeyboardClient* kb = new KeyboardClient();
    kb->owner = sc;
    kb->res = kRes;
    kb->state = xkb_state_new(s->xkbKeymap);
    wl_resource_set_implementation(kRes, &keyboardImpl, kb, keyboard_resource_destroyed);
    sc->keyboard = kb;
    s->send_keymap(kb);
    if (wl_resource_get_version(kRes) >= WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION) {
        wl_keyboard_send_repeat_info(kRes, kKeyRepeatRate, kKeyRepeatDelay);
    }
    if (s->keyboardFocus && s->keyboardFocus->res &&
        wl_resource_get_client(s->keyboardFocus->res) == client) {
        s->surface_enter_send(kb, s->keyboardFocus);
    }
}

void WlServer::Impl::seat_get_touch_cb(wl_client* client, wl_resource* res, uint32_t id) {
    (void)id;
    wl_resource_post_error(res, WL_SEAT_ERROR_MISSING_CAPABILITY,
                           "this seat has no touch capability");
}

void WlServer::Impl::seat_release_cb(wl_client*, wl_resource* res) { wl_resource_destroy(res); }

void WlServer::Impl::seat_resource_destroyed(wl_resource* res) {
    SeatClient* sc = static_cast<SeatClient*>(wl_resource_get_user_data(res));
    if (!sc) return;
    Impl* s = sc->srv;
    s->seats.erase(std::remove(s->seats.begin(), s->seats.end(), sc), s->seats.end());
    if (sc->pointer) {
        sc->pointer->owner = nullptr;
    }
    if (sc->keyboard) {
        sc->keyboard->owner = nullptr;
    }
    sc->res = nullptr;
    delete sc;
}

void WlServer::Impl::pointer_resource_destroyed(wl_resource* res) {
    PointerClient* pc = static_cast<PointerClient*>(wl_resource_get_user_data(res));
    if (!pc) return;
    if (pc->owner && pc->owner->pointer == pc) pc->owner->pointer = nullptr;
    delete pc;
}

void WlServer::Impl::keyboard_resource_destroyed(wl_resource* res) {
    KeyboardClient* kb = static_cast<KeyboardClient*>(wl_resource_get_user_data(res));
    if (!kb) return;
    if (kb->owner && kb->owner->keyboard == kb) kb->owner->keyboard = nullptr;
    if (kb->state) {
        xkb_state_unref(kb->state);
        kb->state = nullptr;
    }
    delete kb;
}

void WlServer::Impl::pointer_release_cb(wl_client*, wl_resource* res) { wl_resource_destroy(res); }
void WlServer::Impl::keyboard_release_cb(wl_client*, wl_resource* res) { wl_resource_destroy(res); }

void WlServer::Impl::pointer_set_cursor_cb(wl_client*, wl_resource* res, uint32_t,
                                           wl_resource* surface, int32_t, int32_t) {
    if (!surface) return;
    Surface* s = static_cast<Surface*>(wl_resource_get_user_data(surface));
    if (s && !s->xdg) s->cursor = true;
}

// ---------------------------------------------------------------------------
// Text input
// ---------------------------------------------------------------------------

void WlServer::Impl::text_input_manager_bind(wl_client* client, void* data, uint32_t version,
                                             uint32_t id) {
    Impl* s = static_cast<Impl*>(data);
    wl_resource* res = wl_resource_create(
        client, &zwp_text_input_manager_v3_interface,
        std::min(version, kTextInputManagerVersion), id);
    if (!res) return;
    wl_resource_set_implementation(res, &textInputManagerImpl, s, nullptr);
}

void WlServer::Impl::text_input_destroyed(wl_resource* res) {
    TextInput* ti = static_cast<TextInput*>(wl_resource_get_user_data(res));
    if (!ti) return;
    Impl* s = ti->srv;
    s->textInputs.erase(std::remove(s->textInputs.begin(), s->textInputs.end(), ti),
                        s->textInputs.end());
    delete ti;
}

void WlServer::Impl::text_input_commit(TextInput* ti) {
    if (!ti || !ti->res) return;
    ti->enabled = ti->pendingEnabled;
    if (ti->enabled) {
        if (keyboardFocus && keyboardFocus->res && !ti->entered &&
            wl_resource_get_client(ti->res) == wl_resource_get_client(keyboardFocus->res)) {
            ti->entered = keyboardFocus;
            zwp_text_input_v3_send_enter(ti->res, keyboardFocus->res);
        }
    } else if (ti->entered) {
        if (ti->entered->res) zwp_text_input_v3_send_leave(ti->res, ti->entered->res);
        ti->entered = nullptr;
    }
}

// ---------------------------------------------------------------------------
// Core protocol trampolines
// ---------------------------------------------------------------------------

void WlServer::Impl::compositor_bind(wl_client* client, void* data, uint32_t version,
                                     uint32_t id) {
    Impl* s = static_cast<Impl*>(data);
    wl_resource* res = wl_resource_create(client, &wl_compositor_interface,
                                          std::min(version, kCompositorVersion), id);
    if (!res) return;
    wl_resource_set_implementation(res, &compositorImpl, s, nullptr);
}

void WlServer::Impl::compositor_create_surface_cb(wl_client* client, wl_resource* res,
                                                  uint32_t id) {
    Impl* s = static_cast<Impl*>(wl_resource_get_user_data(res));
    s->create_surface(client, id, wl_resource_get_version(res));
}

void WlServer::Impl::compositor_create_region_cb(wl_client* client, wl_resource* res,
                                                 uint32_t id) {
    wl_resource* region = wl_resource_create(client, &wl_region_interface, 1, id);
    if (!region) return;
    wl_resource_set_implementation(region, &regionImpl, nullptr, nullptr);
}

void WlServer::Impl::compositor_release_cb(wl_client*, wl_resource* res) {
    wl_resource_destroy(res);
}

void WlServer::Impl::region_destroy_cb(wl_client*, wl_resource* res) { wl_resource_destroy(res); }
void WlServer::Impl::region_add_cb(wl_client*, wl_resource*, int32_t, int32_t, int32_t,
                                   int32_t) {}
void WlServer::Impl::region_subtract_cb(wl_client*, wl_resource*, int32_t, int32_t, int32_t,
                                        int32_t) {}

void WlServer::Impl::surface_destroy_cb(wl_client*, wl_resource* res) {
    wl_resource_destroy(res);
}

void WlServer::Impl::surface_attach_cb(wl_client*, wl_resource* res, wl_resource* buffer,
                                       int32_t x, int32_t y) {
    Surface* s = static_cast<Surface*>(wl_resource_get_user_data(res));
    if (s) s->srv->attach(s, buffer, x, y);
}

void WlServer::Impl::surface_damage_cb(wl_client*, wl_resource* res, int32_t x, int32_t y,
                                       int32_t w, int32_t h) {
    Surface* s = static_cast<Surface*>(wl_resource_get_user_data(res));
    if (s) s->srv->damage(s, x, y, w, h);
}

void WlServer::Impl::surface_frame_cb(wl_client* client, wl_resource* res, uint32_t callback) {
    Surface* s = static_cast<Surface*>(wl_resource_get_user_data(res));
    if (s) s->srv->add_frame_callback(s, client, callback);
}

void WlServer::Impl::surface_set_opaque_region_cb(wl_client*, wl_resource*, wl_resource*) {}
void WlServer::Impl::surface_set_input_region_cb(wl_client*, wl_resource*, wl_resource*) {}

void WlServer::Impl::surface_commit_cb(wl_client*, wl_resource* res) {
    Surface* s = static_cast<Surface*>(wl_resource_get_user_data(res));
    if (s) s->srv->commit(s);
}

void WlServer::Impl::surface_set_buffer_transform_cb(wl_client*, wl_resource*, int32_t) {}

void WlServer::Impl::surface_set_buffer_scale_cb(wl_client*, wl_resource* res, int32_t scale) {
    Surface* s = static_cast<Surface*>(wl_resource_get_user_data(res));
    if (s) s->pendingScale = scale > 0 ? scale : 1;
}

void WlServer::Impl::surface_damage_buffer_cb(wl_client*, wl_resource* res, int32_t x,
                                              int32_t y, int32_t w, int32_t h) {
    Surface* s = static_cast<Surface*>(wl_resource_get_user_data(res));
    if (!s || w <= 0 || h <= 0) return;
    const int scale = s->pendingScale > 0 ? s->pendingScale : 1;
    s->srv->damage(s, x / scale, y / scale, (w + scale - 1) / scale, (h + scale - 1) / scale);
}

void WlServer::Impl::surface_offset_cb(wl_client*, wl_resource*, int32_t, int32_t) {}

void WlServer::Impl::output_release_cb(wl_client*, wl_resource* res) {
    wl_resource_destroy(res);
}

// ---------------------------------------------------------------------------
// xdg-shell trampolines
// ---------------------------------------------------------------------------

void WlServer::Impl::wm_base_destroy_cb(wl_client*, wl_resource* res) {
    wl_resource_destroy(res);
}

void WlServer::Impl::wm_base_create_positioner_cb(wl_client* client, wl_resource* res,
                                                  uint32_t id) {
    Impl* s = static_cast<Impl*>(wl_resource_get_user_data(res));
    wl_resource* pRes = wl_resource_create(client, &xdg_positioner_interface,
                                           wl_resource_get_version(res), id);
    if (!pRes) return;
    Positioner* pos = new Positioner();
    wl_resource_set_implementation(pRes, &positionerImpl, pos, positioner_destroyed);
    (void)s;
}

void WlServer::Impl::wm_base_get_xdg_surface_cb(wl_client* client, wl_resource* res,
                                                uint32_t id, wl_resource* surfaceRes) {
    Impl* s = static_cast<Impl*>(wl_resource_get_user_data(res));
    Surface* surface = static_cast<Surface*>(wl_resource_get_user_data(surfaceRes));
    if (!s || !surface) return;
    if (surface->xdg) {
        wl_resource_post_error(res, XDG_WM_BASE_ERROR_ROLE,
                               "the wl_surface already has an xdg_surface role");
        return;
    }
    wl_resource* xsRes = wl_resource_create(client, &xdg_surface_interface,
                                            wl_resource_get_version(res), id);
    if (!xsRes) return;
    XdgSurface* xs = new XdgSurface();
    xs->srv = s;
    xs->res = xsRes;
    xs->surface = surface;
    surface->xdg = xs;
    wl_resource_set_implementation(xsRes, &xdgSurfaceImpl, xs, xdg_surface_destroyed);
}

void WlServer::Impl::wm_base_pong_cb(wl_client*, wl_resource*, uint32_t) {}

void WlServer::Impl::positioner_destroy_cb(wl_client*, wl_resource* res) {
    wl_resource_destroy(res);
}

void WlServer::Impl::positioner_set_size_cb(wl_client*, wl_resource* res, int32_t w,
                                            int32_t h) {
    Positioner* pos = static_cast<Positioner*>(wl_resource_get_user_data(res));
    if (pos) {
        pos->w = w;
        pos->h = h;
    }
}

void WlServer::Impl::positioner_set_anchor_rect_cb(wl_client*, wl_resource* res, int32_t x,
                                                   int32_t y, int32_t w, int32_t h) {
    Positioner* pos = static_cast<Positioner*>(wl_resource_get_user_data(res));
    if (pos) pos->anchor = Rect{x, y, w, h};
}

void WlServer::Impl::positioner_set_anchor_cb(wl_client*, wl_resource* res, uint32_t anchor) {
    Positioner* pos = static_cast<Positioner*>(wl_resource_get_user_data(res));
    if (pos) pos->anchorBits = anchor;
}

void WlServer::Impl::positioner_set_gravity_cb(wl_client*, wl_resource* res, uint32_t gravity) {
    Positioner* pos = static_cast<Positioner*>(wl_resource_get_user_data(res));
    if (pos) pos->gravity = gravity;
}

void WlServer::Impl::positioner_set_constraint_adjustment_cb(wl_client*, wl_resource* res,
                                                             uint32_t adjustment) {
    Positioner* pos = static_cast<Positioner*>(wl_resource_get_user_data(res));
    if (pos) pos->constraint = adjustment;
}

void WlServer::Impl::positioner_set_offset_cb(wl_client*, wl_resource* res, int32_t x,
                                              int32_t y) {
    Positioner* pos = static_cast<Positioner*>(wl_resource_get_user_data(res));
    if (pos) {
        pos->offX = x;
        pos->offY = y;
    }
}

void WlServer::Impl::positioner_set_reactive_cb(wl_client*, wl_resource*) {}
void WlServer::Impl::positioner_set_parent_size_cb(wl_client*, wl_resource*, int32_t,
                                                   int32_t) {}
void WlServer::Impl::positioner_set_parent_configure_cb(wl_client*, wl_resource*, uint32_t) {}

void WlServer::Impl::xdg_surface_destroy_cb(wl_client*, wl_resource* res) {
    wl_resource_destroy(res);
}

void WlServer::Impl::xdg_surface_get_toplevel_cb(wl_client* client, wl_resource* res,
                                                 uint32_t id) {
    XdgSurface* xs = static_cast<XdgSurface*>(wl_resource_get_user_data(res));
    if (!xs) return;
    if (xs->toplevel || xs->popup) {
        wl_resource_post_error(res, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED,
                               "xdg_surface already has a role object");
        return;
    }
    wl_resource* tlRes = wl_resource_create(client, &xdg_toplevel_interface,
                                            wl_resource_get_version(res), id);
    if (!tlRes) return;
    Toplevel* tl = new Toplevel();
    tl->srv = xs->srv;
    tl->xs = xs;
    tl->res = tlRes;
    xs->kind = XdgSurface::Kind::Toplevel;
    xs->toplevel = tl;
    wl_resource_set_implementation(tlRes, &xdgToplevelImpl, tl, toplevel_destroyed);
}

void WlServer::Impl::xdg_surface_get_popup_cb(wl_client* client, wl_resource* res,
                                              uint32_t id, wl_resource* parentRes,
                                              wl_resource* positionerRes) {
    XdgSurface* xs = static_cast<XdgSurface*>(wl_resource_get_user_data(res));
    if (!xs) return;
    if (xs->toplevel || xs->popup) {
        wl_resource_post_error(res, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED,
                               "xdg_surface already has a role object");
        return;
    }
    Positioner* pos = positionerRes
                          ? static_cast<Positioner*>(wl_resource_get_user_data(positionerRes))
                          : nullptr;
    XdgSurface* parent =
        parentRes ? static_cast<XdgSurface*>(wl_resource_get_user_data(parentRes)) : nullptr;
    wl_resource* popRes = wl_resource_create(client, &xdg_popup_interface,
                                             wl_resource_get_version(res), id);
    if (!popRes) return;
    Popup* pop = new Popup();
    pop->srv = xs->srv;
    pop->xs = xs;
    pop->res = popRes;
    pop->parent = parent;
    if (pos) pop->positioner = *pos;
    xs->kind = XdgSurface::Kind::Popup;
    xs->popup = pop;
    wl_resource_set_implementation(popRes, &xdgPopupImpl, pop, popup_destroyed);
    xs->srv->compute_popup_relative(pop);
}

void WlServer::Impl::xdg_surface_set_window_geometry_cb(wl_client*, wl_resource* res,
                                                        int32_t x, int32_t y, int32_t w,
                                                        int32_t h) {
    XdgSurface* xs = static_cast<XdgSurface*>(wl_resource_get_user_data(res));
    if (xs) xs->geometry = Rect{x, y, w, h};
}

void WlServer::Impl::xdg_surface_ack_configure_cb(wl_client*, wl_resource* res,
                                                  uint32_t serial) {
    XdgSurface* xs = static_cast<XdgSurface*>(wl_resource_get_user_data(res));
    if (xs) xs->lastAckSerial = serial;
}

void WlServer::Impl::toplevel_destroy_cb(wl_client*, wl_resource* res) {
    wl_resource_destroy(res);
}

void WlServer::Impl::toplevel_set_parent_cb(wl_client*, wl_resource*, wl_resource*) {}

void WlServer::Impl::toplevel_set_title_cb(wl_client*, wl_resource* res, const char* title) {
    Toplevel* tl = static_cast<Toplevel*>(wl_resource_get_user_data(res));
    if (tl) tl->title = title ? title : "";
}

void WlServer::Impl::toplevel_set_app_id_cb(wl_client*, wl_resource* res, const char* appId) {
    Toplevel* tl = static_cast<Toplevel*>(wl_resource_get_user_data(res));
    if (tl) tl->appId = appId ? appId : "";
}

void WlServer::Impl::toplevel_show_window_menu_cb(wl_client*, wl_resource*, wl_resource*,
                                                  uint32_t, int32_t, int32_t) {}
void WlServer::Impl::toplevel_move_cb(wl_client*, wl_resource*, wl_resource*, uint32_t) {}
void WlServer::Impl::toplevel_resize_cb(wl_client*, wl_resource*, wl_resource*, uint32_t,
                                        uint32_t) {}

void WlServer::Impl::toplevel_set_max_size_cb(wl_client*, wl_resource* res, int32_t w,
                                              int32_t h) {
    Toplevel* tl = static_cast<Toplevel*>(wl_resource_get_user_data(res));
    if (tl) {
        tl->maxW = w;
        tl->maxH = h;
    }
}

void WlServer::Impl::toplevel_set_min_size_cb(wl_client*, wl_resource* res, int32_t w,
                                              int32_t h) {
    Toplevel* tl = static_cast<Toplevel*>(wl_resource_get_user_data(res));
    if (tl) {
        tl->minW = w;
        tl->minH = h;
    }
}

void WlServer::Impl::toplevel_set_maximized_cb(wl_client*, wl_resource* res) {
    Toplevel* tl = static_cast<Toplevel*>(wl_resource_get_user_data(res));
    if (!tl) return;
    tl->maximized = true;
    if (tl->xs && tl->xs->initialConfigured) tl->srv->configure_toplevel(tl);
}

void WlServer::Impl::toplevel_unset_maximized_cb(wl_client*, wl_resource* res) {
    Toplevel* tl = static_cast<Toplevel*>(wl_resource_get_user_data(res));
    if (!tl) return;
    tl->maximized = false;
    if (tl->xs && tl->xs->initialConfigured) tl->srv->configure_toplevel(tl);
}

void WlServer::Impl::toplevel_set_fullscreen_cb(wl_client*, wl_resource* res, wl_resource*) {
    Toplevel* tl = static_cast<Toplevel*>(wl_resource_get_user_data(res));
    if (!tl) return;
    tl->fullscreen = true;
    if (tl->xs && tl->xs->initialConfigured) tl->srv->configure_toplevel(tl);
}

void WlServer::Impl::toplevel_unset_fullscreen_cb(wl_client*, wl_resource* res) {
    Toplevel* tl = static_cast<Toplevel*>(wl_resource_get_user_data(res));
    if (!tl) return;
    tl->fullscreen = false;
    if (tl->xs && tl->xs->initialConfigured) tl->srv->configure_toplevel(tl);
}

void WlServer::Impl::toplevel_set_minimized_cb(wl_client*, wl_resource*) {}

void WlServer::Impl::popup_destroy_cb(wl_client*, wl_resource* res) {
    wl_resource_destroy(res);
}

void WlServer::Impl::popup_grab_cb(wl_client*, wl_resource* res, wl_resource* seat,
                                   uint32_t) {
    Popup* pop = static_cast<Popup*>(wl_resource_get_user_data(res));
    if (!pop) return;
    pop->grabbed = true;
    (void)seat;
}

void WlServer::Impl::popup_reposition_cb(wl_client*, wl_resource* res, wl_resource* positioner,
                                         uint32_t token) {
    Popup* pop = static_cast<Popup*>(wl_resource_get_user_data(res));
    if (!pop) return;
    Positioner* pos = positioner
                          ? static_cast<Positioner*>(wl_resource_get_user_data(positioner))
                          : nullptr;
    if (pos) pop->positioner = *pos;
    pop->srv->configure_popup_reposition(pop, token);
}

// ---------------------------------------------------------------------------
// Text input trampolines
// ---------------------------------------------------------------------------

void WlServer::Impl::text_input_manager_destroy_cb(wl_client*, wl_resource* res) {
    wl_resource_destroy(res);
}

void WlServer::Impl::text_input_manager_get_cb(wl_client* client, wl_resource* res,
                                               uint32_t id, wl_resource* seat) {
    Impl* s = static_cast<Impl*>(wl_resource_get_user_data(res));
    if (!s) return;
    wl_resource* tiRes = wl_resource_create(client, &zwp_text_input_v3_interface,
                                            wl_resource_get_version(res), id);
    if (!tiRes) return;
    TextInput* ti = new TextInput();
    ti->srv = s;
    ti->client = client;
    ti->res = tiRes;
    ti->seat = seat;
    wl_resource_set_implementation(tiRes, &textInputImpl, ti, text_input_destroyed);
    s->textInputs.push_back(ti);
}

void WlServer::Impl::text_input_destroy_cb(wl_client*, wl_resource* res) {
    wl_resource_destroy(res);
}

void WlServer::Impl::text_input_enable_cb(wl_client*, wl_resource* res) {
    TextInput* ti = static_cast<TextInput*>(wl_resource_get_user_data(res));
    if (ti) ti->pendingEnabled = true;
}

void WlServer::Impl::text_input_disable_cb(wl_client*, wl_resource* res) {
    TextInput* ti = static_cast<TextInput*>(wl_resource_get_user_data(res));
    if (ti) ti->pendingEnabled = false;
}

void WlServer::Impl::text_input_set_surrounding_cb(wl_client*, wl_resource*, const char*, int32_t,
                                                   int32_t) {}
void WlServer::Impl::text_input_set_change_cause_cb(wl_client*, wl_resource*, uint32_t) {}
void WlServer::Impl::text_input_set_content_type_cb(wl_client*, wl_resource*, uint32_t,
                                                    uint32_t) {}
void WlServer::Impl::text_input_set_cursor_rect_cb(wl_client*, wl_resource*, int32_t, int32_t,
                                                   int32_t, int32_t) {}

void WlServer::Impl::text_input_commit_cb(wl_client*, wl_resource* res) {
    TextInput* ti = static_cast<TextInput*>(wl_resource_get_user_data(res));
    if (ti) ti->srv->text_input_commit(ti);
}

// ---------------------------------------------------------------------------
// Interface tables
// ---------------------------------------------------------------------------

const struct wl_compositor_interface WlServer::Impl::compositorImpl = {
    compositor_create_surface_cb,
    compositor_create_region_cb,
    compositor_release_cb,
};

const struct wl_region_interface WlServer::Impl::regionImpl = {
    region_destroy_cb,
    region_add_cb,
    region_subtract_cb,
};

const struct wl_surface_interface WlServer::Impl::surfaceImpl = {
    surface_destroy_cb,
    surface_attach_cb,
    surface_damage_cb,
    surface_frame_cb,
    surface_set_opaque_region_cb,
    surface_set_input_region_cb,
    surface_commit_cb,
    surface_set_buffer_transform_cb,
    surface_set_buffer_scale_cb,
    surface_damage_buffer_cb,
    surface_offset_cb,
    nullptr,  // get_release (since 7, not advertised)
};

const struct wl_output_interface WlServer::Impl::outputImpl = {
    output_release_cb,
};

const struct wl_seat_interface WlServer::Impl::seatImpl = {
    seat_get_pointer_cb,
    seat_get_keyboard_cb,
    seat_get_touch_cb,
    seat_release_cb,
};

const struct wl_pointer_interface WlServer::Impl::pointerImpl = {
    pointer_set_cursor_cb,
    pointer_release_cb,
};

const struct wl_keyboard_interface WlServer::Impl::keyboardImpl = {
    keyboard_release_cb,
};

const struct xdg_wm_base_interface WlServer::Impl::xdgWmBaseImpl = {
    wm_base_destroy_cb,
    wm_base_create_positioner_cb,
    wm_base_get_xdg_surface_cb,
    wm_base_pong_cb,
};

const struct xdg_positioner_interface WlServer::Impl::positionerImpl = {
    positioner_destroy_cb,
    positioner_set_size_cb,
    positioner_set_anchor_rect_cb,
    positioner_set_anchor_cb,
    positioner_set_gravity_cb,
    positioner_set_constraint_adjustment_cb,
    positioner_set_offset_cb,
    positioner_set_reactive_cb,
    positioner_set_parent_size_cb,
    positioner_set_parent_configure_cb,
};

const struct xdg_surface_interface WlServer::Impl::xdgSurfaceImpl = {
    xdg_surface_destroy_cb,
    xdg_surface_get_toplevel_cb,
    xdg_surface_get_popup_cb,
    xdg_surface_set_window_geometry_cb,
    xdg_surface_ack_configure_cb,
};

const struct xdg_toplevel_interface WlServer::Impl::xdgToplevelImpl = {
    toplevel_destroy_cb,
    toplevel_set_parent_cb,
    toplevel_set_title_cb,
    toplevel_set_app_id_cb,
    toplevel_show_window_menu_cb,
    toplevel_move_cb,
    toplevel_resize_cb,
    toplevel_set_max_size_cb,
    toplevel_set_min_size_cb,
    toplevel_set_maximized_cb,
    toplevel_unset_maximized_cb,
    toplevel_set_fullscreen_cb,
    toplevel_unset_fullscreen_cb,
    toplevel_set_minimized_cb,
};

const struct xdg_popup_interface WlServer::Impl::xdgPopupImpl = {
    popup_destroy_cb,
    popup_grab_cb,
    popup_reposition_cb,
};

const struct zwp_text_input_manager_v3_interface
    WlServer::Impl::textInputManagerImpl = {
        text_input_manager_destroy_cb,
        text_input_manager_get_cb,
};

const struct zwp_text_input_v3_interface WlServer::Impl::textInputImpl = {
    text_input_destroy_cb,
    text_input_enable_cb,
    text_input_disable_cb,
    text_input_set_surrounding_cb,
    text_input_set_change_cause_cb,
    text_input_set_content_type_cb,
    text_input_set_cursor_rect_cb,
    text_input_commit_cb,
    nullptr,  // set_available_actions (v2, not advertised)
    nullptr,  // show_input_panel (v2)
    nullptr,  // hide_input_panel (v2)
};

// ---------------------------------------------------------------------------
// WlServer public wrapper
// ---------------------------------------------------------------------------

WlServer::WlServer() : impl_(std::make_unique<Impl>()) { impl_->owner = this; }

WlServer::~WlServer() { stop(); }

bool WlServer::init(int width, int height, const std::string& socketName, std::string& error) {
    if (!impl_) return false;
    if (!impl_->init(width, height, socketName, error)) {
        impl_->cleanup();
        return false;
    }
    socketName_ = socketName;
    return true;
}

void WlServer::start() {
    if (impl_) impl_->start_thread();
}

void WlServer::stop() {
    if (impl_) impl_->stop();
}

void WlServer::resize(int width, int height) {
    if (!impl_) return;
    Impl::Command cmd;
    cmd.type = Impl::CmdType::Resize;
    cmd.w = width;
    cmd.h = height;
    impl_->post(std::move(cmd));
}

void WlServer::pointer_event(const PointerEvent& event) {
    if (!impl_) return;
    Impl::Command cmd;
    cmd.type = Impl::CmdType::Pointer;
    cmd.pointer = event;
    impl_->post(std::move(cmd));
}

void WlServer::key_event(const KeyEvent& event) {
    if (!impl_) return;
    Impl::Command cmd;
    cmd.type = Impl::CmdType::Key;
    cmd.key = event;
    impl_->post(std::move(cmd));
}

}  // namespace wayland
}  // namespace emboss
