// Minimal Wayland client used by the Wayland backend regression tests. It opens
// one xdg-shell toplevel, paints a solid colour into a wl_shm buffer, and
// changes the colour in response to injected input:
//   initial / 'r'              blue
//   left mouse button press    green
//   right mouse button press   cyan
//   mouse wheel                orange
//   key 'a'                    yellow
//   text-input commit "中"      magenta
//   key 'q'                    destroys the window and exits cleanly
// Set EMBOSS_TEST_FIXED=1 to ignore the configured size and always use 300x200
// (exercising the fixed-size / centred window policy).

#include <wayland-client.h>

#include <linux/input-event-codes.h>
#include <xkbcommon/xkbcommon.h>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "text-input-unstable-v3-client-protocol.h"
#include "xdg-shell-client-protocol.h"

namespace {

struct App {
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    wl_seat* seat = nullptr;
    xdg_wm_base* wmBase = nullptr;
    zwp_text_input_manager_v3* textInputManager = nullptr;

    wl_pointer* pointer = nullptr;
    wl_keyboard* keyboard = nullptr;
    zwp_text_input_v3* textInput = nullptr;
    xkb_context* xkbCtx = nullptr;
    xkb_keymap* xkbKeymap = nullptr;
    xkb_state* xkbState = nullptr;

    wl_surface* surface = nullptr;
    xdg_surface* xdgSurface = nullptr;
    xdg_toplevel* toplevel = nullptr;

    wl_buffer* buffer = nullptr;
    void* shmData = nullptr;
    size_t shmSize = 0;
    int bufW = 0;
    int bufH = 0;

    int configuredW = 0;
    int configuredH = 0;
    bool fixedSize = false;

