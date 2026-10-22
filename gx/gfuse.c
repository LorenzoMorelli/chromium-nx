/*
 * gfuse.c - a folder of the host in the guest's filesystem, through FUSE.
 *
 * The kernel (LKL) has FUSE: a filesystem whose every operation is a message
 * on /dev/fuse, answered by whoever opened it. Here that is a thread of ours,
 * which does each operation on a folder of the host with its own file calls:
 * on the Switch, a folder of the SD card. What the guest writes there is a
 * file of the card as it is written, with nothing in memory and no copy at
 * the end: a browser's downloads, for a video player of the console to find.
 *
 * Only what files and folders need is done: no links, no extended
 * attributes, no locks. Messages are answered one at a time.
 *
 * The card is FAT (or exFAT): some characters a Linux name may have are not
 * allowed there, and are kept as their full-width forms (":" as U+FF1A),
 * which a player of the console shows as they look. Its errors are the
 * host's C library's, numbered its own way: the kernel is told Linux's.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <lkl.h>
#include "gx.h"
#include "gfuse.h"

/* The protocol, version 7.31: what of its structures is used. */
#define FUSE_MAJOR 7
#define FUSE_MINOR 31
enum {
	OP_LOOKUP = 1, OP_FORGET = 2, OP_GETATTR = 3, OP_SETATTR = 4, OP_READLINK = 5,
	OP_SYMLINK = 6, OP_MKNOD = 8, OP_MKDIR = 9,
	OP_UNLINK = 10, OP_RMDIR = 11, OP_RENAME = 12, OP_OPEN = 14, OP_READ = 15,
	OP_WRITE = 16, OP_STATFS = 17, OP_RELEASE = 18, OP_FSYNC = 20, OP_FLUSH = 25,
	OP_INIT = 26, OP_OPENDIR = 27, OP_READDIR = 28, OP_RELEASEDIR = 29,
	OP_FSYNCDIR = 30, OP_ACCESS = 34, OP_CREATE = 35, OP_INTERRUPT = 36,
	OP_DESTROY = 38, OP_BATCH_FORGET = 42, OP_RENAME2 = 45,
};
#define FUSE_WRITEBACK_CACHE (1 << 16)
#define SET_MODE (1 << 0)
#define SET_SIZE (1 << 3)

struct in_header {
	uint32_t len, opcode;
	uint64_t unique, nodeid;
	uint32_t uid, gid, pid;
	uint16_t total_extlen, padding;
};

struct out_header {
	uint32_t len;
	int32_t error;
	uint64_t unique;
};

struct attr {
	uint64_t ino, size, blocks, atime, mtime, ctime;
	uint32_t atimensec, mtimensec, ctimensec, mode, nlink, uid, gid, rdev, blksize, flags;
};

struct entry_out {
	uint64_t nodeid, generation, entry_valid, attr_valid;
	uint32_t entry_valid_nsec, attr_valid_nsec;
	struct attr attr;
};

struct attr_out {
	uint64_t attr_valid;
	uint32_t attr_valid_nsec, dummy;
	struct attr attr;
};

struct init_in {
	uint32_t major, minor, max_readahead, flags;
};

struct init_out {
	uint32_t major, minor, max_readahead, flags;
	uint16_t max_background, congestion_threshold;
	uint32_t max_write, time_gran;
	uint16_t max_pages, map_alignment;
	uint32_t flags2, max_stack_depth, unused[6];
};

struct open_out {
	uint64_t fh;
	uint32_t open_flags;
	int32_t backing_id;
};

struct read_in {
	uint64_t fh, offset;
	uint32_t size, read_flags;
	uint64_t lock_owner;
	uint32_t flags, padding;
};

struct write_in {
	uint64_t fh, offset;
	uint32_t size, write_flags;
	uint64_t lock_owner;
	uint32_t flags, padding;
};

struct write_out {
	uint32_t size, padding;
};

struct setattr_in {
	uint32_t valid, padding;
	uint64_t fh, size, lock_owner, atime, mtime, ctime;
	uint32_t atimensec, mtimensec, ctimensec, mode, unused4, uid, gid, unused5;
};

struct create_in {
	uint32_t flags, mode, umask, open_flags;
};

struct mknod_in {
	uint32_t mode, rdev, umask, padding;
};

struct mkdir_in {
	uint32_t mode, umask;
};

struct rename2_in {
	uint64_t newdir;
	uint32_t flags, padding;
};

struct forget_one {
	uint64_t nodeid, nlookup;
};

struct statfs_out {
	uint64_t blocks, bfree, bavail, files, ffree;
	uint32_t bsize, namelen, frsize, padding, spare[6];
};

struct dirent_out {
	uint64_t ino, off;
	uint32_t namelen, type;
	char name[];
};

/* How long the kernel may keep what it was told of a name or a file. Only
 * the guest changes the folder while it runs, and always through the kernel,
 * which forgets what a change makes wrong: the card is asked again only now
 * and then (on Horizon every stat opens and closes the file). */
#define CACHED_S 30

#define MAX_WRITE (128 << 10)
#define BUFFER_SIZE (MAX_WRITE + 4096)
#define MAX_NODES 4096
#define MAX_FILES 64
#define PATH_MAX_LEN 1024

/* What the kernel knows by a number: a path under the folder, and how many
 * times it was told of it. Node 1 is the folder. */
static struct {
	char *path;     /* NULL: the slot is free */
	uint64_t lookups;
	/* Its attributes, once the card was asked: only the guest changes
	 * the folder while it runs, and every change comes through here
	 * (writes make it longer, a truncate or a delete forgets it). On
	 * Horizon a stat opens and closes the file: run 136, 2000 of them
	 * for the modes a browser sets on what it unpacked, 2.3 ms each. */
	int known;
	struct attr attr;
} nodes[MAX_NODES];

/* Open files and folders, by the number the kernel is given for them. */
static struct {
	int used;
	int share;       /* a file: its slot in shared[], or -1 */
	char *listing;   /* a folder: its names, one after the other with their zeroes */
	size_t listing_len;
} files[MAX_FILES];

/*
 * The host's open files, one per file however many times the guest opened
 * it: Horizon lets a file be open for writing only once, and neither renamed
 * nor deleted while it is open. Every read and write comes with its offset,
 * so one descriptor serves them all. It is let go before the file is renamed
 * or deleted (the kernel says a file is closed only later, after the rename
 * that follows: a browser's download failed so) and opened again, under its
 * new name, when it is next read or written.
 */
static struct {
	uint64_t node;
	int fd;          /* -1: let go, to be opened again */
	int refs;        /* 0: the slot is free */
	int writable;
	char *gone;      /* deleted while open: where the host keeps it until closed */
	/* Writes not yet on the card: the guest writes a file in pieces of a
	 * KB or two (an extension being unpacked: 30000 writes), each one a
	 * call to Horizon of 1.5 ms; they go together, WRITE_BEHIND at most. */
	uint8_t *wbuf;
	uint32_t wlen;
	uint64_t woff;
	int werr;        /* the error of writes already answered as done */
} shared[MAX_FILES];
#define WRITE_BEHIND (256 << 10)

