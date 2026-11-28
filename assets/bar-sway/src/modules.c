/* The bar's modules, ported one-for-one from the X11 bar (assets/bar-i3/src).
 *
 * Every module returns the width it occupies and, when the x coordinate is
 * real (not MEASURE_X), draws itself and registers its click regions.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bar.h"

/* ---------- workspaces ------------------------------------------------- */
int
module_workspaces(Bar *b, int x, int y, int h)
{
	int start = x;
	(void)h;

	for (int i = 0; i < b->ws_count; i++) {
		int num = b->ws[i].num;
		int focused = b->ws[i].focused;
		int urgent = b->ws[i].urgent;

		char label[16];
		snprintf(label, sizeof label, "%d", num);

		int tw = text_width(b, label);
		int cw = tw < WS_MIN_W ? WS_MIN_W : tw;
		int pw = cw + 2 * WS_PAD_X;

		int bx = start + WS_MARGIN_X;
		int by = y + PILL_MARGIN + 1;
		int bh = WS_MIN_H;

		if (x != MEASURE_X) {
			if (focused) {
				draw_pill_r(b, bx, by, pw, bh, WS_RADIUS, C_AMBER);
				draw_text_n(b, bx + (pw - tw) / 2, y, label,
				            FONT_SIZE, FONT_WEIGHT_WS_ACTIVE, C_DARK_FG);
			} else if (urgent) {
				draw_pill_r(b, bx, by, pw, bh, WS_RADIUS, C_ALERT);
				draw_text_n(b, bx + (pw - tw) / 2, y, label,
				            FONT_SIZE, FONT_WEIGHT, C_DARK_FG);
			} else {
				draw_text_n(b, bx + (pw - tw) / 2, y, label,
				            FONT_SIZE, FONT_WEIGHT, C_WHITE);
			}

			char cmd[64];
			snprintf(cmd, sizeof cmd, "swaymsg workspace number %d", num);
			add_region(b, bx, by, pw, bh, cmd, NULL, NULL);
		}

		start += pw + 2 * WS_MARGIN_X;
	}

	return (start - x) + 4;   /* box.workspaces { margin-right: 4px } */
}

/* ---------- separator -------------------------------------------------- */
int
module_separator(Bar *b, int x, int y, int h)
{
	const char *glyph = "|";
	int tw = text_width_sized(b, glyph, FONT_SIZE_SEP, PANGO_WEIGHT_NORMAL);
	int w = tw + 2 * PAD_SEP;

	(void)h;

	if (x != MEASURE_X)
		draw_text_n(b, x + PAD_SEP, y, glyph, FONT_SIZE_SEP,
		            PANGO_WEIGHT_NORMAL, C_SEP);

	return w + 2 * 2;   /* margin: 5px 2px */
}

/* Camera: left = full screenshot, middle = colour picker, right = region. */
int
module_screenshot(Bar *b, int x, int y, int h)
{
	const char *glyph = "\xef\x80\xb0";   /* U+F030 camera */
	int tw = text_width(b, glyph);
	int w = tw + 2 * PILL_PAD_X;

	if (x != MEASURE_X) {
		int bx = x + PILL_MARGIN;
		int by = y + PILL_MARGIN;
		int bh = h - 2 * PILL_MARGIN;

		draw_pill(b, bx, by, w, bh, C_PILL);
		draw_text(b, bx + PILL_PAD_X, y, glyph, C_WHITE);
		add_region(b, bx, by, w, bh,
		           "sway-everforest-shot",
		           "sway-everforest-pick",
		           "sway-everforest-shot region");
		set_region_tip(b, "Screenshot / colour picker\n"
		                 "Left: full screen   Middle: pick a colour\n"
		                 "Right / Long press: drag a region");
	}
	return w + 2 * PILL_MARGIN;
}

