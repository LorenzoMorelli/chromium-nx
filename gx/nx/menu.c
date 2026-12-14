/*
 * The menu of programs.txt's entries: large tiles, for a finger or the d-pad,
 * drawn into a framebuffer before the browser has the screen. The letters are
 * libnx's console font, 16 by 16 dots, made larger dot by dot: no font of
 * anyone else's. Plain C, so that it can be drawn on the PC as well.
 */
#include <stdio.h>
#include <string.h>
#include "menu.h"

#define RGB(r, g, b) (0xff000000u | (uint32_t)(b) << 16 | (uint32_t)(g) << 8 | (uint32_t)(r))

#define BACKGROUND RGB(0x10, 0x14, 0x1a)
#define TITLE      RGB(0xe8, 0xee, 0xf5)
#define HINT       RGB(0x8a, 0x97, 0xa8)
#define TILE       RGB(0x1e, 0x26, 0x32)
#define TILE_LIT   RGB(0x22, 0x36, 0x54)
#define TILE_HELD  RGB(0x2c, 0x4a, 0x78)
#define BORDER_LIT RGB(0x4c, 0x8d, 0xff)
#define LABEL      RGB(0xf2, 0xf5, 0xf9)

#define MARGIN 64      /* the screen's edges */
#define GAP 32         /* between tiles */
#define TOP 168        /* the tiles' first row, under the title */
#define BOTTOM 104     /* below the last row: the hint */
#define RADIUS 18
#define BORDER 6
#define DIM 0x40       /* what is left of the tiles' light under a question, of 0x100 */
#define NOTICE_Y 128   /* the notice's line, between the title and the tiles */
#define NOTICE_H 32

struct box { int x, y, w, h; };

/* The rows drawn between these two, for the tiles moved by the scroll. */
static int clip_top, clip_bottom;

static int columns(int count)
{
	return count <= 3 ? count : count == 4 ? 2 : 3;
}

/* A tile's height. Up to three rows fill the room; more are scrolled, and
 * a part of the fourth shows that there is more below. */
static int tile_height(int h, int count)
{
	int cols = columns(count), rows = (count + cols - 1) / cols, room = h - TOP - BOTTOM;
	int th = rows <= 3 ? (room - (rows - 1) * GAP) / rows : (room - 3 * GAP) * 5 / 17;

	if (th > 300)
		th = 300;
	if (th < 64)
		th = 64;
	return th;
}

/* Where tile i is; the same for drawing and for a finger. */
static struct box tile_box(int w, int h, int count, int scroll, int i)
{
	int cols = columns(count), tw = (w - 2 * MARGIN - (cols - 1) * GAP) / cols, th = tile_height(h, count);
	struct box b;

	b.w = tw;
	b.h = th;
	b.x = MARGIN + (i % cols) * (tw + GAP);
	b.y = TOP + (i / cols) * (th + GAP) - scroll;
	return b;
}

int menu_tile_at(int w, int h, const struct menu *m, int x, int y)
{
	if (y < TOP || y >= h - BOTTOM)
		return -1;
	for (int i = 0; i < m->count; i++) {
		struct box b = tile_box(w, h, m->count, m->scroll, i);

		if (x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h)
			return i;
	}
	return -1;
}

int menu_notice_at(int w, int h, int x, int y)
{
	(void)h;
	return x >= MARGIN && x < w - MARGIN && y >= NOTICE_Y - 8 && y < NOTICE_Y + NOTICE_H + 4;
}

int menu_scroll(int w, int h, const struct menu *m, int lit_shown)
{
	int cols, rows, th, most, scroll = m->scroll;

	if (!m->count)
		return 0;   /* no tiles: only the notice, when the browser's files are missing */
	cols = columns(m->count);
	rows = (m->count + cols - 1) / cols;
	th = tile_height(h, m->count);
	most = rows * th + (rows - 1) * GAP - (h - TOP - BOTTOM);
	if (lit_shown && m->lit >= 0) {
		struct box b = tile_box(w, h, m->count, 0, m->lit);

		if (b.y - TOP < scroll)
			scroll = b.y - TOP;
		if (b.y + b.h - (h - BOTTOM) > scroll)
			scroll = b.y + b.h - (h - BOTTOM);
	}
	if (scroll > most)
		scroll = most;
	return scroll < 0 ? 0 : scroll;
}

int menu_move(int count, int lit, int dx, int dy)
{
	int cols, col, row, rows;

	if (!count)
		return lit;
	cols = columns(count);
	col = lit % cols;
	row = lit / cols;
	rows = (count + cols - 1) / cols;
	if (dx) {
		/* Along the row, and on to the next row at its end. */
		lit = (lit + dx + count) % count;
	} else if (dy) {
		row = (row + dy + rows) % rows;
		lit = row * cols + col;
		if (lit >= count)   /* the last row is short */
			lit = dy > 0 ? col : count - 1;
	}
	return lit;
}

