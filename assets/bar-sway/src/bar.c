/* Main: state, poll event loop, pointer and native wl_touch handling.
 *
 * Structure matches the X11 bar:
 *   - 30Hz tick drives the CPU sparkline and cheap state refreshes
 *   - workspace/window changes arrive over a dedicated sway IPC event socket
 *   - pointer enter/motion/leave drives hover veil and async tooltips
 *   - native wl_touch handles taps (left click) and 500ms long-presses
 *     (right click) with touch-friendly hit boxes and zero stuck states
 *   - canonical libwayland prepare_read/poll/read_events loop prevents stalls
 */
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "bar.h"

static volatile sig_atomic_t running = 1;
static volatile sig_atomic_t reload_config = 0;

static void
on_signal(int sig)
{
	if (sig == SIGHUP)
		reload_config = 1;
	else
		running = 0;
}

/* Create or recreate the offscreen Cairo canvas matching the current surface
 * dimensions. wl.c copies from this canvas into a free wl_shm double buffer
 * on commit, so cairo never writes directly into compositor-owned memory. */
static void
bar_cairo_setup(Bar *b)
{
	draw_reset_layout();

	if (b->cr) {
		cairo_destroy(b->cr);
		b->cr = NULL;
	}
	if (b->surface) {
		cairo_surface_destroy(b->surface);
		b->surface = NULL;
	}

	b->surface = cairo_image_surface_create(
	    CAIRO_FORMAT_ARGB32, b->wl.width, b->wl.height);
	b->cr = cairo_create(b->surface);
}

static double
opacity_from_name(const char *name)
{
	if (!name || !*name)
		return -1.0;
	if (strcmp(name, "soft") == 0)
		return OPACITY_SOFT;
	if (strcmp(name, "clear") == 0)
		return OPACITY_CLEAR;
	if (strcmp(name, "solid") == 0)
		return OPACITY_SOLID;
	return -1.0;
}

static double
load_opacity(void)
{
	const char *env = getenv("BAR_WL_OPACITY");
	double from_env = opacity_from_name(env);

	if (from_env >= 0.0)
		return from_env;

	{
		const char *home = getenv("HOME");
		char path[512];
		FILE *fp;

		if (!home || !*home)
			return OPACITY_SOLID;

		if (snprintf(path, sizeof path, "%s/.config/i3-everforest/bar.conf",
		             home) >= (int)sizeof path)
			return OPACITY_SOLID;

		fp = fopen(path, "r");
		if (!fp)
			return OPACITY_SOLID;

		{
			char line[256];
			double result = OPACITY_SOLID;

			while (fgets(line, sizeof line, fp)) {
				char *p = line;

				while (*p == ' ' || *p == '\t')
					p++;
				if (*p == '#' || *p == '\n' || *p == '\r' || *p == '\0')
					continue;

				if (strncmp(p, "opacity", 7) != 0)
					continue;
				p += 7;
				while (*p == ' ' || *p == '\t')
					p++;
				if (*p != '=')
					continue;
				p++;
				while (*p == ' ' || *p == '\t')
					p++;

				{
					char *end = p + strlen(p);
					while (end > p && (end[-1] == '\n' || end[-1] == '\r' ||
					                   end[-1] == ' ' || end[-1] == '\t'))
						*--end = '\0';
				}

				{
					double v = opacity_from_name(p);
					if (v >= 0.0) {
						result = v;
						break;
					}
				}
			}
			fclose(fp);
			return result;
		}
	}
}

/* =====================  state refresh  ================================= */

static int
field_int(const char *obj, const char *end, const char *key, size_t keylen)
{
	const char *q = obj;

	while ((q = strstr(q, key)) != NULL) {
		if (q >= end)
			return 0;
		q += keylen;
		while (*q == ' ' || *q == '\t')
			q++;
		return atoi(q);
	}
	return 0;
}

static int
field_bool(const char *obj, const char *end, const char *key, size_t keylen)
{
	const char *q;

	if (!obj || !key)
		return 0;

	q = strstr(obj, key);
	if (!q || q >= end)
		return 0;

	q += keylen;
	while (*q == ' ' || *q == '\t')
		q++;
	return strncmp(q, "true", 4) == 0;
}

static void
refresh_workspaces(Bar *b)
{
	char buf[8192];

	if (sway_get_workspaces(buf, sizeof buf) < 0)
		return;

	b->ws_count = 0;

	const char *p = buf;
	while (*p && b->ws_count < 16) {
		const char *obj = strchr(p, '{');
		const char *end;
		int depth = 0, in_str = 0;

		if (!obj)
			break;

		end = obj;
		while (*end) {
			if (in_str) {
				if (*end == '\\' && end[1])
					end++;
				else if (*end == '"')
					in_str = 0;
			} else if (*end == '"') {
				in_str = 1;
			} else if (*end == '{') {
				depth++;
			} else if (*end == '}') {
				if (--depth == 0)
					break;
			}
			end++;
		}
		if (!*end)
			break;

		WsInfo *wsi = &b->ws[b->ws_count];
		wsi->num = field_int(obj, end, "\"num\":", 6);
		wsi->focused = field_bool(obj, end, "\"focused\":", 10);
		wsi->urgent = field_bool(obj, end, "\"urgent\":", 9);

		b->ws_count++;
		p = end + 1;
	}
}

