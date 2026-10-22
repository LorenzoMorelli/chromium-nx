/* The menu of programs.txt's entries, drawn in a framebuffer (menu.c). */
#ifndef GX_NX_MENU_H
#define GX_NX_MENU_H

#include <stdint.h>

/* Draws the menu, one tile an entry, into pixels of w by h, stride pixels a
 * row, RGBA in memory (0xAABBGGRR). font: libnx's console font, 256
 * characters of 16 by 16 dots, one bit a dot. lit: the tile chosen, pressed:
 * whether it is held down (a finger on it). */
void menu_draw(uint32_t *pixels, int stride, int w, int h, const uint8_t *font,
	       const char *const *labels, const int *lengths, int count, int lit, int pressed);

/* The tile at (x, y), or -1. */
int menu_tile_at(int w, int h, int count, int x, int y);

/* The tile after lit going by (dx, dy) on the grid, with the d-pad. */
int menu_move(int count, int lit, int dx, int dy);

/* The screen while the entry starts: "Loading <label>" and dots, 0 to 3. */
void menu_loading(uint32_t *pixels, int stride, int w, int h, const uint8_t *font,
		  const char *label, int length, int dots);

#endif
