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

struct wl_webos_foreign;
struct wl_webos_exported;

extern const struct wl_interface wl_webos_foreign_interface;

enum wl_webos_foreign_webos_exported_type {
    WL_WEBOS_FOREIGN_WEBOS_EXPORTED_TYPE_VIDEO_OBJECT = 0,
    WL_WEBOS_FOREIGN_WEBOS_EXPORTED_TYPE_SUBTITLE_OBJECT = 1,
    WL_WEBOS_FOREIGN_WEBOS_EXPORTED_TYPE_TRANSPARENT_OBJECT = 2,
    WL_WEBOS_FOREIGN_WEBOS_EXPORTED_TYPE_OPAQUE_OBJECT = 3,
};

struct wl_webos_exported_listener {
    void (*window_id_assigned)(
        void *data, struct wl_webos_exported *wl_webos_exported, const char *window_id, uint32_t exported_type);
};

struct wl_webos_exported *wl_webos_foreign_export_element(
    struct wl_webos_foreign *wl_webos_foreign, struct wl_surface *surface, uint32_t exported_type);
void wl_webos_foreign_destroy(struct wl_webos_foreign *wl_webos_foreign);
int wl_webos_exported_add_listener(
    struct wl_webos_exported *wl_webos_exported, const struct wl_webos_exported_listener *listener, void *data);
void wl_webos_exported_destroy(struct wl_webos_exported *wl_webos_exported);
void wl_webos_exported_set_crop_region(struct wl_webos_exported *wl_webos_exported, struct wl_region *original_input,
    struct wl_region *source_region, struct wl_region *destination_region);

#ifdef __cplusplus
}
#endif