static int device = -1;
static char host_dir[PATH_MAX_LEN];
static uint8_t *in_buffer, *out_buffer;
/* The names the folder may have at its top: NULL for any. */
static const char *const *top_names;

/* Sockets, pipes and links made in the folder: the card cannot have them, so
 * they are only here, by path, until the program ends. The kernel knows a
 * socket by its node, which a lookup of the same path gives back: the socket
 * and links a browser makes to say it is the one running (its "singleton")
 * work as on a disk. */
#define MAX_SPECIALS 16
static struct {
	char *path;     /* NULL: the slot is free */
	char *target;   /* a link's */
	uint32_t mode;
} specials[MAX_SPECIALS];

static int special_of(const char *path)
{
	for (int i = 0; i < MAX_SPECIALS; i++)
		if (specials[i].path && !strcmp(specials[i].path, path))
			return i;
	return -1;
}

/* Forgets the ones at path and under it. */
static void specials_gone(const char *path)
{
	size_t len = strlen(path);

	for (int i = 0; i < MAX_SPECIALS; i++) {
		const char *p = specials[i].path;

		if (p && !strncmp(p, path, len) && (!p[len] || p[len] == '/')) {
			free(specials[i].path);
			free(specials[i].target);
			specials[i].path = specials[i].target = NULL;
		}
	}
}

/* A host's error as the kernel numbers it. */
static int linux_error(int e)
{
	switch (e) {
	case ENOENT: return -LKL_ENOENT;
	case EEXIST: return -LKL_EEXIST;
	case ENOTDIR: return -LKL_ENOTDIR;
	case EISDIR: return -LKL_EISDIR;
	case ENOTEMPTY: return -LKL_ENOTEMPTY;
	case ENOSPC: return -LKL_ENOSPC;
	case EFBIG: return -LKL_EFBIG;   /* past 4 GB on FAT32 */
	case EACCES: return -LKL_EACCES;
	case EPERM: return -LKL_EPERM;
	case EINVAL: return -LKL_EINVAL;
	case ENAMETOOLONG: return -LKL_ENAMETOOLONG;
	case EROFS: return -LKL_EROFS;
	case EBUSY: return -LKL_EBUSY;
	case EMFILE: return -LKL_EMFILE;
	case ENFILE: return -LKL_ENFILE;
	case ENOMEM: return -LKL_ENOMEM;
	case EXDEV: return -LKL_EXDEV;
	case EBADF: return -LKL_EBADF;
	default: return -LKL_EIO;
	}
}

/* Characters a name may have on Linux and not on the card, kept there as
 * their full-width forms: U+FF01-FF5E are ASCII 0x21-0x7E plus 0xFEE0. */
static const char not_on_card[] = "\\:*?\"<>|";

/* A guest's path as the card has it, or back (to_card 0), into out. */
static void card_name(char *out, size_t room, const char *in, int to_card)
{
	size_t n = 0;

	for (; *in && n + 4 < room; in++) {
		unsigned char c = *in;

		if (to_card && c && strchr(not_on_card, c)) {
			unsigned cp = c + 0xFEE0;

			out[n++] = 0xE0 | cp >> 12;
			out[n++] = 0x80 | (cp >> 6 & 0x3F);
			out[n++] = 0x80 | (cp & 0x3F);
			continue;
		}
		if (!to_card && c == 0xEF && (in[1] & 0xFE) == 0xBC && (in[2] & 0xC0) == 0x80) {
			unsigned cp = 0xF000 | (in[1] & 0x3F) << 6 | (in[2] & 0x3F);

			if (cp >= 0xFF01 && cp <= 0xFF5E && strchr(not_on_card, cp - 0xFEE0)) {
				out[n++] = cp - 0xFEE0;
				in += 2;
				continue;
			}
		}
		out[n++] = c;
	}
	out[n] = 0;
}

/* The host's path of a node's path, in a buffer of ours. */
static const char *host_path(const char *path)
{
	static char full[PATH_MAX_LEN * 2];
	size_t n = snprintf(full, sizeof(full), "%s", host_dir);

	card_name(full + n, sizeof(full) - n, path, 1);
	return full;
}

static uint64_t node_of(const char *path)
{
	int free_slot = -1;

	for (int i = 1; i < MAX_NODES; i++) {
		if (nodes[i].path && !strcmp(nodes[i].path, path)) {
			nodes[i].lookups++;
			return i;
		}
		if (!nodes[i].path && free_slot < 0 && i > 1)
			free_slot = i;
	}
	if (free_slot < 0 || !(nodes[free_slot].path = strdup(path)))
		return 0;
	nodes[free_slot].lookups = 1;
	nodes[free_slot].known = 0;
	return free_slot;
}

static const char *path_of(uint64_t node)
{
	return node && node < MAX_NODES ? nodes[node].path : NULL;
}

/* The path of name in the folder that is node, in a buffer of ours. */
static const char *child(uint64_t node, const char *name)
{
	static char path[PATH_MAX_LEN];
	const char *dir = path_of(node);

	if (!dir || strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, ".."))
		return NULL;
	if (node == 1 && top_names) {
		int known = 0;

		for (const char *const *t = top_names; *t; t++)
			known |= !strcmp(*t, name);
		if (!known)
			return NULL;
	}
	if (snprintf(path, sizeof(path), "%s/%s", strcmp(dir, "/") ? dir : "", name) >= (int)sizeof(path))
		return NULL;
	return path;
}

static int share_of(const char *path);
static void failed(const char *what, const char *path, int error);
static void flush_writes(int s);
static int gone_share(uint64_t node);
static int share_fd(int s);
/* A file being made: its path and descriptor, for its attributes. */
static const char *creating_path;
static int creating_fd = -1;

/*
 * The attributes of a file: by its open descriptor when the host has it open.
 * Horizon's stat() opens the file to know its size, and a file open for
 * writing cannot be opened again: the answer to the making of a file, and
 * the stat of a download in progress, failed, and with them the browser's
 * downloads (empty temporary files were left on the card). The bench plays
 * the same refusal, so that a stat by path of an open file shows there too.
 */
static int host_stat(const char *path, struct stat *st)
{
	int s = share_of(path);
	int fd = s >= 0 ? shared[s].fd : creating_path && !strcmp(creating_path, path) ? creating_fd : -1;

	if (s >= 0 && shared[s].wlen) {
		flush_writes(s);
		fd = shared[s].fd;
	}
	if (fd >= 0)
		return fstat(fd, st);
#ifndef __SWITCH__
	for (int i = 0; i < MAX_FILES; i++)
		if (shared[i].refs && shared[i].fd >= 0 && !shared[i].gone && path_of(shared[i].node) &&
		    !strcmp(path_of(shared[i].node), path)) {
			errno = EBUSY;
			return -1;
		}
#endif
	return stat(host_path(path), st);
}

