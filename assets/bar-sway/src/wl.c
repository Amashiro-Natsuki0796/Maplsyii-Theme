/* Wayland plumbing: registry, double-buffered shared memory, layer surface.
 *
 * The goal is the smallest correct native-Wayland path for a bar:
 *
 *   - wl_shm instead of EGL. Two rotating buffers with wl_buffer.release
 *     tracking ensure we never mutate pixels while the compositor is reading
 *     them, and resizing/rotating cleanly unmaps and reallocates buffers.
 *   - wlr-layer-shell for placement. It is what gives the compositor a
 *     reserved strip (like _NET_WM_STRUT on X11) and keeps the bar above normal
 *     windows without an override-redirect hack.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "bar.h"

#define FRAME_CB_TIMEOUT_MS 1000UL

static void
shm_format(void *data, struct wl_shm *shm, uint32_t format)
{
	(void)data; (void)shm; (void)format;
}

static const struct wl_shm_listener shm_listener = {
	.format = shm_format,
};

/* ---- shared memory double buffers ------------------------------------- */
static int
create_shm_file(size_t size)
{
	char name[128];
	int fd;
	const char *dir = getenv("XDG_RUNTIME_DIR");

	if (!dir || !*dir)
		dir = "/tmp";

	snprintf(name, sizeof name, "%s/bar-wl-XXXXXX", dir);
	fd = mkostemp(name, O_CLOEXEC);
	if (fd < 0)
		return -1;
	unlink(name);

	if (ftruncate(fd, (off_t)size) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static void
buf_release(void *data, struct wl_buffer *buffer)
{
	struct wl_shm_buf *slot = data;

	(void)buffer;
	slot->busy = 0;
}

static const struct wl_buffer_listener buf_listener = {
	.release = buf_release,
};

static void
destroy_buf_slot(struct wl_shm_buf *slot)
{
	if (slot->buffer) {
		wl_buffer_destroy(slot->buffer);
		slot->buffer = NULL;
	}
	if (slot->data) {
		munmap(slot->data, slot->size);
		slot->data = NULL;
	}
	slot->size = 0;
	slot->width = 0;
	slot->height = 0;
	slot->busy = 0;
	slot->gen = 0;
}

static void
destroy_all_buffers(struct wl_state *w)
{
	for (int i = 0; i < WL_NUM_BUFFERS; i++)
		destroy_buf_slot(&w->bufs[i]);
}

static int
alloc_buf_slot(struct wl_state *w, struct wl_shm_buf *slot)
{
	int stride = w->width * 4;
	size_t size = (size_t)stride * (size_t)w->height;
	struct wl_shm_pool *pool;
	int fd;

	if (w->width <= 0 || w->height <= 0 || !w->shm)
		return -1;

	destroy_buf_slot(slot);

	fd = create_shm_file(size);
	if (fd < 0) {
		fprintf(stderr, "bar: cannot create shm file: %s\n", strerror(errno));
		return -1;
	}

	slot->data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (slot->data == MAP_FAILED) {
		close(fd);
		slot->data = NULL;
		return -1;
	}
	slot->size = size;
	slot->width = w->width;
	slot->height = w->height;
	slot->busy = 0;
	slot->gen = 0;

	pool = wl_shm_create_pool(w->shm, fd, (int32_t)size);
	slot->buffer = wl_shm_pool_create_buffer(pool, 0, w->width, w->height,
	                                         stride, WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);

	if (!slot->buffer) {
		destroy_buf_slot(slot);
		return -1;
	}
	wl_buffer_add_listener(slot->buffer, &buf_listener, slot);
	return 0;
}

static struct wl_shm_buf *
pick_free_buffer(struct wl_state *w)
{
	for (int i = 0; i < WL_NUM_BUFFERS; i++) {
		struct wl_shm_buf *slot = &w->bufs[i];
		if (!slot->busy) {
			if (!slot->buffer || slot->width != w->width ||
			    slot->height != w->height) {
				if (alloc_buf_slot(w, slot) != 0)
					return NULL;
			}
			return slot;
		}
	}
	return NULL;
}

static void
clear_frame_cb(struct wl_state *w)
{
	if (w->frame_cb) {
		wl_callback_destroy(w->frame_cb);
		w->frame_cb = NULL;
	}
	w->frame_ready = 1;
	w->frame_cb_ms = 0;
}

/* ---- layer surface callbacks ------------------------------------------ */
static void
ls_configure(void *data, struct zwlr_layer_surface_v1 *ls,
             uint32_t serial, uint32_t width, uint32_t height)
{
	struct wl_state *w = data;
	int first = (w->configured == 0);
	int new_w = width > 0 ? (int)width : w->width;
	int new_h = height > 0 ? (int)height : w->height;

	if (new_w != w->width || new_h != w->height) {
		w->width = new_w;
		w->height = new_h;
		destroy_all_buffers(w);
		clear_frame_cb(w);
		if (!first)
			w->resized = 1;
	}

	zwlr_layer_surface_v1_ack_configure(ls, serial);
	w->configured = 1;

	/* On the very first configure, satisfy the layer-shell contract by
	 * attaching an initial empty buffer before bar.c creates its cairo
	 * canvas and paints the real frame. On subsequent resizes (e.g. tablet
	 * rotation or monitor change), bar.c sees w->resized, rebuilds cairo for
	 * the new size, and commits a real frame immediately without flashing
	 * blank pixels. */
	if (first) {
		struct wl_shm_buf *slot = pick_free_buffer(w);
		if (!slot) {
			fprintf(stderr, "bar: cannot create initial buffer\n");
			return;
		}
		memset(slot->data, 0, slot->size);
		slot->busy = 1;
		wl_surface_attach(w->surface, slot->buffer, 0, 0);
		wl_surface_damage_buffer(w->surface, 0, 0, w->width, w->height);
		wl_surface_commit(w->surface);
		wl_display_flush(w->dpy);
	}
}

static void
ls_closed(void *data, struct zwlr_layer_surface_v1 *ls)
{
	(void)ls;
	struct wl_state *w = data;
	/* The compositor closed us (output removed, or sway exiting). */
	w->configured = -1;
}

static const struct zwlr_layer_surface_v1_listener ls_listener = {
	.configure = ls_configure,
	.closed = ls_closed,
};

/* ---- registry --------------------------------------------------------- */
static void
reg_global(void *data, struct wl_registry *reg, uint32_t name,
           const char *iface, uint32_t version)
{
	struct wl_state *w = data;

	if (strcmp(iface, wl_compositor_interface.name) == 0) {
		w->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
		                                 version < 4 ? version : 4);
	} else if (strcmp(iface, wl_shm_interface.name) == 0) {
		w->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
		wl_shm_add_listener(w->shm, &shm_listener, w);
	} else if (strcmp(iface, wl_seat_interface.name) == 0) {
		w->seat = wl_registry_bind(reg, name, &wl_seat_interface,
		                           version < 5 ? version : 5);

		/* Attach the listener the moment the seat is bound so we never lose
		 * the initial capabilities event on the wl_init roundtrip. */
		extern void bar_seat_attach(struct wl_seat *seat);
		bar_seat_attach(w->seat);
	} else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
		w->layer_shell = wl_registry_bind(reg, name,
		                                  &zwlr_layer_shell_v1_interface,
		                                  version < 4 ? version : 4);
	}
}

