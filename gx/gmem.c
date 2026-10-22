/*
 * gmem.c - the guest's address space.
 *
 * LKL has no MMU, so mmap/munmap/mprotect/brk are ours. One arena is reserved
 * from the host and a byte per page says what is mapped there. File mappings
 * are private copies read through LKL. Executable file mappings get their
 * `svc #0` instructions patched as they are mapped, which is what lets ld.so
 * and dlopen() load libraries we never saw.
 *
 * Anonymous memory that is not code ("data": heaps, stacks) is always readable
 * and writable for the host, whatever protection the guest gives it, and is
 * committed 256 KB at a time when the guest commits pieces of a reservation.
 * The guest cannot tell: there are no signals here, so a protection it sets is
 * only ever a fault it does not want. The host can: its kernel keeps a record
 * per run of pages mapped alike, out of a store that runs out (Horizon stops
 * serving the process at about ten thousand), and an allocator that commits
 * its memory sixteen kilobytes at a time makes one run of each.
 *
 * Shared file mappings (MAP_SHARED) are views of one copy of the file, made
 * of memory the host can map at several addresses. The copy is written back
 * to the file when its last view goes, so that a later mapping finds it. On
 * a host without such memory, every view of a file is at the same address.
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include "gx.h"

/* How much address space the guest gets. Reserving costs nothing, and some
 * programs reserve a lot (Chromium's allocators take tens of gigabytes). */
#ifndef GX_ARENA_SIZE
#define GX_ARENA_SIZE (4UL << 30)
#endif
#define ARENA_MAX_PAGES (GX_ARENA_SIZE / GX_PAGE)
#define ARENA_MIN (1UL << 30)
#define BRK_SIZE (256UL << 20)
/* The largest mapping the guest gets where it lets gx choose. V8 asks for its
 * sandbox (a terabyte and a guard of 4 GB) and halves what it asks until it
 * fits: left alone, it stops at 132 GB, half the arena, and Widevine, which
 * needs 32 GB in one piece, finds none. So past 16 GB only a power of two is
 * given (Chromium's allocators ask for 16 and 32 GB, and cannot do without),
 * and V8 settles for 12 GB, which fits between the holes of the Switch. */
#define MAPPING_MAX (32UL << 30)
#define MAPPING_ODD_MAX (16UL << 30)
/* Places of 32 GB, aligned: what an allocator asking for 32 GB in one piece
 * needs (Chromium's, and Widevine's own). The Switch's arena has holes, and
 * only a few such places are whole; smaller mappings go elsewhere when they
 * can, so as not to take one. */
#define SLOT_SHIFT 35
#define MAX_SLOTS 16

#define PG_USED 0x80
#define PG_COMMITTED 0x40
#define PG_SHARED 0x20   /* a view of a shared file */
#define PG_COPY 0x10     /* the one copy of a shared file, where views cannot be told apart */
#define PG_HOLE 0x08     /* not ours: the host could not reserve it */
#define PG_PROT 0x07

#define SVC0 0xD4000001u
#define VENEER_SIZE 32
#define BRANCH_RANGE (128L << 20)
#define MAX_IMAGES 1024
/* What data is committed by, inside reservations. Large, because a host may
 * pay for every piece it is asked to map whatever its size: Horizon keeps two
 * records per piece, never merged with their neighbours, and has room for
 * about ten thousand in all; a browser with a gigabyte of data in pieces of
 * 256 KB went through them. */
#define DATA_UNIT (1UL << 20)
#define DATA_PROT (GX_PROT_READ | GX_PROT_WRITE)
#define MAX_SHARED 512
#define MAX_VIEWS 4096
#define MAX_CHUNKS 256
#define KEEP_MAX 24            /* files kept without a view before a clean-up */
#define RAMFS_MAGIC 0x858458f6L
#define CHUNK_MAX_PAGES 4096   /* 16 MB */
#define MADV_DONTNEED 4

/* An image is one non-fixed file mapping (what ld.so makes first for each
 * library) followed by the pool its veneers are taken from. */
struct image {
	uint64_t start, end;
	uint64_t pool, pool_end, pool_next;
	char path[96];   /* the file it came from, for /proc/self/maps */
};

/* The paths of open files, for the images mapped from them (gsys.c tells). */
#define MAX_FD_PATHS 1024
static char fd_paths[MAX_FD_PATHS][96];

/*
 * A piece of the host's shared memory. Hosts only map such a piece whole, and
 * may have few to give (Horizon has 80 for the whole console): a large shared
 * file has a chunk of its own, and small ones are put together in chunks of
 * the size the host suggests.
 */
struct chunk {
	uint64_t addr, size;   /* our own mapping of it; size is 0 when the slot is free */
	uint64_t used;         /* pages of it that files have */
	int handle;
	int pooled;            /* shared between files, by chunk_pages[] */
};

/* A file with shared mappings: its contents while it has some. */
struct shared {
	uint64_t dev, ino;
	uint64_t addr, size;   /* where we see all of it, to load and save it */
	struct chunk *chunk;   /* NULL: the host has no shared memory, views are at addr */
	uint64_t off;          /* where the file is in its chunk */
	int views;             /* mappings the guest has of it */
	int kept;              /* without views, but the file may be mapped again */
	int fd;                /* the file, to write the copy back */
	int own;               /* fd is an opening of our own: see is_dead() */
	int written;           /* some view was writable */
};

/* A view maps the whole chunk of its file; the guest has the part it asked
 * for. */
struct view {
	uint64_t base;         /* where the chunk is mapped for this view */
	uint64_t addr, pages;  /* the guest's part; pages is 0 when the slot is free */
	struct shared *object;
};

static struct chunk chunks[MAX_CHUNKS];
static uint8_t chunk_pages[MAX_CHUNKS][CHUNK_MAX_PAGES];
static struct shared shared[MAX_SHARED];
static struct view views[MAX_VIEWS];
static uint8_t *arena;
/*
 * What is known of each page of the arena, in leaves of LEAF_PAGES pages (4 MB
 * of addresses): its state (PG_*), and whether it is known to be zeroes and
 * was committed ahead (see discard(), mark_ahead()). A leaf that is not there
 * is all one state, uniform[], and has neither bit: the reservations of V8 and
 * PartitionAlloc, tens of GB, cost nothing. A byte per page of the arena was
 * 64 MB of the Switch's memory (and two bitmaps 16 MB more) and held the arena
 * to 256 GB, half the addresses: run 101 had one place of 32 GB in it, and
 * Oilpan found none. Read with PS(); changed by set_states() and the bits'
 * own functions only. A leaf, once made, stays: some read the table without
 * the lock (the watchdog's count of the kernel's records, a crash report),
 * and the most a browser had was some 350 (450 KB).
 */
#define LEAF_PAGES 1024
#define LEAVES (ARENA_MAX_PAGES / LEAF_PAGES)
struct pleaf {
	uint8_t state[LEAF_PAGES];
	uint8_t discarded[LEAF_PAGES / 8];
	uint8_t ahead[LEAF_PAGES / 8];
};
static struct pleaf *pleaves[LEAVES];
static uint8_t uniform[LEAVES];
/*
 * And a copy of each leaf, apart, with a sum of it kept as it changes: run
 * 120 died on compiled code whose pages' states in the table were bytes no
 * state is (8f dc 46 13 cc 4a be cf 00..., twice), written over by something
 * that is not gx's own. Every 30 s (gmem_report()) the leaves are held up
 * to their copies: the one that does not match the sum was written over,
 * which is said, and put right from the other.
 */
static struct pleaf *pshadow[LEAVES];
static uint64_t psum[LEAVES];
static uint64_t table_overwrites;

/* Byte off of leaf i (the leaf as bytes: state, discarded, ahead) to v, in
 * the leaf, its copy and its sum. */
static inline void leaf_put(uint64_t i, size_t off, uint8_t v)
{
	uint8_t *b = (uint8_t *)pleaves[i], *c = (uint8_t *)pshadow[i];

	psum[i] += ((uint64_t)v - b[off]) * (off + 1);
	b[off] = c[off] = v;
}

static uint64_t leaf_sum(const struct pleaf *l)
{
	const uint8_t *b = (const uint8_t *)l;
	uint64_t sum = 0;

	for (size_t off = 0; off < sizeof(*l); off++)
		sum += (uint64_t)b[off] * (off + 1);
	return sum;
}
static uint64_t leaves_now, leaves_peak;   /* for the report */
/*
 * The leaves and their copies come out of a block taken when gx starts and
 * never given back: runs 120 and 127 found 16 bytes of a leaf written over
 * (8fdc4613cc4abecf 0..., 00000000 ffffffff 0...), the shape of what the GPU
 * writes back (a fence's or a query's report), as if into memory that was
 * freed and then given to the leaf. Memory nothing had before cannot be
 * written to late. Past LEAF_RESERVE, from the heap as before.
 */
#define LEAF_RESERVE 1024
static struct pleaf *leaf_reserve;
static uint64_t leaf_reserve_used;

static struct pleaf *leaf_alloc(void)
{
	static int said;

	if (leaf_reserve && leaf_reserve_used < 2 * LEAF_RESERVE)
		return &leaf_reserve[leaf_reserve_used++];
	if (!said++)
		host_log("gx: the pages' table has used its reserve: leaves from the heap now\n");
	return calloc(1, sizeof(struct pleaf));
}
static uint64_t maps_generation;   /* see gmem_maps_text() */

static inline uint8_t PS(uint64_t p)
{
	const struct pleaf *l = pleaves[p / LEAF_PAGES];

	return l ? l->state[p % LEAF_PAGES] : uniform[p / LEAF_PAGES];
}

/* The leaf of page p, made if it is not there. */
static struct pleaf *leaf_for(uint64_t p)
{
	uint64_t i = p / LEAF_PAGES;
	struct pleaf *l = pleaves[i];

	if (l)
		return l;
	l = leaf_alloc();
	pshadow[i] = leaf_alloc();
	if (!l || !pshadow[i]) {
		host_log("gx: no memory for the state of the guest's pages\n");
		abort();
	}
	memset(l->state, uniform[i], LEAF_PAGES);
	memcpy(pshadow[i], l, sizeof(*l));
	psum[i] = leaf_sum(l);
	pleaves[i] = l;
	if (++leaves_now > leaves_peak)
		leaves_peak = leaves_now;
	return l;
}

/* Slots of 32 GB (see SLOT_SHIFT): whether each is not all in the arena or
 * has a hole (for good), and how many of its pages are used now. A slot is
 * whole again when its last page goes: run 74's browser had two places of
 * 32 GB, made a reservation of 32 GB it let go of at once (as on the PC),
 * and the place stayed taken for good, V8 put its sandbox there, and
 * Widevine found none. */
static uint8_t slot_unusable[MAX_SLOTS];
static uint64_t slot_pages[MAX_SLOTS];
static void count_slot_pages(uint64_t first, uint8_t state, uint64_t n);

static void set_states(uint64_t first, uint8_t state, uint64_t n)
{
	if (!n)
		return;
	maps_generation++;
	count_slot_pages(first, state, n);
	for (uint64_t p = first, end = first + n; p < end;) {
		uint64_t i = p / LEAF_PAGES, from = i * LEAF_PAGES, to = from + LEAF_PAGES < end ? from + LEAF_PAGES : end;

		if (!pleaves[i] && uniform[i] == state) {
			p = to;
			continue;
		}
		if (p == from && to == from + LEAF_PAGES && !pleaves[i]) {
			uniform[i] = state;
			p = to;
			continue;
		}
		leaf_for(p);
		for (uint64_t q = p; q < to; q++)
			leaf_put(i, offsetof(struct pleaf, state) + (q - from), state);
		p = to;
	}
}
/* The pages of data the guest has made inaccessible and given up (madvise,
 * or found zero when made inaccessible): known to be zeroes, they go back to
 * the host in runs (give_back_units()), and come back as zeroes. And among
 * them, the pages committed ahead with a unit (commit_data()) that the guest
 * has never named in any call: zeroes too, but about to be asked for, so not
 * given back with the others (run 78: the pieces given back and committed
 * again, and the kernel's records with them), only when memory runs low
 * (reclaim()). */
static uint64_t ahead_pages;
static int disc(uint64_t p);
static int ahd(uint64_t p);
static int bit(const uint8_t *map, uint64_t i);
/* For the report: data committed and inaccessible (given up by the guest:
 * PG_USED | PG_COMMITTED and nothing else), and how much of it is known to be
 * zeroes (page_discarded), kept as the states change rather than counted over
 * the arena at each report (run 78: 80-540 ms a report, PS() read
 * whole). */
static uint64_t given_up_kept_pages, given_up_zeroed_pages;
static uint64_t arena_size;    /* what the host could reserve */
static uint64_t search_hint;
static struct image images[MAX_IMAGES];
/* GX_TOUCH (see touch_track()): a page mapped from a file, not touched yet,
 * and by image (the last: none) the pages mapped and touched. */
static struct image *image_of(uint64_t addr);
static uint8_t *touch_bits;
static uint64_t touch_mapped[MAX_IMAGES + 1], touch_seen[MAX_IMAGES + 1], touch_strays;
static uint64_t touch_by[3];   /* touched by: a fault, mprotect, madvise */
static int touch_cause;
/* Who touched, by the pc of the fault (a table of 4096, by hash). */
#define TOUCH_PCS 4096
static struct { uint64_t pc, lr, up[3], n; int said; } touch_pcs[TOUCH_PCS];
uint64_t gmem_touch_fp;   /* the frame pointer of the fault, from the host (PC) */
static uint64_t touch_pcs_other;
static uint64_t brk_start, brk_cur;
static struct host_lock *lock;

static inline uint64_t page_of(uint64_t addr) { return (addr - (uint64_t)arena) / GX_PAGE; }
static inline int in_arena(uint64_t addr, uint64_t len)
{
	return addr >= (uint64_t)arena && len <= arena_size &&
	       addr - (uint64_t)arena <= arena_size - len;
}

/* The first slot is the one the arena starts in. */
static int slot_of(uint64_t addr)
{
	return (int)((addr >> SLOT_SHIFT) - ((uint64_t)arena >> SLOT_SHIFT));
}

static uint64_t slot_start(int i)
{
	return (((uint64_t)arena >> SLOT_SHIFT) + i) << SLOT_SHIFT;
}

static int slot_whole(int i)
{
	return i >= 0 && i < MAX_SLOTS && !slot_unusable[i] && !slot_pages[i];
}

/* Pages [first, first+n) about to be state: the used pages of each slot
 * they are in, counted (holes are not: they make a slot unusable), and the
 * report's counts of what is given up among them. */
static void count_slot_pages(uint64_t first, uint8_t state, uint64_t n)
{
	int now = (state & PG_USED) && !(state & PG_HOLE);
	int kept_now = state == (PG_USED | PG_COMMITTED);
	int64_t kept = 0, zeroed = 0;

	if (!arena)
		return;
	for (uint64_t p = first, end = first + n; p < end;) {
		int i = slot_of((uint64_t)arena + p * GX_PAGE);
		uint64_t stop = (slot_start(i + 1) - (uint64_t)arena) / GX_PAGE, was = 0;

		if (stop > end)
			stop = end;
		for (uint64_t q = p; q < stop;) {
			uint64_t l = q / LEAF_PAGES, e = (l + 1) * LEAF_PAGES < stop ? (l + 1) * LEAF_PAGES : stop;

			if (!pleaves[l]) {
				/* A leaf all one state, without bits: at once (V8
				 * reserves 32 GB, eight million pages). */
				uint8_t u = uniform[l];

				was += (u & (PG_USED | PG_HOLE)) == PG_USED ? e - q : 0;
				if ((u == (PG_USED | PG_COMMITTED)) != kept_now)
					kept += kept_now ? (int64_t)(e - q) : -(int64_t)(e - q);
				q = e;
				continue;
			}
			for (; q < e; q++) {
				was += (PS(q) & (PG_USED | PG_HOLE)) == PG_USED;
				if ((PS(q) == (PG_USED | PG_COMMITTED)) != kept_now) {
					kept += kept_now ? 1 : -1;
					if (disc(q))
						zeroed += kept_now ? 1 : -1;
				}
			}
		}
		if (i >= 0 && i < MAX_SLOTS)
			slot_pages[i] += (now ? stop - p : 0) - was;
		p = stop;
	}
	given_up_kept_pages += kept;
	given_up_zeroed_pages += zeroed;
}

/* The first whole slot that [addr, addr+len) touches, or -1. */
static int whole_slot_in(uint64_t addr, uint64_t len)
{
	for (int i = slot_of(addr); i <= slot_of(addr + len - 1); i++)
		if (slot_whole(i))
			return i;
	return -1;
}

/* Whether any of the n pages from first is a hole. */
static int any_hole(uint64_t first, uint64_t n)
{
	for (uint64_t p = first; p < first + n;) {
		if (!pleaves[p / LEAF_PAGES]) {
			if (uniform[p / LEAF_PAGES] == (PG_USED | PG_HOLE))
				return 1;
			p = (p / LEAF_PAGES + 1) * LEAF_PAGES;
			continue;
		}
		if (PS(p) == (PG_USED | PG_HOLE))
			return 1;
		p++;
	}
	return 0;
}

int gmem_init(void)
{
	size_t size = GX_ARENA_SIZE;

	leaf_reserve = calloc(2 * LEAF_RESERVE, sizeof(struct pleaf));

	/* As much as asked for if the host has it, less otherwise: programs
	 * that reserve a lot will find out. */
	arena = host_reserve(&size);
	arena_size = GX_PAGE_DOWN(size);
	void *hole;

	if (!arena || arena_size < ARENA_MIN || arena_size > GX_ARENA_SIZE)
		return -1;
	for (int i = 0; host_reserved_hole(i, &hole, &size); i++) {
		uint64_t from = GX_PAGE_DOWN(hole), to = GX_PAGE_UP((uint64_t)hole + size);

		if (in_arena(from, to - from))
			set_states(page_of(from), PG_USED | PG_HOLE, (to - from) / GX_PAGE);
	}
	for (int i = 0; i < MAX_SLOTS; i++) {
		uint64_t from = slot_start(i), len = 1UL << SLOT_SHIFT;

		slot_unusable[i] = !in_arena(from, len) ||
				   any_hole(page_of(from), len / GX_PAGE);
	}
	lock = host_lock_new();
	if (getenv("GX_TOUCH"))
		touch_bits = calloc(arena_size / GX_PAGE / 8 + 1, 1);
	return 0;
}

/* Finds free pages at an address that is a multiple of align bytes: if it can,
 * not in a whole slot unless it is one that is asked for. */