static int fill_attr(uint64_t node, const char *path, struct attr *a)
{
	struct stat st;
	int special = special_of(path);

	memset(a, 0, sizeof(*a));
	a->ino = node;
	a->blksize = 4096;
	a->nlink = 1;
	if (special >= 0) {
		a->mode = specials[special].mode;
		a->size = specials[special].target ? strlen(specials[special].target) : 0;
		return 0;
	}
	if (node > 1 && node < MAX_NODES && nodes[node].known && nodes[node].path &&
	    !strcmp(nodes[node].path, path)) {
		*a = nodes[node].attr;
		a->ino = node;
		return 0;
	}
	{
		int gone = gone_share(node), fd;

		if (gone >= 0) {
			flush_writes(gone);
			fd = share_fd(gone);
		}
		if (gone >= 0 ? fd < 0 || fstat(fd, &st) : host_stat(path, &st)) {
			if (errno != ENOENT)
				failed("stat", path, errno);
			return linux_error(errno);
		}
	}
	a->size = st.st_size;
	a->blocks = (st.st_size + 511) / 512;
	a->atime = st.st_atime;
	a->mtime = st.st_mtime;
	a->ctime = st.st_ctime;
	/* The card knows nothing of owners and modes: everything is root's,
	 * and only root's (a browser checks that the folder of its socket is
	 * 0700, or stops). */
	a->mode = S_ISDIR(st.st_mode) ? (S_IFDIR | 0700) : (S_IFREG | 0600);
	a->nlink = S_ISDIR(st.st_mode) ? 2 : 1;
	if (node > 1 && node < MAX_NODES && nodes[node].path && !strcmp(nodes[node].path, path)) {
		nodes[node].attr = *a;
		nodes[node].known = 1;
	}
	return 0;
}

/* What is known of path's attributes is no longer so. */
static void forget_attr(const char *path)
{
	for (int i = 2; i < MAX_NODES; i++)
		if (nodes[i].path && !strcmp(nodes[i].path, path))
			nodes[i].known = 0;
}

/* A write made the file node at least end long. */
static void grew(uint64_t node, uint64_t end)
{
	if (node > 1 && node < MAX_NODES && nodes[node].known && nodes[node].attr.size < end) {
		nodes[node].attr.size = end;
		nodes[node].attr.blocks = (end + 511) / 512;
	}
}

static int entry(const char *path, struct entry_out *e)
{
	uint64_t node;
	int ret;

	memset(e, 0, sizeof(*e));
	node = node_of(path);
	if (!node)
		return -LKL_ENOMEM;
	ret = fill_attr(node, path, &e->attr);
	if (ret) {
		/* Not there after all: no lookup to count. */
		if (!--nodes[node].lookups) {
			free(nodes[node].path);
			nodes[node].path = NULL;
		}
		return ret;
	}
	e->nodeid = node;
	e->entry_valid = e->attr_valid = CACHED_S;
	return 0;
}

static void forget(uint64_t node, uint64_t count)
{
	if (node <= 1 || node >= MAX_NODES || !nodes[node].path)
		return;
	if (nodes[node].lookups <= count) {
		free(nodes[node].path);
		nodes[node].path = NULL;
		nodes[node].lookups = 0;
	} else {
		nodes[node].lookups -= count;
	}
}

/* A node's path changed (rename): its children's too. */
static void moved(const char *from, const char *to)
{
	size_t len = strlen(from);

	for (int i = 2; i < MAX_NODES; i++) {
		char *p = nodes[i].path, *now;

		if (!p || strncmp(p, from, len) || (p[len] && p[len] != '/'))
			continue;
		now = malloc(strlen(to) + strlen(p + len) + 1);
		if (!now)
			continue;
		strcpy(now, to);
		strcat(now, p + len);
		free(p);
		nodes[i].path = now;
	}
}

/* The first failures of the host's file calls, for the log. */
static void failed(const char *what, const char *path, int error)
{
	static int said;

	if (said < 20 && ++said)
		host_log("gx: fuse: %s %s: %s\n", what, path, strerror(error));
}

static int new_file(void)
{
	for (int i = 1; i < MAX_FILES; i++)
		if (!files[i].used) {
			memset(&files[i], 0, sizeof(files[i]));
			files[i].used = 1;
			files[i].share = -1;
			return i;
		}
	return -1;
}

/*
 * A file deleted while it is open: still read and written by those that have
 * it open, as on Linux (a program's anonymous temporary file is made so),
 * which Horizon does not allow. It is put aside in the card's tmp/, under
 * a name of ours, and deleted when the last of them closes it.
 */
static int delete_open(int s, const char *path)
{
	static unsigned serial;
	char aside[PATH_MAX_LEN * 2];

	flush_writes(s);
	close(shared[s].fd);
	shared[s].fd = -1;
	snprintf(aside, sizeof(aside), "%s/tmp/.gx-gone-%u", host_dir, ++serial);
	if (rename(host_path(path), aside)) {
		snprintf(aside, sizeof(aside), "%s/.gx-gone-%u", host_dir, serial);
		if (rename(host_path(path), aside)) {
			failed("put aside", path, errno);
			return linux_error(errno);
		}
	}
	shared[s].gone = strdup(aside);
	shared[s].fd = open(aside, shared[s].writable ? O_RDWR : O_RDONLY);
	return 0;
}

/* The open host file of a node that was deleted while open (put aside by
 * delete_open()), or -1: its name is no more, its descriptor is what tells
 * its size and takes a new one. Asked by its old name, Blink's anonymous
 * temporary file answered "no such file", and every write after the first
 * failed ("DISK: Cannot write to disk", runs 149-157). */
static int gone_share(uint64_t node)
{
	for (int i = 0; i < MAX_FILES; i++)
		if (shared[i].refs && shared[i].gone && shared[i].node == node)
			return i;
	return -1;
}

/*
 * A read from a host file: past its end, nothing, as on Linux. The card
 * refuses one (EIO), and the kernel asks for one when it writes part of a
 * page of a file it holds more of than the card has yet (its writeback
 * cache): every write of Blink's to its temporary file failed with it after
 * the first (runs 149-158: "DISK: Cannot write to disk"). The bench refuses
 * one too, as the card does.
 */
static long host_read(int fd, void *buf, size_t size, uint64_t offset)
{
	struct stat st;
	long n;

#ifndef __SWITCH__
	if (!fstat(fd, &st) && offset > (uint64_t)st.st_size) {
		errno = EIO;
		n = -1;
	} else
#endif
		n = read(fd, buf, size);
	if (n < 0 && !fstat(fd, &st) && offset >= (uint64_t)st.st_size)
		return 0;
	return n;
}

/* The open host file that is path, or -1. */
static int share_of(const char *path)
{
	for (int i = 0; i < MAX_FILES; i++)
		if (shared[i].refs && !shared[i].gone && path_of(shared[i].node) &&
		    !strcmp(path_of(shared[i].node), path))
			return i;
	return -1;
}

/* The descriptor of an open host file, opened again if it was let go. */
static int share_fd(int s)
{
	const char *path;

	if (s < 0) {
		errno = EBADF;
		return -1;
	}
	path = shared[s].gone ? shared[s].gone : path_of(shared[s].node);
	if (shared[s].fd < 0 && path) {
		shared[s].fd = open(shared[s].gone ? path : host_path(path), shared[s].writable ? O_RDWR : O_RDONLY);
		if (shared[s].fd < 0)
			failed("reopen", path, errno);
	}
	return shared[s].fd;
}

static int file_fd(uint64_t fh)
{
	return share_fd(fh < MAX_FILES && files[fh].used ? files[fh].share : -1);
}

