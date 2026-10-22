/*
 * The menu of programs.txt's entries: large tiles, for a finger or the d-pad,
 * drawn into a framebuffer before the browser has the screen. The letters are
 * libnx's console font, 16 by 16 dots, made larger dot by dot: no font of
 * anyone else's. Plain C, so that it can be drawn on the PC as well.
 */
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

struct box { int x, y, w, h; };

static int columns(int count)
{
	return count <= 3 ? count : count == 4 ? 2 : 3;
}

/* Where tile i is; the same for drawing and for a finger. */
static struct box tile_box(int w, int h, int count, int i)
{
	int cols = columns(count), rows = (count + cols - 1) / cols;
	int tw = (w - 2 * MARGIN - (cols - 1) * GAP) / cols;
	int th = (h - TOP - BOTTOM - (rows - 1) * GAP) / rows;
	struct box b;

	if (th > 300)
		th = 300;
	if (th < 64)
		th = 64;
	b.w = tw;
	b.h = th;
	b.x = MARGIN + (i % cols) * (tw + GAP);
	b.y = TOP + (i / cols) * (th + GAP);
	return b;
}

int menu_tile_at(int w, int h, int count, int x, int y)
{
	for (int i = 0; i < count; i++) {
		struct box b = tile_box(w, h, count, i);

		if (x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h)
			return i;
	}
	return -1;
}

int menu_move(int count, int lit, int dx, int dy)
{
	int cols = columns(count), col = lit % cols, row = lit / cols;
	int rows = (count + cols - 1) / cols;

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
		if (y < 0 || y >= h)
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

						if (px_x >= 0 && px_x < w && px_y >= 0 && px_y < h)
							px[px_y * stride + px_x] = color;
					}
			}
	}
}

void menu_draw(uint32_t *pixels, int stride, int w, int h, const uint8_t *font,
	       const char *const *labels, const int *lengths, int count, int lit, int pressed)
{
	static const char title[] = "Chromium NX";
	static const char hint[] = "A: open    D-pad: choose    +: quit";

	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++)
			pixels[y * stride + x] = BACKGROUND;
	text(pixels, stride, w, h, font, MARGIN, 56, title, sizeof(title) - 1, 4, TITLE);
	for (int i = 0; i < count; i++) {
		struct box b = tile_box(w, h, count, i);
		int len = lengths[i], scale = 4;

		fill(pixels, stride, w, h, b, RADIUS, 0, i != lit ? TILE : pressed ? TILE_HELD : TILE_LIT);
		if (i == lit)
			fill(pixels, stride, w, h, b, RADIUS, BORDER, BORDER_LIT);
		/* As large as fits; a label longer than that at the font's own
		 * size is cut. */
		while (scale > 1 && (len * 16 * scale > b.w - 48 || 16 * scale > b.h - 24))
			scale--;
		if (len * 16 * scale > b.w - 48)
			len = (b.w - 48) / (16 * scale);
		text(pixels, stride, w, h, font, b.x + (b.w - len * 16 * scale) / 2, b.y + (b.h - 16 * scale) / 2,
		     labels[i], len, scale, LABEL);
	}
	text(pixels, stride, w, h, font, MARGIN, h - 72, hint, sizeof(hint) - 1, 2, HINT);
}

void menu_loading(uint32_t *pixels, int stride, int w, int h, const uint8_t *font,
		  const char *label, int length, int dots)
{
	static const char loading[] = "Loading ";
	int scale = 4, len = (int)sizeof(loading) - 1 + length + 3, x;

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