static uint64_t find_free_aligned(uint64_t pages, uint64_t align)
{
	int spare = align < (1UL << SLOT_SHIFT);

	for (int pass = 0; pass < 2 + 2 * spare; pass++) {
		int keep_slots = spare && pass < 2;
		uint64_t addr = (uint64_t)arena + (pass % 2 ? 0 : search_hint) * GX_PAGE;

		for (;;) {
			uint64_t first, p;
			int slot;

			addr = (addr + align - 1) & ~(align - 1);
			first = page_of(addr);
			if (first >= (arena_size / GX_PAGE) || pages > (arena_size / GX_PAGE) - first)
				break;
			if (keep_slots && (slot = whole_slot_in(addr, pages * GX_PAGE)) >= 0) {
				addr = slot_start(slot + 1);
				continue;
			}
			for (p = first; p < first + pages && !(PS(p) & PG_USED); p++)
				;
			if (p == first + pages) {
				if (align == GX_PAGE && keep_slots)
					search_hint = p;
				if (spare && !keep_slots && whole_slot_in(addr, pages * GX_PAGE) >= 0) {
					int left = -1;   /* this one is about to be taken */

					for (int i = 0; i < MAX_SLOTS; i++)
						left += slot_whole(i);
					host_log("gx: %lu MB of addresses found room only in a place of 32 GB: "
						 "%d such places left\n", (unsigned long)(pages * GX_PAGE >> 20), left);
				}
				return addr;
			}
			addr = (uint64_t)arena + (p + 1) * GX_PAGE;
		}
	}
	return 0;
}

/* When a large mapping finds no room: how full the arena is, a character per
 * 4 GB of it from its start (. empty, 1 to 9 tenths used, # full, x holes). */
static void report_no_room(uint64_t size)
{
	static int said;
	char map[160];
	uint64_t per = (4UL << 30) / GX_PAGE, pages = arena_size / GX_PAGE, used_all = 0;
	int n = 0;

	if (said++ >= 8)
		return;
	for (uint64_t from = 0; from < pages && n < (int)sizeof(map) - 1; from += per) {
		uint64_t used = 0, holes = 0, to = from + per < pages ? from + per : pages;

		for (uint64_t p = from; p < to; p++) {
			used += !!(PS(p) & PG_USED);
			holes += !!(PS(p) & PG_HOLE);
		}
		used_all += used;
		map[n++] = holes ? 'x' : !used ? '.' : used == to - from ? '#' : '0' + used * 10 / (to - from);
	}
	map[n] = 0;
	host_log("gx: no room for %lu MB of addresses: %lu of %lu GB used, arena at %p\n"
		 "gx:   [%s]\n", (unsigned long)(size >> 20),
		 (unsigned long)(used_all * GX_PAGE >> 30), (unsigned long)(arena_size >> 30),
		 (void *)arena, map);
}

static uint64_t find_free(uint64_t pages)
{
	return find_free_aligned(pages, GX_PAGE);
}

/* Large anonymous mappings are given the alignment of their size: allocators
 * that need aligned memory (glibc's arenas, PartitionAlloc's pools of tens of
 * gigabytes) otherwise map twice as much to cut an aligned piece out of it,
 * which the arena may not have. A size that is not a power of two is given
 * the largest power of two it is a multiple of: V8's sandbox of 8 GB and its
 * guard of 4 GB need 4 GB, and on 8 GB they have fewer places to go outside
 * the slots of 32 GB, which Widevine needs one of. */
static uint64_t find_free_anonymous(uint64_t size)
{
	uint64_t align = GX_PAGE;

	if (size >= (2UL << 20))
		while (align * 2 <= size && !(size & (align * 2 - 1)) && align < (32UL << 30))
			align *= 2;
	return find_free_aligned(size / GX_PAGE, align);
}

/* What a host that commits for real has to find: pages committed now and at
 * most, and how far into the arena the guest got. */
static uint64_t committed_pages, committed_peak, top_page;
static int chunk_count, chunk_peak;   /* pieces of the host's shared memory */
static uint64_t wx_to_write, wx_to_exec, wx_read_waits, wx_read_turned;   /* see gmem_fault() */
static uint64_t wx_discards_kept, wx_discards_kept_pages;   /* see gmem_madvise() */
static uint64_t pages_given_back;   /* see give_back_units() */
static uint64_t fixed_kept, fixed_kept_pages;   /* see keep_over_data() */
static uint64_t lazy_commits, lazy_committed_pages;   /* see commit_lazy() */
static uint64_t file_loads, file_loaded_pages, file_load_ns, file_load_worst_ns, file_lazy_pages;   /* see map_file_lazily() */
static uint64_t pages_reclaimed, reclaims, reclaimed_at_committed;   /* see reclaim() */

uint64_t gmem_committed_pages(void) { return committed_pages; }

static void count_committed(int64_t pages, uint64_t last_page)
{
	committed_pages += pages;
	if (committed_pages > committed_peak)
		committed_peak = committed_pages;
	if (last_page > top_page)
		top_page = last_page;
}

/* For the report: how often the map was asked for, and the longest it took
 * (lock in hand: every change to the memory waits meanwhile). */
static uint64_t maps_reads, maps_worst_ns, maps_ns, maps_cached;
/* What the map last said, and of what (see gmem_maps_text()): every change
 * to the pages or the images makes a new generation. */
static uint64_t maps_cache_generation;
static char *maps_cache;
static size_t maps_cache_len;

/* The lock over all of this, timed for the report: how long each kind of
 * call held it, the longest hold, and how long threads waited for it. Every
 * thread that touches memory goes through it, the turns of compiled code
 * (gmem_fault()) included. Counted lock in hand; reset at each report. */
enum { LOCK_FAULT, LOCK_MMAP, LOCK_MUNMAP, LOCK_MPROTECT, LOCK_MADVISE, LOCK_MAPS, LOCK_BRK, LOCK_OTHER,
       LOCK_KINDS };
static const char *const lock_kind_names[LOCK_KINDS] = {
	"turns", "mmap", "munmap", "mprotect", "madvise", "maps", "brk", "other",
};
static uint64_t held_ns[LOCK_KINDS], held_worst_ns, held_worst_ran_ns, waited_ns, waited_worst_ns;
static int held_worst_kind, held_worst_ran_known, holder;
static uint64_t held_since, held_cpu_since;
static int held_cpu_known;
static uint64_t holder_thread;   /* host_thread_self() of the holder, 0 while nobody holds it */
static uint64_t turns_counted, turns_ns, turns_worst_ns;   /* see gmem_fault() */

/* The guest thread this is, by the host's name for it; NULL for the host's
 * own threads. A walk of the table, so only when there is something to
 * charge. */
static struct gx_thread *this_thread(void)
{
	uint64_t id = host_thread_self();

	for (int i = 0; i < GX_MAX_THREADS; i++)
		if (gx_tp_tab[i].guest_tp != ~0UL && gx_tp_tab[i].thread && gx_tp_tab[i].thread->host_id == id)
			return gx_tp_tab[i].thread;
	return NULL;
}

static void mem_lock(int kind)
{
	uint64_t asked = host_now_ns();

	host_lock_acquire(lock);
	/* Held above the time-sliced guest: a holder left waiting for its
	 * slice held every thread that touches memory (run 69: a turn of 149
	 * ms; run 73: an mmap held 102 ms, run 3.4 of it). The turns of
	 * compiled code at the host's work's priority, being short (0.1-0.2
	 * ms); the rest only level with what draws, being sometimes long
	 * work (run 70: 85-516 ms), which at the work's priority took the
	 * cores from the video's threads (pauses up to 1.8 s). */
	host_hold_begin(kind == LOCK_FAULT);
	held_since = host_now_ns();
	/* The holder's own time, to tell a long hold that ran from one that
	 * waited: not for the turns of compiled code, short and many (run
	 * 78: 1,500 in 10 s), for which the host's call costs as much as
	 * the turn. */
	held_cpu_known = kind != LOCK_FAULT;
	held_cpu_since = held_cpu_known ? host_thread_cpu_ns(host_thread_self()) : 0;
	holder_thread = host_thread_self();
	waited_ns += held_since - asked;
	if (held_since - asked > waited_worst_ns)
		waited_worst_ns = held_since - asked;
	if (held_since - asked > 50000) {   /* charged to the thread, past 50 us */
		struct gx_thread *t = this_thread();

		if (t)
			t->lock_wait_ns += held_since - asked;
	}
	holder = kind;
}

static void mem_unlock(void)
{
	uint64_t held = host_now_ns() - held_since;

	held_ns[holder] += held;
	if (held > held_worst_ns) {
		/* And how much of it the holder ran: the rest it waited, for a
		 * core or for the host. */
		held_worst_ns = held;
		held_worst_ran_known = held_cpu_known;
		held_worst_ran_ns = held_cpu_known ? host_thread_cpu_ns(host_thread_self()) - held_cpu_since : 0;
		held_worst_kind = holder;
	}
	holder_thread = 0;
	host_lock_release(lock);
	host_hold_end();
}

/* Milliseconds with a tenth, for the report. */
#define MS(ns) (unsigned long)((ns) / 1000000), (unsigned long)((ns) / 100000 % 10)

static void report_touch(void)
{
	uint64_t mapped = 0, seen = 0;
	int order[MAX_IMAGES + 1], n = 0;

	for (int i = 0; i <= MAX_IMAGES; i++) {
		mapped += touch_mapped[i];
		seen += touch_seen[i];
		if (touch_mapped[i] >= 256)
			order[n++] = i;
	}
	host_log("gx: touch: %lu MB of files mapped, %lu MB touched so far (by an access %lu, mprotect %lu, madvise "
		 "%lu MB; %lu pages opened outside the count)\n", (unsigned long)(mapped >> 8), (unsigned long)(seen >> 8),
		 (unsigned long)(touch_by[0] >> 8), (unsigned long)(touch_by[1] >> 8), (unsigned long)(touch_by[2] >> 8),
		 (unsigned long)touch_strays);
	for (int r = 0; r < 8; r++) {
		int best = -1;
		struct image *img;

		for (int i = 0; i < TOUCH_PCS; i++)
			if (touch_pcs[i].n && !touch_pcs[i].said && (best < 0 || touch_pcs[i].n > touch_pcs[best].n))
				best = i;
		if (best < 0 || touch_pcs[best].n < 16)
			break;
		img = image_of(touch_pcs[best].pc);
		{
			struct image *by = image_of(touch_pcs[best].lr);

			host_log("gx: touch:   pc %#lx (%s+%#lx), last lr %s+%#lx: %lu pages\n",
				 (unsigned long)touch_pcs[best].pc,
				 img ? (img->path[0] ? img->path : "image") : "not an image",
				 (unsigned long)(img ? touch_pcs[best].pc - img->start : 0),
				 by ? (by->path[0] ? by->path : "image") : "not an image",
				 (unsigned long)(by ? touch_pcs[best].lr - by->start : touch_pcs[best].lr),
				 (unsigned long)touch_pcs[best].n);
			for (int k = 0; k < 3 && touch_pcs[best].up[k]; k++) {
				struct image *up = image_of(touch_pcs[best].up[k]);

				host_log("gx: touch:     from %s+%#lx\n", up ? (up->path[0] ? up->path : "image") : "?",
					 (unsigned long)(up ? touch_pcs[best].up[k] - up->start : touch_pcs[best].up[k]));
			}
		}
		touch_pcs[best].said = 1;
	}
	for (int i = 0; i < TOUCH_PCS; i++)
		touch_pcs[i].said = 0;
	host_log("gx: touch:   other pcs: %lu pages\n", (unsigned long)touch_pcs_other);
	for (int k = 0; k < n && k < 12; k++) {
		int best = k;

		for (int j = k + 1; j < n; j++)
			if (touch_mapped[order[j]] > touch_mapped[order[best]])
				best = j;
		int t = order[k];

		order[k] = order[best];
		order[best] = t;
		host_log("gx: touch:   %s: %lu of %lu MB\n",
			 order[k] == MAX_IMAGES ? "(no image)" : images[order[k]].path[0] ? images[order[k]].path : "?",
			 (unsigned long)(touch_seen[order[k]] >> 8), (unsigned long)(touch_mapped[order[k]] >> 8));
	}
}

/* The leaves against their copies (see pshadow), under the lock. */
static void check_table(void)
{
	host_lock_acquire(lock);
	for (uint64_t i = 0; i < LEAVES; i++) {
		struct pleaf *l = pleaves[i], *c = pshadow[i];
		const uint8_t *bad, *good;
		size_t first = 0, last = 0;
		char was[100], now[100];
		int leaf_bad;

		if (!l || !memcmp(l, c, sizeof(*l)))
			continue;
		leaf_bad = leaf_sum(c) == psum[i];
		bad = (const uint8_t *)(leaf_bad ? l : c);
		good = (const uint8_t *)(leaf_bad ? c : l);
		while (first < sizeof(*l) && bad[first] == good[first])
			first++;
		for (last = sizeof(*l); last > first && bad[last - 1] == good[last - 1]; last--)
			;
		was[0] = now[0] = 0;
		for (size_t k = first; k < last && k < first + 32; k++) {
			snprintf(was + strlen(was), sizeof(was) - strlen(was), "%02x", good[k]);
			snprintf(now + strlen(now), sizeof(now) - strlen(now), "%02x", bad[k]);
		}
		if (table_overwrites++ < 20)
			host_log("gx: the pages' table was written over: %s of %#lx, bytes %zu-%zu (pages %#lx-), at %p; "
				 "was %s, now %s%s\n", leaf_bad ? "the leaf" : "the copy",
				 (unsigned long)((uint64_t)arena + i * LEAF_PAGES * GX_PAGE), first, last - 1,
				 (unsigned long)((uint64_t)arena + (i * LEAF_PAGES + (first < LEAF_PAGES ? first : 0)) * GX_PAGE),
				 (void *)(bad + first), was, now, leaf_sum(l) != psum[i] && leaf_sum(c) != psum[i] ?
				 " (and neither matches: both kept as they are)" : "");
		if (leaf_bad)
			memcpy(l, c, sizeof(*l));
		else if (leaf_sum(l) == psum[i])
			memcpy(c, l, sizeof(*l));
	}
	host_lock_release(lock);
}

void gmem_report(void)
{
	check_table();
	if (touch_bits) {
		host_lock_acquire(lock);
		report_touch();
		host_lock_release(lock);
	}
	uint64_t held[LOCK_KINDS], held_all = 0, held_worst, worst_ran, waited, waited_worst, turns, t_ns, t_worst, m_ns;
	uint64_t m_reads, m_worst, m_cached, r_waits, r_turned;
	int worst_kind, worst_ran_known;
	char by[160], ran[48];
	size_t n = 0;

	/* What the lock counted since the last report, taken and cleared
	 * under it (and not counted: this is the report's own). */
	host_lock_acquire(lock);
	memcpy(held, held_ns, sizeof(held));
	memset(held_ns, 0, sizeof(held_ns));
	held_worst = held_worst_ns;
	worst_ran = held_worst_ran_ns;
	worst_ran_known = held_worst_ran_known;
	worst_kind = held_worst_kind;
	waited = waited_ns;
	waited_worst = waited_worst_ns;
	turns = turns_counted;
	t_ns = turns_ns;
	t_worst = turns_worst_ns;
	m_reads = maps_reads;
	m_cached = maps_cached;
	m_worst = maps_worst_ns;
	m_ns = maps_ns;
	r_waits = wx_read_waits;
	r_turned = wx_read_turned;
	held_worst_ns = waited_ns = waited_worst_ns = turns_counted = turns_ns = turns_worst_ns = 0;
	maps_reads = maps_worst_ns = maps_ns = maps_cached = 0;
	host_lock_release(lock);

	by[0] = 0;
	for (int k = 0; k < LOCK_KINDS; k++) {
		held_all += held[k];
		if (held[k] >= 1000000 && n < sizeof(by))
			n += snprintf(by + n, sizeof(by) - n, "%s%s %lu", n ? ", " : "", lock_kind_names[k],
				      (unsigned long)(held[k] / 1000000));
	}
	if (worst_ran_known)
		snprintf(ran, sizeof(ran), "ran %lu.%lu ms of it", MS(worst_ran));
	else
		snprintf(ran, sizeof(ran), "a turn: not timed");
	host_log("gx: guest memory: %lu MB committed at most, %lu MB at exit, %lu MB of addresses, "
		 "%d pieces of shared memory at most; its lock held %lu.%lu ms (%s), the longest %lu.%lu ms "
		 "by %s (%s), waited for %lu.%lu ms in all, %lu.%lu ms at most\n",
		 (unsigned long)(committed_peak >> 8), (unsigned long)(committed_pages >> 8),
		 (unsigned long)(top_page >> 8), chunk_peak, MS(held_all), by[0] ? by : "-", MS(held_worst),
		 lock_kind_names[worst_kind], ran, MS(waited), MS(waited_worst));
	/* The rest only when it changed: lines cost, on the card. */
	{
		static int places_said = -1;
		int places = 0;

		for (int i = 0; i < MAX_SLOTS; i++)
			places += slot_whole(i);
		if (places != places_said)
			host_log("gx: %d places of 32 GB free (Widevine needs one)\n", places);
		places_said = places;
	}
	{
		static uint64_t said[7];
		uint64_t now[7] = { pages_given_back >> 8, pages_reclaimed >> 8, reclaims,
				    given_up_kept_pages >> 8, given_up_zeroed_pages >> 8, ahead_pages >> 8,
				    fixed_kept };

		if (memcmp(said, now, sizeof(now)))
			host_log("gx: %lu MB of data given back, %lu MB more when memory ran low (%lu times); %lu MB "
				 "committed and inaccessible, %lu MB of them known to be zeroes, %lu MB committed "
				 "ahead and never asked for; %lu mappings of nothing over data kept as data (%lu MB "
				 "zeroed)\n",
				 (unsigned long)now[0], (unsigned long)now[1], (unsigned long)now[2],
				 (unsigned long)now[3], (unsigned long)now[4], (unsigned long)now[5],
				 (unsigned long)now[6], (unsigned long)(fixed_kept_pages >> 8));
		memcpy(said, now, sizeof(now));
	}
	{
		static uint64_t said;
		uint64_t ns = file_load_ns, worst = file_load_worst_ns;

		if (file_loads != said)
			host_log("gx: files: %lu pieces read when first touched, %lu of %lu MB mapped so; %lu.%lu ms in all, "
				 "%lu.%lu ms at most\n", (unsigned long)file_loads, (unsigned long)(file_loaded_pages >> 8),
				 (unsigned long)(file_lazy_pages >> 8), MS(ns), MS(worst));
		said = file_loads;
	}
	{
		static uint64_t said;

		if (lazy_commits != said)
			host_log("gx: stacks: %lu times a piece committed when first used, %lu MB in all\n",
				 (unsigned long)lazy_commits, (unsigned long)(lazy_committed_pages >> 8));
		said = lazy_commits;
	}
	if (gx_diag && (turns || r_waits))
		host_log("gx: compiled code: made writable %lu times, executable %lu times; %lu turns since the "
			 "last report, %lu.%lu ms in all, %lu.%lu ms at most (lock in hand); %lu reads waited "
			 "for a turn, %lu were turned after all; %lu small discards kept (%lu MB)\n",
			 (unsigned long)wx_to_write, (unsigned long)wx_to_exec, (unsigned long)turns, MS(t_ns),
			 MS(t_worst), (unsigned long)r_waits, (unsigned long)r_turned,
			 (unsigned long)wx_discards_kept, (unsigned long)(wx_discards_kept_pages >> 8));
	{
		static uint64_t said;

		if (gx_diag && leaves_peak != said)
			host_log("gx: the pages' table: %lu leaves now (%lu KB), %lu at most\n", (unsigned long)leaves_now,
				 (unsigned long)(leaves_now * sizeof(struct pleaf) >> 10), (unsigned long)leaves_peak);
		said = leaves_peak;
	}
	if (gx_diag && m_reads)
		host_log("gx: memory map: read %lu times (%lu from the last text), the longest took %lu.%lu ms, "
			 "%lu.%lu ms in all\n", (unsigned long)m_reads, (unsigned long)m_cached, MS(m_worst),
			 MS(m_ns));
	/* The page's thread: what of its time went to the guest's memory,
	 * the user's wait being its time. Only when it lost something. */
	for (int i = 0; i < GX_MAX_THREADS; i++) {
		struct gx_thread *t = gx_tp_tab[i].thread;

		if (gx_tp_tab[i].guest_tp == ~0UL || !t || strcmp(t->name, "Chrome_InProcRe"))
			continue;
		if (gx_diag && (t->lock_wait_ns != t->reported_lock_wait_ns || t->turns != t->reported_turns))
			host_log("gx: the page's thread waited %lu.%lu ms for the memory lock and spent %lu.%lu ms in "
				 "%lu turns of compiled code since the last report (the longest %lu.%lu ms)\n",
				 MS(t->lock_wait_ns - t->reported_lock_wait_ns), MS(t->turn_ns - t->reported_turn_ns),
				 (unsigned long)(t->turns - t->reported_turns), MS(t->turn_worst_ns));
		t->reported_lock_wait_ns = t->lock_wait_ns;
		t->reported_turn_ns = t->turn_ns;
		t->reported_turns = t->turns;
		t->turn_worst_ns = 0;
		break;
	}
}