/* Keyboard glyph: left toggles the IME, right / long press opens settings & OSK. */
int
module_ime(Bar *b, int x, int y, int h)
{
	const char *glyph = "\xef\x84\x9c";   /* U+F11C keyboard */
	int tw = text_width(b, glyph);
	int cw = tw < ICON_MIN_W ? ICON_MIN_W : tw;
	int w = cw + 2 * PAD_IME;

	(void)h;

	if (x != MEASURE_X) {
		int bx = x + PILL_MARGIN;
		int by = y + PILL_MARGIN;
		int bh = BAR_HEIGHT - 2 * PILL_MARGIN;

		draw_pill(b, bx, by, w, bh, C_PILL);
		draw_text(b, bx + PAD_IME + (cw - tw) / 2, y, glyph, C_WHITE);
		add_region(b, bx, by, w, bh,
		           "sway-everforest-ime toggle", NULL,
		           "sway-everforest-ime config");
		set_region_tip(b, "Input method\n"
		                 "Left: switch   Right / Long press: configure & OSK");
	}
	return w + 2 * PILL_MARGIN;
}

/* ---------- CPU graph -------------------------------------------------- */
void
module_draw_cpu_graph(Bar *b, int x, int y, int w, int h)
{
	int n = b->cpu_count;
	double step = (double)w / (GRAPH_POINTS - 1);
	double pts[GRAPH_POINTS + 1][2];
	int np;

	if (n < 2)
		return;

	double frac = b->cpu_frac;
	if (frac < 0) frac = 0;
	if (frac > 1.0) frac = 1.0;

	for (int i = 0; i < n; i++) {
		int v = b->cpu_history[i];

		pts[i][0] = w - (double)(n - 1 - i) * step - frac * step;
		pts[i][1] = h - (v / 100.0) * (h - 2) - 1;
	}
	np = n;

	if (pts[np - 1][0] < w) {
		pts[np][0] = w + step;
		pts[np][1] = pts[np - 1][1];
		np++;
	}

	cairo_t *cr = b->cr;
	cairo_save(cr);
	cairo_translate(cr, x, y);
	cairo_rectangle(cr, 0, 0, w, h);
	cairo_clip(cr);

	/* Filled area under the line. */
	cairo_new_path(cr);
	cairo_move_to(cr, pts[0][0], h);
	for (int i = 0; i < np; i++)
		cairo_line_to(cr, pts[i][0], pts[i][1]);
	cairo_line_to(cr, pts[np - 1][0], h);
	cairo_close_path(cr);
	cairo_set_source_rgba(cr, 0.902, 0.706, 0.314, 0.26);
	cairo_fill(cr);

	/* Faint 50% guide. */
	cairo_set_source_rgba(cr, 1, 1, 1, 0.10);
	cairo_set_line_width(cr, 1.0);
	cairo_move_to(cr, 0, h / 2.0);
	cairo_line_to(cr, w, h / 2.0);
	cairo_stroke(cr);

	/* The line itself. */
	cairo_new_path(cr);
	for (int i = 0; i < np; i++) {
		if (i == 0)
			cairo_move_to(cr, pts[i][0], pts[i][1]);
		else
			cairo_line_to(cr, pts[i][0], pts[i][1]);
	}
	cairo_set_source_rgb(cr, 0.902, 0.706, 0.314);
	cairo_set_line_width(cr, 1.6);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);

	cairo_stroke(cr);

	cairo_restore(cr);
}

void
sysinfo_outline(Bar *b, int x, int y, int w, int h)
{
	cairo_t *cr = b->cr;

	rounded_rect(cr, x + 0.5, y + 0.5, w - 1, h - 1, PILL_RADIUS);
	cairo_set_source_rgba(cr, 0.55, 0.60, 0.58, 0.55);
	cairo_set_line_width(cr, 1.0);
	cairo_stroke(cr);
}

/* ---------- sysinfo (memory % + CPU line) ------------------------------ */
int
module_sysinfo(Bar *b, int x, int y, int h)
{
	char label[64];
	snprintf(label, sizeof label, "\xef\x87\x80 %d%%", b->memory_pct);

	int tw = text_width(b, label);
	int w = tw + SYSINFO_LABEL_PAD + 2 * PAD_SYSINFO + 6 + GRAPH_WIDTH;

	if (x != MEASURE_X) {
		int bx = x + PILL_MARGIN;
		int by = y + PILL_MARGIN;
		int bh = h - 2 * PILL_MARGIN;

		draw_pill(b, bx, by, w, bh, C_PILL);
		sysinfo_outline(b, bx, by, w, bh);
		draw_text_in(b, bx + PAD_SYSINFO, by, bh, label,
		             FONT_SIZE, FONT_WEIGHT, C_WHITE);

		b->graph_x = bx;
		b->graph_y = by;
		b->graph_w = w;
		b->graph_h = bh;
		b->plot_x = bx + PAD_SYSINFO + tw + SYSINFO_LABEL_PAD + 6;
		b->plot_y = by + (bh - GRAPH_HEIGHT) / 2;
		b->plot_w = GRAPH_WIDTH;
		b->plot_h = GRAPH_HEIGHT;

		module_draw_cpu_graph(b, b->plot_x, b->plot_y,
		                      GRAPH_WIDTH, GRAPH_HEIGHT);

		add_region(b, bx, by, w, bh,
		           "sway-everforest-sysinfo-monitor", NULL,
		           "sway-everforest-sysinfo-monitor");
		set_region_tip(b, "Memory usage\n"
		                 "Line = CPU history, click for a live view");
	}
	return w + 2 * PILL_MARGIN;
}

