/* Updates of Chromium NX from the releases on GitHub, at the menu (update.c). */
#ifndef GX_NX_UPDATE_H
#define GX_NX_UPDATE_H

#include <stddef.h>

/* The fork's own releases, and only its: never another repository's. */
#define UPDATE_REPO "LorenzoMorelli/chromium-nx"
#define UPDATE_DIR "sdmc:/switch/chromium-nx"
/* The files of a release, under their names on the card. */
#define UPDATE_PROGRAM "chromium-nx.nro"
#define UPDATE_IMAGE "chromium-full.sqfs"
#define UPDATE_PROFILE "profile.ext4.gz"
#define UPDATE_MENU "programs.txt"

/* Whether the card lacks what the browser needs (the image or programs.txt):
 * the menu is then shown, to offer them. */
int update_files_missing(void);

/* Looks for a newer release, and at the card's files, on a thread of its own:
 * the menu is never held up by the network. */
void update_check(void);

/* The menu's line about it, empty when there is nothing to say. */
void update_line(char *line, size_t room);

/* X (or a finger on the line): downloads what the line offers, stops a
 * download (it goes on from there next time), or looks again after an
 * error. */
void update_act(void);

/* The program or programs.txt was replaced: the program is to start again. */
int update_restart_wanted(void);

/* Starts the program again (the system's restart, for an application);
 * otherwise asks the user to. Does not return. */
void update_restart(void) __attribute__((noreturn));

/* Before the browser: whatever runs stops, and the network is let go, for
 * the browser's own. Returns how long that took, in milliseconds. */
unsigned update_exit(void);

#endif