static int
refresh_clock(Bar *b)
{
	time_t t = time(NULL);
	struct tm tm;
	char clock[sizeof b->clock];
	char date[sizeof b->date];

	localtime_r(&t, &tm);
	strftime(clock, sizeof clock, "%H:%M", &tm);
	strftime(date, sizeof date, "%A %d %B %Y", &tm);

	if (strcmp(b->clock, clock) == 0 && strcmp(b->date, date) == 0)
		return 0;

	memcpy(b->clock, clock, sizeof b->clock);
	memcpy(b->date, date, sizeof b->date);
	return 1;
}

static int
refresh_memory(Bar *b)
{
	FILE *f = fopen("/proc/meminfo", "r");
	unsigned long total = 0, avail = 0;
	char line[256];
	int pct;

	if (!f)
		return 0;
	while (fgets(line, sizeof line, f)) {
		if (sscanf(line, "MemTotal: %lu", &total) == 1)
			continue;
		if (sscanf(line, "MemAvailable: %lu", &avail) == 1)
			continue;
	}
	fclose(f);

	if (total == 0)
		return 0;
	if (avail > total)
		avail = total;
	pct = (int)((total - avail) * 100 / total);
	if (pct == b->memory_pct)
		return 0;

	b->memory_pct = pct;
	return 1;
}

static void
refresh_cpu(Bar *b)
{
	FILE *f = fopen("/proc/stat", "r");
	char line[512];
	unsigned long long v[8] = { 0 };
	unsigned long long total = 0, idle;
	int n;

	if (!f)
		return;
	if (!fgets(line, sizeof line, f)) {
		fclose(f);
		return;
	}
	fclose(f);

	n = sscanf(line, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
	           &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);
	if (n < 4)
		return;

	for (int i = 0; i < 8; i++)
		total += v[i];
	idle = v[3] + v[4];   /* idle + iowait */

	if (b->cpu_seen && total > b->prev_total) {
		unsigned long long dt = total - b->prev_total;
		unsigned long long di = idle >= b->prev_idle ? idle - b->prev_idle : 0;
		if (di > dt)
			di = dt;
		int pct = (int)((dt - di) * 100 / dt);

		if (pct < 0) pct = 0;
		if (pct > 100) pct = 100;
		b->cpu_value = pct;

		if (b->cpu_count < GRAPH_POINTS) {
			b->cpu_history[b->cpu_count++] = pct;
		} else {
			memmove(b->cpu_history, b->cpu_history + 1,
			        (GRAPH_POINTS - 1) * sizeof b->cpu_history[0]);
			b->cpu_history[GRAPH_POINTS - 1] = pct;
		}
		b->cpu_last_ms = now_ms();
	}
	b->prev_total = total;
	b->prev_idle = idle;
	b->cpu_seen = 1;
}

static int
refresh_network(Bar *b)
{
	DIR *d = opendir("/sys/class/net");
	struct dirent *e;
	int wifi_up = 0, wired_up = 0, saw_wifi = 0, saw_wired = 0;
	int new_conn, new_wifi;

	if (!d)
		return 0;

	while ((e = readdir(d)) != NULL) {
		char path[288], buf[32] = "";
		int is_wifi, up;
		FILE *f;

		if (e->d_name[0] == '.' || strcmp(e->d_name, "lo") == 0)
			continue;

		snprintf(path, sizeof path, "/sys/class/net/%.200s/wireless", e->d_name);
		is_wifi = access(path, F_OK) == 0;

		snprintf(path, sizeof path, "/sys/class/net/%.200s/carrier", e->d_name);
		f = fopen(path, "r");
		if (!f)
			continue;
		if (fgets(buf, sizeof buf, f))
			buf[strcspn(buf, "\n")] = '\0';
		fclose(f);
		up = buf[0] == '1';

		if (is_wifi) { saw_wifi = 1; if (up) wifi_up = 1; }
		else         { saw_wired = 1; if (up) wired_up = 1; }
	}
	closedir(d);

	if (wifi_up || (saw_wifi && !saw_wired)) {
		new_wifi = 1;
		new_conn = wifi_up;
	} else if (wired_up || saw_wired) {
		new_wifi = 0;
		new_conn = wired_up;
	} else {
		new_wifi = 1;
		new_conn = 0;
	}

	if (new_wifi == b->network_is_wifi && new_conn == b->network_connected)
		return 0;

	b->network_is_wifi = new_wifi;
	b->network_connected = new_conn;
	return 1;
}

static int
refresh_title(Bar *b)
{
	char title[512];
	int rc = sway_get_active_app(title, sizeof title, NULL, 0);

	if (rc < 0)
		return 0;   /* IPC failure: keep previous title */
	if (rc > 0)
		title[0] = '\0';   /* empty workspace: clear stale title */

	if (strcmp(b->title, title) == 0)
		return 0;

	snprintf(b->title, sizeof b->title, "%s", title);
	return 1;
}