static int bit(const uint8_t *map, uint64_t i) { return map[i / 8] >> (i % 8) & 1; }
static void set_bit(uint8_t *map, uint64_t i) { map[i / 8] |= 1 << (i % 8); }
static void clear_bit(uint8_t *map, uint64_t i) { map[i / 8] &= ~(1 << (i % 8)); }
/* A bit of page p's leaf, in the bitmap at off in the leaf (discarded, ahead). */
static void leaf_bit(uint64_t p, size_t off, int on)
{
	uint64_t i = p / LEAF_PAGES, k = p % LEAF_PAGES;
	uint8_t *b;

	leaf_for(p);
	b = (uint8_t *)pleaves[i] + off + k / 8;
	leaf_put(i, off + k / 8, on ? (uint8_t)(*b | 1 << (k % 8)) : (uint8_t)(*b & ~(1 << (k % 8))));
}
/* The two bits of page p (see struct pleaf). */
static int disc(uint64_t p)
{
	const struct pleaf *l = pleaves[p / LEAF_PAGES];

	return l && bit(l->discarded, p % LEAF_PAGES);
}

static int ahd(uint64_t p)
{
	const struct pleaf *l = pleaves[p / LEAF_PAGES];

	return l && bit(l->ahead, p % LEAF_PAGES);
}

/* The guest's page p is known to be zeroes (given up), or no longer: the only
 * ways to page_discarded, for the report's count of such pages among the
 * committed and inaccessible (given_up_zeroed_pages) to follow. */
static void discard(uint64_t p)
{
	if (!disc(p)) {
		leaf_bit(p, offsetof(struct pleaf, discarded), 1);
		given_up_zeroed_pages += PS(p) == (PG_USED | PG_COMMITTED);
	}
}

static void undiscard(uint64_t p)
{
	if (disc(p)) {
		leaf_bit(p, offsetof(struct pleaf, discarded), 0);
		given_up_zeroed_pages -= PS(p) == (PG_USED | PG_COMMITTED);
	}
}

/* Page p was committed ahead of the guest's asking, or the guest has now
 * named it (in an mprotect, madvise, munmap: it is its own then). */
static void mark_ahead(uint64_t p)
{
	if (!ahd(p)) {
		leaf_bit(p, offsetof(struct pleaf, ahead), 1);
		ahead_pages++;
	}
}

static void unmark_ahead(uint64_t p)
{
	if (ahd(p)) {
		leaf_bit(p, offsetof(struct pleaf, ahead), 0);
		ahead_pages--;
	}
}

/* Whether the guest's page p is all zeroes. */
static int page_is_zero(uint64_t p)
{
	const uint64_t *w = (const uint64_t *)(arena + p * GX_PAGE);

	for (size_t i = 0; i < GX_PAGE / sizeof(*w); i += 4)
		if (w[i] | w[i + 1] | w[i + 2] | w[i + 3])
			return 0;
	return 1;
}

static void give_back_units(uint64_t first, uint64_t n);

/* Pages that are something new: not given up, and a unit they are part of
 * no longer what the host was given in one piece. */
static void renew_pages(uint64_t first, uint64_t n)
{
	for (uint64_t p = first; p < first + n; p++) {
		undiscard(p);
		unmark_ahead(p);
	}
}

/*
 * Code given up: what release() was asked to let go of while some of it was
 * code (or writable and executable by turns), and the syscall that asked.
 * The last few are kept, and said only when a thread jumps where code no
 * longer is (gmem_report_code_given_up()).
 */
#define GIVEN_UP_MAX 256
static struct given_up {
	uint64_t addr, len, pc, lr;
	int tid;
	uint8_t state;   /* of its first page of code, before */
	char op;         /* 'u' munmap, 'm' mmap (over it, when fixed), 'p' an image's pool, 'g' gx */
	char name[16];
} given_up[GIVEN_UP_MAX];
static uint64_t given_up_count;
static const struct gx_frame *caller;   /* lock in hand: the syscall at work, NULL for gx's own */
static char caller_op = 'g';

static int is_wx(uint8_t state);

static void note_given_up(uint64_t addr, uint64_t len, uint8_t state)
{
	struct given_up *g = &given_up[given_up_count++ % GIVEN_UP_MAX];

	memset(g, 0, sizeof(*g));
	g->addr = addr;
	g->len = len;
	g->state = state;
	g->op = caller ? caller_op : 'g';
	if (caller) {
		const struct gx_thread *t = (const struct gx_thread *)caller->ctx;

		g->pc = caller->exit;
		g->lr = caller->x30;
		g->tid = t ? t->tid : 0;
		if (t)
			memcpy(g->name, t->name, sizeof(g->name));
	}
}

/*
 * Large mappings and what is let go of: each mmap of 16 MB or more and each
 * one refused, and each release() of 1 MB or more, with the syscall that
 * asked. Said only when a thread faults where the guest has nothing
 * (gmem_report_mappings()): run 163 wrote the first page of compiled code
 * after V8's builtins into addresses gx did not have as the guest's.
 */
#define MAP_NOTES_MAX 256
static struct map_note {
	uint64_t addr, len, hint, pc, lr;
	long ret;
	int tid;
	char op;         /* 'm' mmap, 'r' release by: 'u' munmap, 'f' a fixed mmap, 'p' an image's pool, 'g' gx */
	char name[16];
} map_notes[MAP_NOTES_MAX];
static uint64_t map_notes_count;

static void note_mapping(char op, uint64_t addr, uint64_t len, uint64_t hint, long ret)
{
	struct map_note *m = &map_notes[map_notes_count++ % MAP_NOTES_MAX];

	memset(m, 0, sizeof(*m));
	m->op = op;
	m->addr = addr;
	m->len = len;
	m->hint = hint;
	m->ret = ret;
	if (caller) {
		const struct gx_thread *t = (const struct gx_thread *)caller->ctx;

		m->pc = caller->exit;
		m->lr = caller->x30;
		m->tid = t ? t->tid : 0;
		if (t)
			memcpy(m->name, t->name, sizeof(m->name));
	}
}

/*
 * GX_TOUCH=1, a measure for the PC: how much of what files gx maps (each a
 * private copy read whole into the guest's memory) is ever touched. The pages
 * are loaded as always, then made inaccessible to the host; the first access
 * of any kind faults, the page is given its protection back and counted, per
 * image (the file it came from). Pages the guest itself changes or gives up
 * before they were touched count as touched.
 */
static struct image *image_of(uint64_t addr);

static int touch_image(uint64_t addr)
{
	struct image *img = image_of(addr);

	return img ? (int)(img - images) : MAX_IMAGES;
}

static void touch_track(uint64_t addr, uint64_t size)
{
	if (!touch_bits)
		return;
	for (uint64_t a = addr; a < addr + size; a += GX_PAGE) {
		if (bit(touch_bits, page_of(a)))
			continue;
		set_bit(touch_bits, page_of(a));
		touch_mapped[touch_image(a)]++;
	}
	host_protect((void *)addr, size, 0);
}

/* The page is touched (or the guest changes it): its protection back. */
static void touch_seen_page(uint64_t p, int restore)
{
	uint64_t a = (uint64_t)arena + p * GX_PAGE;

	if (!touch_bits || !bit(touch_bits, p))
		return;
	clear_bit(touch_bits, p);
	if (!restore) {
		touch_mapped[touch_image(a)]--;   /* unmapped, never touched: not counted */
		return;
	}
	touch_seen[touch_image(a)]++;
	touch_by[touch_cause]++;
	if (PS(p) & PG_PROT)
		host_protect((void *)a, GX_PAGE, PS(p) & PG_PROT);
}

static void touch_untrack(uint64_t first, uint64_t n, int restore)
{
	for (uint64_t p = first; touch_bits && p < first + n; p++)
		touch_seen_page(p, restore);
}

static void forget_lazy_files(uint64_t addr, uint64_t size);

static void release(uint64_t addr, uint64_t len)
{
	uint64_t first = page_of(addr), n = len / GX_PAGE;
	uint64_t committed = 0;
	int code = -1;

	touch_untrack(first, n, 0);
	forget_lazy_files(addr, len);
	renew_pages(first, n);

	for (uint64_t p = first; p < first + n; p++) {
		committed += !!(PS(p) & PG_COMMITTED);
		if (code < 0 && (PS(p) & PG_USED) && !(PS(p) & PG_HOLE) &&
		    ((PS(p) & GX_PROT_EXEC) || is_wx(PS(p))))
			code = PS(p);
	}
	if (code >= 0)
		note_given_up(addr, len, (uint8_t)code);
	if (len >= (1UL << 20))
		note_mapping(!caller ? 'g' : caller_op == 'm' ? 'f' : caller_op, addr, len, 0, 0);
	count_committed(-(int64_t)committed, 0);
	if (committed)
		host_decommit((void *)addr, len);
	set_states(first, 0, n);
	if (first < search_hint)
		search_hint = first;
}

static void give_back_units(uint64_t first, uint64_t n);

/*
 * The host's memory for the guest is a pool (the Switch's: 1440 MB). When it
 * runs low, what the guest has given up and the host still holds goes back
 * before more is asked for: the pages committed ahead with a unit and never
 * asked for, and what was given up in runs too short to give back as it was
 * (give_back_units()). Run 70 ran out with the PC's measure of such pages
 * at 150 MB, and the browser's page died of it. In runs of 256 KB and more,
 * as give_back_units(): each run given back from inside a mapping costs the
 * kernel two records, and running out of those is the other way to die;
 * runs of 64 KB only when the pool is nearly empty. Once per 16 MB
 * committed at most while low: a pass looks at the whole arena, by its
 * summaries.
 */
#define LOW_WATER ((64UL << 20) / GX_PAGE)
#define RECLAIM_MIN ((256UL << 10) / GX_PAGE)
#define GIVE_BACK_MIN ((256UL << 10) / GX_PAGE)   /* see give_back_units() */
#define RECLAIM_MIN_DESPERATE ((64UL << 10) / GX_PAGE)
#define RECLAIM_EVERY ((16UL << 20) / GX_PAGE)

static void reclaim(int desperate)
{
	const uint64_t pages = arena_size / GX_PAGE, min = desperate ? RECLAIM_MIN_DESPERATE : RECLAIM_MIN;

	for (uint64_t p = 0; p < pages;) {
		uint64_t a, b;

		/* A leaf that is not there has no page known to be zeroes. */
		if (!pleaves[p / LEAF_PAGES]) {
			p = (p / LEAF_PAGES + 1) * LEAF_PAGES;
			continue;
		}
		if (!(p % 8) && p + 8 <= pages) {
			/* Eight pages at a time: none of them committed and
			 * inaccessible, the usual case, is a word with no byte
			 * equal to that state. */
			uint64_t w, x;

			memcpy(&w, &pleaves[p / LEAF_PAGES]->state[p % LEAF_PAGES], 8);
			x = w ^ 0x0101010101010101UL * (PG_USED | PG_COMMITTED);
			if (!((x - 0x0101010101010101UL) & ~x & 0x8080808080808080UL)) {
				p += 8;
				continue;
			}
		}
		if (PS(p) != (PG_USED | PG_COMMITTED) || !disc(p)) {
			p++;
			continue;
		}
		for (a = p, b = p; b < pages && PS(b) == (PG_USED | PG_COMMITTED) && disc(b); b++)
			;
		p = b;
		if (b - a < min || host_decommit(arena + a * GX_PAGE, (b - a) * GX_PAGE))
			continue;
		renew_pages(a, b - a);
		set_states(a, PG_USED, b - a);
		count_committed(-(int64_t)(b - a), 0);
		pages_reclaimed += b - a;
	}
	reclaims++;
}

static int commit_host(void *addr, size_t len, int prot)
{
	uint64_t free_pages = host_free_pages();

	if (free_pages < len / GX_PAGE + LOW_WATER &&
	    (!reclaims || committed_pages >= reclaimed_at_committed + RECLAIM_EVERY ||
	     committed_pages + RECLAIM_EVERY <= reclaimed_at_committed)) {
		reclaim(free_pages < LOW_WATER / 4);
		reclaimed_at_committed = committed_pages;
	}
	return host_commit(addr, len, prot);
}

static int commit(uint64_t addr, uint64_t len, int prot)
{
	uint8_t state = PG_USED | (prot & PG_PROT);

	if (prot & PG_PROT) {
		if (commit_host((void *)addr, len, prot))
			return -1;
		renew_pages(page_of(addr), len / GX_PAGE);
		state |= PG_COMMITTED;
		count_committed(len / GX_PAGE, page_of(addr) + len / GX_PAGE);
	}
	set_states(page_of(addr), state, len / GX_PAGE);
	return 0;
}

static struct image *image_of(uint64_t addr);

/*
 * Memory the guest wants writable and executable at once: what a compiler
 * that runs inside a program (V8's) writes its code to, one large piece asked
 * for once. A host may not have such memory (Horizon does not), so a page of
 * it is one or the other at any time, whichever was needed last: nothing is
 * there until the page is touched, and the fault of a write to a page that is
 * executable, or of a jump to one that is writable, turns it into the other
 * (gmem_fault(), which the host calls). Such a page is known by its
 * protection, all three; PG_COMMITTED says whether it is there.
 *
 * Whole units change together: the host keeps a record per run of pages
 * mapped alike, and compiled code comes in small pieces.
 */
#define WX_UNIT (256UL << 10)
#define WX_PROT (GX_PROT_READ | GX_PROT_WRITE | GX_PROT_EXEC)

static int is_wx(uint8_t state)
{
	return (state & (PG_USED | PG_SHARED | PG_COPY | PG_HOLE | PG_PROT)) == (PG_USED | WX_PROT);
}

/* What is known of the page at addr, for a host to say when a fault there is
 * not understood: the bits of PS(), or -1 outside the arena. */
int gmem_page_state(uint64_t addr)
{
	return arena && in_arena(addr, 1) ? PS(page_of(addr)) : -1;
}

/* And of the whole unit of compiled code the page is in, one hex digit pair
 * a page, into text (room for 2 * 64 + 1): to tell, after a fault there, what
 * the guest had asked of the pages around. Returns the unit's first address. */
uint64_t gmem_unit_states(uint64_t addr, char *text, size_t room)
{
	uint64_t first;

	text[0] = 0;
	if (!arena || !in_arena(addr, 1))
		return 0;
	first = page_of(addr) & ~(WX_UNIT / GX_PAGE - 1);
	for (uint64_t p = first; p < first + WX_UNIT / GX_PAGE && p < arena_size / GX_PAGE && room > 2; p++) {
		snprintf(text, room, "%02x", PS(p));
		text += 2;
		room -= 2;
	}
	return (uint64_t)arena + first * GX_PAGE;
}

/* The last fault that was not turned around, for the host's report of the
 * thread that died of it: the page's state as it was, and why. */
static struct {
	uint64_t addr;
	int state, access;
	const char *why;
} refused;

const char *gmem_fault_refused(uint64_t addr, int *state, int *access)
{
	if (!refused.why || refused.addr != addr)
		return NULL;
	*state = refused.state;
	*access = refused.access;
	return refused.why;
}

/* For the report of a thread that jumped where code no longer is: the code
 * given up last in the unit of compiled code around addr, and who asked. Read
 * without the lock: the thread that faulted may hold it. */
void gmem_report_code_given_up(uint64_t addr)
{
	uint64_t unit, end, n = given_up_count < GIVEN_UP_MAX ? given_up_count : GIVEN_UP_MAX;
	int said = 0;

	if (!arena || !in_arena(addr, 1))
		return;
	unit = (uint64_t)arena + (page_of(addr) & ~(WX_UNIT / GX_PAGE - 1)) * GX_PAGE;
	end = unit + WX_UNIT;
	for (uint64_t i = given_up_count - n; i < given_up_count; i++) {
		const struct given_up *g = &given_up[i % GIVEN_UP_MAX];

		if (g->addr >= end || g->addr + g->len <= unit)
			continue;
		host_log("  code given up there (%lu of %lu): %s %#lx+%#lx, page state %#x, by [%d] %s, "
			 "pc %#lx lr %#lx\n", (unsigned long)(i + 1), (unsigned long)given_up_count,
			 g->op == 'u' ? "munmap" : g->op == 'm' ? "mmap" : g->op == 'p' ? "image pool" :
			 g->op == 'a' ? "madvise" : "gx",
			 (unsigned long)g->addr, (unsigned long)g->len, g->state, g->tid, g->name,
			 (unsigned long)g->pc, (unsigned long)g->lr);
		said = 1;
	}
	if (!said)
		host_log("  no code given up there among the last %lu (of %lu)\n",
			 (unsigned long)n, (unsigned long)given_up_count);
}

