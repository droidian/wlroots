#ifndef TYPES_WLR_DMABUF_SYNC_V1_H
#define TYPES_WLR_DMABUF_SYNC_V1_H

#include <wayland-server-core.h>

struct wlr_dmabuf_sync_v1;

struct wlr_dmabuf_sync_v1 *wlr_dmabuf_sync_v1_create(struct wl_display *display);
void wlr_dmabuf_sync_v1_destroy(struct wlr_dmabuf_sync_v1 *sync);

#endif