static void
bar_refresh(Bar *b)
{
	unsigned long t = now_ms();

	if (b->ws_dirty) {
		refresh_workspaces(b);

		unsigned long sig = 0;
		for (int i = 0; i < b->ws_count; i++) {
			sig = sig * 31 + (unsigned long)b->ws[i].num;
			sig = sig * 31 + (unsigned long)b->ws[i].focused;
			sig = sig * 31 + (unsigned long)b->ws[i].urgent;
		}
		sig = sig * 31 + (unsigned long)b->ws_count;
		b->ws_sig = sig;
	}
	if (t - b->last_clock >= TICK_CLOCK_MS) {
		if (refresh_clock(b))
			b->clock_dirty = 1;
		b->last_clock = t;
	}
	if (t - b->last_sysinfo >= TICK_SYSINFO_MS) {
		if (refresh_memory(b))
			b->mem_dirty = 1;
		refresh_cpu(b);
		b->last_sysinfo = t;

		if (refresh_title(b))
			b->title_dirty = 1;
	}
	if (t - b->last_network >= TICK_NETWORK_MS) {
		if (refresh_network(b))
			b->network_dirty = 1;
		b->last_network = t;
	}

	if (b->cpu_last_ms) {
		double iv = TICK_SYSINFO_MS;
		double ph = (b->cpu_last_ms >= t)
		                ? 0.0
		                : (double)(t - b->cpu_last_ms) / iv;

		if (ph > 1.0) ph = 1.0;
		b->cpu_frac = ph;
	} else {
		b->cpu_frac = 0.0;
	}
}

/* =====================  drawing  ======================================= */

static void
free_regions(Bar *b)
{
	for (int i = 0; i < b->region_count; i++) {
		free(b->regions[i].left);
		free(b->regions[i].middle);
		free(b->regions[i].right);
		free(b->regions[i].tip);
	}
	b->region_count = 0;
}

static int
region_at(Bar *b, int x, int y)
{
	for (int i = 0; i < b->region_count; i++) {
		HitRegion *r = &b->regions[i];
		if (x >= r->x && x < r->x + r->w &&
		    y >= r->y && y < r->y + r->h)
			return i;
	}
	return -1;
}

/* Touch hit-testing: accept the full bar height [0..wl.height) so taps near
 * the top edge of the screen or in the 4-6px margins around pills register
 * reliably, and snap horizontally within TOUCH_HIT_PAD_X to the nearest pill. */
static int
region_at_touch(Bar *b, int x, int y)
{
	int best = -1;
	int best_dist = TOUCH_HIT_PAD_X + 1;

	if (y < 0 || y >= b->wl.height)
		return -1;

	for (int i = 0; i < b->region_count; i++) {
		HitRegion *r = &b->regions[i];
		if (x >= r->x && x < r->x + r->w)
			return i;
	}

	for (int i = 0; i < b->region_count; i++) {
		HitRegion *r = &b->regions[i];
		int dist;
		if (x < r->x)
			dist = r->x - x;
		else if (x >= r->x + r->w)
			dist = x - (r->x + r->w - 1);
		else
			dist = 0;

		if (dist <= TOUCH_HIT_PAD_X && dist < best_dist) {
			best_dist = dist;
			best = i;
		}
	}
	return best;
}

static int
region_contains_slop(const HitRegion *r, int x, int y, int slop, int bar_h)
{
	if (x < r->x - slop || x >= r->x + r->w + slop)
		return 0;
	if (y < -slop || y >= bar_h + slop)
		return 0;
	return 1;
}

