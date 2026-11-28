/* Hover tooltip: an asynchronous layer surface that pops under the hovered
 * control.
 *
 * Strictly non-blocking: tooltip_show() never calls wl_display_dispatch().
 * Earlier code spun in `while (tip.configured == 0) wl_display_dispatch()`
 * from inside ptr_motion(); if a pointer leave or touch tap arrived during
 * that nested dispatch and called tooltip_close(), tip.configured was reset to
 * 0 after tip.layer had already been destroyed, deadlocking the bar forever.
 *
 * Instead, tooltip_show() configures the surface and returns immediately. When
 * the compositor sends zwlr_layer_surface_v1.configure, tip_configure() allocates
 * a right-sized SHM buffer, renders the tooltip, attaches and commits it.
 *
 * An empty wl_region input region is set on the tooltip surface so it never
 * steals pointer or touch events from the bar or underlying windows.
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "bar.h"

#define TIP_PAD_X    10
#define TIP_PAD_Y    7
#define TIP_LINE_H   18
#define TIP_FONT_SZ  12
#define TIP_RADIUS   7.0
#define TIP_GAP      6      /* distance below the bar */
#define TIP_MAX_W    420

struct tip_state {
	Bar *bar;

	struct wl_surface *surface;
	struct zwlr_layer_surface_v1 *layer;
	struct wl_buffer *buffer;
	void *data;
	size_t size;

	int width, height;
	int configured;
	int mapped;

	int want_x, want_y, want_w, want_h;
	char text[1024];
};

static struct tip_state tip;
static int tip_in_use;

static void
tip_free_buffer(struct tip_state *t)
{
	if (t->buffer) {
		wl_buffer_destroy(t->buffer);
		t->buffer = NULL;
	}
	if (t->data) {
		munmap(t->data, t->size);
		t->data = NULL;
	}
	t->size = 0;
	t->width = 0;
	t->height = 0;
}

static int
tip_alloc(struct tip_state *t, int w, int h)
{
	int stride;
	size_t size;
	char name[128];
	const char *dir;
	int fd;
	struct wl_shm_pool *pool;

	if (w <= 0 || h <= 0 || !t->bar || !t->bar->wl.shm)
		return -1;

	tip_free_buffer(t);

	stride = w * 4;
	size = (size_t)stride * (size_t)h;

	dir = getenv("XDG_RUNTIME_DIR");
	if (!dir || !*dir)
		dir = "/tmp";

	snprintf(name, sizeof name, "%s/bar-wl-tip-XXXXXX", dir);
	fd = mkostemp(name, O_CLOEXEC);
	if (fd < 0)
		return -1;
	unlink(name);
	if (ftruncate(fd, (off_t)size) < 0) {
		close(fd);
		return -1;
	}

	t->data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (t->data == MAP_FAILED) {
		t->data = NULL;
		close(fd);
		return -1;
	}
	t->size = size;
	t->width = w;
	t->height = h;

	pool = wl_shm_create_pool(t->bar->wl.shm, fd, (int32_t)size);
	t->buffer = wl_shm_pool_create_buffer(pool, 0, w, h,
	                                      stride, WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);

	if (!t->buffer) {
		tip_free_buffer(t);
		return -1;
	}
	return 0;
}