/* A box with rounded corners, or only its border when line is not 0. */
static void fill(uint32_t *px, int stride, int w, int h, struct box b, int radius, int line, uint32_t color)
{
	for (int y = b.y; y < b.y + b.h; y++) {
		if (y < clip_top || y >= clip_bottom || y < 0 || y >= h)
			continue;
		for (int x = b.x; x < b.x + b.w; x++) {
			/* How far into a corner's square, and whether out of its
			 * circle (or, for a border, inside the inner one). */
			int cx = x < b.x + radius ? b.x + radius - 1 - x : x >= b.x + b.w - radius ? x - (b.x + b.w - radius) : -1;
			int cy = y < b.y + radius ? b.y + radius - 1 - y : y >= b.y + b.h - radius ? y - (b.y + b.h - radius) : -1;

			if (x < 0 || x >= w)
				continue;
			if (cx >= 0 && cy >= 0) {
				int d = cx * cx + cy * cy;

				if (d >= radius * radius)
					continue;
				if (line && d < (radius - line) * (radius - line))
					continue;
			} else if (line && x >= b.x + line && x < b.x + b.w - line &&
				   y >= b.y + line && y < b.y + b.h - line) {
				continue;
			}
			px[y * stride + x] = color;
		}
	}
}

/* The tile that adds an app: a ring with a + in it, in the middle of b. */
static void plus_sign(uint32_t *px, int stride, int w, int h, struct box b, uint32_t color)
{
	int r = (b.w < b.h ? b.w : b.h) * 3 / 10, line = r / 8 + 2, arm = r * 11 / 20;
	int mx = b.x + b.w / 2, my = b.y + b.h / 2;

	for (int y = my - r; y <= my + r; y++) {
		if (y < clip_top || y >= clip_bottom || y < 0 || y >= h)
			continue;
		for (int x = mx - r; x <= mx + r; x++) {
			int dx = x - mx, dy = y - my, d = dx * dx + dy * dy;
			int ring = d < r * r && d >= (r - line) * (r - line);
			int cross = (dx >= -line / 2 && dx < line - line / 2 && dy >= -arm && dy <= arm) ||
				    (dy >= -line / 2 && dy < line - line / 2 && dx >= -arm && dx <= arm);

			if (x >= 0 && x < w && (ring || cross))
				px[y * stride + x] = color;
		}
	}
}

/* Text at (x, y), each dot of the font scale pixels wide. A row is two
 * bytes, a 16-bit number with its lowest byte first and its leftmost dot
 * the highest bit. */
static void text(uint32_t *px, int stride, int w, int h, const uint8_t *font,
		 int x, int y, const char *s, int len, int scale, uint32_t color)
{
	for (int i = 0; i < len; i++, x += 16 * scale) {
		const uint8_t *glyph = font + (uint8_t)s[i] * 32;

		for (int row = 0; row < 16; row++)
			for (int dot = 0; dot < 16; dot++) {
				if (!((glyph[row * 2] | glyph[row * 2 + 1] << 8) >> (15 - dot) & 1))
					continue;
				for (int sy = 0; sy < scale; sy++)
					for (int sx = 0; sx < scale; sx++) {
						int px_x = x + dot * scale + sx, px_y = y + row * scale + sy;

						if (px_x >= 0 && px_x < w && px_y >= 0 && px_y < h &&
						    px_y >= clip_top && px_y < clip_bottom)
							px[px_y * stride + px_x] = color;
					}
			}
	}
}

/* A label in the middle of b, as large as fits up to scale; one longer than
 * that at the font's own size is cut. */
static void label(uint32_t *px, int stride, int w, int h, const uint8_t *font,
		  struct box b, const char *s, int len, int scale, uint32_t color)
{
	while (scale > 1 && (len * 16 * scale > b.w - 48 || 16 * scale > b.h - 24))
		scale--;
	if (len * 16 * scale > b.w - 48)
		len = (b.w - 48) / (16 * scale);
	text(px, stride, w, h, font, b.x + (b.w - len * 16 * scale) / 2, b.y + (b.h - 16 * scale) / 2,
	     s, len, scale, color);
}

/* The question over the tiles, and its two buttons. */
static struct box question_box(int w, int h)
{
	struct box b = { (w - 800) / 2, (h - 320) / 2, 800, 320 };

	return b;
}

static struct box button_box(int w, int h, int i)
{
	struct box q = question_box(w, h), b = { q.x + 40 + i * (q.w - 80 - 340), q.y + q.h - 40 - 96, 340, 96 };

	return b;
}

int menu_button_at(int w, int h, int x, int y)
{
	for (int i = 0; i < 2; i++) {
		struct box b = button_box(w, h, i);

		if (x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h)
			return i;
	}
	return -1;
}