static void
bar_draw(Bar *b)
{
	int y = MARGIN_TOP;
	int x, rx;
	int widths[8], n = 0;
	unsigned char *data;
	int stride;

	if (!b->cr || !b->surface || b->wl.width <= 0 || b->wl.height <= 0)
		return;

	draw_panel(b);
	free_regions(b);

	/* left: workspaces | separator | screenshot | ime */
	x = MARGIN_SIDE + LEFT_INSET;
	x += module_workspaces(b, x, y, BAR_HEIGHT);
	x += module_separator(b, x, y, BAR_HEIGHT);
	x += module_screenshot(b, x, y, BAR_HEIGHT);
	x += module_ime(b, x, y, BAR_HEIGHT);

	/* right: measure first, then place from the edge inwards. */
	widths[n++] = module_network(b, MEASURE_X, y, BAR_HEIGHT);
	widths[n++] = module_clock(b, MEASURE_X, y, BAR_HEIGHT);
	widths[n++] = module_power(b, MEASURE_X, y, BAR_HEIGHT);
	widths[n++] = module_notifications(b, MEASURE_X, y, BAR_HEIGHT);
	widths[n++] = module_launcher(b, MEASURE_X, y, BAR_HEIGHT);
	widths[n++] = module_sysinfo(b, MEASURE_X, y, BAR_HEIGHT);

	rx = b->wl.width - MARGIN_SIDE - 8;
	for (int i = 0; i < n; i++) {
		rx -= widths[i];
		switch (i) {
		case 0: module_network(b, rx, y, BAR_HEIGHT); break;
		case 1: module_clock(b, rx, y, BAR_HEIGHT); break;
		case 2: module_power(b, rx, y, BAR_HEIGHT); break;
		case 3: module_notifications(b, rx, y, BAR_HEIGHT); break;
		case 4: module_launcher(b, rx, y, BAR_HEIGHT); break;
		case 5: module_sysinfo(b, rx, y, BAR_HEIGHT); break;
		}
	}

	/* centre: window title, clipped to the gap between the clusters */
	{
		int mid = x + (rx - x) / 2;
		module_window(b, mid, y, BAR_HEIGHT, rx - x);
	}

	/* Re-sync pointer hover after regions are rebuilt (workspaces may have
	 * shifted indices). */
	if (b->wl.pointer_inside && !b->touch_active) {
		b->hover_region = region_at(b, (int)b->wl.pointer_x, (int)b->wl.pointer_y);
		if (b->hover_region >= 0) {
			HitRegion *r = &b->regions[b->hover_region];
			b->hb_x = r->x;
			b->hb_y = r->y;
			b->hb_w = r->w;
			b->hb_h = r->h;
		} else {
			b->hb_w = 0;
			b->hb_h = 0;
		}
	}

	/* Expire a stale press (when no finger is currently holding down). */
	if (!b->touch_active && b->pressed_region >= 0 && now_ms() > b->pressed_until)
		b->pressed_region = -1;

	/* Re-sync press rect if index is still valid. */
	if (b->pressed_region >= 0 && b->pressed_region < b->region_count) {
		HitRegion *r = &b->regions[b->pressed_region];
		b->fb_x = r->x;
		b->fb_y = r->y;
		b->fb_w = r->w;
		b->fb_h = r->h;
		draw_feedback(b, b->fb_x, b->fb_y, b->fb_w, b->fb_h,
		              PILL_RADIUS, PRESS_ALPHA);
	} else if (b->hover_region >= 0 && b->hover_region < b->region_count) {
		draw_feedback(b, b->hb_x, b->hb_y, b->hb_w, b->hb_h,
		              PILL_RADIUS, HOVER_ALPHA);
	}

	cairo_surface_flush(b->surface);
	data = cairo_image_surface_get_data(b->surface);
	stride = cairo_image_surface_get_stride(b->surface);

	if (wl_commit_full(&b->wl, data, stride) != 0)
		b->full_dirty = 1;
	else
		b->full_dirty = 0;
}

void
bar_draw_graph_only(Bar *b)
{
	cairo_t *cr = b->cr;
	int px, py, pw, ph;
	unsigned char *data;
	int stride;

	if (!cr || !b->surface || !b->plot_w || !b->plot_h)
		return;

	px = b->plot_x - 1;
	py = b->plot_y - 1;
	pw = b->plot_w + 2;
	ph = b->plot_h + 2;

	cairo_save(cr);
	cairo_rectangle(cr, px, py, pw, ph);
	cairo_clip(cr);

	cairo_set_source_rgb(cr, C_PILL);
	cairo_paint(cr);

	module_draw_cpu_graph(b, b->plot_x, b->plot_y, b->plot_w, b->plot_h);

	/* Keep hover/press tint consistent when the sysinfo pill is active. */
	if (b->pressed_region >= 0 && b->pressed_region < b->region_count &&
	    b->fb_x == b->graph_x && b->fb_y == b->graph_y) {
		cairo_set_source_rgba(cr, 1, 1, 1, PRESS_ALPHA);
		cairo_paint(cr);
	} else if (b->hover_region >= 0 && b->hover_region < b->region_count &&
	           b->hb_x == b->graph_x && b->hb_y == b->graph_y) {
		cairo_set_source_rgba(cr, 1, 1, 1, HOVER_ALPHA);
		cairo_paint(cr);
	}

	cairo_restore(cr);
	cairo_surface_flush(b->surface);

	data = cairo_image_surface_get_data(b->surface);
	stride = cairo_image_surface_get_stride(b->surface);
	wl_commit_rect(&b->wl, data, stride, px, py, pw, ph);
}

/* =====================  popup & input  ================================= */

static int
opens_menu(const char *cmd)
{
	static const char *const menus[] = {
		"wofi", "rofi",
		"sway-everforest-wifi",
		"sway-everforest-ime config",
		"sway-everforest-powermenu",
		"sway-everforest-notifications history",
		NULL
	};

	if (!cmd || !*cmd)
		return 0;

	for (int i = 0; menus[i]; i++)
		if (strstr(cmd, menus[i]))
			return 1;
	return 0;
}

static int
popup_alive(Bar *b)
{
	if (b->popup_pid <= 0)
		return 0;

	if (waitpid(b->popup_pid, NULL, WNOHANG) == 0)
		return 1;

	b->popup_pid = 0;
	b->popup_cmd[0] = '\0';
	return 0;
}

