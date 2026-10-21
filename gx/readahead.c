/*
 * The root's disk read ahead, for a disk that is read only.
 *
 * The kernel reads the root's image at most 64 KB at a time (16 pages, see
 * lkl-disk-segments.patch), squashfs one block after the other and waiting
 * for each. On the console a read of the card costs about half a millisecond
 * whatever its size, on top of the bytes (runs 141 and 146: some 0.57 ms and
 * 110 MB/s): 133 MB in 2840 reads took 2.8 s of the start. Here, once the
 * kernel reads on from where it stopped, the card is read in pieces that
 * double from 128 KB up to a megabyte as it goes on, and once it has gone on
 * for a while the next piece is read by a thread of its own while the kernel
 * unpacks the one it has. A read elsewhere (the filesystem's tables) goes to
 * the card as it is, nothing more.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "gx.h"

#define CHUNK (1UL << 20)
#define FIRST (128UL << 10)   /* a stream's first piece: it doubles as it goes on */
#define BUFFERS 4
#define STREAMS 4

enum { EMPTY, LOADING, READY };

struct ra_buffer {
	uint64_t start, len;   /* len: what the card gave, short at its end */
	uint64_t want;         /* what was asked of the card */
	int state, err;
	uint64_t used;         /* when it was last read from, for the choice of one to reuse */
	uint8_t *data;
};

struct ra_disk {
	ra_read_fn read_at;
	void *handle;
	struct host_lock *lock;
	struct host_cond *changed;    /* a buffer is READY, or the thread has work */
	struct ra_buffer buf[BUFFERS];
	struct {
		uint64_t end;         /* where the last read of it ended: a read from there goes on */
		uint64_t window;      /* what to read of the card next */
	} streams[STREAMS];
	int next_end;
	uint64_t clock;
	struct ra_buffer *job;        /* for the thread to fill, NULL when it has none */
	struct ra_counts counts;
};

static void count_read(struct ra_disk *d, uint64_t len, uint64_t ns)
{
	d->counts.reads++;
	d->counts.bytes += len;
	d->counts.ns += ns;
}

static long fill(struct ra_disk *d, struct ra_buffer *b)
{
	uint64_t started = host_now_ns();
	long n = d->read_at(d->handle, b->start, b->data, b->want);

	host_lock_acquire(d->lock);
	count_read(d, n > 0 ? n : 0, host_now_ns() - started);
	return n;
}

/* The thread that reads ahead: one buffer at a time, as asked. */
static void ahead(void *arg)
{
	struct ra_disk *d = arg;

	host_thread_call_me("read ahead");
	host_lock_acquire(d->lock);
	for (;;) {
		struct ra_buffer *b;
		long n;

		while (!d->job)
			host_cond_wait(d->changed, d->lock, -1);
		b = d->job;
		host_lock_release(d->lock);
		n = fill(d, b);   /* takes the lock back */
		b->len = n > 0 ? n : 0;
		b->err = n < 0;
		b->state = READY;
		d->job = NULL;
		d->counts.ahead++;
		host_cond_broadcast(d->changed);
	}
}

struct ra_disk *ra_new(ra_read_fn read_at, void *handle)
{
	struct ra_disk *d = calloc(1, sizeof(*d));

	if (!d)
		return NULL;
	d->read_at = read_at;
	d->handle = handle;
	d->lock = host_lock_new();
	d->changed = host_cond_new();
	for (int i = 0; i < BUFFERS; i++) {
		d->buf[i].data = malloc(CHUNK);
		if (!d->buf[i].data)
			return NULL;
	}
	for (int i = 0; i < STREAMS; i++)
		d->streams[i].end = ~0ULL;
	if (!d->lock || !d->changed || host_thread_start(ahead, d))
		return NULL;
	return d;
}

static struct ra_buffer *holding(struct ra_disk *d, uint64_t pos)
{
	for (int i = 0; i < BUFFERS; i++) {
		struct ra_buffer *b = &d->buf[i];

		if (b->state != EMPTY && pos >= b->start && pos < b->start + (b->state == READY ? b->len : b->want))
			return b;
	}
	return NULL;
}

/* A buffer to fill: an empty one, or the one read from longest ago; never
 * one being filled. */
static struct ra_buffer *to_reuse(struct ra_disk *d)
{
	struct ra_buffer *best = NULL;

	for (int i = 0; i < BUFFERS; i++) {
		struct ra_buffer *b = &d->buf[i];

		if (b->state == LOADING)
			continue;
		if (b->state == EMPTY)
			return b;
		if (!best || b->used < best->used)
			best = b;
	}
	return best;
}