static void
tip_render(struct tip_state *t)
{
	cairo_surface_t *surf;
	cairo_t *cr;
	PangoLayout *layout;
	PangoFontDescription *desc;
	int stride = t->width * 4;

	if (!t->data || t->width <= 0 || t->height <= 0)
		return;

	surf = cairo_image_surface_create_for_data(t->data, CAIRO_FORMAT_ARGB32,
	                                           t->width, t->height, stride);
	if (!surf || cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
		if (surf)
			cairo_surface_destroy(surf);
		return;
	}

	cr = cairo_create(surf);
	if (!cr || cairo_status(cr) != CAIRO_STATUS_SUCCESS) {
		if (cr)
			cairo_destroy(cr);
		cairo_surface_destroy(surf);
		return;
	}

	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cr, 0, 0, 0, 0);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

	/* Panel. */
	rounded_rect(cr, 0.5, 0.5, t->width - 1, t->height - 1, TIP_RADIUS);
	cairo_set_source_rgba(cr, 0x1e / 255.0, 0x23 / 255.0, 0x26 / 255.0, 0.96);
	cairo_fill_preserve(cr);
	cairo_set_source_rgba(cr, 0x4a / 255.0, 0x52 / 255.0, 0x50 / 255.0, 0.9);
	cairo_set_line_width(cr, 1.0);
	cairo_stroke(cr);

	/* Render text with its own PangoLayout bound directly to `cr` so we never
	 * touch or alias Bar's main cairo context. */
	layout = pango_cairo_create_layout(cr);
	desc = pango_font_description_new();
	pango_font_description_set_family(desc, FONT_STACK);
	pango_font_description_set_absolute_size(desc, TIP_FONT_SZ * PANGO_SCALE);
	pango_font_description_set_weight(desc, PANGO_WEIGHT_NORMAL);
	pango_layout_set_font_description(layout, desc);
	pango_layout_set_single_paragraph_mode(layout, TRUE);

	{
		char buf[1024];
		char *line;
		int ly = TIP_PAD_Y;

		snprintf(buf, sizeof buf, "%s", t->text);
		line = buf;

		cairo_save(cr);
		cairo_rectangle(cr, TIP_PAD_X, TIP_PAD_Y,
		                t->width - 2 * TIP_PAD_X,
		                t->height - 2 * TIP_PAD_Y);
		cairo_clip(cr);

		while (line && *line) {
			char *nl = strchr(line, '\n');
			int tw, th;

			if (nl)
				*nl = '\0';

			pango_layout_set_text(layout, line, -1);
			pango_layout_get_pixel_size(layout, &tw, &th);
			cairo_set_source_rgb(cr, C_TEXT);
			cairo_move_to(cr, TIP_PAD_X, ly + (TIP_LINE_H - th) / 2.0);
			pango_cairo_show_layout(cr, layout);

			ly += TIP_LINE_H;
			line = nl ? nl + 1 : NULL;
		}
		cairo_restore(cr);
	}

	pango_font_description_free(desc);
	g_object_unref(layout);

	cairo_surface_flush(surf);
	cairo_destroy(cr);
	cairo_surface_destroy(surf);
}

static void
tip_paint_and_commit(struct tip_state *t, int w, int h)
{
	if (!tip_in_use || !t->surface || !t->bar)
		return;

	if (!t->buffer || t->width != w || t->height != h) {
		if (tip_alloc(t, w, h) != 0)
			return;
	}

	tip_render(t);

	wl_surface_attach(t->surface, t->buffer, 0, 0);
	wl_surface_damage_buffer(t->surface, 0, 0, t->width, t->height);
	wl_surface_commit(t->surface);
	wl_display_flush(t->bar->wl.dpy);
	t->mapped = 1;
}

static void
tip_configure(void *data, struct zwlr_layer_surface_v1 *ls,
              uint32_t serial, uint32_t width, uint32_t height)
{
	struct tip_state *t = data;
	int w, h;

	zwlr_layer_surface_v1_ack_configure(ls, serial);

	if (!tip_in_use || t->layer != ls)
		return;

	t->configured = 1;
	w = width > 0 ? (int)width : t->want_w;
	h = height > 0 ? (int)height : t->want_h;
	tip_paint_and_commit(t, w, h);
}

static void
tip_closed(void *data, struct zwlr_layer_surface_v1 *ls)
{
	struct tip_state *t = data;

	if (!tip_in_use || t->layer != ls)
		return;
	tooltip_close(t->bar);
}

static const struct zwlr_layer_surface_v1_listener tip_listener = {
	.configure = tip_configure,
	.closed = tip_closed,
};

/* Measure the text at the actual tooltip font size and work out the box.
 * Returns 0 when there is nothing to show (empty text). */