static void
popup_close(Bar *b)
{
	if (b->popup_pid <= 0) {
		b->popup_cmd[0] = '\0';
		return;
	}

	kill(-b->popup_pid, SIGTERM);
	kill(b->popup_pid, SIGTERM);

	if (waitpid(b->popup_pid, NULL, WNOHANG) == 0) {
		int reaped = 0;
		for (int i = 0; i < 10; i++) {
			if (waitpid(b->popup_pid, NULL, WNOHANG) != 0) {
				reaped = 1;
				break;
			}
			usleep(5000);   /* 50ms grace */
		}
		if (!reaped) {
			/* Force-terminate stubborn helpers (e.g. a stalled wifi scan)
			 * so they cannot pop up a delayed menu later or leave a zombie. */
			kill(-b->popup_pid, SIGKILL);
			kill(b->popup_pid, SIGKILL);
			waitpid(b->popup_pid, NULL, WNOHANG);
		}
	}
	b->popup_pid = 0;
	b->popup_cmd[0] = '\0';
}

static void
popup_toggle(Bar *b, const char *cmd)
{
	int was_open = popup_alive(b);
	int same = was_open && cmd && strcmp(b->popup_cmd, cmd) == 0;

	popup_close(b);

	if (same)
		return;

	if (!cmd || !*cmd)
		return;

	b->popup_pid = spawn_child(cmd);
	if (b->popup_pid > 0)
		snprintf(b->popup_cmd, sizeof b->popup_cmd, "%s", cmd);
	else
		b->popup_cmd[0] = '\0';
}

static void
bar_activate_region(Bar *b, int idx, uint32_t button, int from_touch)
{
	HitRegion *r;
	const char *cmd = NULL;

	if (idx < 0 || idx >= b->region_count)
		return;
	r = &b->regions[idx];

	b->pressed_region = idx;
	b->pressed_until = now_ms() + (from_touch ? TOUCH_TAP_FLASH_MS : 600);

	if (b->tip_region != -1) {
		b->tip_region = -1;
		tooltip_close(b);
	}
	if (!from_touch)
		b->tip_suppress = idx;

	b->fb_x = r->x;
	b->fb_y = r->y;
	b->fb_w = r->w;
	b->fb_h = r->h;

	if (button == 0x110)        /* BTN_LEFT */
		cmd = r->left;
	else if (button == 0x112)   /* BTN_MIDDLE */
		cmd = r->middle;
	else if (button == 0x111)   /* BTN_RIGHT */
		cmd = r->right;

	if (cmd && *cmd) {
		if (strncmp(cmd, "swaymsg ", 8) == 0) {
			spawn(cmd);
		} else if (opens_menu(cmd)) {
			popup_toggle(b, cmd);
		} else {
			spawn(cmd);
		}
	}
	bar_draw(b);
}

static void
bar_handle_click(Bar *b, int x, int y, uint32_t button)
{
	int idx = region_at(b, x, y);
	if (idx >= 0)
		bar_activate_region(b, idx, button, 0);
}

/* ---- pointer listeners ------------------------------------------------ */
static void
ptr_enter(void *data, struct wl_pointer *p, uint32_t serial,
          struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy)
{
	Bar *b = data;
	(void)p; (void)serial;

	if (surface != b->wl.surface)
		return;

	b->wl.pointer_inside = 1;
	b->wl.pointer_x = wl_fixed_to_double(sx);
	b->wl.pointer_y = wl_fixed_to_double(sy);

	if (b->touch_active)
		return;

	{
		int nx = wl_fixed_to_int(sx);
		int ny = wl_fixed_to_int(sy);
		int was = b->hover_region;

		b->hover_region = region_at(b, nx, ny);
		if (b->hover_region >= 0) {
			HitRegion *r = &b->regions[b->hover_region];
			b->hb_x = r->x;
			b->hb_y = r->y;
			b->hb_w = r->w;
			b->hb_h = r->h;
		} else {
			b->hb_w = 0;
			b->hb_h = 0;
		}
		if (was != b->hover_region)
			bar_draw(b);
	}
}

static void
ptr_leave(void *data, struct wl_pointer *p, uint32_t serial,
          struct wl_surface *surface)
{
	Bar *b = data;
	int need_draw = 0;
	(void)p; (void)serial;

	if (surface != b->wl.surface)
		return;

	b->wl.pointer_inside = 0;
	b->wl.pointer_button = 0;
	b->tip_suppress = -1;

	if (b->tip_region != -1) {
		b->tip_region = -1;
		tooltip_close(b);
	}

	if (b->hover_region >= 0) {
		b->hover_region = -1;
		b->hb_w = 0;
		b->hb_h = 0;
		need_draw = 1;
	}
	if (!b->touch_active && b->pressed_region >= 0) {
		b->pressed_region = -1;
		need_draw = 1;
	}
	if (need_draw)
		bar_draw(b);
}

