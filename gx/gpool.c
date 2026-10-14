/*
 * gpool.c - the pool of pages a host maps into the arena (Horizon's: see the
 * top of host_nx.c), which page of the pool goes where. On the Switch it is
 * what the guest's memory is made of; on the PC it is only counted, with the
 * same choices, so that the records the console's kernel would keep can be
 * seen without the console (host_posix.c, GX_RECORDS).
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "gx.h"

int gpool_init(struct gpool *p, size_t pages)
{
	p->used = calloc(pages, 1);
	p->pages = p->free = pages;
	p->hint = 0;
	return p->used ? 0 : -1;
}

/* Finds free pool pages, n at most and in one piece. Large pieces come from
 * the top of the pool, at places that are multiples of their usual size, and
 * small ones from the bottom: memory that is given back in pieces of every
 * size otherwise leaves the pool, and with it the heap it is made of, cut
 * into thousands of runs the kernel keeps a record of each. */
size_t gpool_take(struct gpool *pool, size_t n, size_t *first)
{
	uint8_t *used = pool->used;

	if (n >= GPOOL_LARGE && n <= pool->pages) {
		/* All of it in one run, the highest there is; in pieces as for
		 * small ones if the pool has no such run left. */
		for (size_t p = (pool->pages - n) & ~(size_t)(GPOOL_LARGE - 1);; p -= GPOOL_LARGE) {
			if (!used[p] && !used[p + n - 1] && !memchr(&used[p], 1, n)) {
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
		const uint8_t *in_the_way = memchr(&used[p], 1, n);

		if (!in_the_way) {
			memset(&used[p], 1, n);
			pool->free -= n;
			*first = p;
			return n;
		}
		/* On to the next free page after what is in the way. */
		p = in_the_way - used + 1;
		while (p < pool->pages && used[p])
			p++;
	}
	/* No such run: in pieces, lowest first. */
	for (size_t p = pool->hint; p < pool->pages; p++) {
		size_t run = 0;

		if (used[p])
			continue;
		while (run < n && p + run < pool->pages && !used[p + run])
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