static int
tip_measure(struct tip_state *t, const char *text, int anchor_x, int anchor_w)
{
	Bar *b = t->bar;
	int screen_w = b->wl.width;
	int lines = 1;
	int tw = 0;

	for (const char *p = text; *p; p++)
		if (*p == '\n')
			lines++;

	{
		char buf[1024];
		char *line;

		snprintf(buf, sizeof buf, "%s", text);
		line = buf;

		while (line && *line) {
			char *nl = strchr(line, '\n');
			int w;

			if (nl)
				*nl = '\0';
			w = text_width_sized(b, line, TIP_FONT_SZ, PANGO_WEIGHT_NORMAL);
			if (w > tw)
				tw = w;
			line = nl ? nl + 1 : NULL;
		}
	}
	if (tw == 0)
		return 0;

	int box_w = tw + 2 * TIP_PAD_X;
	int box_h = lines * TIP_LINE_H + 2 * TIP_PAD_Y;

	if (box_w > TIP_MAX_W)
		box_w = TIP_MAX_W;
	if (screen_w > 16 && box_w > screen_w - 8)
		box_w = screen_w - 8;

	/* Centre under the control, then clamp to screen bounds safely. */
	int box_x = anchor_x + anchor_w / 2 - box_w / 2;
	if (box_x + box_w > screen_w - 4)
		box_x = screen_w - 4 - box_w;
	if (box_x < 4)
		box_x = 4;

	t->want_x = box_x;
	t->want_y = WINDOW_HEIGHT + TIP_GAP;
	t->want_w = box_w;
	t->want_h = box_h;
	snprintf(t->text, sizeof t->text, "%s", text);
	return 1;
}

void
tooltip_show(Bar *b, const char *text, int x, int w)
{
	int size_changed = 0;

	if (!text || !*text || !b || !b->wl.compositor || !b->wl.layer_shell) {
		tooltip_close(b);
		return;
	}

	if (!tip_in_use) {
		struct wl_region *empty;

		memset(&tip, 0, sizeof tip);
		tip.bar = b;

		tip.surface = wl_compositor_create_surface(b->wl.compositor);
		if (!tip.surface)
			return;

		/* Make the tooltip click/touch-through so it never steals focus
		 * or triggers spurious pointer leave/enter oscillations. */
		empty = wl_compositor_create_region(b->wl.compositor);
		if (empty) {
			wl_surface_set_input_region(tip.surface, empty);
			wl_region_destroy(empty);
		}

		tip.layer = zwlr_layer_shell_v1_get_layer_surface(
		    b->wl.layer_shell, tip.surface, NULL,
		    ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "i3-everforest-tooltip");
		if (!tip.layer) {
			wl_surface_destroy(tip.surface);
			tip.surface = NULL;
			return;
		}
		zwlr_layer_surface_v1_add_listener(tip.layer, &tip_listener, &tip);

		zwlr_layer_surface_v1_set_anchor(tip.layer,
		                                 ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
		                                 ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
		zwlr_layer_surface_v1_set_keyboard_interactivity(
		    tip.layer, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
		zwlr_layer_surface_v1_set_exclusive_zone(tip.layer, 0);
		tip_in_use = 1;
		size_changed = 1;
	}

	{
		int prev_w = tip.want_w;
		int prev_h = tip.want_h;

		if (!tip_measure(&tip, text, x, w)) {
			tooltip_close(b);
			return;
		}
		if (tip.want_w != prev_w || tip.want_h != prev_h)
			size_changed = 1;
	}

	zwlr_layer_surface_v1_set_size(tip.layer, (uint32_t)tip.want_w,
	                               (uint32_t)tip.want_h);
	zwlr_layer_surface_v1_set_margin(tip.layer, tip.want_y, 0, 0, tip.want_x);

	if (!tip.configured || size_changed) {
		/* Let the compositor send configure; tip_configure() will allocate
		 * the right-sized buffer and commit asynchronously. */
		if (size_changed && tip.configured) {
			tip_free_buffer(&tip);
			tip.configured = 0;
		}
		wl_surface_commit(tip.surface);
		wl_display_flush(b->wl.dpy);
	} else {
		/* Already configured at the exact same size: repaint in place. */
		tip_paint_and_commit(&tip, tip.want_w, tip.want_h);
	}
}

void
tooltip_close(Bar *b)
{
	if (!tip_in_use)
		return;

	tip_free_buffer(&tip);
	if (tip.layer) {
		zwlr_layer_surface_v1_destroy(tip.layer);
		tip.layer = NULL;
	}
	if (tip.surface) {
		wl_surface_destroy(tip.surface);
		tip.surface = NULL;
	}
	tip.configured = 0;
	tip.mapped = 0;
	tip_in_use = 0;

	if (b && b->wl.dpy)
		wl_display_flush(b->wl.dpy);
}
