// Stand-in for a header of LG's webOS SDK, for the host syntax check
// (spool_webos_syntax) only. Declarations of what Spool names and nothing
// else; the real build compiles against the SDK's own header.
#pragma once
#include <stdint.h>
#include <wayland-client.h>
struct wl_webos_foreign;
struct wl_webos_exported;
extern const struct wl_interface wl_webos_foreign_interface;
enum wl_webos_foreign_webos_exported_type { WL_WEBOS_FOREIGN_WEBOS_EXPORTED_TYPE_VIDEO_OBJECT = 1 };
struct wl_webos_exported_listener {
    void (*window_id_assigned)(void *data, struct wl_webos_exported *exported, const char *window_id, uint32_t token);
};
struct wl_webos_exported *wl_webos_foreign_export_element(
    struct wl_webos_foreign *foreign, struct wl_surface *surface, uint32_t type);
void wl_webos_foreign_destroy(struct wl_webos_foreign *foreign);
int wl_webos_exported_add_listener(
    struct wl_webos_exported *exported, const struct wl_webos_exported_listener *listener, void *data);
void wl_webos_exported_destroy(struct wl_webos_exported *exported);
void wl_webos_exported_set_crop_region(
    struct wl_webos_exported *exported, struct wl_region *orig, struct wl_region *src, struct wl_region *dst);