    uint8_t r = 30, g = 60, b = 200;  // initial blue
};

App* gApp = nullptr;

void set_color(App* app, uint8_t r, uint8_t g, uint8_t b) {
    app->r = r;
    app->g = g;
    app->b = b;
}

void render(App* app);

void destroy_window_and_exit(App* app) {
    if (app->textInput) {
        zwp_text_input_v3_destroy(app->textInput);
        app->textInput = nullptr;
    }
    if (app->toplevel) {
        xdg_toplevel_destroy(app->toplevel);
        app->toplevel = nullptr;
    }
    if (app->xdgSurface) {
        xdg_surface_destroy(app->xdgSurface);
        app->xdgSurface = nullptr;
    }
    if (app->surface) {
        wl_surface_destroy(app->surface);
        app->surface = nullptr;
    }
    if (app->display) wl_display_roundtrip(app->display);
    std::exit(0);
}

void recreate_buffer(App* app, int w, int h) {
    if (app->buffer) {
        wl_buffer_destroy(app->buffer);
        app->buffer = nullptr;
    }
    if (app->shmData) {
        munmap(app->shmData, app->shmSize);
        app->shmData = nullptr;
    }
    const size_t size = size_t(w) * size_t(h) * 4;
    const int fd = memfd_create("emboss-wl-test", MFD_CLOEXEC);
    if (fd < 0) {
        std::perror("memfd_create");
        std::exit(2);
    }
    if (ftruncate(fd, off_t(size)) != 0) {
        std::perror("ftruncate");
        std::exit(2);
    }
    app->shmData = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (app->shmData == MAP_FAILED) {
        std::perror("mmap");
        std::exit(2);
    }
    app->shmSize = size;
    wl_shm_pool* pool = wl_shm_create_pool(app->shm, fd, int(size));
    app->buffer = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    app->bufW = w;
    app->bufH = h;
}

void render(App* app) {
    if (!app->surface || !app->xdgSurface) return;
    int w = app->fixedSize ? 300 : (app->configuredW > 0 ? app->configuredW : 300);
    int h = app->fixedSize ? 200 : (app->configuredH > 0 ? app->configuredH : 200);
    if (w <= 0) w = 300;
    if (h <= 0) h = 200;
    if (!app->buffer || app->bufW != w || app->bufH != h) recreate_buffer(app, w, h);
    uint8_t* dst = static_cast<uint8_t*>(app->shmData);
    for (size_t i = 0; i < size_t(w) * size_t(h); ++i) {
        dst[i * 4 + 0] = app->b;
        dst[i * 4 + 1] = app->g;
        dst[i * 4 + 2] = app->r;
        dst[i * 4 + 3] = 255;
    }
    wl_surface_attach(app->surface, app->buffer, 0, 0);
    wl_surface_damage(app->surface, 0, 0, w, h);
    wl_surface_commit(app->surface);
}

// --- xdg_surface / xdg_toplevel ------------------------------------------------

void xdg_surface_handle_configure(void* data, xdg_surface* surface, uint32_t serial) {
    App* app = static_cast<App*>(data);
    xdg_surface_ack_configure(surface, serial);
    render(app);
}

const xdg_surface_listener kXdgSurfaceListener = {
    .configure = xdg_surface_handle_configure,
};

void xdg_toplevel_handle_configure(void* data, xdg_toplevel*, int32_t width, int32_t height,
                                   wl_array*) {
    App* app = static_cast<App*>(data);
    if (!app->fixedSize && width > 0 && height > 0) {
        app->configuredW = width;
        app->configuredH = height;
    }
}

void xdg_toplevel_handle_close(void* data, xdg_toplevel*) {
    destroy_window_and_exit(static_cast<App*>(data));
}

void xdg_toplevel_handle_configure_bounds(void*, xdg_toplevel*, int32_t, int32_t) {}
void xdg_toplevel_handle_wm_capabilities(void*, xdg_toplevel*, wl_array*) {}

const xdg_toplevel_listener kXdgToplevelListener = {
    .configure = xdg_toplevel_handle_configure,
    .close = xdg_toplevel_handle_close,
    .configure_bounds = xdg_toplevel_handle_configure_bounds,
    .wm_capabilities = xdg_toplevel_handle_wm_capabilities,
};

void wm_base_handle_ping(void*, xdg_wm_base* wmBase, uint32_t serial) {
    xdg_wm_base_pong(wmBase, serial);
}

const xdg_wm_base_listener kWmBaseListener = {
    .ping = wm_base_handle_ping,
};

// --- pointer -------------------------------------------------------------------

void pointer_handle_button(void* data, wl_pointer*, uint32_t, uint32_t,
                           uint32_t button, uint32_t state) {
    App* app = static_cast<App*>(data);
    if (state != WL_POINTER_BUTTON_STATE_PRESSED) return;
    if (button == BTN_LEFT) {
        set_color(app, 30, 180, 60);   // green
        render(app);
    } else if (button == BTN_RIGHT) {
        set_color(app, 30, 180, 220);  // cyan
        render(app);
    }
}

void pointer_handle_axis(void* data, wl_pointer*, uint32_t, uint32_t axis, wl_fixed_t value) {
    App* app = static_cast<App*>(data);
    if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
    if (wl_fixed_to_double(value) == 0.0) return;
    set_color(app, 240, 120, 20);  // orange
    render(app);
}

void pointer_handle_enter(void*, wl_pointer*, uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t) {}
void pointer_handle_leave(void*, wl_pointer*, uint32_t, wl_surface*) {}
void pointer_handle_motion(void*, wl_pointer*, uint32_t, wl_fixed_t, wl_fixed_t) {}
void pointer_handle_frame(void*, wl_pointer*) {}
void pointer_handle_axis_source(void*, wl_pointer*, uint32_t) {}
void pointer_handle_axis_stop(void*, wl_pointer*, uint32_t, uint32_t) {}
void pointer_handle_axis_discrete(void*, wl_pointer*, uint32_t, int32_t) {}

const wl_pointer_listener kPointerListener = {
    .enter = pointer_handle_enter,
    .leave = pointer_handle_leave,
    .motion = pointer_handle_motion,
    .button = pointer_handle_button,
    .axis = pointer_handle_axis,
    .frame = pointer_handle_frame,
    .axis_source = pointer_handle_axis_source,
    .axis_stop = pointer_handle_axis_stop,
    .axis_discrete = pointer_handle_axis_discrete,
};

// --- keyboard ------------------------------------------------------------------

void handle_keysym(App* app, xkb_keysym_t sym) {
    if (sym == XKB_KEY_a) {
        set_color(app, 220, 200, 30);  // yellow
        render(app);
    } else if (sym == XKB_KEY_r) {
        set_color(app, 30, 60, 200);  // blue
        render(app);
    } else if (sym == XKB_KEY_q) {
        destroy_window_and_exit(app);
    }
}

void keyboard_handle_keymap(void* data, wl_keyboard*, uint32_t format, int32_t fd,
                            uint32_t size) {
    App* app = static_cast<App*>(data);
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
        close(fd);
        return;
    }
    void* map = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return;
    if (!app->xkbCtx) app->xkbCtx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (app->xkbKeymap) xkb_keymap_unref(app->xkbKeymap);
    if (app->xkbState) {
        xkb_state_unref(app->xkbState);
        app->xkbState = nullptr;
    }
    app->xkbKeymap = xkb_keymap_new_from_string(app->xkbCtx,
                                                static_cast<const char*>(map),
                                                XKB_KEYMAP_FORMAT_TEXT_V1,
                                                XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, size);
    if (app->xkbKeymap) app->xkbState = xkb_state_new(app->xkbKeymap);
}