/* For the report of a thread that faulted where the guest has nothing: how
 * far that goes, and the large mappings and releases noted (note_mapping())
 * that cover the address. Read without the lock, as above. */
void gmem_report_mappings(uint64_t addr)
{
	uint64_t n = map_notes_count < MAP_NOTES_MAX ? map_notes_count : MAP_NOTES_MAX;
	uint64_t p, first, last, pages;
	int said = 0;

	if (!arena || !in_arena(addr, 1) || PS(page_of(addr)))
		return;
	pages = arena_size / GX_PAGE;
	p = page_of(addr);
	/* 4 GB each way at most: the arena is mostly nothing. */
	for (first = p; first > 0 && p - first < (4UL << 30) / GX_PAGE && !PS(first - 1); first--)
		;
	for (last = p; last + 1 < pages && last - p < (4UL << 30) / GX_PAGE && !PS(last + 1); last++)
		;
	host_log("  nothing of the guest's from %#lx to %#lx; page state before it %#x, after it %#x\n",
		 (unsigned long)(arena + first * GX_PAGE), (unsigned long)(arena + (last + 1) * GX_PAGE),
		 first > 0 ? PS(first - 1) : 0, last + 1 < pages ? PS(last + 1) : 0);
	for (uint64_t i = map_notes_count; i > map_notes_count - n; i--) {   /* the latest first */
		const struct map_note *m = &map_notes[(i - 1) % MAP_NOTES_MAX];
		uint64_t from = m->op == 'm' && !m->addr ? m->hint : m->addr;

		if ((addr < from || addr >= from + m->len) && m->ret >= 0)
			continue;
		if (said++ >= 12)
			break;
		if (m->op == 'm')
			host_log("  mapping %lu of %lu: mmap of %#lx at %#lx (asked %#lx) = %ld, by [%d] %s, pc %#lx lr %#lx\n",
				 (unsigned long)i, (unsigned long)map_notes_count, (unsigned long)m->len,
				 (unsigned long)m->addr, (unsigned long)m->hint, m->ret, m->tid, m->name,
				 (unsigned long)m->pc, (unsigned long)m->lr);
		else
			host_log("  mapping %lu of %lu: %s let go of %#lx+%#lx, by [%d] %s, pc %#lx lr %#lx\n",
				 (unsigned long)i, (unsigned long)map_notes_count,
				 m->op == 'u' ? "munmap" : m->op == 'f' ? "a fixed mmap" : m->op == 'p' ? "an image's pool" : "gx",
				 (unsigned long)m->addr, (unsigned long)m->len, m->tid, m->name,
				 (unsigned long)m->pc, (unsigned long)m->lr);
	}
	if (!said)
		host_log("  no large mapping or release there among the last %lu (of %lu)\n",
			 (unsigned long)n, (unsigned long)map_notes_count);
}

int gmem_code_given_up_last(uint64_t addr, uint64_t *from, uint64_t *len, uint64_t *pc, uint64_t *lr)
{
	uint64_t unit, end, n = given_up_count < GIVEN_UP_MAX ? given_up_count : GIVEN_UP_MAX;

	if (!arena || !in_arena(addr, 1))
		return 0;
	unit = (uint64_t)arena + (page_of(addr) & ~(WX_UNIT / GX_PAGE - 1)) * GX_PAGE;
	end = unit + WX_UNIT;
	for (uint64_t i = given_up_count; i > given_up_count - n; i--) {
		const struct given_up *g = &given_up[(i - 1) % GIVEN_UP_MAX];

		if (g->addr >= end || g->addr + g->len <= unit)
			continue;
		*from = g->addr;
		*len = g->len;
		*pc = g->pc;
		*lr = g->lr;
		return 1;
	}
	return 0;
}

/* Whether a read of a page of compiled code that is there is to wait for the
 * lock and be tried again as the unit is, rather than turn the unit: not when
 * the same read has come back eight times, the page being inaccessible for
 * the host for some other reason. Lock in hand. */
static int read_may_wait(uint64_t p)
{
	static uint64_t last_page;
	static int again;

	if (p != last_page) {
		last_page = p;
		again = 0;
		return 1;
	}
	if (++again < 8)
		return 1;
	again = 0;
	wx_read_turned++;
	return 0;
}

/*
 * The last turns of compiled code: which thread turned which unit, for a
 * write, a jump or a read that waited, at what address, from what pc. Said
 * only in a crash report, for the unit the crash is in (run 86: the first
 * twelve bytes of a function were 19200000.0, the Switch's timer frequency
 * as a double, and a zero: written by something other than V8's compiler).
 * A write that finds the unit writable already does not fault, and is not
 * here.
 */
#define TURNS_MAX 1024
static struct turn {
	uint64_t addr, pc, lr, ns;
	int tid;
	uint8_t access, state;
	char name[16];
	/* For a write to code that was there: the 16 bytes at addr before the
	 * turn, and the instruction that wrote. Run 95: after such a turn the
	 * first bytes of a function were not what the store had in its
	 * register; whether they are what was there before tells a store
	 * that was not done again from one done with something else. */
	uint8_t before[16];
	uint32_t insn;
	uint8_t have_before;
} turns_ring[TURNS_MAX];
static uint64_t turns_noted;

static void note_turn(uint64_t addr, int access, uint64_t pc, uint64_t lr, uint8_t state)
{
	struct turn *t = &turns_ring[turns_noted++ % TURNS_MAX];
	const struct gx_thread *th = this_thread();

	t->addr = addr;
	t->pc = pc;
	t->lr = lr;
	t->ns = host_now_ns();
	t->access = (uint8_t)access;
	t->state = state;
	t->tid = th ? th->tid : 0;
	if (th)
		memcpy(t->name, th->name, sizeof(t->name));
	else
		strcpy(t->name, "?");
	/* Readable for the host when committed: code is, whichever way the
	 * unit is turned. The 16 bytes stay within the page (stores of up to
	 * 16 bytes are aligned so in V8's code copy; others are cut). */
	t->have_before = 0;
	t->insn = 0;
	if (access == GX_FAULT_WRITE && (state & PG_COMMITTED)) {
		uint64_t n = GX_PAGE - (addr & (GX_PAGE - 1));

		memset(t->before, 0, sizeof(t->before));
		memcpy(t->before, (const void *)addr, n < 16 ? n : 16);
		t->have_before = 1;
	}
	/* The instruction, where the guest's code is there to read (an image's
	 * pages, compiled code); the lock is in hand, so committed is enough. */
	if (pc && in_arena(pc, 4) && !(pc & 3) && (PS(page_of(pc)) & PG_COMMITTED) &&
	    (PS(page_of(pc)) & PG_PROT))
		t->insn = *(const uint32_t *)pc;
}

static void say_where(char *out, size_t room, uint64_t addr)
{
	const struct image *img = image_of(addr);

	if (img)
		snprintf(out, room, "%#lx (%s+%#lx)", (unsigned long)addr, img->path[0] ? img->path : "image",
			 (unsigned long)(addr - img->start));
	else
		snprintf(out, room, "%#lx", (unsigned long)addr);
}

/* Read without the lock, as gmem_report_code_given_up(). */
void gmem_report_turns(uint64_t addr)
{
	uint64_t unit, n = turns_noted < TURNS_MAX ? turns_noted : TURNS_MAX, now = host_now_ns();
	int said = 0;

	if (!arena || !in_arena(addr, 1))
		return;
	unit = (uint64_t)arena + (page_of(addr) & ~(WX_UNIT / GX_PAGE - 1)) * GX_PAGE;
	for (uint64_t i = turns_noted; i-- > turns_noted - n && said < 16;) {
		const struct turn *t = &turns_ring[i % TURNS_MAX];
		char pc[160], lr[160];

		if (t->addr < unit || t->addr >= unit + WX_UNIT)
			continue;
		say_where(pc, sizeof(pc), t->pc);
		say_where(lr, sizeof(lr), t->lr);
		host_log("  turn %lu, %lu.%lu ms before: %s at %#lx (+%#lx in the unit, page state %#x) by [%d] %s, "
			 "pc %s lr %s\n", (unsigned long)(i + 1), MS(now - t->ns),
			 t->access == GX_FAULT_EXEC ? "a jump" : t->access == GX_FAULT_WRITE ? "a write" : "a read",
			 (unsigned long)t->addr, (unsigned long)(t->addr - unit), t->state, t->tid, t->name, pc, lr);
		if (t->have_before) {
			const uint32_t *b = (const uint32_t *)t->before;
			uint32_t now_w[4] = { 0 };
			uint64_t n = GX_PAGE - (t->addr & (GX_PAGE - 1));

			if (PS(page_of(t->addr)) & PG_COMMITTED)
				memcpy(now_w, (const void *)t->addr, n < 16 ? n : 16);
			host_log("    the store %08x; before it %08x %08x %08x %08x, now %08x %08x %08x %08x\n",
				 t->insn, b[0], b[1], b[2], b[3], now_w[0], now_w[1], now_w[2], now_w[3]);
		}
		said++;
	}
	if (!said)
		host_log("  no turn of the unit at %#lx among the last %lu\n", (unsigned long)unit, (unsigned long)n);
}

static int is_lazy(uint8_t state);
static int commit_lazy(uint64_t addr);
static struct lazy_file *lazy_file_at(uint64_t addr);
static int load_file_chunk(uint64_t addr);

int gmem_fault(uint64_t addr, int access, uint64_t pc, uint64_t lr)
{
	int exec = access == GX_FAULT_EXEC;
	int prot = GX_PROT_READ | (exec ? GX_PROT_EXEC : GX_PROT_WRITE);
	uint64_t first, end, at, turn_started;
	int ret = 0, state_was;
	const char *why = "not compiled code";

	if (!arena || !in_arena(addr, 1)) {
		refused.addr = addr;
		refused.state = -1;
		refused.access = access;
		refused.why = "outside the arena";
		return 0;
	}
	/* gx's own access, the lock in hand (a page the host keeps
	 * inaccessible, read by mistake): taking the lock again would hold
	 * the process for good, and nothing would be said. To the host's
	 * report instead. */
	if (holder_thread == host_thread_self()) {
		refused.addr = addr;
		refused.state = PS(page_of(addr));
		refused.access = access;
		refused.why = "gx's own, the memory lock in hand";
		return 0;
	}
	mem_lock(LOCK_FAULT);
	turn_started = host_now_ns();
	at = page_of(addr);
	state_was = PS(at);
	if (touch_bits && bit(touch_bits, at)) {
		int slot = -1;

		for (int k = 0, h = (int)((pc >> 2) * 2654435761u % TOUCH_PCS); k < 64 && slot < 0; k++)
			if (touch_pcs[(h + k) % TOUCH_PCS].pc == pc || !touch_pcs[(h + k) % TOUCH_PCS].n)
				slot = (h + k) % TOUCH_PCS;
		if (slot >= 0) {
			touch_pcs[slot].pc = pc;
			touch_pcs[slot].lr = lr;
			touch_pcs[slot].n++;
			/* Three frames up, where the stack is there to read. */
			{
				uint64_t fp = gmem_touch_fp;

				memset(touch_pcs[slot].up, 0, sizeof(touch_pcs[slot].up));
				for (int k = 0; k < 3; k++) {
					if (!in_arena(fp, 16) || !(PS(page_of(fp)) & PG_COMMITTED) ||
					    (PS(page_of(fp)) & PG_PROT) != (GX_PROT_READ | GX_PROT_WRITE))
						break;
					touch_pcs[slot].up[k] = ((const uint64_t *)fp)[1];
					fp = ((const uint64_t *)fp)[0];
				}
			}
		} else {
			touch_pcs_other++;
		}
		touch_cause = 0;
		touch_seen_page(at, 1);
		mem_unlock();
		return 1;
	}
	if (touch_bits && !is_wx(state_was) && (state_was & PG_COMMITTED) && (state_was & PG_PROT) &&
	    !(state_was & (PG_SHARED | PG_COPY))) {
		/* Left inaccessible by the measure's own bookkeeping (a page
		 * tracked again over one already counted): opened, not counted. */
		host_protect((void *)((uint64_t)arena + at * GX_PAGE), GX_PAGE, state_was & PG_PROT);
		touch_strays++;
		mem_unlock();
		return 1;
	}
	if (is_wx(state_was))
		note_turn(addr, access, pc, lr, (uint8_t)state_was);
	if (!is_wx(state_was) && (state_was & PG_COMMITTED) && (state_was & PG_USED) &&
	    !(state_was & PG_HOLE) &&
	    (state_was & (access == GX_FAULT_EXEC ? GX_PROT_EXEC : access == GX_FAULT_WRITE ? GX_PROT_WRITE
										      : GX_PROT_READ))) {
		/* Already there, as the access may have it: another thread
		 * committed it (a lazy page, a file's or a stack's) while this
		 * one waited for the lock. Tried again; twice in a row at the
		 * same address by the same thread is not that, and is refused. */
		struct gx_thread *t = this_thread();
		static uint64_t host_last;   /* a host's thread (the kernel's): one for all */
		uint64_t *last = t ? &t->fault_retried : &host_last;

		ret = *last != addr;
		*last = ret ? addr : 0;
		if (!ret)
			why = "there already, and refused again";
	} else if (is_lazy(state_was) && lazy_file_at(addr)) {
		/* A file's page touched for the first time: see map_file_lazily(). */
		ret = load_file_chunk(addr);
		if (!ret)
			why = "the file's page could not be read";
	} else if (is_lazy(state_was)) {
		/* A stack's page touched for the first time: see is_lazy(). */
		ret = commit_lazy(addr);
		if (!ret)
			why = "the host would not commit the stack's page";
	} else if (is_wx(PS(at)) && access == GX_FAULT_READ && (PS(at) & PG_COMMITTED) &&
	    read_may_wait(at)) {
		/* A read of code that is there (V8's marking reads it): readable
		 * whichever way the unit is turned, so the fault came while the
		 * host had the page away for another thread's turn (on the
		 * Switch, data made code is mapped anew). Turned to writable for
		 * the read, as for a write, the unit was turned back by the next
		 * jump: a ping-pong (run 75). The lock waited for, the turn is
		 * done, and the read is tried again as the unit is. */
		ret = 1;
		wx_read_waits++;
	} else if (is_wx(PS(at))) {
		first = at & ~(WX_UNIT / GX_PAGE - 1);
		end = first + WX_UNIT / GX_PAGE;
		if (end > arena_size / GX_PAGE)
			end = arena_size / GX_PAGE;
		ret = 1;
		for (uint64_t p = first, q; p < end; p = q) {
			uint8_t state = PS(p);
			void *run = arena + p * GX_PAGE;
			int failed;

			for (q = p; q < end && PS(q) == state; q++)
				;
			if (!is_wx(state))
				continue;
			if (state & PG_COMMITTED) {
				failed = host_protect(run, (q - p) * GX_PAGE, prot);
			} else {
				failed = commit_host(run, (q - p) * GX_PAGE, prot);
				if (!failed) {
					set_states(p, state | PG_COMMITTED, q - p);
					count_committed(q - p, q);
				}
			}
			if (failed && at >= p && at < q) {
				ret = 0;
				why = state & PG_COMMITTED ? "the host would not change the protection"
							   : "the host would not commit the page";
			} else if (!failed && exec)
				host_flush_icache(run, (q - p) * GX_PAGE);
		}
		if (exec)
			wx_to_exec++;
		else
			wx_to_write++;
		{
			/* From a time of this turn's own (run 85: the page's
			 * thread was charged 4.29 s, 2^32 ns, once or twice in
			 * 10 s, which the lock's own count never saw). */
			uint64_t took = host_now_ns() - turn_started;
			struct gx_thread *t = this_thread();
			static int odd;

			if (took > 1000000000ULL && odd++ < 4)
				host_log("gx: compiled code: a turn of %lu.%lu ms? started %#lx, lock taken %#lx, now %#lx\n",
					 MS(took), (unsigned long)turn_started, (unsigned long)held_since,
					 (unsigned long)host_now_ns());
			turns_counted++;
			turns_ns += took;
			if (took > turns_worst_ns)
				turns_worst_ns = took;
			if (t) {
				t->turn_ns += took;
				t->turns++;
				if (took > t->turn_worst_ns)
					t->turn_worst_ns = took;
			}
		}
	}
	if (!ret) {
		refused.addr = addr;
		refused.state = state_was;
		refused.access = access;
		refused.why = why;
	}
	mem_unlock();
	return ret;
}

/* Whether memory at addr, for a given protection, is data in the sense above:
 * not code, and not part of a file's image (where a page is what its segment
 * says). */
static int is_data(uint64_t addr, int prot)
{
	return !(prot & GX_PROT_EXEC) && !image_of(addr);
}

/* Commits [addr, addr+len), reserved and not committed yet, as data the guest
 * sees with prot. Whole units where a unit is all reservation, so that the
 * pieces a guest commits one after the other are one mapping for the host. */
static int commit_data(uint64_t addr, uint64_t len, int prot)
{
	uint64_t end = addr + len;

	for (uint64_t unit = addr & ~(DATA_UNIT - 1); unit < end; unit += DATA_UNIT) {
		uint64_t from = unit > addr ? unit : addr;
		uint64_t to = unit + DATA_UNIT < end ? unit + DATA_UNIT : end;
		int whole = in_arena(unit, DATA_UNIT);

		for (uint64_t a = unit; whole && a < unit + DATA_UNIT; a += GX_PAGE)
			whole = (PS(page_of(a)) &
				 (PG_USED | PG_COMMITTED | PG_SHARED | PG_COPY | PG_HOLE)) == PG_USED;
		if (whole && !image_of(unit) && !image_of(unit + DATA_UNIT - 1)) {
			if (commit_host((void *)unit, DATA_UNIT, DATA_PROT))
				return -1;
			/* All of it is there; the guest has what it asked for. The
			 * rest is zeroes it has not asked for: given up already,
			 * as far as giving the unit back goes. */
			renew_pages(page_of(unit), DATA_UNIT / GX_PAGE);
			for (uint64_t a = unit; a < unit + DATA_UNIT; a += GX_PAGE)
				if (a < addr || a >= end) {
					discard(page_of(a));
					mark_ahead(page_of(a));
				}
			set_states(page_of(unit), PG_USED | PG_COMMITTED, DATA_UNIT / GX_PAGE);
			count_committed(DATA_UNIT / GX_PAGE, page_of(unit) + DATA_UNIT / GX_PAGE);
			continue;
		}
		/* A unit with something else in it: what is asked and, of the
		 * unit, the plain reservation on either side of it, which is
		 * likely to be asked for next. */
		while (from > unit && in_arena(from - GX_PAGE, GX_PAGE) &&
		       PS(page_of(from - GX_PAGE)) == PG_USED && !image_of(from - GX_PAGE))
			from -= GX_PAGE;
		while (to < unit + DATA_UNIT && in_arena(to, GX_PAGE) &&
		       PS(page_of(to)) == PG_USED && !image_of(to))
			to += GX_PAGE;
		for (uint64_t a = from; a < to;) {
			uint64_t b = a;

			if (PS(page_of(a)) & PG_COMMITTED) {
				a += GX_PAGE;
				continue;
			}
			while (b < to && !(PS(page_of(b)) & PG_COMMITTED))
				b += GX_PAGE;
			if (commit_host((void *)a, b - a, DATA_PROT))
				return -1;
			renew_pages(page_of(a), (b - a) / GX_PAGE);
			set_states(page_of(a), PG_USED | PG_COMMITTED, (b - a) / GX_PAGE);
			count_committed((b - a) / GX_PAGE, page_of(b));
			/* What the guest did not ask for is zeroes committed
			 * ahead, as in a whole unit above: reclaim() may give
			 * it back. */
			for (uint64_t c = a; c < b; c += GX_PAGE)
				if (c < addr || c >= end) {
					discard(page_of(c));
					mark_ahead(page_of(c));
				}
			a = b;
		}
	}
	set_states(page_of(addr), PG_USED | PG_COMMITTED | (prot & PG_PROT), len / GX_PAGE);
	return 0;
}