static void
reg_remove(void *data, struct wl_registry *reg, uint32_t name)
{
	(void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener reg_listener = {
	.global = reg_global,
	.global_remove = reg_remove,
};

/* ---- frame callback --------------------------------------------------- */
static void
frame_done(void *data, struct wl_callback *cb, uint32_t time)
{
	struct wl_state *w = data;

	(void)time;
	if (w->frame_cb == cb)
		w->frame_cb = NULL;
	wl_callback_destroy(cb);
	w->frame_ready = 1;
	w->frame_cb_ms = 0;
}

static const struct wl_callback_listener frame_listener = {
	.done = frame_done,
};

static void
arm_frame(struct wl_state *w)
{
	if (!w->surface || w->frame_cb)
		return;
	w->frame_ready = 0;
	w->frame_cb_ms = now_ms();
	w->frame_cb = wl_surface_frame(w->surface);
	wl_callback_add_listener(w->frame_cb, &frame_listener, w);
}

int
wl_frame_ready(struct wl_state *w, unsigned long now)
{
	if (!w->frame_cb)
		return 1;
	if (w->frame_ready)
		return 1;
	/* Safety timeout: if the bar was occluded (fullscreen app / swaylock /
	 * DPMS off) and a frame callback went stale, recover cleanly instead of
	 * freezing the CPU sparkline forever. */
	if (w->frame_cb_ms > 0 && now - w->frame_cb_ms >= FRAME_CB_TIMEOUT_MS) {
		clear_frame_cb(w);
		return 1;
	}
	return 0;
}

/* ---- commits ---------------------------------------------------------- */
int
wl_commit_full(struct wl_state *w, const void *src, int stride)
{
	struct wl_shm_buf *slot;

	if (!w->surface || !src || w->width <= 0 || w->height <= 0)
		return -1;

	slot = pick_free_buffer(w);
	if (!slot)
		return -1;

	w->canvas_gen++;
	if (stride == w->width * 4) {
		memcpy(slot->data, src, slot->size);
	} else {
		const unsigned char *sp = src;
		unsigned char *dp = slot->data;
		size_t rowbytes = (size_t)w->width * 4;
		for (int row = 0; row < w->height; row++)
			memcpy(dp + (size_t)row * rowbytes, sp + (size_t)row * (size_t)stride, rowbytes);
	}
	slot->gen = w->canvas_gen;
	slot->busy = 1;

	wl_surface_attach(w->surface, slot->buffer, 0, 0);
	wl_surface_damage_buffer(w->surface, 0, 0, w->width, w->height);
	wl_surface_commit(w->surface);
	wl_display_flush(w->dpy);
	return 0;
}

int
wl_commit_rect(struct wl_state *w, const void *src, int stride,
               int x, int y, int width, int height)
{
	struct wl_shm_buf *slot;

	if (!w->surface || !src || w->width <= 0 || w->height <= 0)
		return -1;

	if (width <= 0 || height <= 0)
		return wl_commit_full(w, src, stride);

	{
		int bw = w->width;
		int bh = w->height;
		int x0 = x < 0 ? 0 : x;
		int y0 = y < 0 ? 0 : y;
		int x1 = x + width;
		int y1 = y + height;

		if (x1 > bw) x1 = bw;
		if (y1 > bh) y1 = bh;

		width = x1 - x0;
		height = y1 - y0;
		x = x0;
		y = y0;

		if (width <= 0 || height <= 0)
			return wl_commit_full(w, src, stride);
	}

	slot = pick_free_buffer(w);
	if (!slot)
		return -1;

	/* If this slot has not yet seen the latest full canvas (the other buffer
	 * was used for the last full draw), sync the whole frame once so partial
	 * updates never expose stale pixels from an earlier draw. */
	if (slot->gen != w->canvas_gen) {
		if (stride == w->width * 4) {
			memcpy(slot->data, src, slot->size);
		} else {
			const unsigned char *sp = src;
			unsigned char *dp = slot->data;
			size_t rowbytes = (size_t)w->width * 4;
			for (int row = 0; row < w->height; row++)
				memcpy(dp + (size_t)row * rowbytes,
				       sp + (size_t)row * (size_t)stride, rowbytes);
		}
		slot->gen = w->canvas_gen;
		slot->busy = 1;
		wl_surface_attach(w->surface, slot->buffer, 0, 0);
		wl_surface_damage_buffer(w->surface, 0, 0, w->width, w->height);
	} else {
		const unsigned char *sp = src;
		unsigned char *dp = slot->data;
		size_t dst_stride = (size_t)w->width * 4;
		size_t copy_bytes = (size_t)width * 4;
		size_t xoff = (size_t)x * 4;

		for (int row = y; row < y + height; row++) {
			memcpy(dp + (size_t)row * dst_stride + xoff,
			       sp + (size_t)row * (size_t)stride + xoff,
			       copy_bytes);
		}
		slot->busy = 1;
		wl_surface_attach(w->surface, slot->buffer, 0, 0);
		wl_surface_damage_buffer(w->surface, x, y, width, height);
	}

	arm_frame(w);
	wl_surface_commit(w->surface);
	wl_display_flush(w->dpy);
	return 0;
}

/* ---- init ------------------------------------------------------------- */
int
wl_init(struct wl_state *w, int width, int height)
{
	memset(w, 0, sizeof *w);
	w->width = width;
	w->height = height;
	w->pointer_inside = 0;
	w->frame_ready = 1;

	w->dpy = wl_display_connect(NULL);
	if (!w->dpy) {
		fprintf(stderr, "bar: cannot connect to Wayland display "
		                "(WAYLAND_DISPLAY=%s)\n",
		        getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "(unset)");
		return -1;
	}

	/* Ensure spawned child processes never inherit the Wayland socket fd. */
	{
		int fd = wl_display_get_fd(w->dpy);
		int flags = fcntl(fd, F_GETFD);
		if (flags >= 0)
			fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
	}

	w->registry = wl_display_get_registry(w->dpy);
	wl_registry_add_listener(w->registry, &reg_listener, w);
	wl_display_roundtrip(w->dpy);

	if (!w->compositor || !w->shm || !w->layer_shell) {
		fprintf(stderr, "bar: missing globals (compositor=%p shm=%p "
		                "layer_shell=%p)\n",
		        (void *)w->compositor, (void *)w->shm, (void *)w->layer_shell);
		return -1;
	}

	w->surface = wl_compositor_create_surface(w->compositor);
	if (!w->surface)
		return -1;

	w->layer_surface = zwlr_layer_shell_v1_get_layer_surface(
	    w->layer_shell, w->surface, NULL,
	    ZWLR_LAYER_SHELL_V1_LAYER_TOP, "i3-everforest-bar");

	zwlr_layer_surface_v1_add_listener(w->layer_surface, &ls_listener, w);

	zwlr_layer_surface_v1_set_anchor(w->layer_surface,
	                                 ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
	                                 ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
	                                 ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
	zwlr_layer_surface_v1_set_size(w->layer_surface, 0, (uint32_t)height);
	zwlr_layer_surface_v1_set_exclusive_zone(w->layer_surface, height);
	zwlr_layer_surface_v1_set_keyboard_interactivity(
	    w->layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);

	wl_surface_commit(w->surface);

	/* Wait for the first configure before returning to main(). */
	while (w->configured == 0) {
		if (wl_display_dispatch(w->dpy) < 0) {
			fprintf(stderr, "bar: display dispatch failed during configure\n");
			return -1;
		}
	}
	if (w->configured < 0)
		return -1;

	return 0;
}

void
wl_finish(struct wl_state *w)
{
	clear_frame_cb(w);
	destroy_all_buffers(w);
	if (w->layer_surface) zwlr_layer_surface_v1_destroy(w->layer_surface);
	if (w->surface) wl_surface_destroy(w->surface);
	if (w->pointer) wl_pointer_destroy(w->pointer);
	if (w->touch) wl_touch_destroy(w->touch);
	if (w->seat) wl_seat_destroy(w->seat);
	if (w->layer_shell) zwlr_layer_shell_v1_destroy(w->layer_shell);
	if (w->shm) wl_shm_destroy(w->shm);
	if (w->compositor) wl_compositor_destroy(w->compositor);
	if (w->registry) wl_registry_destroy(w->registry);
	if (w->dpy) wl_display_disconnect(w->dpy);
}
