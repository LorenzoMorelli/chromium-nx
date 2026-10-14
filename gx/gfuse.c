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
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <lkl.h>
#include "gx.h"

/* The protocol, version 7.31: what of its structures is used. */
#define FUSE_MAJOR 7
#define FUSE_MINOR 31
enum {
	OP_LOOKUP = 1, OP_FORGET = 2, OP_GETATTR = 3, OP_SETATTR = 4, OP_MKDIR = 9,
	OP_UNLINK = 10, OP_RMDIR = 11, OP_RENAME = 12, OP_OPEN = 14, OP_READ = 15,
	OP_WRITE = 16, OP_STATFS = 17, OP_RELEASE = 18, OP_FSYNC = 20, OP_FLUSH = 25,
	OP_INIT = 26, OP_OPENDIR = 27, OP_READDIR = 28, OP_RELEASEDIR = 29,
	OP_FSYNCDIR = 30, OP_ACCESS = 34, OP_CREATE = 35, OP_INTERRUPT = 36,
	OP_DESTROY = 38, OP_BATCH_FORGET = 42, OP_RENAME2 = 45,
};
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
} nodes[MAX_NODES];

/* Open files and folders, by the number the kernel is given for them. */
static struct {
	int used;
	int fd;          /* a file */
	char *listing;   /* a folder: its names, one after the other with their zeroes */
	size_t listing_len;
} files[MAX_FILES];

static int device = -1;
static char host_dir[PATH_MAX_LEN];
static uint8_t *in_buffer, *out_buffer;

/* The host's path of a node's path, in a buffer of ours. */
static const char *host_path(const char *path)
{
	static char full[PATH_MAX_LEN * 2];

	snprintf(full, sizeof(full), "%s%s", host_dir, path);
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
	if (snprintf(path, sizeof(path), "%s/%s", strcmp(dir, "/") ? dir : "", name) >= (int)sizeof(path))
		return NULL;
	return path;
}

static int fill_attr(uint64_t node, const char *path, struct attr *a)
{
	struct stat st;

	if (stat(host_path(path), &st))
		return -errno;
	memset(a, 0, sizeof(*a));
	a->ino = node;
	a->size = st.st_size;
	a->blocks = (st.st_size + 511) / 512;
	a->atime = st.st_atime;
	a->mtime = st.st_mtime;
	a->ctime = st.st_ctime;
	/* The card knows nothing of owners and modes: everything is root's,
	 * and can be read and written. */
	a->mode = S_ISDIR(st.st_mode) ? (S_IFDIR | 0755) : (S_IFREG | 0644);
	a->nlink = S_ISDIR(st.st_mode) ? 2 : 1;
	a->blksize = 4096;
	return 0;
}