/* Puts on the card what was written behind; its error is kept for later. */
static void flush_writes(int s)
{
	uint32_t done = 0;
	long n = 0;
	int fd;

	if (s < 0 || !shared[s].wlen)
		return;
	fd = share_fd(s);
	if (fd >= 0 && lseek(fd, shared[s].woff, SEEK_SET) >= 0) {
		while (done < shared[s].wlen && (n = write(fd, shared[s].wbuf + done, shared[s].wlen - done)) > 0)
			done += n;
	}
	if (done < shared[s].wlen) {
		shared[s].werr = errno ? errno : EIO;
		failed("write", path_of(shared[s].node) ? path_of(shared[s].node) : "?", shared[s].werr);
	}
	shared[s].wlen = 0;
}

/* Lets go of the host's descriptors of path and of what is under it. */
static void let_go(const char *path)
{
	size_t len = strlen(path);

	for (int i = 0; i < MAX_FILES; i++) {
		const char *p = shared[i].refs && shared[i].fd >= 0 && !shared[i].gone ?
				path_of(shared[i].node) : NULL;

		if (p && !strncmp(p, path, len) && (!p[len] || p[len] == '/')) {
			flush_writes(i);
			close(shared[i].fd);
			shared[i].fd = -1;
		}
	}
}

static void close_file(uint64_t fh)
{
	int s;

	if (fh >= MAX_FILES || !files[fh].used)
		return;
	s = files[fh].share;
	if (s >= 0 && !--shared[s].refs) {
		flush_writes(s);
		free(shared[s].wbuf);
		shared[s].wbuf = NULL;
		shared[s].werr = 0;
		if (shared[s].fd >= 0)
			close(shared[s].fd);
		if (shared[s].gone)
			unlink(shared[s].gone);
		free(shared[s].gone);
		shared[s].gone = NULL;
	}
	free(files[fh].listing);
	files[fh].used = 0;
}

static int list(int fh, const char *path)
{
	DIR *dir = opendir(host_path(path));
	struct dirent *d;
	size_t room = 4096, len = 0;
	char *names = malloc(room), name[PATH_MAX_LEN];

	if (!dir || !names) {
		int ret = dir ? -LKL_ENOMEM : linux_error(errno);

		free(names);
		if (dir)
			closedir(dir);
		return ret;
	}
	while ((d = readdir(dir))) {
		size_t n;

		card_name(name, sizeof(name), d->d_name, 0);
		/* At the top, only the folders that are shared. */
		if (!strcmp(path, "/") && top_names && !child(1, name))
			continue;
		n = strlen(name) + 1;

		if (len + n > room) {
			char *more = realloc(names, room * 2 + n);

			if (!more)
				break;
			names = more;
			room = room * 2 + n;
		}
		memcpy(names + len, d->d_name, n);
		len += n;
	}
	closedir(dir);
	files[fh].listing = names;
	files[fh].listing_len = len;
	return 0;
}

/* From the listing, what fits in size bytes from the entry at offset on.
 * The offset of an entry is where the next one starts in the listing. */
static size_t read_listing(int fh, uint64_t offset, uint32_t size, uint8_t *out)
{
	size_t used = 0;

	while (offset < files[fh].listing_len) {
		const char *name = files[fh].listing + offset;
		size_t n = strlen(name), record = (sizeof(struct dirent_out) + n + 7) & ~(size_t)7;
		struct dirent_out *d = (struct dirent_out *)(out + used);

		if (used + record > size)
			break;
		memset(d, 0, record);
		offset += n + 1;
		d->ino = 0xffffffff;   /* unknown: the kernel asks with a lookup */
		d->off = offset;
		d->namelen = n;
		d->type = 0;           /* DT_UNKNOWN */
		memcpy(d->name, name, n);
		used += record;
	}
	return used;
}

static void reply(uint64_t unique, int error, const void *data, size_t len)
{
	struct out_header *h = (struct out_header *)out_buffer;

	if (gx_trace)
		host_log("gx: fuse: %llu answered %d (%zu bytes)\n", (unsigned long long)unique, error,
			 error ? 0 : len);
	h->len = sizeof(*h) + (error ? 0 : len);
	h->error = error;
	h->unique = unique;
	if (!error && len && data != out_buffer + sizeof(*h))
		memcpy(out_buffer + sizeof(*h), data, len);
	lkl_sys_write(device, (const char *)out_buffer, h->len);
}

/* Opens path for the guest's open file fh, sharing the host's descriptor if
 * the file is open already. Its node is for the caller to set. */
static int open_shared(int fh, const char *path, int host_flags)
{
	int s = share_of(path), fd;

	if (s >= 0) {
		if ((host_flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL))
			return -LKL_EEXIST;
		if (host_flags & O_TRUNC) {
			flush_writes(s);
			fd = shared[s].fd >= 0 ? shared[s].fd : open(host_path(path), O_RDWR);
			if (fd < 0 || ftruncate(fd, 0)) {
				int error = errno;

				if (fd >= 0 && fd != shared[s].fd)
					close(fd);
				failed("truncate", path, error);
				return linux_error(error);
			}
			shared[s].fd = fd;   /* kept, if it was let go */
		}
		shared[s].refs++;
		files[fh].share = s;
		return 0;
	}
	for (s = 0; s < MAX_FILES && shared[s].refs; s++)
		;
	if (s == MAX_FILES)
		return -LKL_EMFILE;
	/* Read and written alike, whatever this opening asks: the next one
	 * may write. A file that cannot be written is read only. */
	fd = open(host_path(path), (host_flags & ~(O_ACCMODE | O_APPEND)) | O_RDWR, 0644);
	shared[s].writable = fd >= 0;
	if (fd < 0 && (host_flags & O_ACCMODE) == O_RDONLY && (errno == EACCES || errno == EROFS || errno == EPERM))
		fd = open(host_path(path), host_flags & ~O_APPEND);
	if (fd < 0) {
		int error = errno;

		if (error != ENOENT && error != EEXIST)
			failed("open", path, error);
		return linux_error(error);
	}
	shared[s].fd = fd;
	shared[s].refs = 1;
	shared[s].node = 0;
	files[fh].share = s;
	return 0;
}

