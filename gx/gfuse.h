/*
 * gfuse - a folder of the host (the SD card's) in the guest's filesystem,
 * through the kernel's FUSE. See gfuse.c.
 */
#ifndef GX_GFUSE_H
#define GX_GFUSE_H

/* Where gfuse_browser_folders() puts the host's folder, and the guest's
 * TMPDIR in it. */
#define GFUSE_MOUNT "/run/sd"
#define GFUSE_TMPDIR GFUSE_MOUNT "/tmp"

/* Shows host_folder at guest_folder (which has to exist) and starts the thread
 * that serves it. Once only: there is one folder. To be called once the
 * kernel runs and its /dev is there. */
int gfuse_start(const char *host_folder, const char *guest_folder);

/* The browser's downloads, extensions and temporary files in host_folder, at
 * the places the browser looks for them (and TMPDIR=GFUSE_TMPDIR). Once its
 * profile is mounted, before it starts. */
int gfuse_browser_folders(const char *host_folder);

/* Undoes what gfuse_browser_folders() leaves in the profile, for a run
 * without the card's folders. */
void gfuse_browser_folders_off(void);

/* A line for the periodic report: what the card was asked since the last. */
void gfuse_report(void);

#endif