void keyboard_handle_enter(void* data, wl_keyboard*, uint32_t, wl_surface*, wl_array*) {
    App* app = static_cast<App*>(data);
    if (app->textInput) {
        zwp_text_input_v3_enable(app->textInput);
        zwp_text_input_v3_commit(app->textInput);
    }
}

void keyboard_handle_leave(void* data, wl_keyboard*, uint32_t, wl_surface*) {
    App* app = static_cast<App*>(data);
    if (app->textInput) {
        zwp_text_input_v3_disable(app->textInput);
        zwp_text_input_v3_commit(app->textInput);
    }
}

void keyboard_handle_key(void* data, wl_keyboard*, uint32_t, uint32_t, uint32_t key,
                         uint32_t state) {
    App* app = static_cast<App*>(data);
    if (!app->xkbState) return;
    xkb_state_update_key(app->xkbState, key + 8,
                         state == WL_KEYBOARD_KEY_STATE_PRESSED ? XKB_KEY_DOWN : XKB_KEY_UP);
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED) return;
    const xkb_keysym_t sym = xkb_state_key_get_one_sym(app->xkbState, key + 8);
    handle_keysym(app, sym);
}

void keyboard_handle_modifiers(void* data, wl_keyboard*, uint32_t, uint32_t depressed,
                               uint32_t latched, uint32_t locked, uint32_t group) {
    App* app = static_cast<App*>(data);
    if (!app->xkbState) return;
    xkb_state_update_mask(app->xkbState, depressed, latched, locked, 0, 0, group);
}

void keyboard_handle_repeat_info(void*, wl_keyboard*, int32_t, int32_t) {}

const wl_keyboard_listener kKeyboardListener = {
    .keymap = keyboard_handle_keymap,
    .enter = keyboard_handle_enter,
    .leave = keyboard_handle_leave,
    .key = keyboard_handle_key,
    .modifiers = keyboard_handle_modifiers,
    .repeat_info = keyboard_handle_repeat_info,
};

// --- text-input -----------------------------------------------------------------

void text_input_handle_commit_string(void* data, zwp_text_input_v3*, const char* text) {
    App* app = static_cast<App*>(data);
    if (text && std::strstr(text, "中") != nullptr) {
        set_color(app, 200, 30, 200);  // magenta
        render(app);
    }
}

void text_input_handle_enter(void*, zwp_text_input_v3*, wl_surface*) {}
void text_input_handle_leave(void*, zwp_text_input_v3*, wl_surface*) {}
void text_input_handle_preedit_string(void*, zwp_text_input_v3*, const char*, int32_t, int32_t) {}
void text_input_handle_delete(void*, zwp_text_input_v3*, uint32_t, uint32_t) {}
void text_input_handle_done(void*, zwp_text_input_v3*, uint32_t) {}

const zwp_text_input_v3_listener kTextInputListener = {
    .enter = text_input_handle_enter,
    .leave = text_input_handle_leave,
    .preedit_string = text_input_handle_preedit_string,
    .commit_string = text_input_handle_commit_string,
    .delete_surrounding_text = text_input_handle_delete,
    .done = text_input_handle_done,
};

// --- seat / registry -----------------------------------------------------------