/* One message: its answer, or nothing for the ones that have none. */
static void handle(const struct in_header *h, const uint8_t *arg)
{
	uint8_t *out = out_buffer + sizeof(struct out_header);
	const char *path = path_of(h->nodeid);
	int ret = 0;

	switch (h->opcode) {
	case OP_INIT: {
		const struct init_in *in = (const void *)arg;
		struct init_out o = { 0 };

		o.major = FUSE_MAJOR;
		o.minor = in->minor < FUSE_MINOR ? in->minor : FUSE_MINOR;
		o.max_readahead = in->max_readahead;
		o.max_background = 4;
		o.congestion_threshold = 3;
		o.max_write = MAX_WRITE;
		o.time_gran = 1000000000;
		/* The kernel keeps what is written in its own pages and hands
		 * it over MAX_WRITE at a time, when the file is closed or the
		 * memory is wanted: a browser writes in pieces of a KB or two,
		 * and every message here is a turn of this thread's (run 135:
		 * an extension's install was 30000 writes, 1.5 ms each). */
		o.flags = in->flags & FUSE_WRITEBACK_CACHE;
		reply(h->unique, 0, &o, sizeof(o));
		return;
	}
	case OP_DESTROY:
		reply(h->unique, 0, NULL, 0);
		return;
	case OP_FORGET:
		forget(h->nodeid, *(const uint64_t *)arg);
		return;
	case OP_BATCH_FORGET: {
		uint32_t count = *(const uint32_t *)arg;
		const struct forget_one *f = (const void *)(arg + 8);

		for (uint32_t i = 0; i < count; i++)
			forget(f[i].nodeid, f[i].nlookup);
		return;
	}
	case OP_INTERRUPT:
		return;
	case OP_LOOKUP: {
		const char *p = child(h->nodeid, (const char *)arg);

		ret = p ? entry(p, (struct entry_out *)out) : -LKL_ENOENT;
		if (ret == -LKL_ENOENT && p) {
			/* Not there: said so with node 0, which the kernel
			 * keeps as "not there" for a while (a browser asks for
			 * the same missing names again and again). */
			struct entry_out *e = (struct entry_out *)out;

			memset(e, 0, sizeof(*e));
			e->entry_valid = CACHED_S;
			ret = 0;
		}
		reply(h->unique, ret, out, sizeof(struct entry_out));
		return;
	}
	case OP_GETATTR: {
		struct attr_out *a = (struct attr_out *)out;

		memset(a, 0, sizeof(*a));
		a->attr_valid = CACHED_S;
		ret = path ? fill_attr(h->nodeid, path, &a->attr) : -LKL_ENOENT;
		reply(h->unique, ret, out, sizeof(*a));
		return;
	}
	case OP_SETATTR: {
		const struct setattr_in *in = (const void *)arg;
		struct attr_out *a = (struct attr_out *)out;

		if (!path) {
			ret = -LKL_ENOENT;
		} else if (in->valid & SET_SIZE) {
			/* By the open file if there is one: truncate() of a
			 * path is not what every host has, and Horizon does
			 * not open a file twice for writing. */
			int s = share_of(path), fd, own = 0;

			if (s < 0)
				s = gone_share(h->nodeid);
			flush_writes(s);
			if (s >= 0) {
				fd = share_fd(s);
			} else {
				fd = open(host_path(path), O_RDWR);
				own = 1;
			}
			if (fd < 0 || ftruncate(fd, in->size)) {
				ret = linux_error(errno);
				failed("truncate", path, errno);
			}
			forget_attr(path);
			if (own && fd >= 0)
				close(fd);
		}
		/* Times and modes the card does not keep: taken as done. */
		memset(a, 0, sizeof(*a));
		a->attr_valid = CACHED_S;
		if (!ret)
			ret = fill_attr(h->nodeid, path, &a->attr);
		reply(h->unique, ret, out, sizeof(*a));
		return;
	}
	case OP_MKDIR: {
		const char *p = child(h->nodeid, (const char *)arg + sizeof(struct mkdir_in));

		if (!p)
			ret = -LKL_EINVAL;
		else if (mkdir(host_path(p), 0755))
			ret = linux_error(errno);
		else
			ret = entry(p, (struct entry_out *)out);
		reply(h->unique, ret, out, sizeof(struct entry_out));
		return;
	}
	case OP_UNLINK:
	case OP_RMDIR: {
		const char *p = child(h->nodeid, (const char *)arg);

		if (p)
			forget_attr(p);
		if (!p)
			ret = -LKL_EINVAL;
		else if (h->opcode == OP_UNLINK && special_of(p) >= 0)
			specials_gone(p);
		else if (h->opcode == OP_UNLINK && share_of(p) >= 0)
			ret = delete_open(share_of(p), p);
		else if ((let_go(p), h->opcode == OP_UNLINK ? unlink(host_path(p)) : rmdir(host_path(p)))) {
			ret = linux_error(errno);
			failed(h->opcode == OP_UNLINK ? "unlink" : "rmdir", p, errno);
		}
		else if (h->opcode == OP_RMDIR)
			specials_gone(p);
		reply(h->unique, ret, NULL, 0);
		return;
	}
	case OP_READLINK: {
		int special = path ? special_of(path) : -1;

		if (special < 0 || !specials[special].target)
			reply(h->unique, -LKL_EINVAL, NULL, 0);
		else
			reply(h->unique, 0, specials[special].target, strlen(specials[special].target));
		return;
	}
	case OP_MKNOD:
	case OP_SYMLINK: {
		const struct mknod_in *in = (const void *)arg;
		/* A link: its name, then what it points to. */
		const char *name = h->opcode == OP_SYMLINK ? (const char *)arg : (const char *)arg + sizeof(*in);
		const char *p = child(h->nodeid, name);
		uint32_t type = h->opcode == OP_SYMLINK ? LKL_S_IFLNK : in->mode & LKL_S_IFMT;
		int slot = -1;

		for (int i = 0; i < MAX_SPECIALS && slot < 0; i++)
			if (!specials[i].path)
				slot = i;
		if (!p)
			ret = -LKL_EINVAL;
		else if (type != LKL_S_IFSOCK && type != LKL_S_IFIFO && type != LKL_S_IFLNK)
			ret = -LKL_EPERM;   /* devices: not on a card */
		else if (special_of(p) >= 0 || !access(host_path(p), F_OK))
			ret = -LKL_EEXIST;
		else if (slot < 0 || !(specials[slot].path = strdup(p)))
			ret = -LKL_ENOSPC;
		if (!ret && type == LKL_S_IFLNK &&
		    !(specials[slot].target = strdup(name + strlen(name) + 1))) {
			specials_gone(p);
			ret = -LKL_ENOMEM;
		}
		if (!ret) {
			specials[slot].mode = type | (type == LKL_S_IFLNK ? 0777 : 0600);
			ret = entry(p, (struct entry_out *)out);
			if (ret)
				specials_gone(p);
		}
		reply(h->unique, ret, out, sizeof(struct entry_out));
		return;
	}
	case OP_RENAME:
	case OP_RENAME2: {
		uint64_t to_dir = *(const uint64_t *)arg;
		const char *names = (const char *)arg + (h->opcode == OP_RENAME ? 8 : sizeof(struct rename2_in));
		char from[PATH_MAX_LEN], to[PATH_MAX_LEN], host_from[PATH_MAX_LEN * 2];
		const char *p;

		if (h->opcode == OP_RENAME2 && ((const struct rename2_in *)arg)->flags) {
			reply(h->unique, -LKL_EINVAL, NULL, 0);   /* no exchange, no "not over" */
			return;
		}
		p = child(h->nodeid, names);
		if (!p) {
			reply(h->unique, -LKL_EINVAL, NULL, 0);
			return;
		}
		strcpy(from, p);
		p = child(to_dir, names + strlen(names) + 1);
		if (!p) {
			reply(h->unique, -LKL_EINVAL, NULL, 0);
			return;
		}
		strcpy(to, p);
		strcpy(host_from, host_path(from));
		let_go(from);
		let_go(to);
		forget_attr(to);
		/* Over what is there, as rename() does: not every host's does. */
		unlink(host_path(to));
		if (rename(host_from, host_path(to))) {
			ret = linux_error(errno);
			failed("rename to", to, errno);
		} else {
			moved(from, to);
		}
		reply(h->unique, ret, NULL, 0);
		return;
	}
	case OP_CREATE:
	case OP_OPEN: {
		const struct create_in *in = (const void *)arg;
		int flags = h->opcode == OP_CREATE ? (int)in->flags : (int)((const uint32_t *)arg)[0];
		int host_flags = ((flags & 3) == 0 ? O_RDONLY : (flags & 3) == 1 ? O_WRONLY : O_RDWR) |
				 (flags & 0100 ? O_CREAT : 0) | (flags & 01000 ? O_TRUNC : 0) |
				 (flags & 0200 ? O_EXCL : 0) | (flags & 02000 ? O_APPEND : 0);
		int fh = new_file();
		struct open_out *o;
		const char *p = path;

		if (h->opcode == OP_CREATE)
			p = child(h->nodeid, (const char *)arg + sizeof(struct create_in));
		if (fh < 0 || !p) {
			reply(h->unique, fh < 0 ? -LKL_EMFILE : -LKL_EINVAL, NULL, 0);
			if (fh >= 0)
				close_file(fh);
			return;
		}
		if (h->opcode == OP_CREATE)
			host_flags |= O_CREAT;
		if (host_flags & (O_TRUNC | O_CREAT))
			forget_attr(p);
		ret = open_shared(fh, p, host_flags);
		if (ret) {
			close_file(fh);
			reply(h->unique, ret, NULL, 0);
			return;
		}
		if (h->opcode == OP_CREATE) {
			creating_path = p;
			creating_fd = shared[files[fh].share].fd;
			ret = entry(p, (struct entry_out *)out);
			creating_path = NULL;
			creating_fd = -1;
			if (ret) {
				close_file(fh);
				reply(h->unique, ret, NULL, 0);
				return;
			}
			shared[files[fh].share].node = ((struct entry_out *)out)->nodeid;
			o = (struct open_out *)(out + sizeof(struct entry_out));
		} else {
			shared[files[fh].share].node = h->nodeid;
			o = (struct open_out *)out;
		}
		memset(o, 0, sizeof(*o));
		o->fh = fh;
		reply(h->unique, 0, out,
		      (h->opcode == OP_CREATE ? sizeof(struct entry_out) : 0) + sizeof(*o));
		return;
	}
	case OP_READ: {
		const struct read_in *in = (const void *)arg;
		uint32_t size = in->size < MAX_WRITE ? in->size : MAX_WRITE;
		long n = -1;

		int fd;

		if (in->fh < MAX_FILES && files[in->fh].used)
			flush_writes(files[in->fh].share);
		fd = file_fd(in->fh);
		if (fd >= 0 && lseek(fd, in->offset, SEEK_SET) >= 0)
			n = host_read(fd, out, size, in->offset);
		if (n < 0)
			failed("read", path ? path : "?", errno);
		reply(h->unique, n < 0 ? linux_error(errno) : 0, out, n < 0 ? 0 : n);
		return;
	}
	case OP_WRITE: {
		const struct write_in *in = (const void *)arg;
		struct write_out o = { 0 };
		const uint8_t *data = arg + sizeof(*in);
		long n = -1;
		int s = in->fh < MAX_FILES && files[in->fh].used ? files[in->fh].share : -1;
		int fd;

		grew(h->nodeid, in->offset + in->size);

		/* Behind, if it follows what is kept and there is room. */
		if (s >= 0 && shared[s].wlen && shared[s].woff + shared[s].wlen == in->offset &&
		    shared[s].wlen + in->size <= WRITE_BEHIND) {
			memcpy(shared[s].wbuf + shared[s].wlen, data, in->size);
			shared[s].wlen += in->size;
			o.size = in->size;
			reply(h->unique, 0, &o, sizeof(o));
			return;
		}
		flush_writes(s);
		if (s >= 0 && shared[s].werr) {
			ret = linux_error(shared[s].werr);
			shared[s].werr = 0;
			reply(h->unique, ret, NULL, 0);
			return;
		}
		if (s >= 0 && in->size < WRITE_BEHIND &&
		    (shared[s].wbuf || (shared[s].wbuf = malloc(WRITE_BEHIND)))) {
			memcpy(shared[s].wbuf, data, in->size);
			shared[s].woff = in->offset;
			shared[s].wlen = in->size;
			o.size = in->size;
			reply(h->unique, 0, &o, sizeof(o));
			return;
		}
		fd = file_fd(in->fh);
		if (fd >= 0 && lseek(fd, in->offset, SEEK_SET) >= 0) {
			uint32_t done = 0;

			while (done < in->size && (n = write(fd, data + done, in->size - done)) > 0)
				done += n;
			n = done == in->size ? (long)done : -1;
		}
		if (n < 0)
			failed("write", path ? path : "?", errno);
		o.size = n < 0 ? 0 : n;
		/* A card that is full says so: a download then stops as
		 * "disk full", not as a fault of the browser's. */
		reply(h->unique, n < 0 ? linux_error(errno) : 0, &o, sizeof(o));
		return;
	}
	case OP_RELEASE:
	case OP_RELEASEDIR:
		close_file(*(const uint64_t *)arg);
		reply(h->unique, 0, NULL, 0);
		return;
	case OP_FSYNC: {
		uint64_t fh = *(const uint64_t *)arg;

		int fd;

		if (fh < MAX_FILES && files[fh].used)
			flush_writes(files[fh].share);
		fd = file_fd(fh);
		if (fd >= 0)
			fsync(fd);
		reply(h->unique, 0, NULL, 0);
		return;
	}
	case OP_FLUSH: {
		/* A close() of the guest's: what was written behind goes, and
		 * its error, if there was one, is the close's. */
		uint64_t fh = *(const uint64_t *)arg;
		int s = fh < MAX_FILES && files[fh].used ? files[fh].share : -1;

		flush_writes(s);
		if (s >= 0 && shared[s].werr) {
			ret = linux_error(shared[s].werr);
			shared[s].werr = 0;
		}
		reply(h->unique, ret, NULL, 0);
		return;
	}
	case OP_FSYNCDIR:
	case OP_ACCESS:
		reply(h->unique, 0, NULL, 0);
		return;
	case OP_OPENDIR: {
		int fh = new_file();
		struct open_out o = { 0 };

		if (fh < 0 || !path) {
			reply(h->unique, fh < 0 ? -LKL_EMFILE : -LKL_ENOENT, NULL, 0);
			return;
		}
		ret = list(fh, path);
		if (ret) {
			close_file(fh);
			reply(h->unique, ret, NULL, 0);
			return;
		}
		o.fh = fh;
		reply(h->unique, 0, &o, sizeof(o));
		return;
	}
	case OP_READDIR: {
		const struct read_in *in = (const void *)arg;
		uint32_t size = in->size < MAX_WRITE ? in->size : MAX_WRITE;

		if (in->fh >= MAX_FILES || !files[in->fh].used || !files[in->fh].listing) {
			reply(h->unique, -LKL_EBADF, NULL, 0);
			return;
		}
		reply(h->unique, 0, out, read_listing(in->fh, in->offset, size, out));
		return;
	}
	case OP_STATFS: {
		struct statfs_out *s = (struct statfs_out *)out;
		struct statvfs v;

		/* What the card has free, for a browser that checks before a
		 * download; plenty, said, if the host cannot tell. */
		memset(s, 0, sizeof(*s));
		s->bsize = s->frsize = 4096;
		s->blocks = s->bfree = s->bavail = 64UL << 20 >> 2;   /* 64 GB */
		if (!statvfs(host_dir, &v) && v.f_blocks) {
			uint64_t unit = v.f_frsize ? v.f_frsize : v.f_bsize;

			s->blocks = v.f_blocks * unit / 4096;
			s->bfree = v.f_bfree * unit / 4096;
			s->bavail = v.f_bavail * unit / 4096;
		}
		s->files = s->ffree = 1 << 20;
		s->namelen = 255;
		reply(h->unique, 0, out, sizeof(*s));
		return;
	}
	default:
		reply(h->unique, -LKL_ENOSYS, NULL, 0);
		return;
	}
}