static int entry(const char *path, struct entry_out *e)
{
	uint64_t node;
	int ret;

	memset(e, 0, sizeof(*e));
	node = node_of(path);
	if (!node)
		return -ENOMEM;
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
	e->entry_valid = e->attr_valid = 1;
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

static int new_file(void)
{
	for (int i = 1; i < MAX_FILES; i++)
		if (!files[i].used) {
			memset(&files[i], 0, sizeof(files[i]));
			files[i].used = 1;
			files[i].fd = -1;
			return i;
		}
	return -1;
}

static void close_file(uint64_t fh)
{
	if (fh >= MAX_FILES || !files[fh].used)
		return;
	if (files[fh].fd >= 0)
		close(files[fh].fd);
	free(files[fh].listing);
	files[fh].used = 0;
}

static int list(int fh, const char *path)
{
	DIR *dir = opendir(host_path(path));
	struct dirent *d;
	size_t room = 4096, len = 0;
	char *names = malloc(room);

	if (!dir || !names) {
		free(names);
		if (dir)
			closedir(dir);
		return -EIO;
	}
	while ((d = readdir(dir))) {
		size_t n = strlen(d->d_name) + 1;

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

	h->len = sizeof(*h) + (error ? 0 : len);
	h->error = error;
	h->unique = unique;
	if (!error && len && data != out_buffer + sizeof(*h))
		memcpy(out_buffer + sizeof(*h), data, len);
	lkl_sys_write(device, (const char *)out_buffer, h->len);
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

		ret = p ? entry(p, (struct entry_out *)out) : -ENOENT;
		reply(h->unique, ret, out, sizeof(struct entry_out));
		return;
	}
	case OP_GETATTR: {
		struct attr_out *a = (struct attr_out *)out;

		memset(a, 0, sizeof(*a));
		a->attr_valid = 1;
		ret = path ? fill_attr(h->nodeid, path, &a->attr) : -ENOENT;
		reply(h->unique, ret, out, sizeof(*a));
		return;
	}
	case OP_SETATTR: {
		const struct setattr_in *in = (const void *)arg;
		struct attr_out *a = (struct attr_out *)out;

		if (!path) {
			ret = -ENOENT;
		} else if (in->valid & SET_SIZE) {
			/* By the open file if there is one: truncate() of a
			 * path is not what every host has. */
			int fd = in->fh < MAX_FILES && files[in->fh].used ? files[in->fh].fd : -1;
			int own = fd < 0;

			if (own)
				fd = open(host_path(path), O_RDWR);
			if (fd < 0 || ftruncate(fd, in->size))
				ret = -errno;
			if (own && fd >= 0)
				close(fd);
		}
		/* Times and modes the card does not keep: taken as done. */
		memset(a, 0, sizeof(*a));
		a->attr_valid = 1;
		if (!ret)
			ret = fill_attr(h->nodeid, path, &a->attr);
		reply(h->unique, ret, out, sizeof(*a));
		return;
	}
	case OP_MKDIR: {
		const char *p = child(h->nodeid, (const char *)arg + sizeof(struct mkdir_in));

		if (!p)
			ret = -EINVAL;
		else if (mkdir(host_path(p), 0755))
			ret = -errno;
		else
			ret = entry(p, (struct entry_out *)out);
		reply(h->unique, ret, out, sizeof(struct entry_out));
		return;
	}
	case OP_UNLINK:
	case OP_RMDIR: {
		const char *p = child(h->nodeid, (const char *)arg);

		if (!p)
			ret = -EINVAL;
		else if (h->opcode == OP_UNLINK ? unlink(host_path(p)) : rmdir(host_path(p)))
			ret = -errno;
		reply(h->unique, ret, NULL, 0);
		return;
	}
	case OP_RENAME:
	case OP_RENAME2: {
		uint64_t to_dir = *(const uint64_t *)arg;
		const char *names = (const char *)arg + (h->opcode == OP_RENAME ? 8 : sizeof(struct rename2_in));
		char from[PATH_MAX_LEN], to[PATH_MAX_LEN], host_from[PATH_MAX_LEN * 2];
		const char *p;

		if (h->opcode == OP_RENAME2 && ((const struct rename2_in *)arg)->flags) {
			reply(h->unique, -EINVAL, NULL, 0);   /* no exchange, no "not over" */
			return;
		}
		p = child(h->nodeid, names);
		if (!p) {
			reply(h->unique, -EINVAL, NULL, 0);
			return;
		}
		strcpy(from, p);
		p = child(to_dir, names + strlen(names) + 1);
		if (!p) {
			reply(h->unique, -EINVAL, NULL, 0);
			return;
		}
		strcpy(to, p);
		strcpy(host_from, host_path(from));
		/* Over what is there, as rename() does: not every host's does. */
		unlink(host_path(to));
		if (rename(host_from, host_path(to)))
			ret = -errno;
		else
			moved(from, to);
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
			reply(h->unique, fh < 0 ? -EMFILE : -EINVAL, NULL, 0);
			if (fh >= 0)
				close_file(fh);
			return;
		}
		files[fh].fd = open(host_path(p), host_flags | (h->opcode == OP_CREATE ? O_CREAT : 0), 0644);
		if (files[fh].fd < 0) {
			ret = -errno;
			close_file(fh);
			reply(h->unique, ret, NULL, 0);
			return;
		}
		if (h->opcode == OP_CREATE) {
			ret = entry(p, (struct entry_out *)out);
			if (ret) {
				close_file(fh);
				reply(h->unique, ret, NULL, 0);
				return;
			}
			o = (struct open_out *)(out + sizeof(struct entry_out));
		} else {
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

		if (in->fh < MAX_FILES && files[in->fh].used && files[in->fh].fd >= 0 &&
		    lseek(files[in->fh].fd, in->offset, SEEK_SET) >= 0)
			n = read(files[in->fh].fd, out, size);
		reply(h->unique, n < 0 ? -EIO : 0, out, n < 0 ? 0 : n);
		return;
	}
	case OP_WRITE: {
		const struct write_in *in = (const void *)arg;
		struct write_out o = { 0 };
		const uint8_t *data = arg + sizeof(*in);
		long n = -1;

		if (in->fh < MAX_FILES && files[in->fh].used && files[in->fh].fd >= 0 &&
		    lseek(files[in->fh].fd, in->offset, SEEK_SET) >= 0) {
			uint32_t done = 0;

			while (done < in->size && (n = write(files[in->fh].fd, data + done, in->size - done)) > 0)
				done += n;
			n = done == in->size ? (long)done : -1;
		}
		o.size = n < 0 ? 0 : n;
		reply(h->unique, n < 0 ? -EIO : 0, &o, sizeof(o));
		return;
	}
	case OP_RELEASE:
	case OP_RELEASEDIR:
		close_file(*(const uint64_t *)arg);
		reply(h->unique, 0, NULL, 0);
		return;
	case OP_FSYNC: {
		uint64_t fh = *(const uint64_t *)arg;

		if (fh < MAX_FILES && files[fh].used && files[fh].fd >= 0)
			fsync(files[fh].fd);
		reply(h->unique, 0, NULL, 0);
		return;
	}
	case OP_FLUSH:
	case OP_FSYNCDIR:
	case OP_ACCESS:
		reply(h->unique, 0, NULL, 0);
		return;
	case OP_OPENDIR: {
		int fh = new_file();
		struct open_out o = { 0 };

		if (fh < 0 || !path) {
			reply(h->unique, fh < 0 ? -EMFILE : -ENOENT, NULL, 0);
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
			reply(h->unique, -EBADF, NULL, 0);
			return;
		}
		reply(h->unique, 0, out, read_listing(in->fh, in->offset, size, out));
		return;
	}
	case OP_STATFS: {
		struct statfs_out *s = (struct statfs_out *)out;

		/* What is free on the card is not asked: plenty, said. */
		memset(s, 0, sizeof(*s));
		s->bsize = s->frsize = 4096;
		s->blocks = s->bfree = s->bavail = 64UL << 20 >> 2;   /* 64 GB */
		s->files = s->ffree = 1 << 20;
		s->namelen = 255;
		reply(h->unique, 0, out, sizeof(*s));
		return;
	}
	default:
		reply(h->unique, -ENOSYS, NULL, 0);
		return;
	}
}

static void serve(void *arg)
{
	host_thread_call_me("fuse");
	(void)arg;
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
		handle(h, in_buffer + sizeof(*h));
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
	in_buffer = malloc(BUFFER_SIZE);
	out_buffer = malloc(BUFFER_SIZE);
	if (!in_buffer || !out_buffer || !nodes[1].path)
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
