#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/util/addon.h>
#include <wlr/util/log.h>

#include "zphoc-dmabuf-sync-v1-protocol.h"
#include "types/wlr_dmabuf_sync_v1.h"

/*
 * Droidian extension: a minimal per-surface acquire fence.
 *
 * The client sends a pollable fd (sync_file on the current stack) before the
 * commit of a dma-buf.  We must not block the compositor event loop waiting
 * for the client GPU, so instead we take a pending-state lock and wait for the
 * fd with the Wayland event loop.  When both the fence is readable and the
 * client has committed, the cached state is unlocked and gets committed by
 * wlroots as usual.
 *
 * This intentionally does not replace wp_linux_drm_syncobj_v1: KGSL has no
 * timeline syncobj support, so a sync_file plus event-loop fd is the usable
 * primitive here.
 */

struct wlr_dmabuf_sync_v1 {
	struct wl_global *global;
};

struct dmabuf_sync_surface {
	struct wlr_addon addon;
	struct wlr_surface *surface;
	struct wl_display *display;

	struct wl_listener client_commit;
	struct wl_listener destroy;

	struct wl_event_source *fence_source;
	struct wl_event_source *idle_source;
	struct wl_event_source *timeout_source;

	int fd;
	uint32_t lock_seq;
	bool lock_held;
	bool fence_ready;
	bool commit_seen;
};

static void idle_unlock(void *data) {
	struct dmabuf_sync_surface *state = data;
	state->idle_source = NULL;
	static bool logged;
	if (!logged) {
		wlr_log(WLR_INFO, "dma-buf sync: async acquire fence ready, committing surface");
		logged = true;
	}

	if (!state->lock_held || !state->fence_ready || !state->commit_seen) {
		return;
	}

	state->lock_held = false;
	state->fence_ready = false;
	state->commit_seen = false;
	wlr_surface_unlock_cached(state->surface, state->lock_seq);
}

static void schedule_unlock(struct dmabuf_sync_surface *state) {
	if (!state->lock_held || !state->fence_ready || !state->commit_seen) {
		return;
	}
	if (state->idle_source != NULL) {
		return;
	}
	struct wl_event_loop *loop =
		wl_display_get_event_loop(state->display);
	state->idle_source = wl_event_loop_add_idle(loop, idle_unlock, state);
	if (state->idle_source == NULL) {
		/* Fallback: unlock synchronously; this is the old blocking path's
		 * behaviour but should basically never happen. */
		idle_unlock(state);
	}
}

static int handle_fence_event(int fd, uint32_t mask, void *data) {
	struct dmabuf_sync_surface *state = data;

	if (state->fence_source != NULL) {
		wl_event_source_remove(state->fence_source);
		state->fence_source = NULL;
	}
	if (state->timeout_source != NULL) {
		wl_event_source_remove(state->timeout_source);
		state->timeout_source = NULL;
	}
	if (state->fd >= 0) {
		close(state->fd);
		state->fd = -1;
	}
	state->fence_ready = true;
	schedule_unlock(state);
	return 0;
}

static void handle_client_commit(struct wl_listener *listener, void *data) {
	struct dmabuf_sync_surface *state =
		wl_container_of(listener, state, client_commit);
	state->commit_seen = true;
	schedule_unlock(state);
}

static void handle_surface_destroy(struct wl_listener *listener, void *data) {
	struct dmabuf_sync_surface *state =
		wl_container_of(listener, state, destroy);

	if (state->fence_source != NULL) {
		wl_event_source_remove(state->fence_source);
		state->fence_source = NULL;
	}
	if (state->timeout_source != NULL) {
		wl_event_source_remove(state->timeout_source);
		state->timeout_source = NULL;
	}
	if (state->idle_source != NULL) {
		wl_event_source_remove(state->idle_source);
		state->idle_source = NULL;
	}
	if (state->fd >= 0) {
		close(state->fd);
		state->fd = -1;
	}
	wl_list_remove(&state->client_commit.link);
	wl_list_remove(&state->destroy.link);
	wlr_addon_finish(&state->addon);
	/* The surface is going away; wlroots discards its pending/cached states.
	 * Don't call wlr_surface_unlock_cached() from the destroy path. */
	free(state);
}

/* The addon is removed by handle_surface_destroy() and must not be freed twice
 * when the surface's addon set is torn down. */
static const struct wlr_addon_interface surface_addon_impl = {
	.name = "wlr_dmabuf_sync_v1_surface",
};