static struct image *image_of(uint64_t addr)
{
	for (int i = 0; i < MAX_IMAGES; i++)
		if (images[i].end && addr >= images[i].start && addr < images[i].end)
			return &images[i];
	return NULL;
}

static uint64_t pool_size_for(uint64_t len)
{
	uint64_t size = GX_PAGE_UP(len / 128);

	return size < 16 * GX_PAGE ? 16 * GX_PAGE : size;
}

/* Records [addr, addr+len) as an image whose veneers live at pool. */
static struct image *add_image(uint64_t addr, uint64_t len, uint64_t pool, uint64_t pool_size)
{
	for (int i = 0; i < MAX_IMAGES; i++) {
		if (images[i].end)
			continue;
		/* Never writable and executable at once, which Horizon forbids:
		 * patch_syscalls() opens the pool for writing while it fills it. */
		if (commit(pool, pool_size, GX_PROT_READ | GX_PROT_EXEC))
			return NULL;
		maps_generation++;
		images[i].start = addr;
		images[i].end = addr + len;
		images[i].pool = images[i].pool_next = pool;
		images[i].pool_end = pool + pool_size;
		return &images[i];
	}
	return NULL;
}

/* Finds len bytes plus a veneer pool, and records them as an image. */
static uint64_t new_image(uint64_t len)
{
	uint64_t pool = pool_size_for(len);
	uint64_t addr = find_free((len + pool) / GX_PAGE);

	if (!addr || !add_image(addr, len, addr + len, pool))
		return 0;
	return addr;
}

/* Makes an image of a file mapped at an address the guest chose. ld.so does
 * that for every library aligned to more than a page: it reserves anonymous
 * memory, then maps the file inside it. The pool goes in the first hole after
 * the mapping. */
static struct image *adopt_image(uint64_t addr, uint64_t len)
{
	uint64_t pool = pool_size_for(len), run = 0;

	for (uint64_t p = page_of(addr + len); p < (arena_size / GX_PAGE); p++) {
		run = (PS(p) & PG_USED) ? 0 : run + 1;
		if (run == pool / GX_PAGE)
			return add_image(addr, len, (uint64_t)arena + (p + 1) * GX_PAGE - pool, pool);
	}
	return NULL;
}

/*
 * Code that checks itself. Widevine compares its code with what it should be
 * and, if a single instruction differs, goes round in a loop for ever: its
 * svcs are left as they are. On the Switch an svc #0 is a system call Horizon
 * does not have, which it reports as an exception; the exception handler
 * sends the thread to the veneer the svc would have had (gmem_svc_veneer()),
 * which takes it to gx and back after the svc, as from any other. (Under
 * qemu-user, the PC test bench, qemu carries such svcs out itself, against
 * the PC's own kernel.)
 */
#define MAX_UNPATCHED 4096
static struct {
	uint64_t site, veneer;
} unpatched[MAX_UNPATCHED];
static int unpatched_count;
static long unpatched_fd = -1;

void gmem_leave_unpatched(long fd)
{
	unpatched_fd = fd;
}

void gmem_fd_closed(long fd)
{
	if (fd == unpatched_fd)
		unpatched_fd = -1;
	if (fd >= 0 && fd < MAX_FD_PATHS)
		fd_paths[fd][0] = 0;
}

const char *gmem_fd_name(long fd)
{
	return fd >= 0 && fd < MAX_FD_PATHS && fd_paths[fd][0] ? fd_paths[fd] : "?";
}

void gmem_fd_path(long fd, const char *path)
{
	if (fd < 0 || fd >= MAX_FD_PATHS || !path)
		return;
	strncpy(fd_paths[fd], path, sizeof(fd_paths[fd]) - 1);
	fd_paths[fd][sizeof(fd_paths[fd]) - 1] = 0;
}

/* The svc a call came from, if it came through one of these veneers: exit is
 * where the veneer has gx come back to, 16 bytes into its second half. 0
 * otherwise. */
uint64_t gmem_unpatched_site(uint64_t exit)
{
	for (int i = 0; i < unpatched_count; i++)
		if (unpatched[i].veneer + VENEER_SIZE + 16 == exit)
			return unpatched[i].site;
	return 0;
}

/* Horizon turns such an svc into an exception with x8, the number of the
 * system call, overwritten. The number is in the code, set just before the
 * svc: the last instruction before it that writes x8, if it is a mov of a
 * number and nothing branches in between. -1 if it cannot be told. */
static int syscall_number_before(const uint32_t *code, uint64_t k)
{
	for (uint64_t j = k; j-- > 0 && k - j <= 16;) {
		uint32_t ins = code[j];

		if ((ins & 0x1f) == 8) {
			if ((ins & 0xffe0001fu) == 0x52800008u || (ins & 0xffe0001fu) == 0xd2800008u)
				return (int)((ins >> 5) & 0xffff);   /* movz w8 / x8, #n */
			return -1;
		}
		if ((ins & 0x7c000000u) == 0x14000000u ||   /* b, bl */
		    (ins & 0xff000010u) == 0x54000000u ||   /* b.cond */
		    (ins & 0x7c000000u) == 0x34000000u ||   /* cbz, cbnz, tbz, tbnz */
		    (ins & 0xfe000000u) == 0xd6000000u)     /* br, blr, ret */
			return -1;
	}
	return -1;
}

uint64_t gmem_svc_veneer(uint64_t site)
{
	for (int i = 0; i < unpatched_count; i++)
		if (unpatched[i].site == site)
			return unpatched[i].veneer;
	return 0;
}

/* Replaces each svc #0 in [addr, addr+len) by a branch to a veneer, or with
 * leave_code only makes the veneers and notes where they are. The pool is not
 * executable while veneers are added to it: that is safe as long as an image
 * is mapped entirely before any of it runs, which is what ld.so does. */
static int patch_syscalls(uint64_t addr, uint64_t len, int leave_code)
{
	struct image *img = image_of(addr);
	uint32_t *code = (uint32_t *)addr;
	int patched = 0, ret = 0, unknown = 0;
	uint64_t entry;

	for (uint64_t k = 0; k < len / 4; k++) {
		uint64_t site = addr + k * 4;
		uint32_t *v;
		int64_t to_veneer, back;

		if (code[k] != SVC0)
			continue;
		if (!img)
			img = adopt_image(addr, len);
		if (!img || img->pool_next + (leave_code ? 2 : 1) * VENEER_SIZE > img->pool_end) {
			host_log("gx: no veneer left for the svc at %#lx\n", (unsigned long)site);
			ret = -1;
			break;
		}
		if (!patched && host_protect((void *)img->pool, img->pool_end - img->pool,
					     GX_PROT_READ | GX_PROT_WRITE)) {
			host_log("gx: cannot open the veneer pool at %#lx\n",
				 (unsigned long)img->pool);
			return -1;
		}
		entry = img->pool_next;
		if (leave_code) {
			/* A first half that puts the number back in x8 (see
			 * syscall_number_before()), then the veneer itself. */
			int nr = syscall_number_before(code, k);

			v = (uint32_t *)img->pool_next;
			v[0] = nr >= 0 ? 0xD2800008u | ((uint32_t)nr << 5) : 0xD503201Fu;   /* movz x8 / nop */
			v[1] = 0x14000000u | ((VENEER_SIZE - 4) >> 2);                       /* b veneer */
			unknown += nr < 0;
			img->pool_next += VENEER_SIZE;
		}
		v = (uint32_t *)img->pool_next;
		to_veneer = (int64_t)(img->pool_next - site);
		back = (int64_t)(site + 4 - (img->pool_next + 5 * 4));
		if (to_veneer >= BRANCH_RANGE || back <= -BRANCH_RANGE) {
			host_log("gx: the svc at %#lx is too far from its veneer pool\n",
				 (unsigned long)site);
			ret = -1;
			break;
		}
		v[0] = 0xA9BF47F0u; /* stp x16, x17, [sp, #-16]! */
		v[1] = 0x10000070u; /* adr x16, exit */
		v[2] = 0x58000091u; /* ldr x17, trampoline */
		v[3] = 0xD61F0220u; /* br  x17 */
		v[4] = 0xA8C147F0u; /* exit: ldp x16, x17, [sp], #16 */
		v[5] = 0x14000000u | (((uint32_t)(back >> 2)) & 0x03FFFFFFu);
		*(uint64_t *)&v[6] = (uint64_t)gx_svc_trampoline;
		if (!leave_code) {
			code[k] = 0x14000000u | (((uint32_t)(to_veneer >> 2)) & 0x03FFFFFFu);
		} else if (unpatched_count < MAX_UNPATCHED) {
			unpatched[unpatched_count].site = site;
			unpatched[unpatched_count++].veneer = entry;
		} else {
			host_log("gx: too many svcs left as they are\n");
			ret = -1;
			break;
		}
		img->pool_next += VENEER_SIZE;
		patched++;
	}
	if (patched) {
		if (host_protect((void *)img->pool, img->pool_end - img->pool,
				 GX_PROT_READ | GX_PROT_EXEC)) {
			host_log("gx: cannot close the veneer pool at %#lx\n",
				 (unsigned long)img->pool);
			return -1;
		}
		host_flush_icache((void *)img->pool, img->pool_next - img->pool);
	}
	if (leave_code && patched)
		host_log("gx: %d svcs left as they are, %d of them with a number that cannot be told\n",
			 patched, unknown);
	return ret ? ret : patched;
}

static long read_file_pieces(int fd, uint64_t off, uint8_t *dst, uint64_t len, uint64_t *done_out);

/* What mapping files cost, for the start's report (gmem_file_reads()). */
static uint64_t file_read_bytes, file_read_ns, file_read_worst_ns, file_read_worst_len;
static unsigned file_read_calls;

/* And finding the svcs in the code read (patch_syscalls()), for the same. */
static uint64_t patch_ns;

uint64_t gmem_patch_ns(void) { return patch_ns; }

void gmem_file_reads(uint64_t *bytes, uint64_t *ns, unsigned *calls, uint64_t *worst_ns, uint64_t *worst_len)
{
	*bytes = file_read_bytes;
	*ns = file_read_ns;
	*calls = file_read_calls;
	*worst_ns = file_read_worst_ns;
	*worst_len = file_read_worst_len;
}

static long read_file(int fd, uint64_t off, uint8_t *dst, uint64_t len)
{
	uint64_t done = 0, started = host_now_ns(), took;
	long ret = read_file_pieces(fd, off, dst, len, &done);

	took = host_now_ns() - started;
	if (gx_diag && done >= (1 << 20)) {
		char path[32], name[160];
		long n;

		snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
		n = lkl_sys_readlink(path, name, sizeof(name) - 1);
		name[n > 0 ? n : 0] = 0;
		host_log("gx: mapped file read: %s %lu KB at %lu in %lu ms\n", name, (unsigned long)(done >> 10),
			 (unsigned long)off, (unsigned long)(took / 1000000));
	}
	file_read_bytes += done;
	file_read_ns += took;
	file_read_calls++;
	if (took > file_read_worst_ns) {
		file_read_worst_ns = took;
		file_read_worst_len = done;
	}
	return ret;
}

static long read_file_pieces(int fd, uint64_t off, uint8_t *dst, uint64_t len, uint64_t *done_out)
{
	uint64_t done = 0;

	while (done < len) {
		long n = lkl_sys_pread64(fd, (char *)dst + done, len - done, off + done);

		if (n < 0) {
			*done_out = done;
			return n;
		}
		if (n == 0)
			break;
		done += n;
	}
	*done_out = done;
	return 0;
}

/* Takes one mapping of a chunk out of the arena. */
static void unmap_chunk(struct chunk *c, uint64_t base)
{
	host_shared_unmap(c->handle, (void *)base, c->size);
	set_states(page_of(base), 0, c->size / GX_PAGE);
	if (page_of(base) < search_hint)
		search_hint = page_of(base);
}

/* Where a mapping of a chunk goes. On a 2 MB boundary when the chunk is that
 * large: the host's kernel can then map it in 2 MB pieces instead of pages,
 * and its page tables are a resource that runs out (on Horizon, a few hundred
 * mappings of 16 MB made of pages take them all, and the next one fails). */
static uint64_t find_chunk_place(uint64_t size)
{
	return find_free_aligned(size / GX_PAGE, size >= (2UL << 20) ? 2UL << 20 : GX_PAGE);
}

/* Gets a chunk of the host's shared memory, mapped for ourselves. */
static struct chunk *new_chunk(uint64_t size, int pooled)
{
	struct chunk *c = NULL;

	for (int i = 0; i < MAX_CHUNKS && !c; i++)
		if (!chunks[i].size)
			c = &chunks[i];
	if (!c)
		return NULL;
	/* A place the host's kernel may have taken a page of without saying
	 * (host_occupied_in): then that becomes a hole and another is tried. */
	for (int tries = 0; ; tries++) {
		void *from;
		size_t piece;

		c->addr = find_chunk_place(size);
		c->handle = c->addr ? host_shared_new(size) : -1;
		if (c->handle < 0)
			return NULL;
		if (!host_shared_map(c->handle, (void *)c->addr, size, GX_PROT_READ | GX_PROT_WRITE))
			break;
		host_shared_free(c->handle);
		if (tries >= 8 || !host_occupied_in((void *)c->addr, size, &from, &piece))
			return NULL;
		set_states(page_of(GX_PAGE_DOWN(from)), PG_USED | PG_HOLE,
			   (GX_PAGE_UP((uint64_t)from + piece) - GX_PAGE_DOWN(from)) / GX_PAGE);
		/* A slot with a hole cannot be had whole any more (R5). */
		for (int i = slot_of(GX_PAGE_DOWN(from)); i <= slot_of((uint64_t)from + piece - 1); i++)
			if (i >= 0 && i < MAX_SLOTS)
				slot_unusable[i] = 1;
	}
	set_states(page_of(c->addr), PG_USED | PG_COMMITTED | GX_PROT_READ | GX_PROT_WRITE,
	       size / GX_PAGE);
	count_committed(size / GX_PAGE, page_of(c->addr) + size / GX_PAGE);
	if (++chunk_count > chunk_peak)
		chunk_peak = chunk_count;
	c->size = size;
	c->pooled = pooled;
	c->used = 0;
	if (pooled)
		memset(chunk_pages[c - chunks], 0, CHUNK_MAX_PAGES);
	return c;
}

/* Finds the memory of a shared file: a place in a chunk that small files
 * share, or a chunk of its own. Returns 0 if the host has none to give. */
static int alloc_shared(struct shared *s)
{
	uint64_t chunk_size = host_shared_chunk(), pages = s->size / GX_PAGE;
	struct chunk *c;

	if (chunk_size > CHUNK_MAX_PAGES * GX_PAGE)
		chunk_size = CHUNK_MAX_PAGES * GX_PAGE;
	if (!chunk_size || s->size > chunk_size / 4) {
		c = new_chunk(s->size, 0);
		if (!c)
			return 0;
		c->used = pages;
		s->chunk = c;
		s->off = 0;
		return 1;
	}
	for (int pass = 0; pass < 2; pass++) {
		for (int i = 0; i < MAX_CHUNKS; i++) {
			uint8_t *used = chunk_pages[i];
			uint64_t run = 0;

			c = &chunks[i];
			if (!c->size || !c->pooled)
				continue;
			for (uint64_t p = 0; p < c->size / GX_PAGE; p++) {
				run = used[p] ? 0 : run + 1;
				if (run < pages)
					continue;
				memset(&used[p + 1 - pages], 1, pages);
				c->used += pages;
				s->chunk = c;
				s->off = (p + 1 - pages) * GX_PAGE;
				/* The last file that was here left its contents. */
				memset((void *)(c->addr + s->off), 0, s->size);
				return 1;
			}
		}
		if (pass || !new_chunk(chunk_size, 1))
			break;
	}
	return 0;
}

static void free_shared(struct shared *s)
{
	struct chunk *c = s->chunk;

	if (c->pooled)
		memset(&chunk_pages[c - chunks][s->off / GX_PAGE], 0, s->size / GX_PAGE);
	c->used -= s->size / GX_PAGE;
	if (c->used)
		return;
	unmap_chunk(c, c->addr);
	count_committed(-(int64_t)(c->size / GX_PAGE), 0);
	host_shared_free(c->handle);
	chunk_count--;
	memset(c, 0, sizeof(*c));
}

static int kept_count;
static uint64_t kept_dropped;   /* see map_shared() */

/* Whether a file is of the kernel's memory filesystem, where a file that has
 * no page is a file that was never written. */
int gmem_in_memory_fs(int fd)
{
	struct lkl_statfs fs;
	long params[6] = { fd, (long)&fs };

	return !lkl_syscall(__lkl__NR_fstatfs, params) && (long)fs.f_type == RAMFS_MAGIC;
}

/* Opens the file behind a guest descriptor for ourselves. */
static int open_again(int fd)
{
	char path[32] = "/proc/self/fd/";
	int at = strlen(path), ours;

	for (int digit = 100000; digit; digit /= 10)
		if (fd >= digit || digit == 1)
			path[at++] = '0' + fd / digit % 10;
	path[at] = 0;
	ours = lkl_sys_open(path, LKL_O_RDWR, 0);
	return ours >= 0 ? ours : lkl_sys_open(path, LKL_O_RDONLY, 0);
}

/* Whether nothing can map the file again: it has no name, and nobody but us
 * has it open, not even in a message on its way between two sockets. The
 * kernel grants a write lease on exactly that condition. */
