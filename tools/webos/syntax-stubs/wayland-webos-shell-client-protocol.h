// Stand-in for a header of LG's webOS SDK, for the host syntax check
// (spool_webos_syntax) only. Every declaration is copied from the SDK's
// header and the webOS build holds it to that header
// (tools/webos/check-syntax-stubs.py); a function the SDK defines inline is
// declared without its body. Only what Spool names is here.
#pragma once
#include "wayland-client.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct wl_webos_shell;
struct wl_webos_shell_surface;

extern const struct wl_interface wl_webos_shell_interface;

enum wl_webos_shell_surface_state {
    WL_WEBOS_SHELL_SURFACE_STATE_DEFAULT = 0,
    WL_WEBOS_SHELL_SURFACE_STATE_MINIMIZED = 1,
    WL_WEBOS_SHELL_SURFACE_STATE_MAXIMIZED = 2,
    WL_WEBOS_SHELL_SURFACE_STATE_FULLSCREEN = 3,
};

enum wl_webos_shell_surface_webos_key {
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_HOME = 1,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_BACK = 2,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_EXIT = 4,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_NAVIGATION_LEFT = 8,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_NAVIGATION_RIGHT = 16,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_NAVIGATION_UP = 32,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_NAVIGATION_DOWN = 64,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_NAVIGATION_OK = 128,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_NUMERIC_KEYS = 256,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_REMOTE_COLOR_RED = 512,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_REMOTE_COLOR_GREEN = 1024,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_REMOTE_COLOR_YELLOW = 2048,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_REMOTE_COLOR_BLUE = 4096,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_REMOTE_PROGRAMME_GROUP = 8192,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_REMOTE_PLAYBACK_GROUP = 16384,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_REMOTE_TELETEXT_GROUP = 32768,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_LOCAL_LEFT = 65536,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_LOCAL_RIGHT = 131072,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_LOCAL_UP = 262144,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_LOCAL_DOWN = 524288,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_LOCAL_OK = 1048576,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_REMOTE_MAGNIFIER_GROUP = 2097152,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_MINIMAL_PLAYBACK_GROUP = 4194304,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_GUIDE = 8388608,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_TELETEXT_ACTIVE_GROUP = 16777216,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_DATA = 33554432,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_INFO = 67108864,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_DEFAULT = 0xFFFFFFF8,
};

struct wl_webos_shell_surface_listener {
    void (*state_changed)(void *data, struct wl_webos_shell_surface *wl_webos_shell_surface, uint32_t state);
    void (*position_changed)(void *data, struct wl_webos_shell_surface *wl_webos_shell_surface, int32_t x, int32_t y);
    void (*close)(void *data, struct wl_webos_shell_surface *wl_webos_shell_surface);
    void (*exposed)(void *data, struct wl_webos_shell_surface *wl_webos_shell_surface, struct wl_array *rectangles);
    void (*state_about_to_change)(void *data, struct wl_webos_shell_surface *wl_webos_shell_surface, uint32_t state);
    void (*addon_status_changed)(
        void *data, struct wl_webos_shell_surface *wl_webos_shell_surface, uint32_t addon_status);
};

struct wl_webos_shell_surface *wl_webos_shell_get_shell_surface(
    struct wl_webos_shell *wl_webos_shell, struct wl_surface *surface);
void wl_webos_shell_destroy(struct wl_webos_shell *wl_webos_shell);
int wl_webos_shell_surface_add_listener(struct wl_webos_shell_surface *wl_webos_shell_surface,
    const struct wl_webos_shell_surface_listener *listener, void *data);
void wl_webos_shell_surface_destroy(struct wl_webos_shell_surface *wl_webos_shell_surface);
void wl_webos_shell_surface_set_property(
    struct wl_webos_shell_surface *wl_webos_shell_surface, const char *name, const char *value);
void wl_webos_shell_surface_set_state(struct wl_webos_shell_surface *wl_webos_shell_surface, uint32_t state);
void wl_webos_shell_surface_set_key_mask(struct wl_webos_shell_surface *wl_webos_shell_surface, uint32_t webos_key);

#ifdef __cplusplus
}
#endif