static void
ptr_motion(void *data, struct wl_pointer *p, uint32_t time,
           wl_fixed_t sx, wl_fixed_t sy)
{
	Bar *b = data;
	(void)p; (void)time;

	if (!b->wl.pointer_inside || b->touch_active)
		return;

	int nx = wl_fixed_to_int(sx);
	int ny = wl_fixed_to_int(sy);
	int was = b->hover_region;

	b->wl.pointer_x = wl_fixed_to_double(sx);
	b->wl.pointer_y = wl_fixed_to_double(sy);
	b->hover_region = region_at(b, nx, ny);

	if (b->hover_region >= 0) {
		HitRegion *r = &b->regions[b->hover_region];
		b->hb_x = r->x;
		b->hb_y = r->y;
		b->hb_w = r->w;
		b->hb_h = r->h;
	} else {
		b->hb_w = 0;
		b->hb_h = 0;
	}

	if (b->hover_region != b->tip_suppress)
		b->tip_suppress = -1;

	{
		int want = (b->hover_region == b->tip_suppress) ? -1 : b->hover_region;

		if (want != b->tip_region) {
			b->tip_region = want;
			if (want >= 0 && want < b->region_count &&
			    b->regions[want].tip && b->regions[want].tip[0]) {
				HitRegion *hr = &b->regions[want];
				tooltip_show(b, hr->tip, hr->x, hr->w);
			} else {
				tooltip_close(b);
			}
		}
	}

	if (was != b->hover_region)
		bar_draw(b);
}

static void
ptr_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time,
           uint32_t button, uint32_t state)
{
	Bar *b = data;
	(void)p; (void)serial; (void)time;

	if (b->touch_active)
		return;

	if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
		b->wl.pointer_button = button;
		bar_handle_click(b, (int)b->wl.pointer_x, (int)b->wl.pointer_y, button);
	} else {
		b->wl.pointer_button = 0;
		if (b->pressed_region >= 0) {
			b->pressed_region = -1;
			bar_draw(b);
		}
	}
}

static void
ptr_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis,
         wl_fixed_t value)
{
	(void)data; (void)p; (void)time; (void)axis; (void)value;
}

static void
ptr_frame(void *data, struct wl_pointer *p)
{
	(void)data; (void)p;
}

static void
ptr_axis_source(void *data, struct wl_pointer *p, uint32_t src)
{
	(void)data; (void)p; (void)src;
}

static void
ptr_axis_stop(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis)
{
	(void)data; (void)p; (void)time; (void)axis;
}

static void
ptr_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis, int32_t d)
{
	(void)data; (void)p; (void)axis; (void)d;
}

static const struct wl_pointer_listener pointer_listener = {
	.enter = ptr_enter,
	.leave = ptr_leave,
	.motion = ptr_motion,
	.button = ptr_button,
	.axis = ptr_axis,
	.frame = ptr_frame,
	.axis_source = ptr_axis_source,
	.axis_stop = ptr_axis_stop,
	.axis_discrete = ptr_axis_discrete,
};

/* ---- native wl_touch listeners ---------------------------------------- */
static void
touch_reset(Bar *b)
{
	b->touch_active = 0;
	b->touch_region = -1;
	b->touch_moved_out = 0;
	b->touch_long_fired = 0;
}

static void
touch_down(void *data, struct wl_touch *touch, uint32_t serial, uint32_t time,
           struct wl_surface *surface, int32_t id, wl_fixed_t sx, wl_fixed_t sy)
{
	Bar *b = data;
	int x, y, reg;
	(void)touch; (void)serial; (void)time;

	if (surface != b->wl.surface)
		return;
	if (b->touch_active)
		return;   /* track only the primary finger */

	x = wl_fixed_to_int(sx);
	y = wl_fixed_to_int(sy);
	reg = region_at_touch(b, x, y);

	/* Touch never shows persistent hover veils or hover tooltips. */
	if (b->tip_region != -1) {
		b->tip_region = -1;
		tooltip_close(b);
	}
	b->hover_region = -1;
	b->hb_w = 0;
	b->hb_h = 0;

	b->touch_active = 1;
	b->touch_id = id;
	b->touch_start_x = wl_fixed_to_double(sx);
	b->touch_start_y = wl_fixed_to_double(sy);
	b->touch_cur_x = b->touch_start_x;
	b->touch_cur_y = b->touch_start_y;
	b->touch_down_ms = now_ms();
	b->touch_region = reg;
	b->touch_moved_out = 0;
	b->touch_long_fired = 0;

	if (reg >= 0 && reg < b->region_count) {
		HitRegion *r = &b->regions[reg];
		b->pressed_region = reg;
		b->pressed_until = b->touch_down_ms + 10000;
		b->fb_x = r->x;
		b->fb_y = r->y;
		b->fb_w = r->w;
		b->fb_h = r->h;
	} else {
		b->pressed_region = -1;
	}
	bar_draw(b);
}

static void
touch_motion(void *data, struct wl_touch *touch, uint32_t time,
             int32_t id, wl_fixed_t sx, wl_fixed_t sy)
{
	Bar *b = data;
	(void)touch; (void)time;

	if (!b->touch_active || id != b->touch_id)
		return;

	b->touch_cur_x = wl_fixed_to_double(sx);
	b->touch_cur_y = wl_fixed_to_double(sy);

	if (b->touch_moved_out || b->touch_long_fired || b->touch_region < 0)
		return;

	if (b->touch_region >= b->region_count ||
	    !region_contains_slop(&b->regions[b->touch_region],
	                          (int)b->touch_cur_x, (int)b->touch_cur_y,
	                          TOUCH_SLOP_PX, b->wl.height)) {
		b->touch_moved_out = 1;
		if (b->pressed_region >= 0) {
			b->pressed_region = -1;
			bar_draw(b);
		}
	}
}

