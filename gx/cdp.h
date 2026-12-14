/*
 * cdp - a screen and inputs for a headless Chromium, over its remote
 * debugging pipe. See cdp.c.
 */
#ifndef GX_CDP_H
#define GX_CDP_H

#include <stddef.h>
#include <stdint.h>

enum {
	CDP_NONE,
	CDP_TOUCH_DOWN,   /* x, y: a finger on the page */
	CDP_TOUCH_MOVE,
	CDP_TOUCH_UP,
	CDP_SCROLL,       /* y: pixels, down if positive; x likewise */
	CDP_BACK,
	CDP_RELOAD,
	CDP_NAVIGATE,     /* text: a URL */
	CDP_TEXT,         /* text: typed into whatever has the focus */
	CDP_KEYBOARD,     /* the user wants the on-screen keyboard, to edit what has the focus */
	CDP_ENTER,
	CDP_BACKSPACE,
	CDP_KEY,          /* x: a key pressed and let go, by the number Linux gives it */
	CDP_ACTIVATE,     /* what has the focus is chosen: edited if it is text, pressed otherwise */
	CDP_QUIT,
	CDP_HOME,         /* the front page of the site on the screen */
	CDP_POINTER,      /* x, y: the mouse pointer moved there */
	CDP_CLICK,        /* x, y: the mouse's left button, where the pointer is */
	CDP_RIGHT_CLICK,  /* x, y: its right button */
	CDP_KEY_DOWN,     /* x: a key held, by its Linux number (a USB keyboard) */
	CDP_KEY_UP,       /* x: a key let go */
	CDP_BUTTON,       /* x: a mouse button (Linux's BTN_*), y: 1 pressed, 0 let go */
	CDP_MOTION,       /* x, y: how far the mouse moves, in the window's units */
	CDP_CONTROL_KEY,  /* x: a key pressed with Control held (Ctrl+C, Ctrl+V), with a window */
};

struct cdp_input {
	int type;
	int x, y;
	char text[512];
};

/* Makes the pipe Chromium is told about with --remote-debugging-pipe (its
 * descriptors 3 and 4) and starts the thread at the other end. To be called
 * once the kernel runs and before the guest does, and before anything else
 * opens descriptors for it.
 *
 * With window, Chromium has a window of its own (wl.c shows it and gives it
 * what the user does) and the pipe is only there for what a window does not
 * say: whether what has the focus is text to edit. */
int cdp_start(int window);

/* For wl.c. cdp_activate() asks what CDP_ACTIVATE is to do, and returns 0 if
 * there is no one to ask. cdp_wanted() is the answer when it has come, once:
 * CDP_KEYBOARD (also when the user touched some text: no one asked then),
 * CDP_CLICK at (x, y) of the screen, or CDP_ENTER, and CDP_NONE the rest of
 * the time. */
int cdp_activate(void);
int cdp_wanted(int *x, int *y);
/* The user lifted a finger from the page: if it was on text, cdp_wanted()
 * says CDP_KEYBOARD a moment later. */
void cdp_touched(void);
/* Has the page go back (CDP_BACK), load again (CDP_RELOAD), go to its site's
 * front page (CDP_HOME), or take the keyboard back from the address above it
 * (CDP_NAVIGATE); returns 0 if there is no one to tell. */
int cdp_page(int what);
/* Has the page show pictures all the time (frames 1), for the mouse's
 * pointer drawn over them, or no more (0); returns 0 if there is no one to
 * tell. */
int cdp_pointer(int frames);
/* The same while the host's overlay is open (overlay.c): it is drawn over
 * the page's pictures, so the page is made to show one at every frame. */
void cdp_repaint(int on);
/* A page asked for a file (<input type=file>): 1 once for each time. The
 * file chosen, as the guest has it, is given with cdp_file_chosen(). */
int cdp_file_wanted(void);
void cdp_file_chosen(const char *guest_path);

/* Pictures shown during the last whole second, for a host that wants to
 * display it. */
extern int cdp_frames_per_second;
/* -P: Netflix's previews are not played (the injected script). */
extern int cdp_no_previews;
/* Experiments (gx's -Xs, -Xa, -Xe): no script given to pages, no page
 * attached at all, the pages' errors logged. */
extern int cdp_test_no_script, cdp_test_no_attach, cdp_test_errors;
/* The browser's --app=<address>, if it has one: what a window opened again
 * shows (cdp_app_url), and the session ending, when none is to be. */
extern const char *cdp_app_url;
void cdp_session_ends(void);
/* -Z<percent>: the app's site zoomed so much in the profile, unless the user
 * zoomed it already; before the browser starts. */
void cdp_zoom_profile(int percent);

/* What the host provides. Both are called from the one thread of cdp.c. */

/* A new picture of the page, as a JPEG. */
void host_frame(const uint8_t *jpeg, size_t len);
/* The next thing the user did, if any: returns 0 when there is nothing. */
int host_input(struct cdp_input *in);
/* Whether the host is short of memory for the guest or for itself, and how
 * much each has left: asked once a second. Chromium is then told to shed
 * what it can (caches, tiles, garbage), the way an operating system would
 * tell it: run 81-83 died of memory nobody had asked it to let go of. */
int host_memory_low(unsigned *pool_mb, unsigned *heap_mb);

#endif