/* The stream a read at pos goes on, -1 if none. */
static int stream_of(struct ra_disk *d, uint64_t pos)
{
	for (int i = 0; i < STREAMS; i++)
		if (d->streams[i].end == pos)
			return i;
	return -1;
}

/* After a read that came from b: what follows it read ahead, twice as much
 * up to a megabyte, unless it is there or on its way. Only for a stream that
 * has gone on for a while: a small file's few blocks would bring a megabyte
 * of what comes after them, for nothing. */
static void ask_ahead(struct ra_disk *d, struct ra_buffer *b)
{
	uint64_t next = b->start + b->len;
	struct ra_buffer *n;

	if (d->job || b->want < 2 * FIRST || b->len < b->want || holding(d, next) ||
	    !(n = to_reuse(d)) || n == b)
		return;
	n->start = next;
	n->want = b->want * 2 < CHUNK ? b->want * 2 : CHUNK;
	n->state = LOADING;
	n->used = ++d->clock;
	d->job = n;
	host_cond_broadcast(d->changed);
}

long ra_read(struct ra_disk *d, uint64_t off, void *dst, uint64_t len)
{
	uint8_t *out = dst;
	uint64_t done = 0;
	long ret = 0;
	int s;

	host_lock_acquire(d->lock);
	while (done < len) {
		uint64_t pos = off + done;
		struct ra_buffer *b = holding(d, pos);

		if (b && b->state == LOADING) {
			uint64_t started = host_now_ns();

			while (b->state == LOADING)
				host_cond_wait(d->changed, d->lock, -1);
			d->counts.waits++;
			d->counts.wait_ns += host_now_ns() - started;
			continue;   /* it may hold less than was asked for */
		}
		if (b && !b->err) {
			uint64_t n = b->start + b->len - pos;

			if (n > len - done)
				n = len - done;
			memcpy(out + done, b->data + (pos - b->start), n);
			done += n;
			d->counts.used += n;
			b->used = ++d->clock;
			d->counts.hits++;
			if (pos + n >= b->start + b->len / 2)
				ask_ahead(d, b);
			continue;
		}
		if ((s = stream_of(d, off)) >= 0 && (b = to_reuse(d))) {
			long n;

			/* The kernel reads on: the stream's window from here,
			 * and twice that the next time. */
			b->start = pos;
			b->want = d->streams[s].window;
			if (d->streams[s].window < CHUNK)
				d->streams[s].window *= 2;
			b->state = LOADING;
			b->used = ++d->clock;
			host_lock_release(d->lock);
			n = fill(d, b);
			b->len = n > 0 ? n : 0;
			b->err = n < 0;
			b->state = READY;
			host_cond_broadcast(d->changed);
			if (n <= 0) {
				ret = n < 0 ? n : -1;
				break;
			}
			continue;
		}
		/* Elsewhere: as asked. */
		{
			uint64_t started = host_now_ns();
			long n;

			host_lock_release(d->lock);
			n = d->read_at(d->handle, pos, out + done, len - done);
			host_lock_acquire(d->lock);
			count_read(d, n > 0 ? n : 0, host_now_ns() - started);
			d->counts.direct++;
			d->counts.used += n > 0 ? n : 0;
			if (n <= 0) {
				ret = n < 0 ? n : -1;
				break;
			}
			done += n;
		}
	}
	if (!ret) {
		/* Where it ended, for the next read to go on from: replacing
		 * the end it went on from, or the oldest. */
		int i = stream_of(d, off);

		if (i < 0) {
			i = d->next_end;
			d->next_end = (d->next_end + 1) % STREAMS;
			d->streams[i].window = FIRST;
		}
		d->streams[i].end = off + len;
	}
	host_lock_release(d->lock);
	return ret;
}

void ra_get_counts(struct ra_disk *d, struct ra_counts *c)
{
	host_lock_acquire(d->lock);
	*c = d->counts;
	host_lock_release(d->lock);
}

/* One line for the start's report. */
void ra_log(struct ra_disk *d)
{
	struct ra_counts c;

	if (!d)
		return;
	ra_get_counts(d, &c);
	host_log("gx: start: the root read ahead: the card read %lu times, %lu MB in %lu ms "
		 "(%lu of them ahead), %lu MB of it given to the kernel; %lu pieces from memory, %lu as asked; "
		 "waited for it %lu times, %lu ms\n",
		 (unsigned long)c.reads, (unsigned long)(c.bytes >> 20), (unsigned long)(c.ns / 1000000),
		 (unsigned long)c.ahead, (unsigned long)(c.used >> 20), (unsigned long)c.hits, (unsigned long)c.direct,
		 (unsigned long)c.waits, (unsigned long)(c.wait_ns / 1000000));
}
