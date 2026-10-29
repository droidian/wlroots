#ifndef RENDER_ANDROID_H
#define RENDER_ANDROID_H

#include <stdbool.h>

#include <wlr/render/android.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/egl.h>
#include <wlr/render/gles2.h>
#include <wlr/util/addon.h>

struct wlr_output;

struct wlr_android_renderer {
	struct wlr_renderer *wlr_gles_renderer;
	struct wlr_renderer wlr_renderer;

	struct wlr_egl *egl;
	EGLNativeWindowType window;

	struct wl_list buffers; // wlr_gles2_buffer.link
	struct wlr_drm_format_set shm_formats;
	/* dma-buf formats importable via EGL, advertised through
	 * zwp_linux_dmabuf_v1. Empty until the GLES2 renderer is up. */
	struct wlr_drm_format_set dmabuf_formats;
	/* DRM node used only for linux-dmabuf feedback negotiation (the GPU
	 * itself is KGSL and has no DRM device). -1 when unavailable. */
	int drm_fd;
	bool drm_fd_tried;
};

struct wlr_android_buffer {
	struct wlr_buffer *buffer;
	struct wlr_android_renderer *renderer;
	struct wl_list link; // wlr_gles2_renderer.buffers

	EGLSurface egl_surface;
	struct wlr_output *output;
	bool is_damaged;
	int buffer_age;

	struct wlr_addon addon;
};

struct wlr_android_renderer *android_get_renderer(
	struct wlr_renderer *wlr_renderer);

#endif
