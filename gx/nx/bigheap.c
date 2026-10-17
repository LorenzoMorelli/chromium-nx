/*
 * nx/bigheap.c - the host's large allocations, apart from the small ones.
 *
 * Everything the host allocates comes out of one heap (newlib's malloc): the
 * GPU driver's textures and buffers (Mesa takes them with malloc, calloc,
 * aligned_alloc and memalign), the video's pictures, the threads' stacks, and
 * a great many small things. Run 90 played Netflix for six minutes, and then
 * the heap had 240 MB free in 92,000 pieces and none of them large enough for
 * Mesa's next texture: the GL context was lost and the screen went black with
 * the sound on (run 89 the same). Here allocations of BIG_MIN to BIG_MAX
 * bytes are taken from a region of their own, in grains of 16 KB, where no
 * small one ever lands; the rest, and what the region has no room for, go to
 * malloc as before. The calls are diverted at link time (-Wl,--wrap, see
 * build-nx.sh): Mesa and the others are not changed.
 *
 * Each allocation here has a canary right after the size asked, and the
 * region a guard after its end: run 94 died in newlib's malloc, its lists
 * written over, and right after the region's last grain comes a block of
 * newlib's. The canaries are looked at when the allocation is freed and
 * every 10 s (bigheap_check()); one written over is said with the size and
 * the caller of its allocation.
 */
#include <malloc.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>

void host_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
extern char __start__[];   /* libnx: where the program is loaded, for addr2line on gx.elf */
#define host_log_bigheap host_log

#define BIG_MIN (128UL << 10)
#define BIG_MAX (32UL << 20)
#define GRAIN (16UL << 10)
#define REGION_MAX (256UL << 20)
#define UNITS (REGION_MAX / GRAIN)

void *__real_malloc(size_t n);
void __real_free(void *p);
void *__real_calloc(size_t c, size_t n);
void *__real_realloc(void *p, size_t n);
void *__real_memalign(size_t a, size_t n);
void *__real_aligned_alloc(size_t a, size_t n);

static uint8_t *region;
static size_t units;              /* of the region */
static uint8_t used[UNITS];
static uint32_t length[UNITS];    /* units of the allocation that starts there */
static uint32_t asked[UNITS];     /* bytes asked, for the canary */
static uintptr_t caller[UNITS];   /* who asked */
#define CANARY 0x67786361726e7921ULL   /* "gxcarny!" */
#define GUARD (64UL << 10)
static int said;
static struct overrun {
	size_t size;
	uintptr_t at, caller;
	uint64_t found;
	const char *when;
} pending[8];
static int pending_n;
static size_t hint, in_use, peak, taken, fell_back;
static Mutex lock;

/* The region, out of the heap: before the pool takes the rest. */
size_t bigheap_init(size_t size)
{
	if (size > REGION_MAX)
		size = REGION_MAX;
	region = __real_memalign(2UL << 20, size + GUARD);
	if (!region)
		return 0;
	units = size / GRAIN;
	for (size_t i = 0; i < GUARD / 8; i++)
		((uint64_t *)(region + size))[i] = CANARY;
	return size;
}

static int ours(const void *p)
{
	return region && (const uint8_t *)p >= region && (const uint8_t *)p < region + units * GRAIN;
}

static void canary_set(size_t u, size_t size, uintptr_t from)
{
	uint8_t *end = region + u * GRAIN + size;
	uint64_t c = CANARY;

	asked[u] = (uint32_t)size;
	caller[u] = from;
	memcpy(end, &c, 8);   /* in the slack: a canary always fits, see big_alloc() */
}

/* Whether the canary of the allocation at unit u is whole; says it if not. */
static int canary_ok(size_t u, const char *when)
{
	uint8_t *end = region + u * GRAIN + asked[u];
	uint64_t c;

	memcpy(&c, end, 8);
	if (c == CANARY)
		return 1;
	/* Said by bigheap_check(), not here: this may be inside free(),
	 * with who knows what lock in hand. */
	if (pending_n < 8) {
		struct overrun *o = &pending[pending_n++];

		o->size = asked[u];
		o->at = (uintptr_t)(region + u * GRAIN);
		o->found = c;
		o->caller = caller[u];
		o->when = when;
	}
	memcpy(end, &(uint64_t){ CANARY }, 8);
	return 0;
}

static void *big_alloc_from(size_t size, size_t align, uintptr_t from)
{
	size_t n = (size + 8 + GRAIN - 1) / GRAIN, step = align > GRAIN ? align / GRAIN : 1;
	void *p = NULL;

	if (!region || size < BIG_MIN || size > BIG_MAX || align > (2UL << 20))
		return NULL;
	mutexLock(&lock);
	while (hint < units && used[hint])
		hint++;
	for (size_t u = (hint + step - 1) / step * step; u + n <= units; u += step) {
		size_t k = 0;

		while (k < n && !used[u + k])
			k++;
		if (k < n) {
			/* Past what is in the way, at the next aligned unit. */
			u = (u + k) / step * step;
			continue;
		}
		memset(&used[u], 1, n);
		length[u] = (uint32_t)n;
		canary_set(u, size, from);
		in_use += n;
		if (in_use > peak)
			peak = in_use;
		taken++;
		p = region + u * GRAIN;
		break;
	}
	if (!p)
		fell_back++;
	mutexUnlock(&lock);
	return p;
}