/* What the card was asked, for the report. */
static struct {
	unsigned long calls, read, written;
	uint64_t ns, longest_ns;
	unsigned longest_op;
	unsigned long op_calls[64];
	uint64_t op_ns[64];
} stats;

/* A line of the periodic report, if the card was asked anything since the
 * last one. */
void gfuse_report(void)
{
	static unsigned long calls, op_calls[64];
	static uint64_t ns, read, written, op_ns[64];
	char top[160] = "";
	size_t used = 0;

	if (stats.calls == calls)
		return;
	/* The three operations that took the most time since the last line:
	 * operation:calls/ms (the numbers of the FUSE protocol). */
	for (int k = 0; k < 3; k++) {
		int best = -1;

		for (int i = 0; i < 64; i++)
			if (stats.op_ns[i] > op_ns[i] && (best < 0 || stats.op_ns[i] - op_ns[i] > stats.op_ns[best] - op_ns[best]))
				best = i;
		if (best < 0)
			break;
		used += snprintf(top + used, sizeof(top) - used, " %d:%lu/%lu", best, stats.op_calls[best] - op_calls[best],
				 (unsigned long)((stats.op_ns[best] - op_ns[best]) / 1000000));
		op_calls[best] = stats.op_calls[best];
		op_ns[best] = stats.op_ns[best];
	}
	for (int i = 0; i < 64; i++) {
		op_calls[i] = stats.op_calls[i];
		op_ns[i] = stats.op_ns[i];
	}
	host_log("gx: card: %lu calls in %lu ms (the longest %lu ms, operation %u), %lu KB read, %lu KB written;"
		 " the most:%s\n",
		 stats.calls - calls, (unsigned long)((stats.ns - ns) / 1000000),
		 (unsigned long)(stats.longest_ns / 1000000), stats.longest_op,
		 (unsigned long)((stats.read - read) >> 10), (unsigned long)((stats.written - written) >> 10), top);
	calls = stats.calls;
	ns = stats.ns;
	read = stats.read;
	written = stats.written;
	stats.longest_ns = 0;
}

