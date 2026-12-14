/* The menu of programs.txt's entries, drawn in a framebuffer (menu.c). */
#ifndef GX_NX_MENU_H
#define GX_NX_MENU_H

#include <stdint.h>

/* What the menu shows. labels and lengths: one a tile; the tile plus, if not
 * -1, is the one that adds an app, drawn as a + in a circle (its label is not
 * used). lit: the tile chosen, pressed: whether it is held down (a finger on
 * it). scroll: how many pixels the tiles are moved up, when their rows do not
 * fit (menu_scroll()). removing: the label of the app to remove, of
 * removing_length characters, asked about over the tiles; NULL when nothing
 * is asked, and then button is not used: 0 "Remove" is lit, 1 "Keep". hint:
 * the line at the bottom. notice: the line under the title about updates
 * (nx/update.c), not drawn when empty or NULL. */
struct menu {
	const char *const *labels;
	const int *lengths;
	int count, plus, lit, pressed, scroll;
	const char *removing;
	int removing_length, button;
	const char *hint;
	const char *notice;
};

/* Draws the menu into pixels of w by h, stride pixels a row, RGBA in memory
 * (0xAABBGGRR). font: libnx's console font, 256 characters of 16 by 16 dots,
 * one bit a dot. */
void menu_draw(uint32_t *pixels, int stride, int w, int h, const uint8_t *font, const struct menu *m);

/* The tile at (x, y), or -1. */
int menu_tile_at(int w, int h, const struct menu *m, int x, int y);

/* Whether (x, y) is on the notice's line. */
int menu_notice_at(int w, int h, int x, int y);

/* The button of the question at (x, y): 0 "Remove", 1 "Keep", or -1. */
int menu_button_at(int w, int h, int x, int y);

/* The tile after lit going by (dx, dy) on the grid, with the d-pad. */
int menu_move(int count, int lit, int dx, int dy);

/* m->scroll kept within its bounds and, if lit_shown, moved as little as
 * shows the lit tile whole. */
int menu_scroll(int w, int h, const struct menu *m, int lit_shown);

/* The screen while the entry starts: "Loading <label>" and dots, 0 to 3. */
void menu_loading(uint32_t *pixels, int stride, int w, int h, const uint8_t *font,
		  const char *label, int length, int dots);

#endif