/* ---------- right-hand icon pills -------------------------------------- */
static int
icon_pill(Bar *b, int x, int y, int h, const char *glyph, int pad, int minw,
          double radius, int weight, int yoff,
          double bg_r, double bg_g, double bg_b,
          double fg_r, double fg_g, double fg_b,
          const char *tip, const char *left, const char *middle,
          const char *right)
{
	int tw = text_width(b, glyph);
	int cw = tw < minw ? minw : tw;
	int w = cw + 2 * pad;

	(void)h;

	if (x != MEASURE_X) {
		int bx = x + PILL_MARGIN;
		int by = y + PILL_MARGIN;
		int bh = BAR_HEIGHT - 2 * PILL_MARGIN;

		draw_pill_r(b, bx, by, w, bh, radius, bg_r, bg_g, bg_b);
		draw_text_n(b, bx + pad + (cw - tw) / 2, y + yoff, glyph,
		            FONT_SIZE, weight, fg_r, fg_g, fg_b);
		add_region(b, bx, by, w, bh, left, middle, right);
		if (tip)
			set_region_tip(b, tip);
	}
	return w + 2 * PILL_MARGIN;
}

int
module_launcher(Bar *b, int x, int y, int h)
{
	return icon_pill(b, x, y, h, "\xef\x8c\x9a",   /* U+F31A */
	                 PAD_LAUNCHER, ICON_MIN_W, R_LAUNCHER,
	                 PANGO_WEIGHT_HEAVY, 1,
	                 C_LAUNCHER, C_LAUNCHER_FG,
	                 "Application launcher\nMod+D\n"
	                 "Right / Long press: window switcher",
	                 "wofi --show drun --no-actions", NULL,
	                 "wofi --show windows");
}

int
module_notifications(Bar *b, int x, int y, int h)
{
	return icon_pill(b, x, y, h, "\xef\x83\xb3",   /* U+F0F3 bell */
	                 PAD_NOTIF, ICON_MIN_W, R_NOTIF, FONT_WEIGHT, 1,
	                 C_NOTIF, C_WHITE,
	                 "Notifications\n"
	                 "Left: history   Middle: clear   Right / Long press: do not disturb",
	                 "sway-everforest-notifications history",
	                 "sway-everforest-notifications clear",
	                 "sway-everforest-notifications toggle");
}

int
module_power(Bar *b, int x, int y, int h)
{
	return icon_pill(b, x, y, h, "\xef\x80\x91",   /* U+F011 power */
	                 PAD_POWER, 0, R_POWER, FONT_WEIGHT, 0,
	                 C_POWER, C_CREAM,
	                 "Power menu",
	                 "sway-everforest-powermenu", NULL, NULL);
}

/* ---------- clock ------------------------------------------------------ */
int
module_clock(Bar *b, int x, int y, int h)
{
	const char *label = b->clock;
	int tw = text_width(b, label);
	int w = tw + 2 * PILL_PAD_X;

	if (x != MEASURE_X) {
		int bx = x + PILL_MARGIN;
		int by = y + PILL_MARGIN;
		int bh = h - 2 * PILL_MARGIN;

		draw_pill(b, bx, by, w, bh, C_PILL);
		draw_text_in(b, bx + PILL_PAD_X, by, bh, label,
		             FONT_SIZE, FONT_WEIGHT, C_TEXT);
		add_region(b, bx, by, w, bh,
		           "sway-everforest-calendar", NULL,
		           "sway-everforest-calendar terminal");
		set_region_tip(b, "Date and calendar\nLeft: date   Right / Long press: month view");
	}
	return w + 2 * PILL_MARGIN;
}