static int is_dead(const struct shared *s)
{
	long params[6] = { s->fd, LKL_F_SETLEASE, LKL_F_WRLCK };
	struct lkl_stat st;

	return s->own && !lkl_sys_fstat(s->fd, &st) && !st.st_nlink &&
	       !lkl_syscall(__lkl__NR_fcntl, params);
}

/* Fills the copy from the file, without making the kernel read holes: a file
 * of memory that was only sized, as shared memory is before it is mapped, is
 * all zeroes but for the page its last byte made (see ftruncate in gsys.c).
 * That page alone is read: with RWF_NOWAIT, which the memory filesystem
 * refuses (EOPNOTSUPP), every such file was read whole, 2 MB of zeroes
 * through the kernel with the memory lock in hand, 11 times a second on
 * Netflix (run 155). */
static void load_shared(const struct shared *s, int fd, const struct lkl_stat *st)
{
	if (gmem_in_memory_fs(fd)) {
		uint64_t last = GX_PAGE_DOWN(st->st_size - 1);

		if (!st->st_blocks)
			return;
		if ((uint64_t)st->st_blocks * 512 <= GX_PAGE && (uint64_t)st->st_size > GX_PAGE &&
		    lkl_sys_pread64(fd, (void *)(s->addr + last), st->st_size - last, last) ==
			    (long)(st->st_size - last))
			return;
	}
	read_file(fd, 0, (uint8_t *)s->addr, st->st_size);
}

/* Gives up the copy of a shared file: its contents go back to the file. */
static void close_shared(struct shared *s)
{
	struct lkl_stat st;

	if (s->kept)
		kept_count--;

	if (s->fd >= 0) {
		if (s->written && !lkl_sys_fstat(s->fd, &st)) {
			uint64_t len = (uint64_t)st.st_size < s->size ? (uint64_t)st.st_size : s->size;

			for (uint64_t done = 0; done < len;) {
				long n = lkl_sys_pwrite64(s->fd, (char *)s->addr + done, len - done, done);

				if (n <= 0)
					break;
				done += n;
			}
		}
		lkl_sys_close(s->fd);
	}
	if (s->chunk)
		free_shared(s);
	else
		release(s->addr, s->size);
	memset(s, 0, sizeof(*s));
}

/* Forgets a shared file that is dead: nothing of it is worth writing. */
static void discard_shared(struct shared *s)
{
	lkl_sys_close(s->fd);
	kept_count--;
	free_shared(s);
	memset(s, 0, sizeof(*s));
}

/* The files without a view are too many: the dead go, then the oldest in the
 * table until half are left. */
/* For the report, every 30 s: the files with shared mappings, what they hold
 * of the host's shared memory and of its pieces, and the largest ones; to
 * know what fills the 384 MB (runs 87-91). */
void gmem_report_shared(void)
{
	uint64_t viewed = 0, viewed_mb = 0, kept_mb = 0, copies = 0, top[4] = { 0 };
	uint64_t own = 0, own_mb = 0, pooled = 0, pooled_used = 0;

	host_lock_acquire(lock);
	for (int i = 0; i < MAX_SHARED; i++) {
		const struct shared *s = &shared[i];
		uint64_t size = s->size;

		if (!s->views && !s->kept)
			continue;
		if (s->views) {
			viewed++;
			viewed_mb += size;
		} else {
			kept_mb += size;
		}
		copies += !s->chunk;
		for (int k = 0; k < 4; k++)
			if (size > top[k]) {
				memmove(&top[k + 1], &top[k], (3 - k) * sizeof(top[0]));
				top[k] = size;
				break;
			}
	}
	for (int i = 0; i < MAX_CHUNKS; i++) {
		if (!chunks[i].size)
			continue;
		if (chunks[i].pooled) {
			pooled++;
			pooled_used += chunks[i].used;
		} else {
			own++;
			own_mb += chunks[i].size;
		}
	}
	host_lock_release(lock);
	host_log("gx: shared files: %lu mapped (%lu MB), %d kept without a mapping (%lu MB), %lu without "
		 "shared memory; the largest %lu, %lu, %lu, %lu KB; pieces: %lu of their own (%lu MB), %lu shared "
		 "by small files (%lu MB of %lu used)\n",
		 (unsigned long)viewed, (unsigned long)(viewed_mb >> 20), kept_count, (unsigned long)(kept_mb >> 20),
		 (unsigned long)copies, (unsigned long)(top[0] >> 10), (unsigned long)(top[1] >> 10),
		 (unsigned long)(top[2] >> 10), (unsigned long)(top[3] >> 10), (unsigned long)own,
		 (unsigned long)(own_mb >> 20), (unsigned long)pooled, (unsigned long)(pooled_used >> 8),
		 (unsigned long)(pooled * CHUNK_MAX_PAGES >> 8));
}

static void collect_shared(void)
{
	for (int i = 0; i < MAX_SHARED; i++)
		if (shared[i].kept && is_dead(&shared[i]))
			discard_shared(&shared[i]);
	for (int i = 0; i < MAX_SHARED && kept_count > KEEP_MAX / 2; i++)
		if (shared[i].kept)
			close_shared(&shared[i]);
}

/* The last view of a shared file is gone. The copy stays for a while: shared
 * memory is often unmapped by who filled it before who reads it maps it, and
 * writing it to the file and reading it back each time is most of the cost
 * of a picture going from one thread of Chromium to another. */
static void retire_shared(struct shared *s)
{
	if (!s->chunk || !s->own) {
		close_shared(s);
		return;
	}
	s->kept = 1;
	if (++kept_count > KEEP_MAX)
		collect_shared();
}

uint8_t *gmem_shared_peek(int fd, uint64_t *size)
{
	struct lkl_stat st;
	uint8_t *found = NULL;

	if (lkl_sys_fstat(fd, &st))
		return NULL;
	mem_lock(LOCK_OTHER);
	for (int i = 0; i < MAX_SHARED && !found; i++) {
		if ((shared[i].views || shared[i].kept) && shared[i].dev == st.st_dev &&
		    shared[i].ino == st.st_ino) {
			found = (uint8_t *)shared[i].addr;
			*size = shared[i].size;
		}
	}
	mem_unlock();
	return found;
}

/* How much of the arena a view takes: all of its file's chunk. */
static uint64_t view_span(const struct view *v)
{
	return v->object->chunk ? v->object->chunk->size : v->object->size;
}

/* Unmaps [addr, addr+size), which may hold views of shared files. */
static void unmap_range(uint64_t addr, uint64_t size)
{
	uint64_t end = addr + size;

	while (addr < end) {
		uint8_t kind = PS(page_of(addr)) & (PG_SHARED | PG_COPY | PG_HOLE);
		uint64_t run = GX_PAGE;
		struct view *v = NULL;

		while (addr + run < end &&
		       (PS(page_of(addr + run)) & (PG_SHARED | PG_COPY | PG_HOLE)) == kind)
			run += GX_PAGE;
		if (kind & PG_HOLE) {
			addr += run;   /* never the guest's */
			continue;
		}
		if (!kind) {
			release(addr, run);
			addr += run;
			continue;
		}
		for (int i = 0; i < MAX_VIEWS && !v; i++)
			if (views[i].pages && addr >= views[i].base &&
			    addr < views[i].base + view_span(&views[i]))
				v = &views[i];
		if (!v) {
			addr += GX_PAGE;   /* not the guest's to unmap */
			continue;
		}
		if (run > v->base + view_span(v) - addr)
			run = v->base + view_span(v) - addr;
		/* The mapping goes when the guest has unmapped as much as it
		 * was given, in however many pieces. */
		v->pages -= run / GX_PAGE < v->pages ? run / GX_PAGE : v->pages;
		if (!v->pages) {
			struct shared *s = v->object;

			if (kind == PG_SHARED)
				unmap_chunk(s->chunk, v->base);
			if (!--s->views)
				retire_shared(s);
		}
		addr += run;
	}
}

/* A shared mapping of a regular file. Returns 0 if this one cannot be shared
 * (not a regular file, a file that outgrew its copy...) and is to be mapped
 * as a private copy instead. */
static long map_shared(uint64_t len, int prot, int fd, uint64_t off)
{
	uint64_t size = GX_PAGE_UP(len), base = 0;
	struct shared *s = NULL, *slot = NULL;
	struct view *v = NULL;
	struct lkl_stat st;

	if (lkl_sys_fstat(fd, &st) || (st.st_mode & LKL_S_IFMT) != LKL_S_IFREG)
		return 0;
	/* A view is a copy of the file, and what write() puts in the file later
	 * does not show in it. Whoever maps a file it can write, in a view it
	 * cannot write through, means to see those writes (SQLite does, with
	 * its databases): better no view than one that lies, and such programs
	 * read the file instead when there is none. A file without a name is
	 * shared memory, which nobody writes to with write(). */
	if (!(prot & GX_PROT_WRITE) && st.st_nlink > 0 &&
	    (lkl_sys_fcntl(fd, LKL_F_GETFL, 0) & LKL_O_ACCMODE) == LKL_O_RDWR)
		return -19;   /* ENODEV */
	for (int i = 0; i < MAX_VIEWS && !v; i++)
		if (!views[i].pages)
			v = &views[i];
	for (int i = 0; i < MAX_SHARED; i++) {
		if (!shared[i].views && !shared[i].kept) {
			if (!slot)
				slot = &shared[i];
		} else if (shared[i].dev == st.st_dev && shared[i].ino == st.st_ino) {
			s = &shared[i];
		}
	}
	if (s && s->kept && off + size > s->size) {
		/* It grew since: start again from the file. */
		close_shared(s);
		slot = s;
		s = NULL;
	}
	if (!v || (!s && !slot))
		return 0;

	if (!s) {
		s = slot;
		memset(s, 0, sizeof(*s));
		s->size = GX_PAGE_UP((uint64_t)st.st_size > off + len ? (uint64_t)st.st_size : off + len);
		/* Out of shared memory: first what is kept for files without
		 * mappings (up to KEEP_MAX of them, pieces of their own for the
		 * large ones), then the one copy below. */
		if (!alloc_shared(s) && kept_count) {
			for (int i = 0; i < MAX_SHARED; i++)
				if (shared[i].kept && &shared[i] != s)
					close_shared(&shared[i]);
			kept_dropped++;
			alloc_shared(s);
		}
		if (s->chunk) {
			s->addr = s->chunk->addr + s->off;
		} else {
			/* No such memory on this host, or no more of it: one
			 * plain copy, which every view will be. Programs that
			 * tell their mappings apart by address (Chromium) do
			 * not survive it for long. */
			static int warned;

			if (warned++ < 4)
				host_log("gx: no shared memory for a file of %lu KB: its mappings "
					 "will all be at one address (%d pieces of shared memory; kept files "
					 "dropped %lu times)\n", (unsigned long)(s->size >> 10), chunk_count,
					 (unsigned long)kept_dropped);
			s->chunk = NULL;
			s->addr = find_free(s->size / GX_PAGE);
			if (!s->addr || commit(s->addr, s->size, GX_PROT_READ | GX_PROT_WRITE))
				return -GX_ENOMEM;
			set_states(page_of(s->addr),
			       PG_USED | PG_COMMITTED | PG_COPY | GX_PROT_READ | GX_PROT_WRITE,
			       s->size / GX_PAGE);
		}
		load_shared(s, fd, &st);
		s->dev = st.st_dev;
		s->ino = st.st_ino;
		s->fd = open_again(fd);
		s->own = s->fd >= 0;
		if (!s->own)
			s->fd = lkl_sys_dup(fd);
		s->views = 1;   /* held until this view exists or fails */
	} else {
		/* A file without shared memory has its one copy at one
		 * address: a second view at the same time would be there too,
		 * and Chromium's SharedMemoryTracker ends the process when two
		 * of its mappings are one (run 87). Refused instead, as a
		 * kernel out of memory would. */
		if (!s->chunk && s->views) {
			static int said;

			if (said++ < 4)
				host_log("gx: a second mapping of a file without shared memory refused\n");
			return -GX_ENOMEM;
		}
		if (s->kept) {
			s->kept = 0;
			kept_count--;
		}
		s->views++;
	}

	if (off + size > s->size) {
		host_log("gx: a shared file grew under its mappings; mapping a copy\n");
	} else if (!s->chunk) {
		base = s->addr;
		v->addr = base + off;
	} else {
		base = find_chunk_place(s->chunk->size);
		if (base && host_shared_map(s->chunk->handle, (void *)base, s->chunk->size, prot))
			base = 0;
		if (base)
			set_states(page_of(base),
			       PG_USED | PG_COMMITTED | PG_SHARED | (prot & PG_PROT),
			       s->chunk->size / GX_PAGE);
		v->addr = base + s->off + off;
	}
	if (!base) {
		if (!--s->views)
			close_shared(s);
		return 0;
	}
	v->base = base;
	v->pages = size / GX_PAGE;
	v->object = s;
	s->written |= prot & GX_PROT_WRITE;
	return (long)v->addr;
}

/*
 * Threads' stacks, committed as they are used. glibc reserves each stack
 * (2 MB for Chromium's threads) with MAP_STACK and no access, then makes all
 * but its guard readable and writable; committed whole, 70-80 threads held
 * some 150 MB that they never touch (a thread uses tens of KB). So of such a
 * run only its top STACK_EAGER is committed at once; the rest is readable
 * and writable for the guest but not there (PG_USED and the protection,
 * without PG_COMMITTED: a "lazy" page), and the first access to it commits
 * LAZY_CHUNK around the page (gmem_fault()). The exception handler of a host
 * that runs it on the faulting thread's stack must not do so for such a fault
 * (nx/exception.S, the PC's sigaltstack).
 */
#define STACK_EAGER (128UL << 10)
#define LAZY_CHUNK (128UL << 10)
#define MAX_STACKS 512
static struct { uint64_t start, end; } stacks[MAX_STACKS];

static int is_lazy(uint8_t state)
{
	return (state & (PG_USED | PG_COMMITTED | PG_SHARED | PG_COPY | PG_HOLE)) == PG_USED &&
	       (state & PG_PROT) && !is_wx(state);
}

static int in_stack(uint64_t addr, uint64_t end)
{
	static int eager = -1;   /* GX_EAGER_STACKS=1: committed whole, as before, to compare */

	if (eager < 0)
		eager = getenv("GX_EAGER_STACKS") != NULL;
	if (eager)
		return 0;
	for (int i = 0; i < MAX_STACKS; i++)
		if (stacks[i].end && addr >= stacks[i].start && end <= stacks[i].end)
			return 1;
	return 0;
}

static void note_stack(uint64_t addr, uint64_t size)
{
	for (int i = 0; i < MAX_STACKS; i++)
		if (!stacks[i].end) {
			stacks[i].start = addr;
			stacks[i].end = addr + size;
			return;
		}
}

static void forget_stacks(uint64_t addr, uint64_t size)
{
	for (int i = 0; i < MAX_STACKS; i++)
		if (stacks[i].end && stacks[i].start >= addr && stacks[i].end <= addr + size)
			stacks[i].end = 0;
}

/* Lock in hand: the lazy pages of the LAZY_CHUNK around addr, and of the one
 * below it (stacks grow down), committed. Whether addr's page now is. */
static int commit_lazy(uint64_t addr)
{
	uint64_t chunk = addr & ~(LAZY_CHUNK - 1);
	uint64_t lo = chunk >= (uint64_t)arena + LAZY_CHUNK ? chunk - LAZY_CHUNK : (uint64_t)arena;
	uint64_t hi = chunk + LAZY_CHUNK;

	if (hi > (uint64_t)arena + arena_size)
		hi = (uint64_t)arena + arena_size;
	for (uint64_t p = page_of(lo), q; p < page_of(hi); p = q) {
		uint8_t state = PS(p);

		for (q = p + 1; q < page_of(hi) && PS(q) == state; q++)
			;
		if (!is_lazy(state) || lazy_file_at((uint64_t)arena + p * GX_PAGE))
			continue;   /* a file's are read, not committed empty */
		if (commit_host(arena + p * GX_PAGE, (q - p) * GX_PAGE, DATA_PROT))
			continue;
		renew_pages(p, q - p);
		set_states(p, state | PG_COMMITTED, q - p);
		count_committed(q - p, q);
		lazy_committed_pages += q - p;
	}
	lazy_commits++;
	return (PS(page_of(addr)) & PG_COMMITTED) != 0;
}

/*
 * Before a syscall of a thread whose stack has gone down into its lazy part:
 * the lazy pages from sp up committed, so that the kernel never touches one.
 * It would fault holding its processor, and the fault wants the lock of the
 * guest's memory, which a thread in mmap holds while it waits for that
 * processor to read a file (the code review: a deadlock). The syscall's
 * buffers on the stack are above sp. Cheap when the stack is not deep: a
 * compare with what the thread knows of its stack.
 */
void gmem_stack_syscall(uint64_t sp, struct gx_thread *t)
{
	if (!t || !arena || !in_arena(sp, 1))
		return;
	if (!t->stack_top || sp < t->stack_lo || sp >= t->stack_top) {
		/* Its stack, once (or again, if it is on another now). */
		t->stack_lo = t->stack_top = t->stack_ready = 0;
		mem_lock(LOCK_MMAP);
		for (int i = 0; i < MAX_STACKS; i++)
			if (stacks[i].end && sp >= stacks[i].start && sp < stacks[i].end) {
				t->stack_lo = stacks[i].start;
				t->stack_top = stacks[i].end;
				t->stack_ready = stacks[i].end - STACK_EAGER;
			}
		mem_unlock();
		if (!t->stack_top) {
			t->stack_lo = sp;   /* not a stack of ours: not asked again here */
			t->stack_top = sp + 1;
			t->stack_ready = 0;
		}
	}
	if (sp >= t->stack_ready)
		return;
	/* Down to a LAZY_CHUNK, as a fault on the stack does: committed page
	 * by page as the stack went down, each piece was a mapping of its own
	 * for the host (two of Horizon's records each: +200 on the PC bench). */
	sp &= ~(LAZY_CHUNK - 1);
	if (sp < t->stack_lo)
		sp = t->stack_lo;
	mem_lock(LOCK_MMAP);
	for (uint64_t p = page_of(sp), q, end = page_of(t->stack_ready); p < end; p = q) {
		uint8_t state = PS(p);

		for (q = p + 1; q < end && PS(q) == state; q++)
			;
		if (!is_lazy(state) || commit_host(arena + p * GX_PAGE, (q - p) * GX_PAGE, DATA_PROT))
			continue;
		renew_pages(p, q - p);
		set_states(p, state | PG_COMMITTED, q - p);
		count_committed(q - p, q);
		lazy_committed_pages += q - p;
	}
	t->stack_ready = sp;
	mem_unlock();
}

