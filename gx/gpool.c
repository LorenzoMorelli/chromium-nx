/*
 * gpool.c - the pool of pages a host maps into the arena (Horizon's: see the
 * top of host_nx.c), which page of the pool goes where. On the Switch it is
 * what the guest's memory is made of; on the PC it is only counted, with the
 * same choices, so that the records the console's kernel would keep can be
 * seen without the console (host_posix.c, GX_RECORDS).
 *
 * A pool may be made of pieces (chunks) the host takes from its heap and
 * gives back to it as the guest and the host need: a piece that is not there
 * is a run of pages that are all taken (GPOOL_ABSENT), and nothing taken is
 * across two pieces, which are not next to each other in memory.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "gx.h"

#define GPOOL_ABSENT 2

int gpool_init(struct gpool *p, size_t pages)
{
	p->used = calloc(pages, 1);
	p->pages = p->free = pages;
	p->chunk = pages;
	p->hint = 0;
	return p->used ? 0 : -1;
}

int gpool_init_chunks(struct gpool *p, size_t chunks, size_t chunk_pages)
{
	p->pages = chunks * chunk_pages;
	p->used = malloc(p->pages);
	if (!p->used)
		return -1;
	memset(p->used, GPOOL_ABSENT, p->pages);
	p->free = 0;
	p->chunk = chunk_pages;
	p->hint = p->pages;
	return 0;
}

void gpool_add(struct gpool *p, size_t c)
{
	memset(&p->used[c * p->chunk], 0, p->chunk);
	p->free += p->chunk;
	if (c * p->chunk < p->hint)
		p->hint = c * p->chunk;
}

/* The first page of [from, from + n) that is not free, or NULL. */
static const uint8_t *in_the_way(const uint8_t *from, size_t n)
{
	size_t i = 0;

	for (; i + 8 <= n; i += 8) {
		uint64_t w;

		memcpy(&w, from + i, 8);
		if (w)
			break;
	}
	for (; i < n; i++)
		if (from[i])
			return from + i;
	return NULL;
}

int gpool_chunk_free(const struct gpool *p, size_t c)
{
	return p->used[c * p->chunk] != GPOOL_ABSENT && !in_the_way(&p->used[c * p->chunk], p->chunk);
}

int gpool_chunk_absent(const struct gpool *p, size_t c)
{
	return p->used[c * p->chunk] == GPOOL_ABSENT;
}

int gpool_remove(struct gpool *p, size_t c)
{
	if (!gpool_chunk_free(p, c))
		return -1;
	memset(&p->used[c * p->chunk], GPOOL_ABSENT, p->chunk);
	p->free -= p->chunk;
	return 0;
}

/* Finds free pool pages, n at most and in one piece. Large pieces come from
 * the top of the pool, at places that are multiples of their usual size, and
 * small ones from the bottom: memory that is given back in pieces of every
 * size otherwise leaves the pool, and with it the heap it is made of, cut
 * into thousands of runs the kernel keeps a record of each. */
size_t gpool_take(struct gpool *pool, size_t n, size_t *first)
{
	uint8_t *used = pool->used;
	const size_t chunk = pool->chunk;

	if (n > chunk)
		n = chunk;
	if (n >= GPOOL_LARGE && n <= pool->pages) {
		/* All of it in one run, the highest there is; in pieces as for
		 * small ones if the pool has no such run left. */
		for (size_t p = (pool->pages - n) & ~(size_t)(GPOOL_LARGE - 1);; p -= GPOOL_LARGE) {
			if (p / chunk == (p + n - 1) / chunk && !used[p] && !used[p + n - 1] &&
			    !in_the_way(&used[p], n)) {
				memset(&used[p], 1, n);
				pool->free -= n;
				*first = p;
				return n;
			}
			if (p < GPOOL_LARGE)
				break;
		}
	}
	/* A small piece: the lowest run that holds all of it. Taking whatever
	 * came first, a page here and three there, made one mapping of every
	 * crumb: a browser had 1300 of them after a while, two records each. */
	while (pool->hint < pool->pages && used[pool->hint])
		pool->hint++;
	for (size_t p = pool->hint; p + n <= pool->pages;) {
		const uint8_t *in_way;

		if (p % chunk + n > chunk) {
			p += chunk - p % chunk;   /* not across two pieces */
			continue;
		}
		in_way = in_the_way(&used[p], n);
		if (!in_way) {
			memset(&used[p], 1, n);
			pool->free -= n;
			*first = p;
			return n;
		}
		/* On to the next free page after what is in the way. */
		p = in_way - used + 1;
		while (p < pool->pages && used[p])
			p++;
	}
	/* No such run: in pieces, lowest first. */
	for (size_t p = pool->hint; p < pool->pages; p++) {
		size_t run = 0;

		if (used[p])
			continue;
		while (run < n && p + run < pool->pages && !used[p + run] && (run == 0 || (p + run) % chunk))
			run++;
		memset(&used[p], 1, run);
		pool->free -= run;
		*first = p;
		return run;
	}
	return 0;
}

void gpool_give(struct gpool *pool, size_t first, size_t n)
{
	memset(&pool->used[first], 0, n);
	pool->free += n;
	if (first < pool->hint)
		pool->hint = first;
}