static struct dmabuf_sync_surface *surface_state_get_or_create(
		struct wlr_dmabuf_sync_v1 *sync, struct wlr_surface *surface) {
	struct wlr_addon *addon =
		wlr_addon_find(&surface->addons, sync, &surface_addon_impl);
	if (addon != NULL) {
		struct dmabuf_sync_surface *state =
			wl_container_of(addon, state, addon);
		return state;
	}

	struct dmabuf_sync_surface *state = calloc(1, sizeof(*state));
	if (state == NULL) {
		return NULL;
	}
	state->surface = surface;
	state->fd = -1;
	state->display = wl_client_get_display(
		wl_resource_get_client(surface->resource));
	wlr_addon_init(&state->addon, &surface->addons, sync, &surface_addon_impl);

	state->client_commit.notify = handle_client_commit;
	wl_signal_add(&surface->events.client_commit, &state->client_commit);
	state->destroy.notify = handle_surface_destroy;
	wl_signal_add(&surface->events.destroy, &state->destroy);

	return state;
}

static int handle_fence_timeout(void *data) {
	struct dmabuf_sync_surface *state = data;

	if (state->timeout_source != NULL) {
		wl_event_source_remove(state->timeout_source);
		state->timeout_source = NULL;
	}

	static bool logged;
	if (!logged) {
		wlr_log(WLR_ERROR, "dma-buf sync: acquire fence timed out");
		logged = true;
	}
	if (state->fence_source != NULL) {
		wl_event_source_remove(state->fence_source);
		state->fence_source = NULL;
	}
	if (state->fd >= 0) {
		close(state->fd);
		state->fd = -1;
	}
	state->fence_ready = true;
	schedule_unlock(state);
	return 0;
}

static void handle_set_acquire_fence(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *surface_resource,
		int32_t fd) {
	struct wlr_dmabuf_sync_v1 *sync = wl_resource_get_user_data(resource);
	struct wlr_surface *surface = wlr_surface_from_resource(surface_resource);
	if (surface == NULL) {
		close(fd);
		wlr_log(WLR_ERROR, "dma-buf sync: invalid wl_surface");
		return;
	}

	struct dmabuf_sync_surface *state =
		surface_state_get_or_create(sync, surface);
	if (state == NULL) {
		close(fd);
		wl_client_post_no_memory(client);
		return;
	}

	/* Replacing a fence for the same next commit is allowed. */
	if (state->fence_source != NULL) {
		wl_event_source_remove(state->fence_source);
		state->fence_source = NULL;
	}
	if (state->timeout_source != NULL) {
		wl_event_source_remove(state->timeout_source);
		state->timeout_source = NULL;
	}
	if (state->idle_source != NULL) {
		wl_event_source_remove(state->idle_source);
		state->idle_source = NULL;
	}
	if (state->fd >= 0) {
		close(state->fd);
		state->fd = -1;
	}
	/* A previously ready fence must not unlock on the new commit: the new
	 * fence is the one that orders it. */
	state->fence_ready = false;

	fcntl(fd, F_SETFD, FD_CLOEXEC);

	if (!state->lock_held) {
		state->lock_seq = wlr_surface_lock_pending(surface);
		state->lock_held = true;
		state->fence_ready = false;
		state->commit_seen = false;
	}

	state->fd = fd;
	static bool armed_logged;
	if (!armed_logged) {
		wlr_log(WLR_INFO, "dma-buf sync: async acquire fence armed");
		armed_logged = true;
	}
	struct wl_event_loop *loop =
		wl_display_get_event_loop(state->display);
	state->fence_source = wl_event_loop_add_fd(loop, fd,
		WL_EVENT_READABLE, handle_fence_event, state);
	if (state->fence_source != NULL) {
		state->timeout_source = wl_event_loop_add_timer(loop,
			handle_fence_timeout, state);
		if (state->timeout_source != NULL) {
			wl_event_source_timer_update(state->timeout_source, 5000);
		}
	}
	if (state->fence_source == NULL) {
		wlr_log_errno(WLR_ERROR, "dma-buf sync: failed to watch fence fd");
		close(fd);
		state->fd = -1;
		state->fence_ready = true;
		schedule_unlock(state);
	}
}

static void handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct zphoc_dmabuf_sync_v1_interface sync_impl = {
	.set_acquire_fence = handle_set_acquire_fence,
	.destroy = handle_destroy,
};

static void sync_bind(struct wl_client *client, void *data, uint32_t version,
		uint32_t id) {
	struct wlr_dmabuf_sync_v1 *sync = data;
	struct wl_resource *resource = wl_resource_create(client,
		&zphoc_dmabuf_sync_v1_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &sync_impl, sync, NULL);
}

struct wlr_dmabuf_sync_v1 *wlr_dmabuf_sync_v1_create(struct wl_display *display) {
	struct wlr_dmabuf_sync_v1 *sync = calloc(1, sizeof(*sync));
	if (sync == NULL) {
		return NULL;
	}
	sync->global = wl_global_create(display, &zphoc_dmabuf_sync_v1_interface,
		1, sync, sync_bind);
	if (sync->global == NULL) {
		free(sync);
		return NULL;
	}
	return sync;
}

void wlr_dmabuf_sync_v1_destroy(struct wlr_dmabuf_sync_v1 *sync) {
	if (sync == NULL) {
		return;
	}
	wl_global_destroy(sync->global);
	free(sync);
}