/* ---------- network ---------------------------------------------------- */
int
module_network(Bar *b, int x, int y, int h)
{
	int w = 17 + 2 * PILL_PAD_X;

	if (x != MEASURE_X) {
		int bx = x + PILL_MARGIN;
		int by = y + PILL_MARGIN;
		int bh = h - 2 * PILL_MARGIN;

		draw_pill(b, bx, by, w, bh, C_PILL);

		{
			int ix = bx + (w - 18) / 2;
			int iy = by + (bh - 14) / 2;

			if (b->network_is_wifi) {
				if (b->network_connected)
					draw_wifi(b, ix, iy, 18, 14, WIFI_TOP, WIFI_MID, WIFI_DOT);
				else
					draw_wifi(b, ix, iy, 18, 14, C_ALERT, C_ALERT, C_ALERT);
			} else {
				if (b->network_connected)
					draw_ethernet(b, ix, iy, 18, 14, WIFI_DOT);
				else
					draw_ethernet(b, ix, iy, 18, 14, C_ALERT);
			}
		}

		add_region(b, bx, by, w, bh,
		           "sway-everforest-wifi", NULL,
		           "sway-everforest-wifi config");
		set_region_tip(b, "Network\n"
		                 "Left: scan networks   Right / Long press: connection details");
	}
	return w + 2 * PILL_MARGIN;
}

/* ---------- centre: window title --------------------------------------- */
/* Drop one complete UTF-8 codepoint from the end of `s` (length `len`). */
static size_t
utf8_drop_last(char *s, size_t len)
{
	if (len == 0)
		return 0;
	len--;
	while (len > 0 && ((unsigned char)s[len] & 0xC0) == 0x80)
		len--;
	s[len] = '\0';
	return len;
}

/* Copy up to `max_chars` UTF-8 codepoints from `src` into `dst` (size `dstsz`).
 * Returns 1 if truncation occurred, 0 otherwise. */
static int
utf8_copy_limit(const char *src, char *dst, size_t dstsz, size_t max_chars)
{
	size_t bytes = 0, chars = 0;
	const unsigned char *p = (const unsigned char *)src;

	if (!dstsz)
		return 0;

	while (*p) {
		size_t clen = 1;
		if ((*p & 0x80) == 0x00)      clen = 1;
		else if ((*p & 0xE0) == 0xC0) clen = 2;
		else if ((*p & 0xF0) == 0xE0) clen = 3;
		else if ((*p & 0xF8) == 0xF0) clen = 4;

		/* Verify continuation bytes exist before advancing. */
		for (size_t k = 1; k < clen; k++) {
			if (p[k] == '\0') {
				clen = k;
				break;
			}
		}

		if (chars >= max_chars || bytes + clen + 4 >= dstsz) {
			dst[bytes] = '\0';
			return 1;
		}
		memcpy(dst + bytes, p, clen);
		bytes += clen;
		p += clen;
		chars++;
	}
	dst[bytes] = '\0';
	return 0;
}

int
module_window(Bar *b, int x, int y, int h, int max_w)
{
	(void)h;
	if (!b->title[0])
		return 0;

	if (x == MEASURE_X)
		return text_width(b, b->title);

	/* On narrow screens (e.g. portrait tablets) the gap between left and right
	 * clusters can collapse; do not draw a title over neighbouring pills. */
	if (max_w <= 24)
		return 0;

	char base[512];
	char shown[520];
	int truncated = utf8_copy_limit(b->title, base, sizeof base, 57);
	size_t blen = strlen(base);

	if (truncated)
		snprintf(shown, sizeof shown, "%s...", base);
	else
		snprintf(shown, sizeof shown, "%s", base);

	while (text_width(b, shown) > max_w && blen > 0) {
		blen = utf8_drop_last(base, blen);
		if (blen == 0)
			return 0;
		snprintf(shown, sizeof shown, "%s...", base);
	}

	if (text_width(b, shown) > max_w)
		return 0;

	int tw = text_width(b, shown);
	draw_text(b, x - tw / 2, y, shown, C_TEXT);
	return tw;
}