static void serve(void *arg)
{
	uint64_t start, took;

	host_thread_call_me("fuse");
	(void)arg;
	/* The kernel copies messages by taking hold of the pages of the
	 * buffer (get_user_pages): without an MMU those have to be a mapping
	 * the kernel made for this thread, not the host's memory. */
	in_buffer = lkl_sys_mmap(NULL, BUFFER_SIZE, GX_PROT_READ | GX_PROT_WRITE,
				 GX_MAP_PRIVATE | GX_MAP_ANONYMOUS, -1, 0);
	out_buffer = lkl_sys_mmap(NULL, BUFFER_SIZE, GX_PROT_READ | GX_PROT_WRITE,
				  GX_MAP_PRIVATE | GX_MAP_ANONYMOUS, -1, 0);
	if ((unsigned long)in_buffer > -4096UL || (unsigned long)out_buffer > -4096UL) {
		host_log("gx: fuse: no memory of the kernel's for its messages (%ld, %ld)\n",
			 (long)in_buffer, (long)out_buffer);
		return;
	}
	for (;;) {
		long n = lkl_sys_read(device, (char *)in_buffer, BUFFER_SIZE);
		const struct in_header *h = (const struct in_header *)in_buffer;

		if (n == -LKL_EINTR || n == -LKL_EAGAIN || n == -LKL_ENOENT)
			continue;
		if (n < (long)sizeof(*h)) {
			if (n != -LKL_ENODEV)
				host_log("gx: fuse: the kernel's messages stopped (%ld)\n", n);
			return;
		}
		if (gx_trace)
			host_log("gx: fuse: %llu op %u node %llu %s\n", (unsigned long long)h->unique, h->opcode,
				 (unsigned long long)h->nodeid, path_of(h->nodeid) ? path_of(h->nodeid) : "?");
		start = host_now_ns();
		handle(h, in_buffer + sizeof(*h));
		took = host_now_ns() - start;
		stats.calls++;
		stats.ns += took;
		stats.op_calls[h->opcode & 63]++;
		stats.op_ns[h->opcode & 63] += took;
		if (took > stats.longest_ns) {
			stats.longest_ns = took;
			stats.longest_op = h->opcode;
		}
		if (h->opcode == OP_READ)
			stats.read += ((const struct read_in *)(in_buffer + sizeof(*h)))->size;
		else if (h->opcode == OP_WRITE)
			stats.written += ((const struct write_in *)(in_buffer + sizeof(*h)))->size;
	}
}

int gfuse_start(const char *host_folder, const char *guest_folder)
{
	char options[128];
	long ret;

	snprintf(host_dir, sizeof(host_dir), "%s", host_folder);
	mkdir(host_dir, 0755);
	if (strlen(host_dir) > 1 && host_dir[strlen(host_dir) - 1] == '/')
		host_dir[strlen(host_dir) - 1] = 0;
	nodes[1].path = strdup("/");
	nodes[1].lookups = 1;
	if (!nodes[1].path)
		return -1;
	lkl_sys_mknod("/dev/fuse", LKL_S_IFCHR | 0666, 10 << 8 | 229);
	device = lkl_sys_open("/dev/fuse", LKL_O_RDWR, 0);
	if (device < 0) {
		host_log("gx: fuse: no /dev/fuse (%d)\n", device);
		return -1;
	}
	snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=0,group_id=0,allow_other", device);
	ret = lkl_sys_mount("gx", (char *)guest_folder, "fuse", LKL_MS_NOSUID | LKL_MS_NODEV, options);
	if (ret) {
		host_log("gx: fuse: %s cannot be mounted (%ld)\n", guest_folder, ret);
		lkl_sys_close(device);
		return -1;
	}
	if (host_thread_start(serve, NULL)) {
		host_log("gx: fuse: no thread to serve %s\n", guest_folder);
		return -1;
	}
	host_log("gx: %s is %s\n", guest_folder, host_dir);
	return 0;
}

/* mkdir -p, in the guest. */
static void make_path(const char *path)
{
	char part[256];

	for (const char *p = path + 1; ; p++) {
		if (*p != '/' && *p)
			continue;
		snprintf(part, sizeof(part), "%.*s", (int)(p - path), path);
		lkl_sys_mkdir(part, 0700);
		if (!*p)
			return;
	}
}