/*
 * A fixed mapping of nothing (PROT_NONE, private, anonymous) over data: how
 * V8 decommits its pages. Unmapped and mapped anew, each piece of it cut the
 * host's mapping around it, two records of the kernel each (run 85 ran out
 * of them). It is what mprotect(PROT_NONE) after madvise() is, and done so:
 * runs of committed data shorter than GIVE_BACK_MIN are zeroed and kept as
 * data given up (give_back_units() gives them back with their neighbours
 * when the run is long enough), longer ones go back to the host at once.
 * Only over pages the host has readable and writable, and that are nothing
 * else: free, reserved, data with no access or read and write; and when
 * there is little to zero. Returns 1 if so done, 0 to map it the usual way.
 */
#define KEEP_ZERO_MAX ((2UL << 20) / GX_PAGE)

static int keep_over_data(uint64_t addr, uint64_t size)
{
	const uint8_t data = PG_USED | PG_COMMITTED;
	uint64_t first = page_of(addr), n = size / GX_PAGE, zero = 0, committed = 0;
	static int off = -1;   /* GX_FIXED_UNMAP=1: as before, to compare */

	if (off < 0)
		off = getenv("GX_FIXED_UNMAP") != NULL;
	if (off)
		return 0;

	for (int i = 0; i < MAX_IMAGES; i++)
		if (images[i].end && addr < images[i].end && addr + size > images[i].start)
			return 0;
	for (uint64_t p = first, q; p < first + n; p = q) {
		uint8_t s = PS(p);

		if (s != 0 && s != PG_USED && s != data && s != (data | DATA_PROT))
			return 0;
		for (q = p + 1; q < first + n && (PS(q) & PG_COMMITTED) == (s & PG_COMMITTED); q++) {
			uint8_t t = PS(q);

			if (t != 0 && t != PG_USED && t != data && t != (data | DATA_PROT))
				return 0;
		}
		if (!(s & PG_COMMITTED))
			continue;
		committed += q - p;
		if (q - p < GIVE_BACK_MIN)
			for (uint64_t k = p; k < q; k++)
				zero += !disc(k);
	}
	if (!committed || zero > KEEP_ZERO_MAX)
		return 0;
	for (uint64_t p = first, q; p < first + n; p = q) {
		for (q = p + 1; q < first + n && (PS(q) & PG_COMMITTED) == (PS(p) & PG_COMMITTED); q++)
			;
		if (!(PS(p) & PG_COMMITTED) ||
		    (q - p >= GIVE_BACK_MIN && !host_decommit(arena + p * GX_PAGE, (q - p) * GX_PAGE))) {
			if (PS(p) & PG_COMMITTED)
				count_committed(-(int64_t)(q - p), 0);
			renew_pages(p, q - p);
			set_states(p, PG_USED, q - p);
			continue;
		}
		for (uint64_t k = p; k < q; k++) {
			if (!disc(k))
				memset(arena + k * GX_PAGE, 0, GX_PAGE);
			unmark_ahead(k);
		}
		set_states(p, data, q - p);
		for (uint64_t k = p; k < q; k++)
			discard(k);
	}
	if (first < search_hint)
		search_hint = first;
	give_back_units(first, n);
	fixed_kept++;
	fixed_kept_pages += zero;
	return 1;
}

/*
 * Files mapped privately, loaded when first touched. A mapping of a file was
 * read whole into the guest's memory: Chromium's binary alone is 266 MB, of
 * which a page touches about half (128 MB on the PC, GX_TOUCH). Now a mapping
 * of LAZY_FILE_MIN or more is left uncommitted, its pages lazy (PG_USED and
 * the protection, without PG_COMMITTED, as a stack's: is_lazy()), and the
 * first access to one commits and reads the piece of FILE_CHUNK around it
 * (gmem_fault()). Its svcs are found when it is mapped, reading the file into
 * memory of the host's own, and their veneers written then, as before: the
 * pool is never opened again while the code runs, only the branch to each
 * veneer is put in its piece when that is read. Widevine (unpatched_fd) is
 * read whole as before. Only with GX_LAZY_FILES=1 (GX_FILE_CHUNK_KB): on the
 * PC bench it saved little and cost much (report 6.9).
 */
#define LAZY_FILE_MIN (1UL << 20)
#define MAX_LAZY_FILES 256
#define MAX_FILE_PATCHES 65536
static struct lazy_file {
	uint64_t start, end;    /* the mapping; end 0: the slot is free */
	uint64_t data_end;      /* where the file's bytes end in it: zeroes after */
	uint64_t off;           /* the file's offset at start */
	int fd;                 /* ours, the kernel's */
	uint32_t first, count;  /* its branches in file_patches[] */
} lazy_files[MAX_LAZY_FILES];
static struct { uint64_t site; uint32_t insn; } file_patches[MAX_FILE_PATCHES];
static uint32_t file_patch_count;
static uint64_t file_chunk;   /* bytes, see file_chunk_size() */

static int lazy_files_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *kb = getenv("GX_FILE_CHUNK_KB");

		on = getenv("GX_LAZY_FILES") != NULL;   /* off: see the measures in the report (6.9) */
		file_chunk = (kb && atol(kb) >= 4 ? (uint64_t)atol(kb) << 10 : 256UL << 10) & ~(GX_PAGE - 1);
	}
	return on;
}

static struct lazy_file *lazy_file_at(uint64_t addr)
{
	for (int i = MAX_LAZY_FILES; i-- > 0;)
		if (lazy_files[i].end && addr >= lazy_files[i].start && addr < lazy_files[i].end)
			return &lazy_files[i];
	return NULL;
}

/* [addr, addr+size) going away: the files wholly in it are forgotten. */
static void forget_lazy_files(uint64_t addr, uint64_t size)
{
	for (int i = 0; i < MAX_LAZY_FILES; i++)
		if (lazy_files[i].end && lazy_files[i].start >= addr && lazy_files[i].end <= addr + size) {
			lkl_sys_close(lazy_files[i].fd);
			lazy_files[i].end = 0;
		}
}

/* The veneers of the svcs of code that will be read later, written now, and
 * the branch to put at each svc kept. The file is read in pieces into memory
 * of the host's own. */
static int plan_svcs(uint64_t addr, uint64_t len, int fd, uint64_t off, uint32_t *first, uint32_t *count)
{
	const uint64_t piece = 1UL << 20;
	uint32_t *buf = malloc(piece);
	struct image *img = image_of(addr);
	int opened = 0, ret = 0;

	*first = file_patch_count;
	*count = 0;
	if (!buf)
		return -1;
	for (uint64_t done = 0; done < len && !ret;) {
		uint64_t n = len - done < piece ? len - done : piece;

		if (read_file(fd, off + done, (uint8_t *)buf, n) < 0) {
			ret = -1;
			break;
		}
		for (uint64_t k = 0; k < n / 4; k++) {
			uint64_t site = addr + done + k * 4;
			int64_t to_veneer, back;
			uint32_t *v;

			if (buf[k] != SVC0)
				continue;
			if (!img)
				img = adopt_image(addr, GX_PAGE_UP(len));   /* whole pages, as patch_syscalls() */
			if (!img || img->pool_next + VENEER_SIZE > img->pool_end || file_patch_count >= MAX_FILE_PATCHES) {
				host_log("gx: no veneer left for the svc at %#lx\n", (unsigned long)site);
				ret = -1;
				break;
			}
			if (!opened) {
				if (host_protect((void *)img->pool, img->pool_end - img->pool, GX_PROT_READ | GX_PROT_WRITE)) {
					ret = -1;
					break;
				}
				opened = 1;
			}
			v = (uint32_t *)img->pool_next;
			to_veneer = (int64_t)(img->pool_next - site);
			back = (int64_t)(site + 4 - (img->pool_next + 5 * 4));
			if (to_veneer >= BRANCH_RANGE || back <= -BRANCH_RANGE) {
				host_log("gx: the svc at %#lx is too far from its veneer pool\n", (unsigned long)site);
				ret = -1;
				break;
			}
			v[0] = 0xA9BF47F0u; /* stp x16, x17, [sp, #-16]! */
			v[1] = 0x10000070u; /* adr x16, exit */
			v[2] = 0x58000091u; /* ldr x17, trampoline */
			v[3] = 0xD61F0220u; /* br  x17 */
			v[4] = 0xA8C147F0u; /* exit: ldp x16, x17, [sp], #16 */
			v[5] = 0x14000000u | (((uint32_t)(back >> 2)) & 0x03FFFFFFu);
			*(uint64_t *)&v[6] = (uint64_t)gx_svc_trampoline;
			file_patches[file_patch_count].site = site;
			file_patches[file_patch_count++].insn = 0x14000000u | (((uint32_t)(to_veneer >> 2)) & 0x03FFFFFFu);
			(*count)++;
			img->pool_next += VENEER_SIZE;
		}
		done += n;
	}
	free(buf);
	if (opened) {
		if (host_protect((void *)img->pool, img->pool_end - img->pool, GX_PROT_READ | GX_PROT_EXEC))
			return -1;
		host_flush_icache((void *)img->pool, img->pool_next - img->pool);
	}
	return ret;
}

/* Lock in hand: the lazy pages of a file's mapping in the FILE_CHUNK around
 * addr, committed and read. Whether addr's page now is there. */
static int load_file_chunk(uint64_t addr)
{
	struct lazy_file *lf = lazy_file_at(addr);
	uint64_t started = host_now_ns(), took, lo, hi;

	if (!lf)
		return 0;
	lo = addr & ~(file_chunk - 1);
	hi = lo + file_chunk;
	if (lo < lf->start)
		lo = lf->start;
	if (hi > lf->end)
		hi = lf->end;
	for (uint64_t p = page_of(lo), q; p < page_of(hi); p = q) {
		uint8_t state = PS(p);
		uint64_t a, n, prot;

		for (q = p + 1; q < page_of(hi) && PS(q) == state; q++)
			;
		if (!is_lazy(state))
			continue;
		a = (uint64_t)arena + p * GX_PAGE;
		n = (q - p) * GX_PAGE;
		prot = state & PG_PROT;
		if (commit_host((void *)a, n, DATA_PROT))
			continue;
		if (a < lf->data_end &&
		    read_file(lf->fd, lf->off + (a - lf->start), (uint8_t *)a, (lf->data_end - a < n ? lf->data_end - a : n)) < 0)
			host_log("gx: a mapped file could not be read at %#lx\n", (unsigned long)a);
		for (uint32_t i = lf->first; i < lf->first + lf->count; i++)
			if (file_patches[i].site >= a && file_patches[i].site < a + n)
				*(uint32_t *)file_patches[i].site = file_patches[i].insn;
		if (prot != DATA_PROT && host_protect((void *)a, n, prot))
			host_log("gx: a piece of a mapped file could not be given its protection at %#lx\n", (unsigned long)a);
		if (prot & GX_PROT_EXEC)
			host_flush_icache((void *)a, n);
		renew_pages(p, q - p);
		set_states(p, state | PG_COMMITTED, q - p);
		count_committed(q - p, q);
		file_loaded_pages += q - p;
	}
	file_loads++;
	took = host_now_ns() - started;
	file_load_ns += took;
	if (took > file_load_worst_ns)
		file_load_worst_ns = took;
	return (PS(page_of(addr)) & PG_COMMITTED) != 0;
}

/* Every lazy page of a file in [addr, addr+size) read: before what changes
 * pages as they are (mprotect), which would otherwise commit them empty. */
static void load_file_range(uint64_t addr, uint64_t size)
{
	for (uint64_t a = addr & ~(GX_PAGE - 1); a < addr + size; a += GX_PAGE)
		if (is_lazy(PS(page_of(a))) && lazy_file_at(a))
			load_file_chunk(a);
}

/* A private mapping of a file, left to be read when touched (see above), or
 * 0 to read it now. */
static long map_file_lazily(uint64_t addr, uint64_t len, int prot, int fd, uint64_t off)
{
	uint64_t size = GX_PAGE_UP(len);
	struct lazy_file *lf = NULL;
	uint32_t first, count = 0;
	int ours;

	if (!lazy_files_on() || size < LAZY_FILE_MIN || fd == unpatched_fd || !(prot & PG_PROT))
		return 0;
	for (int i = 0; i < MAX_LAZY_FILES && !lf; i++)
		if (!lazy_files[i].end)
			lf = &lazy_files[i];
	if (!lf || (ours = lkl_sys_dup(fd)) < 0)
		return 0;
	if ((prot & GX_PROT_EXEC) && plan_svcs(addr, len, fd, off, &first, &count) < 0) {
		lkl_sys_close(ours);
		return -GX_ENOMEM;
	}
	if (!count)
		first = file_patch_count;
	if (commit(addr, size, 0))
		return -GX_ENOMEM;
	set_states(page_of(addr), PG_USED | (prot & PG_PROT), size / GX_PAGE);
	lf->start = addr;
	lf->end = addr + size;
	lf->data_end = addr + len;
	lf->off = off;
	lf->fd = ours;
	lf->first = first;
	lf->count = count;
	file_lazy_pages += size / GX_PAGE;
	if (prot & GX_PROT_EXEC) {
		struct image *img = image_of(addr);

		if (img && !img->path[0] && fd >= 0 && fd < MAX_FD_PATHS) {
			memcpy(img->path, fd_paths[fd], sizeof(img->path));
			maps_generation++;
		}
	}
	return (long)addr;
}

static long do_mmap(uint64_t addr, uint64_t len, int prot, int flags, int fd, uint64_t off)
{
	uint64_t size = GX_PAGE_UP(len);
	int anonymous = (flags & GX_MAP_ANONYMOUS) || fd < 0;
	long ret;

	if (!len)
		return -GX_EINVAL;

	if (!anonymous && (flags & GX_MAP_SHARED) &&
	    !(flags & (GX_MAP_FIXED | GX_MAP_FIXED_NOREPLACE)) && !(prot & GX_PROT_EXEC) &&
	    !(off & (GX_PAGE - 1))) {
		ret = map_shared(len, prot, fd, off);
		if (ret)
			return ret;
	}

	if (flags & (GX_MAP_FIXED | GX_MAP_FIXED_NOREPLACE)) {
		if ((addr & (GX_PAGE - 1)) || !in_arena(addr, size))
			return -GX_ENOMEM;
		for (uint64_t p = page_of(addr); p < page_of(addr) + size / GX_PAGE; p++)
			if (PS(p) & PG_HOLE)
				return -GX_ENOMEM;
		if (flags & GX_MAP_FIXED_NOREPLACE) {
			for (uint64_t p = page_of(addr); p < page_of(addr) + size / GX_PAGE; p++)
				if (PS(p) & PG_USED)
					return -17; /* EEXIST */
		}
		if (anonymous && !(prot & PG_PROT) && !(flags & GX_MAP_SHARED) && keep_over_data(addr, size))
			return (long)addr;
		unmap_range(addr, size);
	} else {
		if (anonymous && (size > MAPPING_MAX ||
				  (size > MAPPING_ODD_MAX && (size & (size - 1))))) {
			static int said;

			if (said++ < 8)
				host_log("gx: %lu MB of addresses refused: more than gx gives at once\n",
					 (unsigned long)(size >> 20));
			return -GX_ENOMEM;
		}
		addr = anonymous ? find_free_anonymous(size) : new_image(size);
		if (!addr) {
			if (size >= (1UL << 30))
				report_no_room(size);
			return -GX_ENOMEM;
		}
		if (size >= (8UL << 30) && getenv("GX_BIG_MAPS"))
			host_log("gx: %lu MB of addresses at arena + %lu GB (prot %d)\n",
				 (unsigned long)(size >> 20),
				 (unsigned long)((addr - (uint64_t)arena) >> 30), prot);
	}

	if (anonymous && (flags & GX_MAP_STACK))
		note_stack(addr, size);
	if (anonymous && (prot & PG_PROT) == WX_PROT) {
		/* Nothing of it is there until it is touched: see gmem_fault(). */
		if (commit(addr, size, 0))
			return -GX_ENOMEM;
		set_states(page_of(addr), PG_USED | WX_PROT, size / GX_PAGE);
		return (long)addr;
	}
	if (anonymous) {
		/* Data is the host's to read and write whatever the guest says. */
		if ((prot & PG_PROT) && is_data(addr, prot)) {
			if (commit_host((void *)addr, size, DATA_PROT))
				return -GX_ENOMEM;
			count_committed(size / GX_PAGE, page_of(addr) + size / GX_PAGE);
			set_states(page_of(addr), PG_USED | PG_COMMITTED | (prot & PG_PROT),
			       size / GX_PAGE);
			return (long)addr;
		}
		return commit(addr, size, prot) ? -GX_ENOMEM : (long)addr;
	}

	ret = map_file_lazily(addr, len, prot, fd, off);
	if (ret)
		return ret;
	if (commit(addr, size, GX_PROT_READ | GX_PROT_WRITE))
		return -GX_ENOMEM;
	ret = read_file(fd, off, (uint8_t *)addr, len);
	if (ret < 0) {
		release(addr, size);
		return ret;
	}
	if (prot & GX_PROT_EXEC) {
		struct image *img;

		uint64_t patch_started = host_now_ns();
		int patched = patch_syscalls(addr, size, fd == unpatched_fd);

		patch_ns += host_now_ns() - patch_started;
		if (patched < 0) {
			release(addr, size);
			return -GX_ENOMEM;
		}
		host_flush_icache((void *)addr, size);
		/* The image now has code from this file: that is its name. */
		img = image_of(addr);
		if (img && !img->path[0] && fd >= 0 && fd < MAX_FD_PATHS) {
			memcpy(img->path, fd_paths[fd], sizeof(img->path));
			maps_generation++;
		}
	}
	if (prot != (GX_PROT_READ | GX_PROT_WRITE)) {
		if (prot & PG_PROT) {
			if (host_protect((void *)addr, size, prot)) {
				release(addr, size);
				return -GX_ENOMEM;
			}
			set_states(page_of(addr),
			       PG_USED | PG_COMMITTED | (prot & PG_PROT), size / GX_PAGE);
		} else {
			release(addr, size);
			commit(addr, size, 0);
		}
	}
	if (prot & PG_PROT)
		touch_track(addr, size);
	return (long)addr;
}

long gmem_mmap(uint64_t addr, uint64_t len, int prot, int flags, int fd, uint64_t off,
	       const struct gx_frame *from)
{
	long ret;

	mem_lock(LOCK_MMAP);
	caller = from;
	caller_op = 'm';
	ret = do_mmap(addr, len, prot, flags, fd, off);
	if (len >= (16UL << 20) || ret < 0)
		note_mapping('m', ret < 0 ? 0 : (uint64_t)ret, len, addr, ret);
	caller = NULL;
	mem_unlock();
	return ret;
}

long gmem_reserve_image(uint64_t span)
{
	uint64_t addr;

	mem_lock(LOCK_MMAP);
	addr = new_image(GX_PAGE_UP(span));
	if (addr)
		commit(addr, GX_PAGE_UP(span), 0);
	mem_unlock();
	return addr ? (long)addr : -GX_ENOMEM;
}