static void
touch_up(void *data, struct wl_touch *touch, uint32_t serial, uint32_t time,
         int32_t id)
{
	Bar *b = data;
	int reg, moved, long_fired;
	(void)touch; (void)serial; (void)time;

	if (!b->touch_active || id != b->touch_id)
		return;

	reg = b->touch_region;
	moved = b->touch_moved_out;
	long_fired = b->touch_long_fired;

	touch_reset(b);
	b->hover_region = -1;
	b->hb_w = 0;
	b->hb_h = 0;

	if (!moved && !long_fired && reg >= 0 && reg < b->region_count) {
		bar_activate_region(b, reg, 0x110 /* BTN_LEFT */, 1);
	} else if (b->pressed_region >= 0) {
		b->pressed_region = -1;
		bar_draw(b);
	}
}

static void
touch_frame(void *data, struct wl_touch *touch)
{
	(void)data; (void)touch;
}

static void
touch_cancel(void *data, struct wl_touch *touch)
{
	Bar *b = data;
	int need_draw = (b->pressed_region >= 0 || b->hover_region >= 0);
	(void)touch;

	touch_reset(b);
	b->pressed_region = -1;
	b->hover_region = -1;
	b->hb_w = 0;
	b->hb_h = 0;

	if (b->tip_region != -1) {
		b->tip_region = -1;
		tooltip_close(b);
	}
	if (need_draw)
		bar_draw(b);
}

static const struct wl_touch_listener touch_listener = {
	.down = touch_down,
	.up = touch_up,
	.motion = touch_motion,
	.frame = touch_frame,
	.cancel = touch_cancel,
};

/* ---- wl_seat (supports hotplugging pointer and touch) ----------------- */
static void
seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps)
{
	Bar *b = data;

	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !b->wl.pointer) {
		b->wl.pointer = wl_seat_get_pointer(seat);
		wl_pointer_add_listener(b->wl.pointer, &pointer_listener, b);
	} else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && b->wl.pointer) {
		wl_pointer_destroy(b->wl.pointer);
		b->wl.pointer = NULL;
		b->wl.pointer_inside = 0;
		b->wl.pointer_button = 0;
		if (b->hover_region >= 0) {
			b->hover_region = -1;
			b->full_dirty = 1;
		}
		if (b->tip_region != -1) {
			b->tip_region = -1;
			tooltip_close(b);
		}
	}

	if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !b->wl.touch) {
		b->wl.touch = wl_seat_get_touch(seat);
		wl_touch_add_listener(b->wl.touch, &touch_listener, b);
	} else if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && b->wl.touch) {
		wl_touch_destroy(b->wl.touch);
		b->wl.touch = NULL;
		if (b->touch_active) {
			touch_reset(b);
			b->pressed_region = -1;
			b->full_dirty = 1;
		}
	}
}