/* Deletes a file or a folder and what is in it, in the guest. */
static void remove_tree(const char *path)
{
	char buf[4096], child[512];
	int fd = lkl_sys_open(path, LKL_O_RDONLY | LKL_O_DIRECTORY, 0);
	long n;

	if (fd < 0) {
		lkl_sys_unlink(path);
		return;
	}
	while ((n = lkl_sys_getdents64(fd, (struct lkl_linux_dirent64 *)buf, sizeof(buf))) > 0) {
		for (long at = 0; at < n;) {
			struct lkl_linux_dirent64 *d = (struct lkl_linux_dirent64 *)(buf + at);

			at += d->d_reclen;
			if (!strcmp(d->d_name, ".") || !strcmp(d->d_name, ".."))
				continue;
			if (snprintf(child, sizeof(child), "%s/%s", path, d->d_name) >= (int)sizeof(child))
				continue;
			if (d->d_type == 4)   /* DT_DIR */
				remove_tree(child);
			else
				lkl_sys_unlink(child);
		}
	}
	lkl_sys_close(fd);
	lkl_sys_rmdir(path);
}

/* Empties a folder of the host's, and what is in it. */
static void empty_host_folder(const char *folder)
{
	DIR *dir = opendir(folder);
	struct dirent *d;
	char path[PATH_MAX_LEN];
	struct stat st;

	if (!dir)
		return;
	while ((d = readdir(dir))) {
		if (!strcmp(d->d_name, ".") || !strcmp(d->d_name, ".."))
			continue;
		if (snprintf(path, sizeof(path), "%s/%s", folder, d->d_name) >= (int)sizeof(path))
			continue;
		if (!stat(path, &st) && S_ISDIR(st.st_mode)) {
			empty_host_folder(path);
			rmdir(path);
		} else {
			unlink(path);
		}
	}
	closedir(dir);
}

/*
 * What the browser keeps that can be large goes to the card, in host_folder:
 * its downloads (for the console's players to find, and to be deleted from
 * the card), its extensions, and its temporary files (where it unpacks an
 * extension before it installs it). They would not fit in the profile's
 * disk, which is also kept in memory. Its profile is /root/profile (the
 * --user-data-dir of programs.txt); TMPDIR is to be GFUSE_TMPDIR.
 */
int gfuse_browser_folders(const char *host_folder)
{
	static const char *const names[] = { "downloads", "extensions", "tmp", "cache", NULL };
	/* What the profile's disk had and is to be without: the caches, now
	 * on the card (--disk-cache-dir=/run/sd/cache in the browser's
	 * flags), and two models the browser fetched for itself that a
	 * console has no use for (suggestions typed in the address bar, now
	 * off by a flag, and reading pages aloud): run 138, 88 MB of the
	 * profile's 191, all of it read into memory at every start. */
	static const char *const unwanted[] = {
		"/root/profile/Default/Cache", "/root/profile/Default/Code Cache",
		"/root/profile/OnDeviceHeadSuggestModel", "/root/profile/WasmTtsEngine",
	};
	static const struct {
		const char *name, *guest;
	} links[] = {
		{ GFUSE_MOUNT "/downloads", "/root/Downloads" },
		{ GFUSE_MOUNT "/extensions", "/root/profile/Default/Extensions" },
	};
	char path[64], host_tmp[PATH_MAX_LEN];

	/* A folder of its own, never the host's root: what is in its tmp is
	 * deleted below. */
	if (!host_folder || !host_folder[0] || !strcmp(host_folder, "/"))
		return -1;
	/* What a browser that did not end well left half done there: an
	 * extension half unpacked, its own temporary files. */
	snprintf(host_tmp, sizeof(host_tmp), "%s/tmp", host_folder);
	empty_host_folder(host_tmp);
	top_names = names;
	lkl_sys_mkdir(GFUSE_MOUNT, 0755);
	if (gfuse_start(host_folder, GFUSE_MOUNT))
		return -1;
	for (int i = 0; names[i]; i++) {
		snprintf(path, sizeof(path), GFUSE_MOUNT "/%s", names[i]);
		lkl_sys_mkdir(path, 0755);
	}
	for (size_t i = 0; i < sizeof(unwanted) / sizeof(unwanted[0]); i++) {
		char target[8];

		if (lkl_sys_readlink(unwanted[i], target, sizeof(target)) >= 0 ||
		    lkl_sys_access(unwanted[i], 0))
			continue;
		remove_tree(unwanted[i]);
		host_log("gx: the profile is without %s now\n", unwanted[i]);
	}
	/* Links, not mounts of their own: the browser unpacks an extension in
	 * its TMPDIR and then moves it among its extensions, which is a
	 * rename on one mount and a copy of every file (on the card, one
	 * message at a time: minutes) from one mount to another. */
	for (size_t i = 0; i < sizeof(links) / sizeof(links[0]); i++) {
		char target[64], aside[96];
		long n = lkl_sys_readlink(links[i].guest, target, sizeof(target) - 1);
		long ret = 0;

		if (n > 0 && (size_t)n == strlen(links[i].name) && !memcmp(target, links[i].name, n))
			continue;
		make_path(links[i].guest);
		if (n >= 0) {
			lkl_sys_unlink(links[i].guest);
		} else if (lkl_sys_rmdir(links[i].guest) == -LKL_ENOTEMPTY) {
			/* What the profile's disk had there, kept aside. */
			snprintf(aside, sizeof(aside), "%s.local", links[i].guest);
			ret = lkl_sys_rename(links[i].guest, aside);
			host_log("gx: fuse: %s had files: now %s (%ld)\n", links[i].guest, aside, ret);
		}
		if (!ret)
			ret = lkl_sys_symlink(links[i].name, links[i].guest);
		if (ret) {
			host_log("gx: fuse: %s cannot lead to %s (%ld)\n", links[i].guest, links[i].name, ret);
			return -1;
		}
	}
	/* The pages' cache (pictures, answers) in the kernel's memory, which
	 * it has from the start and holds little of once the browser is
	 * loaded: on the card it kept the card busy 30-96% of the time,
	 * creating, renaming and deleting a file at every picture, one
	 * message at a time, 0.5-1.6 s each at worst (runs 155-156). Gone at
	 * every start; its size is the browser's (--disk-cache-size). The
	 * compiled code's cache ("Code Cache") stays on the card: few files,
	 * and the scripts of a site are not compiled again at every start. */
	make_path(GFUSE_MOUNT "/cache/Default/Cache");
	if (lkl_sys_mount("tmpfs", GFUSE_MOUNT "/cache/Default/Cache", "tmpfs", 0, NULL))
		host_log("gx: fuse: the pages' cache stays on the card\n");
	return 0;
}

/* Without the card: the browser's folders back in its profile. */
void gfuse_browser_folders_off(void)
{
	static const char *const guests[] = { "/root/Downloads", "/root/profile/Default/Extensions" };
	char target[64];

	for (size_t i = 0; i < sizeof(guests) / sizeof(guests[0]); i++)
		if (lkl_sys_readlink(guests[i], target, sizeof(target)) >= 0 && !lkl_sys_unlink(guests[i]))
			lkl_sys_mkdir(guests[i], 0700);
}