static size_t big_size(const void *p)
{
	return (size_t)length[((const uint8_t *)p - region) / GRAIN] * GRAIN;
}

static void big_free(void *p)
{
	size_t u = ((uint8_t *)p - region) / GRAIN;

	mutexLock(&lock);
	if (length[u]) {
		canary_ok(u, "when freed");
		memset(&used[u], 0, length[u]);
		in_use -= length[u];
		length[u] = 0;
		if (u < hint)
			hint = u;
	}
	mutexUnlock(&lock);
}

#define big_alloc(size, align) big_alloc_from(size, align, (uintptr_t)__builtin_return_address(0))

void *__wrap_malloc(size_t n)
{
	void *p = big_alloc(n, GRAIN);

	return p ? p : __real_malloc(n);
}

void *__wrap_memalign(size_t a, size_t n)
{
	void *p = big_alloc(n, a);

	return p ? p : __real_memalign(a, n);
}

void *__wrap_aligned_alloc(size_t a, size_t n)
{
	void *p = big_alloc(n, a);

	return p ? p : __real_aligned_alloc(a, n);
}

void *__wrap_calloc(size_t c, size_t n)
{
	void *p;

	if (n && c > SIZE_MAX / n)
		return NULL;
	p = big_alloc(c * n, GRAIN);
	if (!p)
		return __real_calloc(c, n);
	memset(p, 0, c * n);   /* the region's grains are used again */
	return p;
}

void __wrap_free(void *p)
{
	if (ours(p))
		big_free(p);
	else
		__real_free(p);
}

void *__wrap_realloc(void *p, size_t n)
{
	size_t old;
	void *q;

	if (!p)
		return __wrap_malloc(n);
	if (!n) {
		__wrap_free(p);
		return NULL;
	}
	if (!ours(p)) {
		if (n < BIG_MIN || !(q = big_alloc(n, GRAIN)))
			return __real_realloc(p, n);
		old = malloc_usable_size(p);
		memcpy(q, p, old < n ? old : n);
		__real_free(p);
		return q;
	}
	{
		size_t u = ((uint8_t *)p - region) / GRAIN;

		if (n + 8 <= big_size(p) && n >= BIG_MIN) {
			mutexLock(&lock);
			canary_ok(u, "when reallocated");
			canary_set(u, n, caller[u]);
			mutexUnlock(&lock);
			return p;
		}
		old = asked[u];
	}
	q = big_alloc(n, GRAIN);
	if (!q)
		q = __real_malloc(n);
	if (!q)
		return NULL;
	memcpy(q, p, old < n ? old : n);
	big_free(p);
	return q;
}

/* Every 10 s: every canary, and the guard after the region. */
void bigheap_check(void)
{
	if (!region)
		return;
	mutexLock(&lock);
	for (size_t u = 0; u < units;) {
		if (length[u]) {
			canary_ok(u, "found at a check");
			u += length[u];
		} else {
			u++;
		}
	}
	for (size_t i = 0; i < GUARD / 8; i++)
		if (((uint64_t *)(region + units * GRAIN))[i] != CANARY) {
			if (said++ < 8)
				host_log_bigheap("gx: large allocations: the guard after the region is written over at +%#lx\n",
						 (unsigned long)(i * 8));
			((uint64_t *)(region + units * GRAIN))[i] = CANARY;
		}
	{
		struct overrun seen[8];
		int n = pending_n;

		memcpy(seen, pending, sizeof(seen));
		pending_n = 0;
		mutexUnlock(&lock);
		for (int i = 0; i < n && said++ < 16; i++)
			host_log_bigheap("gx: large allocations: %lu bytes at %#lx written past their end (%s): %016lx "
					 "after them; asked from gx+%#lx\n", (unsigned long)seen[i].size,
					 (unsigned long)seen[i].at, seen[i].when, (unsigned long)seen[i].found,
					 (unsigned long)(seen[i].caller - (uintptr_t)__start__));
	}
}

/* For the report: MB in use now, at most, of the region; allocations taken
 * there so far, and the large ones that found no room and went to malloc. */
void bigheap_usage(unsigned long *now_mb, unsigned long *peak_mb, unsigned long *size_mb,
		   unsigned long *count, unsigned long *fell)
{
	*now_mb = in_use * GRAIN >> 20;
	*peak_mb = peak * GRAIN >> 20;
	*size_mb = units * GRAIN >> 20;
	*count = taken;
	*fell = fell_back;
}
