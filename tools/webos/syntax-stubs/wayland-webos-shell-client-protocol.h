// Stand-in for a header of LG's webOS SDK, for the host syntax check
// (spool_webos_syntax) only. Declarations of what Spool names and nothing
// else; the real build compiles against the SDK's own header.
#pragma once
#include <stdint.h>
#include <wayland-client.h>
struct wl_webos_shell;
struct wl_webos_shell_surface;
extern const struct wl_interface wl_webos_shell_interface;
enum wl_webos_shell_surface_state {
    WL_WEBOS_SHELL_SURFACE_STATE_FULLSCREEN = 1,
    WL_WEBOS_SHELL_SURFACE_STATE_MINIMIZED = 2,
    WL_WEBOS_SHELL_SURFACE_STATE_MAXIMIZED = 3
};
enum wl_webos_shell_surface_webos_key {
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_DEFAULT = 1,
    WL_WEBOS_SHELL_SURFACE_WEBOS_KEY_BACK = 2
};
struct wl_webos_shell_surface_listener {
    void (*state_changed)(void *data, struct wl_webos_shell_surface *surface, uint32_t state);
    void (*position_changed)(void *data, struct wl_webos_shell_surface *surface, int32_t x, int32_t y);
    void (*close)(void *data, struct wl_webos_shell_surface *surface);
    void (*exposed)(void *data, struct wl_webos_shell_surface *surface, struct wl_array *rectangles);
    void (*state_about_to_change)(void *data, struct wl_webos_shell_surface *surface, uint32_t state);
    void (*addon_status_changed)(void *data, struct wl_webos_shell_surface *surface, uint32_t status);
};
struct wl_webos_shell_surface *wl_webos_shell_get_shell_surface(
    struct wl_webos_shell *shell, struct wl_surface *surface);
void wl_webos_shell_destroy(struct wl_webos_shell *shell);
int wl_webos_shell_surface_add_listener(
    struct wl_webos_shell_surface *surface, const struct wl_webos_shell_surface_listener *listener, void *data);
void wl_webos_shell_surface_destroy(struct wl_webos_shell_surface *surface);
void wl_webos_shell_surface_set_property(struct wl_webos_shell_surface *surface, const char *key, const char *value);
void wl_webos_shell_surface_set_state(struct wl_webos_shell_surface *surface, uint32_t state);
void wl_webos_shell_surface_set_key_mask(struct wl_webos_shell_surface *surface, uint32_t mask);