long gmem_munmap(uint64_t addr, uint64_t len, const struct gx_frame *from)
{
	uint64_t size = GX_PAGE_UP(len);

	if ((addr & (GX_PAGE - 1)) || !in_arena(addr, size))
		return -GX_EINVAL;
	mem_lock(LOCK_MUNMAP);
	caller = from;
	caller_op = 'u';
	unmap_range(addr, size);
	forget_stacks(addr, size);
	caller_op = 'p';
	for (int i = 0; i < MAX_IMAGES; i++) {
		struct image *img = &images[i];

		if (!img->end || addr > img->start || addr + size < img->end)
			continue;
		release(img->pool, img->pool_end - img->pool);
		memset(img, 0, sizeof(*img));
		maps_generation++;
	}
	caller = NULL;
	mem_unlock();
	return 0;
}

long gmem_mprotect(uint64_t addr, uint64_t len, int prot)
{
	uint64_t size = GX_PAGE_UP(len);
	uint64_t first, n;
	long ret = 0;
	int give_up = 0;

	if ((addr & (GX_PAGE - 1)) || !in_arena(addr, size))
		return -GX_ENOMEM;
	mem_lock(LOCK_MPROTECT);
	load_file_range(addr, size);
	first = page_of(addr);
	n = size / GX_PAGE;
	/* Pages are handled in runs that share a state, so that a run mapped
	 * PROT_NONE is committed and the others only change protection. */
	for (uint64_t p = first; p < first + n && !ret;) {
		uint64_t q = p;
		uint64_t run_addr = (uint64_t)arena + p * GX_PAGE;

		while (q < first + n && PS(q) == PS(p))
			q++;
		touch_cause = 1;
		touch_untrack(p, q - p, 1);
		if (!(PS(p) & PG_USED) || (PS(p) & PG_HOLE)) {
			ret = -GX_ENOMEM;
		} else if (PS(p) & PG_COPY) {
			/* One protection cannot suit every view of the copy. */
		} else if ((prot & PG_PROT) == WX_PROT && !(PS(p) & PG_SHARED)) {
			/* The host's protection follows when the page is touched:
			 * see gmem_fault(). */
			set_states(p, PG_USED | WX_PROT | (PS(p) & PG_COMMITTED), q - p);
		} else if (!(PS(p) & PG_COMMITTED)) {
			uint64_t run_len = (q - p) * GX_PAGE;

			if (!(prot & PG_PROT)) {
				/* reserved it was, reserved it stays; a lazy page
				 * (see is_lazy()) is reserved again */
				if (is_lazy(PS(p)))
					set_states(p, PG_USED, q - p);
			} else if (is_data(run_addr, prot) && !(PS(p) & PG_PROT) &&
				   run_len > STACK_EAGER && in_stack(run_addr, run_addr + run_len)) {
				/* A thread's stack: its top now, the rest when used. */
				uint64_t top = run_addr + run_len - STACK_EAGER;

				if (commit_host((void *)top, STACK_EAGER, DATA_PROT)) {
					ret = -GX_ENOMEM;
				} else {
					renew_pages(page_of(top), STACK_EAGER / GX_PAGE);
					set_states(page_of(top), PG_USED | PG_COMMITTED | (prot & PG_PROT),
						   STACK_EAGER / GX_PAGE);
					count_committed(STACK_EAGER / GX_PAGE, page_of(top) + STACK_EAGER / GX_PAGE);
					set_states(p, PG_USED | (prot & PG_PROT), (top - run_addr) / GX_PAGE);
				}
			} else if (is_data(run_addr, prot) ? commit_data(run_addr, run_len, prot)
							   : commit(run_addr, run_len, prot))
				ret = -GX_ENOMEM;
		} else if (!(PS(p) & (PG_SHARED | GX_PROT_EXEC)) && is_data(run_addr, prot)) {
			/* Data: the protection is the guest's idea of it, no more.
			 * Accessible, it is no longer given up. Made inaccessible,
			 * it is given up if it is zeroes: PartitionAlloc decommits
			 * by madvise() first, while the pages are still writable,
			 * then mprotect(PROT_NONE), and those pages were kept for
			 * good (run 70: the guest's memory ran out, and on the PC
			 * 130 MB of a gigabyte were such). A page of zeroes given
			 * back comes back as zeroes. */
			for (uint64_t k = p; k < q; k++) {
				unmark_ahead(k);
				if (prot & PG_PROT)
					undiscard(k);
				else if (disc(k) || page_is_zero(k))
					discard(k);   /* known zeroes need no look */
				else
					undiscard(k);
			}
			if (!(prot & PG_PROT))
				give_up = 1;
			set_states(p, PG_USED | PG_COMMITTED | (prot & PG_PROT), q - p);
		} else {
			/* Dropping all access keeps the contents: the guest may
			 * restore it. Code made data is readable and writable for
			 * the host whatever the guest asks, as data is (above: the
			 * protection of data is the guest's idea of it): what gx
			 * does to data with the lock in hand, page_is_zero() and
			 * the zeroing of madvise(), reads and writes it, and a
			 * fault there would take the lock again. */
			int host_prot = !(PS(p) & PG_SHARED) && is_data(run_addr, prot) ? DATA_PROT : prot;

			if (host_protect((void *)run_addr, (q - p) * GX_PAGE, host_prot)) {
				/* A view of a shared file may be stuck with the
				 * protection it was mapped with. */
				if (!(PS(p) & PG_SHARED))
					ret = -13; /* EACCES: the host refuses this protection */
			} else {
				/* Data made code is mapped anew by some hosts. */
				renew_pages(p, q - p);
				set_states(p, PG_USED | PG_COMMITTED | (prot & PG_PROT) |
				       (PS(p) & PG_SHARED), q - p);
			}
		}
		p = q;
	}
	if (give_up)
		give_back_units(first, n);
	mem_unlock();
	return ret;
}

/* Data the guest has given up (inaccessible, and zeroes: cleared by madvise,
 * or found so when made inaccessible) goes back to the host by runs of at
 * least GIVE_BACK_MIN pages around [first, first+n). The guest still has the
 * addresses, inaccessible; making them accessible again commits them anew,
 * zeroes as they were. Whole units at first (what the host gave in one
 * piece goes back in one piece, at no cost in the host's records), and they
 * almost never were: PartitionAlloc keeps a few pages of each of its 2 MB
 * pieces, and gives up the rest, 147 MB on the PC in runs of 256 KB to just
 * under 1 MB (run 70 ran out of memory on the Switch). A run given back from
 * inside a mapping costs the host two records; 256 KB at least keeps that
 * to a few hundred (GIVE_BACK_MIN, above with reclaim()'s). */

static int data_given_up(uint64_t p)
{
	return PS(p) == (PG_USED | PG_COMMITTED) && disc(p) && !ahd(p);
}

static void give_back_units(uint64_t first, uint64_t n)
{
	const uint64_t pages = arena_size / GX_PAGE;

	for (uint64_t p = first; p < first + n && p < pages;) {
		uint64_t a = p, b = p;

		if (!data_given_up(p)) {
			p++;
			continue;
		}
		while (a > 0 && data_given_up(a - 1))
			a--;
		while (b < pages && data_given_up(b))
			b++;
		p = b;
		if (b - a < GIVE_BACK_MIN || host_decommit(arena + a * GX_PAGE, (b - a) * GX_PAGE))
			continue;
		renew_pages(a, b - a);
		set_states(a, PG_USED, b - a);
		count_committed(-(int64_t)(b - a), 0);
		pages_given_back += b - a;
	}
}

long gmem_madvise(uint64_t addr, uint64_t len, int advice, const struct gx_frame *from)
{
	uint64_t size = GX_PAGE_UP(len);

	if ((addr & (GX_PAGE - 1)) || !in_arena(addr, size))
		return -GX_EINVAL;
	if (advice != MADV_DONTNEED)
		return 0;
	/* Private anonymous memory reads as zeroes afterwards, and allocators
	 * count on it. */
	mem_lock(LOCK_MADVISE);
	touch_cause = 2;
	touch_untrack(page_of(addr), size / GX_PAGE, 1);
	for (uint64_t p = page_of(addr), end = p + size / GX_PAGE; p < end;) {
		uint8_t state = PS(p);
		uint64_t q = p;

		while (q < end && PS(q) == state)
			q++;
		if (!(state & PG_COMMITTED) || (state & (PG_SHARED | PG_COPY))) {
			/* nothing there, or not private */
		} else if (is_wx(state) && q - p < GIVE_BACK_MIN) {
			/* A small run of compiled code discarded (V8 lets go of
			 * the pages of code it freed, one or a few at a time):
			 * kept as it is. madvise is a hint, and the contents
			 * undefined after it; giving the run back cut the
			 * mapping around it in pieces for the kernel, two records
			 * each, and run 85 ran out of records (8,500) with 2,000
			 * such discards. The pages come back into use when V8
			 * writes code there again. */
			wx_discards_kept++;
			wx_discards_kept_pages += q - p;
		} else if (is_wx(state)) {
			/* Not to be written to from here: it may be executable.
			 * Noted with the code given up (op 'a'): run 84 jumped
			 * into a page of code whose first words were zeroes, as a
			 * page committed anew is. */
			caller = from;
			caller_op = 'a';
			note_given_up((uint64_t)arena + p * GX_PAGE, (q - p) * GX_PAGE, state);
			caller = NULL;
			host_decommit(arena + p * GX_PAGE, (q - p) * GX_PAGE);
			set_states(p, PG_USED | WX_PROT, q - p);
			count_committed(-(int64_t)(q - p), 0);
		} else if ((state & GX_PROT_WRITE) ||
			   (!(state & PG_PROT) && is_data((uint64_t)arena + p * GX_PAGE, 0))) {
			/* Cleared and kept, also what has no access (how
			 * PartitionAlloc decommits): giving it back would cut the
			 * host's mapping in pieces. What has no access goes back
			 * by whole units, below. */
			/* Zeroed a couple of MB at a time with the lock let go
			 * between (a run of hundreds of MB, V8's, kept every other
			 * thread's memory waiting for as long as the memset), and
			 * each chunk looked at again once the lock is back: it is
			 * zeroed only if it is still what it was. */
			for (uint64_t z = p, ze; z < q; z = ze) {
				ze = z + (2UL << 20) / GX_PAGE < q ? z + (2UL << 20) / GX_PAGE : q;
				if (z > p) {
					mem_unlock();
					mem_lock(LOCK_MADVISE);
					for (uint64_t k = z; k < ze; k++)
						if (PS(k) != state)
							goto changed;
				}
				memset(arena + z * GX_PAGE, 0, (ze - z) * GX_PAGE);
				for (uint64_t k = z; k < ze; k++) {
					unmark_ahead(k);
					if (!(state & PG_PROT))
						discard(k);
				}
			}
changed:
		} else if (!(state & PG_PROT)) {
			host_decommit(arena + p * GX_PAGE, (q - p) * GX_PAGE);
			set_states(p, PG_USED, q - p);
			count_committed(-(int64_t)(q - p), 0);
		}
		p = q;
	}
	give_back_units(page_of(addr), size / GX_PAGE);
	mem_unlock();
	return 0;
}

int gmem_accessible(uint64_t addr, uint64_t len, int write)
{
	uint8_t need = PG_COMMITTED | (write ? GX_PROT_WRITE : GX_PROT_READ);

	if (!len || !in_arena(addr, 1))
		return 1;   /* not ours to judge: the host's own memory */
	if (!in_arena(addr, len))
		return 0;
	for (uint64_t p = page_of(addr); p <= page_of(addr + len - 1); p++)
		if ((PS(p) & need) != need && !is_wx(PS(p)) &&
		    !(is_lazy(PS(p)) && (PS(p) & need & PG_PROT)))
			return 0;
	return 1;
}

void gmem_set_brk(uint64_t start)
{
	(void)start;
	mem_lock(LOCK_OTHER);
	/* The break lives in its own reservation; nothing needs it to follow
	 * the program image. */
	brk_start = find_free(BRK_SIZE / GX_PAGE);
	if (brk_start)
		set_states(page_of(brk_start), PG_USED, BRK_SIZE / GX_PAGE);
	brk_cur = brk_start;
	mem_unlock();
}

long gmem_brk(uint64_t addr)
{
	mem_lock(LOCK_BRK);
	if (brk_start && addr >= brk_start && addr <= brk_start + BRK_SIZE) {
		uint64_t old_top = GX_PAGE_UP(brk_cur), new_top = GX_PAGE_UP(addr);

		if (new_top > old_top) {
			if (commit(old_top, new_top - old_top, GX_PROT_READ | GX_PROT_WRITE) == 0)
				brk_cur = addr;
		} else {
			if (new_top < old_top) {
				host_decommit((void *)new_top, old_top - new_top);
				set_states(page_of(new_top), PG_USED,
				       (old_top - new_top) / GX_PAGE);
			}
			brk_cur = addr;
		}
	}
	addr = brk_cur;
	mem_unlock();
	return (long)addr;
}

/* For crash reports: the image addr belongs to, if any. */
/*
 * The guest's memory as /proc/self/maps would show it: one line per run of
 * pages with the same state, cut at the edges of images, with the path of the
 * file an image came from. Programs read it to know themselves (Chromium for
 * its stack traces, Widevine to check that nothing was put in with it), and
 * the kernel, which has no memory of ours to show, would give an empty file.
 * Returns the length of the text in *out (malloc'd), or -1.
 */
/* The end of the run of pages, from p, that are in the state page p is in:
 * eight pages at a time where it can, the runs being long (a reservation of
 * V8's is tens of millions of pages). */
static uint64_t run_end(uint64_t p, uint64_t last)
{
	uint8_t s = PS(p);
	uint64_t q = p + 1;

	while (q < last) {
		uint64_t i = q / LEAF_PAGES, e = (i + 1) * LEAF_PAGES < last ? (i + 1) * LEAF_PAGES : last;
		const struct pleaf *l = pleaves[i];

		if (!l) {
			if (uniform[i] != s)
				break;
			q = e;
			continue;
		}
		while (q < e && l->state[q % LEAF_PAGES] == s)
			q++;
		if (q < e)
			break;
	}
	return q < last ? q : last;
}

long gmem_maps_text(char **out)
{
	size_t cap = 256 << 10, len = 0;
	char *text;
	uint64_t first, last, started = host_now_ns(), took;
	/* The images there are, by address, once: looked up for each run of
	 * pages (there are thousands), a walk of all MAX_IMAGES each time was
	 * most of the cost. */
	struct image *sorted[MAX_IMAGES];
	int count = 0;

	mem_lock(LOCK_MAPS);
	/* Nothing changed since the last time: the same text, copied, whatever
	 * its size (the browser's map passes 256 KB: run 78 read it anew every
	 * time). Widevine reads the map again and again while it plays (run
	 * 76: up to 45 times in 10 s, up to 21 ms each, the lock in hand all
	 * along). */
	if (maps_cache && maps_cache_generation == maps_generation) {
		text = malloc(maps_cache_len ? maps_cache_len : 1);
		if (text) {
			memcpy(text, maps_cache, maps_cache_len);
			len = maps_cache_len;
		}
		maps_cached++;
		goto done;
	}
	text = malloc(cap);
	if (!text)
		goto done;
	for (int i = 0; i < MAX_IMAGES; i++)
		if (images[i].end)
			sorted[count++] = &images[i];
	for (int i = 1; i < count; i++)   /* insertion sort: few, nearly sorted */
		for (int j = i; j > 0 && sorted[j - 1]->start > sorted[j]->start; j--) {
			struct image *t = sorted[j];

			sorted[j] = sorted[j - 1];
			sorted[j - 1] = t;
		}
	first = 0;
	last = top_page < arena_size / GX_PAGE ? top_page + 1 : arena_size / GX_PAGE;
	for (uint64_t p = first; p < last;) {
		uint8_t s = PS(p);
		uint64_t q = run_end(p, last), a, b, cut;
		struct image *img = NULL;
		int lo = 0, hi = count;

		if (!(s & PG_USED) || (s & PG_HOLE)) {
			p = q;
			continue;
		}
		a = (uint64_t)arena + p * GX_PAGE;
		b = (uint64_t)arena + q * GX_PAGE;
		/* The first image that ends past a (binary search): a is in it
		 * if it starts at or before a; else it is the next one along. */
		while (lo < hi) {
			int mid = (lo + hi) / 2;

			if (sorted[mid]->end <= a)
				lo = mid + 1;
			else
				hi = mid;
		}
		/* Cut the run where an image starts or ends inside it. */
		cut = b;
		if (lo < count && sorted[lo]->start <= a) {
			img = sorted[lo];
			if (img->end < cut)
				cut = img->end;
		} else if (lo < count && sorted[lo]->start < cut) {
			cut = sorted[lo]->start;
		}
		if (len + 256 > cap) {
			char *more = realloc(text, cap * 2);

			if (!more || cap >= (8u << 20))
				break;
			text = more;
			cap *= 2;
		}
		len += snprintf(text + len, cap - len, "%012lx-%012lx %c%c%cp %08lx %s %lu %s%s\n",
				(unsigned long)a, (unsigned long)cut,
				((s & PG_COMMITTED) || is_lazy(s)) && (s & GX_PROT_READ) ? 'r' : '-',
				((s & PG_COMMITTED) || is_lazy(s)) && (s & GX_PROT_WRITE) ? 'w' : '-',
				((s & PG_COMMITTED) || is_lazy(s)) && (s & GX_PROT_EXEC) ? 'x' : '-',
				(unsigned long)(img ? a - img->start : 0),
				img && img->path[0] ? "fd:00" : "00:00",
				img && img->path[0] ? (unsigned long)(img - images) + 1000 : 0UL,
				img && img->path[0] ? "                   " : "",
				img ? img->path : "");
		/* An image that does not end on a page would cut no page off: on
		 * to the run's end rather than the same line again and again
		 * (an 8 MB map, once). */
		p = page_of(cut) > p ? page_of(cut) : q;
	}
	{
		char *copy = realloc(maps_cache, len ? len : 1);

		if (copy) {
			memcpy(copy, text, len);
			maps_cache = copy;
			maps_cache_len = len;
			maps_cache_generation = maps_generation;
		}
	}
done:
	took = host_now_ns() - started;
	maps_ns += took;
	maps_reads++;
	if (took > maps_worst_ns)
		maps_worst_ns = took;
	mem_unlock();
	*out = text;
	return text ? (long)len : -1;
}

int gmem_describe(uint64_t addr, uint64_t *base)
{
	struct image *img;

	if (!in_arena(addr, 1))
		return 0;
	img = image_of(addr);
	*base = img ? img->start : (uint64_t)arena;
	return img ? 2 : 1;
}