static void question(uint32_t *px, int stride, int w, int h, const uint8_t *font, const struct menu *m)
{
	static const char *const buttons[2] = { "Remove", "Keep" };
	struct box q = question_box(w, h), line = { q.x, q.y + 40, q.w, 72 };
	char asked[48];
	int len = m->removing_length;

	/* What is under it, darker. */
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++) {
			uint32_t c = px[y * stride + x];

			px[y * stride + x] = 0xff000000u | ((c & 0xff00ff) * DIM >> 8 & 0xff00ff) |
					     ((c & 0xff00) * DIM >> 8 & 0xff00);
		}
	fill(px, stride, w, h, q, RADIUS, 0, TILE);
	fill(px, stride, w, h, q, RADIUS, BORDER, BORDER_LIT);
	if (len > (int)sizeof(asked) - 9)
		len = sizeof(asked) - 9;
	len = snprintf(asked, sizeof(asked), "Remove %.*s?", len, m->removing);
	label(px, stride, w, h, font, line, asked, len, 3, LABEL);
	for (int i = 0; i < 2; i++) {
		struct box b = button_box(w, h, i);

		fill(px, stride, w, h, b, RADIUS, 0, i == m->button ? TILE_LIT : BACKGROUND);
		if (i == m->button)
			fill(px, stride, w, h, b, RADIUS, BORDER, BORDER_LIT);
		label(px, stride, w, h, font, b, buttons[i], strlen(buttons[i]), 3, LABEL);
	}
}

void menu_draw(uint32_t *pixels, int stride, int w, int h, const uint8_t *font, const struct menu *m)
{
	static const char title[] = "Chromium NX";

	clip_top = 0;
	clip_bottom = h;
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++)
			pixels[y * stride + x] = BACKGROUND;
	text(pixels, stride, w, h, font, MARGIN, 56, title, sizeof(title) - 1, 4, TITLE);
	text(pixels, stride, w, h, font, MARGIN, h - 72, m->hint, strlen(m->hint), 2, HINT);
	if (m->notice && m->notice[0]) {
		/* At the hint's size if it fits, otherwise at the font's own. */
		int len = strlen(m->notice), scale = len * 32 <= w - 2 * MARGIN ? 2 : 1;

		if (len * 16 * scale > w - 2 * MARGIN)
			len = (w - 2 * MARGIN) / (16 * scale);
		text(pixels, stride, w, h, font, MARGIN, NOTICE_Y + (NOTICE_H - 16 * scale) / 2, m->notice, len,
		     scale, BORDER_LIT);
	}
	clip_top = TOP - BORDER;
	clip_bottom = h - BOTTOM + BORDER;
	for (int i = 0; i < m->count; i++) {
		struct box b = tile_box(w, h, m->count, m->scroll, i);

		if (b.y + b.h <= clip_top || b.y >= clip_bottom)
			continue;
		fill(pixels, stride, w, h, b, RADIUS, 0, i != m->lit ? TILE : m->pressed ? TILE_HELD : TILE_LIT);
		if (i == m->lit)
			fill(pixels, stride, w, h, b, RADIUS, BORDER, BORDER_LIT);
		if (i == m->plus)
			plus_sign(pixels, stride, w, h, b, LABEL);
		else
			label(pixels, stride, w, h, font, b, m->labels[i], m->lengths[i], 4, LABEL);
	}
	clip_top = 0;
	clip_bottom = h;
	if (m->removing)
		question(pixels, stride, w, h, font, m);
}

void menu_loading(uint32_t *pixels, int stride, int w, int h, const uint8_t *font,
		  const char *label, int length, int dots)
{
	static const char loading[] = "Loading ";
	int scale = 4, len = (int)sizeof(loading) - 1 + length + 3, x;

	clip_top = 0;
	clip_bottom = h;

	while (scale > 2 && len * 16 * scale > w - 2 * MARGIN)
		scale--;
	if (len * 16 * scale > w - 2 * MARGIN)
		length = (w - 2 * MARGIN) / (16 * scale) - (int)sizeof(loading) + 1 - 3;
	if (length < 0)
		length = 0;
	len = (int)sizeof(loading) - 1 + length + 3;
	for (int y = 0; y < h; y++)
		for (int i = 0; i < w; i++)
			pixels[y * stride + i] = BACKGROUND;
	/* Centred with its three dots, so that it stays put as they come. */
	x = (w - len * 16 * scale) / 2;
	text(pixels, stride, w, h, font, x, (h - 16 * scale) / 2, loading, sizeof(loading) - 1, scale, TITLE);
	x += (int)(sizeof(loading) - 1) * 16 * scale;
	text(pixels, stride, w, h, font, x, (h - 16 * scale) / 2, label, length, scale, TITLE);
	x += length * 16 * scale;
	text(pixels, stride, w, h, font, x, (h - 16 * scale) / 2, "...", dots, scale, BORDER_LIT);
}