void seat_handle_capabilities(void* data, wl_seat* seat, uint32_t caps) {
    App* app = static_cast<App*>(data);
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !app->pointer) {
        app->pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(app->pointer, &kPointerListener, app);
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !app->keyboard) {
        app->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(app->keyboard, &kKeyboardListener, app);
        if (app->textInputManager && !app->textInput) {
            app->textInput = zwp_text_input_manager_v3_get_text_input(app->textInputManager,
                                                                      seat);
            zwp_text_input_v3_add_listener(app->textInput, &kTextInputListener, app);
        }
    }
}

void seat_handle_name(void*, wl_seat*, const char*) {}

const wl_seat_listener kSeatListener = {
    .capabilities = seat_handle_capabilities,
    .name = seat_handle_name,
};

void registry_handle_global(void* data, wl_registry* registry, uint32_t name,
                            const char* interface, uint32_t version) {
    App* app = static_cast<App*>(data);
    if (std::strcmp(interface, wl_compositor_interface.name) == 0) {
        app->compositor = static_cast<wl_compositor*>(wl_registry_bind(
            registry, name, &wl_compositor_interface, std::min(version, 4u)));
    } else if (std::strcmp(interface, wl_shm_interface.name) == 0) {
        app->shm = static_cast<wl_shm*>(wl_registry_bind(registry, name, &wl_shm_interface, 1));
    } else if (std::strcmp(interface, wl_seat_interface.name) == 0) {
        app->seat = static_cast<wl_seat*>(
            wl_registry_bind(registry, name, &wl_seat_interface, std::min(version, 5u)));
        wl_seat_add_listener(app->seat, &kSeatListener, app);
    } else if (std::strcmp(interface, xdg_wm_base_interface.name) == 0) {
        app->wmBase = static_cast<xdg_wm_base*>(
            wl_registry_bind(registry, name, &xdg_wm_base_interface, std::min(version, 4u)));
        xdg_wm_base_add_listener(app->wmBase, &kWmBaseListener, app);
    } else if (std::strcmp(interface, zwp_text_input_manager_v3_interface.name) == 0) {
        app->textInputManager = static_cast<zwp_text_input_manager_v3*>(wl_registry_bind(
            registry, name, &zwp_text_input_manager_v3_interface, 1));
    }
}

void registry_handle_global_remove(void*, wl_registry*, uint32_t) {}

const wl_registry_listener kRegistryListener = {
    .global = registry_handle_global,
    .global_remove = registry_handle_global_remove,
};

}  // namespace

int main() {
    App app;
    gApp = &app;
    const char* fixed = std::getenv("EMBOSS_TEST_FIXED");
    app.fixedSize = fixed && *fixed;
    app.display = wl_display_connect(nullptr);
    if (!app.display) {
        std::fprintf(stderr, "wl_test_client: cannot connect to Wayland display\n");
        return 2;
    }
    app.registry = wl_display_get_registry(app.display);
    wl_registry_add_listener(app.registry, &kRegistryListener, &app);
    wl_display_roundtrip(app.display);
    if (!app.compositor || !app.shm || !app.seat || !app.wmBase || !app.textInputManager) {
        std::fprintf(stderr,
                     "wl_test_client: missing globals compositor=%d shm=%d seat=%d wm_base=%d "
                     "text_input=%d\n",
                     app.compositor != nullptr, app.shm != nullptr, app.seat != nullptr,
                     app.wmBase != nullptr, app.textInputManager != nullptr);
        return 2;
    }
    // Second roundtrip: let seat capabilities create pointer/keyboard/text-input.
    wl_display_roundtrip(app.display);

    app.surface = wl_compositor_create_surface(app.compositor);
    app.xdgSurface = xdg_wm_base_get_xdg_surface(app.wmBase, app.surface);
    xdg_surface_add_listener(app.xdgSurface, &kXdgSurfaceListener, &app);
    app.toplevel = xdg_surface_get_toplevel(app.xdgSurface);
    xdg_toplevel_add_listener(app.toplevel, &kXdgToplevelListener, &app);
    xdg_toplevel_set_title(app.toplevel, "emboss-wl-test");
    xdg_toplevel_set_app_id(app.toplevel, "emboss.test");
    wl_surface_commit(app.surface);  // initial commit: server replies with configure

    while (wl_display_dispatch(app.display) != -1) {
    }
    return 0;
}