static void
seat_name(void *data, struct wl_seat *seat, const char *name)
{
	(void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener seat_listener = {
	.capabilities = seat_capabilities,
	.name = seat_name,
};

static Bar *g_bar;

void
bar_seat_attach(struct wl_seat *seat)
{
	if (seat && g_bar)
		wl_seat_add_listener(seat, &seat_listener, g_bar);
}

/* =====================  main  ========================================== */

int
main(void)
{
	Bar b;
	unsigned long last_tick = 0;
	int wfd;

	memset(&b, 0, sizeof b);
	b.panel_alpha = load_opacity();
	b.hover_region = -1;
	b.pressed_region = -1;
	b.touch_region = -1;
	b.tip_region = -1;
	b.tip_suppress = -1;

	g_bar = &b;

	if (wl_init(&b.wl, 1920, WINDOW_HEIGHT) != 0)
		return 1;

	bar_cairo_setup(&b);

	/* Roundtrip so wl_seat.capabilities arrives and binds pointer/touch. */
	if (wl_display_roundtrip(b.wl.dpy) < 0) {
		fprintf(stderr, "bar: seat roundtrip failed\n");
		return 1;
	}

	if (!b.wl.pointer && !b.wl.touch)
		fprintf(stderr, "bar: no pointer or touch device yet (waiting for seat)\n");

	b.ws_dirty = 1;
	bar_refresh(&b);
	bar_draw(&b);

	sway_subscribe();

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGHUP, on_signal);
	signal(SIGPIPE, SIG_IGN);

	wfd = wl_display_get_fd(b.wl.dpy);

	while (running && b.wl.configured > 0) {
		struct pollfd fds[2];
		int nfds = 0, rc;
		int flush_eagain = 0;
		int ifd;
		unsigned long t;

		/* Canonical Wayland poll integration: drain pending events before
		 * arming prepare_read so buffered events can never strand poll(). */
		while (wl_display_prepare_read(b.wl.dpy) != 0) {
			if (wl_display_dispatch_pending(b.wl.dpy) < 0) {
				running = 0;
				break;
			}
		}
		if (!running || b.wl.configured <= 0) {
			wl_display_cancel_read(b.wl.dpy);
			break;
		}

		while (wl_display_flush(b.wl.dpy) < 0) {
			if (errno == EAGAIN) {
				flush_eagain = 1;
				break;
			}
			if (errno == EINTR)
				continue;
			wl_display_cancel_read(b.wl.dpy);
			running = 0;
			break;
		}
		if (!running)
			break;

		fds[nfds].fd = wfd;
		fds[nfds].events = POLLIN | (flush_eagain ? POLLOUT : 0);
		fds[nfds].revents = 0;
		nfds++;

		ifd = sway_fd();
		if (ifd >= 0) {
			fds[nfds].fd = ifd;
			fds[nfds].events = POLLIN;
			fds[nfds].revents = 0;
			nfds++;
		}

		rc = poll(fds, (nfds_t)nfds, (int)TICK_MS);
		if (rc < 0) {
			wl_display_cancel_read(b.wl.dpy);
			if (errno == EINTR)
				continue;
			break;
		}

		if (rc > 0) {
			if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
				wl_display_cancel_read(b.wl.dpy);
				break;
			}
			if (fds[0].revents & POLLIN) {
				if (wl_display_read_events(b.wl.dpy) < 0)
					break;
				if (wl_display_dispatch_pending(b.wl.dpy) < 0)
					break;
			} else {
				wl_display_cancel_read(b.wl.dpy);
			}
			if (fds[0].revents & POLLOUT) {
				if (wl_display_flush(b.wl.dpy) < 0 &&
				    errno != EAGAIN && errno != EINTR)
					break;
			}

			if (nfds > 1) {
				if (fds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
					sway_close_events();
				} else if (fds[1].revents & POLLIN) {
					while (sway_pending())
						sway_read_event();
					b.ws_dirty = 1;
					if (refresh_title(&b))
						b.title_dirty = 1;
				}
			}
		} else {
			wl_display_cancel_read(b.wl.dpy);
		}

		if (reload_config) {
			reload_config = 0;
			b.panel_alpha = load_opacity();
			b.full_dirty = 1;
		}

		/* Handle output resize / tablet screen rotation cleanly. */
		if (b.wl.resized) {
			b.wl.resized = 0;
			if (b.tip_region != -1) {
				b.tip_region = -1;
				tooltip_close(&b);
			}
			touch_reset(&b);
			b.pressed_region = -1;
			b.hover_region = -1;
			bar_cairo_setup(&b);
			b.full_dirty = 1;
		}

		t = now_ms();

		/* Touch long-press -> right-click action (makes IME/OSK config,
		 * WiFi details, region screenshot, calendar, DND reachable on touch). */
		if (b.touch_active && !b.touch_moved_out && !b.touch_long_fired &&
		    b.touch_region >= 0 && t - b.touch_down_ms >= TOUCH_LONG_PRESS_MS) {
			int reg = b.touch_region;
			b.touch_long_fired = 1;
			if (reg < b.region_count && b.regions[reg].right &&
			    b.regions[reg].right[0]) {
				b.pressed_region = -1;
				bar_activate_region(&b, reg, 0x111 /* BTN_RIGHT */, 1);
			} else {
				b.pressed_region = -1;
				b.full_dirty = 1;
			}
		}

		if (t - last_tick >= TICK_MS) {
			int ws_changed;

			last_tick = t;

			/* Reap exited popup children promptly so zombies do not linger. */
			popup_alive(&b);

			/* Reconnect sway IPC event subscription if it ever dropped. */
			if (sway_fd() < 0 && t - b.last_ipc_retry >= 2000) {
				b.last_ipc_retry = t;
				if (sway_subscribe() == 0) {
					b.ws_dirty = 1;
					if (refresh_title(&b))
						b.title_dirty = 1;
				}
			}

			ws_changed = b.ws_dirty;
			bar_refresh(&b);

			if (!b.touch_active && b.pressed_region >= 0 && t > b.pressed_until) {
				b.pressed_region = -1;
				b.full_dirty = 1;
			}

			if (ws_changed || b.title_dirty || b.clock_dirty ||
			    b.mem_dirty || b.network_dirty || b.full_dirty) {
				b.ws_dirty = 0;
				b.title_dirty = 0;
				b.clock_dirty = 0;
				b.mem_dirty = 0;
				b.network_dirty = 0;
				b.full_dirty = 0;
				bar_draw(&b);
			} else if (wl_frame_ready(&b.wl, t)) {
				bar_draw_graph_only(&b);
			}
		}
	}

	tooltip_close(&b);
	free_regions(&b);
	wl_display_flush(b.wl.dpy);
	wl_finish(&b.wl);
	draw_cleanup();
	if (b.cr) cairo_destroy(b.cr);
	if (b.surface) cairo_surface_destroy(b.surface);
	sway_close_events();

	return 0;
}
