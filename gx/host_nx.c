/*
 * host_nx.c - the host layer and entry point for Horizon (Nintendo Switch,
 * libnx). The LKL host operations are the ones of nro/source/nx_host.c.
 *
 * On the SD card:
 *   sdmc:/gx/sysroot/      copied to the root of the LKL filesystem
 *   sdmc:/gx/programs.txt  one command per line: the first runs, the others
 *                          are a menu of tiles (nx/menu.c) when L or R is held
 *                          at the start (always with a line "#menu"), each
 *                          under the name in brackets if it starts with one. Before the
 *                          program: -t traces the guest's syscalls, -b gives
 *                          a headless Chromium the screen and the controls
 *                          (cdp.c; the keys are at host_input()), -w is a
 *                          Wayland display for one with a window (wl.c), -P
 *                          keeps a site's previews from playing (cdp.c), -Z125
 *                          zooms the site of --app= to 125% (cdp.c), -l keeps
 *                          720p on a TV (1080p otherwise, wl.h), @<image>
 *                          takes an ext4 image of sdmc:/gx as the root instead
 *                          of the sysroot, ><file> copies a guest file to
 *                          sdmc:/gx when the guest exits. A line "#app
 *                          <options and program>" is the entry of the apps
 *                          the user adds from the menu (its + tile), with
 *                          --app=<address> after it
 *   sdmc:/gx/apps.txt      those apps, a line each: the address and the name
 *   sdmc:/gx/gx.log        everything gx and the guest print
 *
 * The screen is the text console until the guest creates an EGL window
 * surface, which takes the screen over; the console comes back when the guest
 * calls eglTerminate(). Meanwhile text only goes to the log.
 *
 * Guest memory. Horizon has no mmap: the only way to put memory at an address
 * of our choosing, and the only memory that can be made executable, is "code
 * memory", an alias of heap pages (svcMapProcessCodeMemory). So the arena is
 * a reserved range of addresses, and committing pages maps pages of a pool
 * taken from the heap. Protections follow the kernel's rules:
 *   - never writable and executable at once;
 *   - a page stays "code" (None, R or RX at will) until it is made writable,
 *     which turns it into "data" (None, R or RW at will) for good;
 *   - a data page becomes code again only by unmapping and remapping it,
 *     which keeps its contents but leaves a short window without the page.
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <malloc.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <switch.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <png.h>
#include <turbojpeg.h>
#include <zlib.h>
#include <lkl.h>
#include <lkl_host.h>
#include "gx.h"
#include "nat.h"
#include "cdp.h"
#include "wl.h"
#include "overlay.h"
#include "keys.h"
#include "glwin.h"
#include "video.h"
#include "gfuse.h"
#include "nx/menu.h"
#include "nx/update.h"

/* Where everything is on the SD card: the root image next to the program, the
 * log, and programs.txt if there is to be a menu. */
#define GX_DIR "sdmc:/switch/chromium-nx"
/* What runs when there is no programs.txt: Chromium with its window (-w) and
 * the debugging pipe (-b), drawing with the GPU, V8 with its compilers. */
#define DEFAULT_COMMAND \
	"-w -b @chromium.ext4 /usr/lib/chromium/chromium-shell --no-sandbox --single-process " \
	"--no-zygote --use-gl=angle --use-angle=gles-egl --ignore-gpu-blocklist " \
	"--disable-gpu-sandbox --in-process-gpu --ozone-platform=wayland " \
	"--enable-spatial-navigation --remote-debugging-pipe https://www.google.com/"
/* The kernel's memory holds every file that is not on the root image (its
 * /tmp, a browser's profile and cache), its network buffers, and its copy
 * of what it read from the disks: the browser's program and libraries, some
 * 400 MB, which the guest faults in piece by piece. With 384 MB the cache
 * was full before the browser had loaded, gsys.c dropped it, and every page
 * of the program was read from the card again and again, each read holding
 * the kernel (sys67 pread 500-750 ms per 10 s during the first minute of a
 * video, the stutter of run 42). With 640 MB the program stays cached. */
#define KERNEL_ARGS "mem=512M loglevel=4"
/* Left to malloc for stacks (a megabyte a thread, eighty threads), libnx, the
 * GPU driver and the video decoder, whose pictures are here too: with 256 MB a
 * third 1080p video in a row left no stack for a new thread. Less when the
 * homebrew runs as an applet and the whole heap is a few hundred megabytes. */
/* What the host keeps of the heap for itself: gx's own tables, the video's
 * pictures and Mesa's buffers for the GPU, which libdrm_nouveau takes with
 * memalign(). Runs 81-83 started with 0-1 MB of heap free and ended in GL
 * out-of-memory: 384 MB were not enough. The kernel's memory (KERNEL_ARGS)
 * was cut by 128 MB for it: its cache of the root image had slack (runs
 * 82-83: 125-270 MB free, 3 reads of the root after the start). That is
 * at the start: then the pool and the heap lend each other pieces as they
 * need (pool_grow(), pool_recall()), except in an applet's small heap. */
#define HEAP_KEPT (640UL << 20)
#define HEAP_KEPT_SMALL (48UL << 20)
static void pin_tls_pages(void);   /* before the arena is chosen: below */
static void say_occupant(const char *what, void *addr, size_t len, Result rc);
#define POOL_WORTH_IT (192UL << 20)
/* Host functions called for the guest (the GL driver) run on these too. */
#define MAIN_STACK (4UL << 20)
#define THREAD_STACK (1UL << 20)
/* The only priority Horizon time-slices: guest threads may spin. */
#define GUEST_PRIO 0x3B
/*
 * Above it, for the few threads of the browser that the picture and the
 * sound depend on, by their names: Horizon lets a thread of a higher
 * priority run the moment it is ready, where one of the guest's priority
 * waits its turn among the others, a slice of 10 ms at a time, behind the
 * page's scripts. Below the host's own (the timer 0x20, the sound 0x2B, the
 * kernel and the display 0x2C). The sound first, then what draws.
 */
void nx_thread_base_priority(Handle handle, s32 prio);   /* nx_host.c: the boost table */
void nx_thread_register(Handle handle, s32 base);        /* nx_host.c: a thread made at that priority */
void nx_thread_forget(Handle handle);                    /* nx_host.c: its handle is about to be closed */
void nx_thread_working(Handle handle, int working);        /* nx_host.c: the host's work on a guest thread */
void nx_thread_holding(Handle handle, int holding);        /* nx_host.c: the lock of the guest's memory */
void nx_kernel_owner(char *out, size_t room);              /* nx_host.c: who holds the kernel's processor now */
void nx_report_holds(void);   /* nx_host.c: who held the kernel's processor */
#define AUDIO_PRIO 0x2D
/* The drawing threads were put at 0x31 by their names for a while, and a
 * page once stayed white under a video that played, then stalled: it was
 * put down to that and they went back to the guest's priority. Run 47 had
 * the same page half loaded with nothing above the guest's priority, so
 * that was no proof. Run 48 (disk, kernel and network clean) left the
 * hitches only while the page loads, with the drawing threads waiting
 * 10-20 ms for a core each hop (a slice of 10 ms at a time, no precedence
 * on waking): what a browser's compositor never does on Linux, where the
 * browser asks for its drawing threads to come first (setpriority, nice
 * -8 or so) and the kernel obliges. So what the browser asks for is done
 * here, for those threads only (host_thread_nice()), not by name. */
#define DRAWING_PRIO GUEST_PRIO
/* Runs 49-53, with the browser's display-critical threads at 0x31: the
 * hitches were the same, while a thread of the guest's priority came to wake
 * up to 170-257 ms late (20 ms in run 48 without) and the kernel's idle
 * path held its processor up to 165 ms (15 ms without): a thread above the
 * guest's priority is not time-sliced, and what shares its core waits for
 * it to block. So the asking is logged and not done, the sound's apart. */
/* Runs 56-57 overturned that evidence: a slot of the host's priority table
 * outlived its thread's handle, which Horizon gave to the next thread made,
 * so from run 31 on any thread of the browser could find itself at 0x2C
 * for good (nx_thread_register()), and the hand-over of the kernel's
 * processor put the giver back at the guest's priority before the waking
 * (cpu_handed_over): runs 49-53 measured those, not the asking. Run 57,
 * with both mended, every measure clean (kernel held 35 ms at most, a
 * thread of the guest's priority 57 ms late at most) and the stalls still
 * 300-560 ms between two pictures while the page loads: each hop of the
 * drawing waits its slice behind the page's workers, and there are four
 * or five hops to a picture. So what the browser asks is done again, one
 * step above the guest's priority, where a thread runs the moment it is
 * ready but a long task of its (the GPU's) holds only its own core. The
 * page's thread stays where it is (see below). */
#define DISPLAY_PRIO 0x3A
/* Run 61: the page's script thread one step above the guest (0x3A, with
 * the drawing at 0x39), as the browser asks: WORSE (gaps of 625-827 ms at
 * the video's start against 535, and 212-236 after against 66-68). Its
 * tasks of 100-190 ms then held a core unsliced, and what the drawing
 * waits for besides the page is at the guest's priority still: the Media
 * thread that hands the pictures over, the tile workers, the sound's
 * feeders. Those fell behind the page instead of sharing with it. So the
 * page's thread stays sliced among the workers. */
#define PAGE_PRIO GUEST_PRIO
/* Run 55 (the kernel's hand-over mended, its holds down to 19 ms): the
 * hitches were still there, and at each one the drawing threads were asleep
 * with the kernel free, while 3-5 of the browser's pool workers (page-load
 * work) had run 30-100 ms each since the last picture, and a thread of the
 * guest's priority woke up to 80 ms late: with the three cores full of
 * runnable threads of the one sliced priority, every hop of the drawing
 * waits for its slice behind the workers. Putting the workers below the
 * guest's priority (0x3C) was built and taken out again before a run: a
 * worker holds the browser's locks (the allocator's among them), and a
 * thread below the sliced priority gets no core at all while threads of
 * the guest's priority are ready on all three, so every thread needing
 * that lock would stand behind one that cannot run, with no inheritance
 * through the guest's futexes. The cause found instead was in the futexes
 * themselves (gsys.c: one lock of the host's for all of them, handed over
 * to threads not yet running). */
/* Run 49: the browser asks that for its page's thread too (the one that runs
 * the scripts, tasks of 50-200 ms), and on Horizon a thread above the
 * guest's priority is not time-sliced: with it on a core, nothing of the
 * guest's priority ran there until it was done, and the video's thread
 * (Media, which decodes and copies in video.c) waited 175-217 ms for a
 * core. Horizon moves a waiting thread to another core only when that core
 * is idle; it does not take the core of a lower thread elsewhere. So the
 * page's thread stays at the guest's priority whatever it asks, and the
 * host's own work on a guest thread (the decode and the copy) runs at
 * NX_WORK_PRIO 0x30 for as long as it lasts (host_work_begin/end()). */

static Mutex print_lock, mem_lock, screen_lock;
static FILE *log_file;
static volatile int finished;
static volatile int faulted;     /* a thread died in a fault and is parked */
static volatile int stopped;     /* a thread of the host's stopped (stop_here()) */
static volatile int kernel_up;   /* lkl_start_kernel() has returned */
static volatile int console_on = 1;   /* changed under screen_lock */
static volatile Handle screen_owner;  /* who has screen_lock for the console */

/* A browser's entry has a loading screen instead of the console until its
 * window takes the screen (nx/menu.c): what is written meanwhile goes to the
 * log, and the last of it is kept, for the console to show should the start
 * end before a window does (a fault, an exit). */
static volatile int loading;          /* changed under screen_lock */
static Framebuffer loading_fb;
static char loading_label[64];
static int loading_length;
static char console_kept[4096];       /* under print_lock */
static size_t console_kept_length;

/* libnx's console font: the letters of the menu and of the loading screen. */
extern const u8 default_font_bin[];

/* screen_lock in hand. */
static void loading_off(void)
{
	framebufferClose(&loading_fb);
	loading = 0;
}

/*
 * The console and whoever takes the screen from it. The console draws under
 * screen_lock, and only under it: when libnx fails to get a buffer to draw in
 * (which happens, for a reason still unknown), the thread that draws stops
 * for good inside libnx, lock in hand, and nothing else may depend on it.
 */
void __appExit(void);   /* libnx's (weak): closes the services main() opened */

static void console_off(void)
{
	int locked = 0, printing = 0;

	/* First the lock of the writes: a write to the console that was under
	 * way when the console went (its framebuffer freed under it) ended in
	 * a fault, or in libnx giving up inside the write, lock in hand, and
	 * every later write waiting for it. The writes see console_on under
	 * this lock, so none starts on a console that is gone. */
	for (int i = 0; i < 100 && !(printing = mutexTryLock(&print_lock)); i++)
		svcSleepThread(10000000ULL);
	for (int i = 0; i < 50 && !(locked = mutexTryLock(&screen_lock)); i++)
		svcSleepThread(10000000ULL);
	console_on = 0;
	if (!locked) {
		/* The thread that draws is stuck: take the window as it is. */
		loading = 0;
		nwindowReleaseBuffers(nwindowGetDefault());
	} else {
		if (loading)
			loading_off();
		else
			consoleExit(NULL);
		mutexUnlock(&screen_lock);
	}
	if (printing)
		mutexUnlock(&print_lock);
}

static void console_back(void)
{
	if (!mutexTryLock(&screen_lock))
		return;
	if (!console_on) {
		if (loading)
			loading_off();
		consoleInit(NULL);
		console_on = 1;
	}
	mutexUnlock(&screen_lock);
}

/* In main(), before the other threads: the loading screen for the entry
 * labelled so, instead of the console. */
static void loading_on(const char *label, int length)
{
	mutexLock(&screen_lock);
	consoleExit(NULL);
	if (R_SUCCEEDED(framebufferCreate(&loading_fb, nwindowGetDefault(), 1280, 720, PIXEL_FORMAT_RGBA_8888, 2))) {
		framebufferMakeLinear(&loading_fb);
		snprintf(loading_label, sizeof(loading_label), "%.*s", length, label);
		loading_length = strlen(loading_label);
		console_on = 0;
		loading = 1;
	} else {
		consoleInit(NULL);
	}
	mutexUnlock(&screen_lock);
}

/* The display thread's: the start ended before a window came. The console
 * again, with the last of what was written meanwhile, from a line's start. */
static void loading_to_console(void)
{
	mutexLock(&print_lock);
	mutexLock(&screen_lock);
	if (loading) {
		const char *from = memchr(console_kept, '\n', console_kept_length);

		loading_off();
		consoleInit(NULL);
		console_on = 1;
		from = from ? from + 1 : console_kept;
		fwrite(from, 1, console_kept + console_kept_length - from, stdout);
	}
	mutexUnlock(&screen_lock);
	mutexUnlock(&print_lock);
}

/* ---------- console, logging ---------- */

/* Where the thread that has print_lock is, for the watchdog to tell when it
 * never lets go: 1 the console, 2 the log, 3 the card. */
static volatile int print_stage;
static volatile Handle print_owner;   /* the thread that has print_lock */

void host_console_write(int fd, const void *buf, size_t len)
{
	mutexLock(&print_lock);
	print_owner = threadGetCurHandle();
	print_stage = 1;
	/* Under screen_lock as well: libnx's console takes a framebuffer for
	 * a line it prints and consoleUpdate() (the display thread) takes one
	 * for the screen, and the two together now and then got none, which
	 * libnx takes as fatal (0x2b59). First print_lock, then screen_lock:
	 * as console_off() has them. */
	if (console_on) {
		mutexLock(&screen_lock);
		screen_owner = threadGetCurHandle();
		if (console_on)
			fwrite(buf, 1, len, stdout);
		screen_owner = 0;
		mutexUnlock(&screen_lock);
	} else if (loading) {
		/* Kept: the last 4 KB, the older half let go when full. */
		if (len > sizeof(console_kept))
			buf = (const char *)buf + len - sizeof(console_kept), len = sizeof(console_kept);
		if (console_kept_length + len > sizeof(console_kept)) {
			size_t drop = console_kept_length + len - sizeof(console_kept);

			if (drop < sizeof(console_kept) / 2)
				drop = sizeof(console_kept) / 2;
			if (drop > console_kept_length)
				drop = console_kept_length;
			memmove(console_kept, console_kept + drop, console_kept_length - drop);
			console_kept_length -= drop;
		}
		memcpy(console_kept + console_kept_length, buf, len);
		console_kept_length += len;
	}
	print_stage = 2;
	if (log_file) {
		static u64 synced;
		u64 now = armGetSystemTick();

		fwrite(buf, 1, len, log_file);
		fflush(log_file);
		/* What is not committed to the card is lost if the console is
		 * switched off or the program is killed. */
		static u64 started;

		/* Every line while things start: a start that hangs is seen
		 * once in a while, and its last lines are what tells where. */
		if (!started)
			started = now;
		if (armTicksToNs(now - started) < 20000000000ULL ||
		    armTicksToNs(now - synced) > (gx_trace ? 20000000ULL : 250000000ULL)) {
			print_stage = 3;
			fsync(fileno(log_file));
			synced = now;
		}
	}
	print_stage = 0;
	print_owner = 0;
	mutexUnlock(&print_lock);
}

static void sync_log(void)
{
	mutexLock(&print_lock);
	if (log_file)
		fsync(fileno(log_file));
	mutexUnlock(&print_lock);
}

void host_log(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > (int)sizeof(buf) - 1)
		n = sizeof(buf) - 1;
	host_console_write(2, buf, n);
}

/* ---------- memory ---------- */

#define PG_MAPPED 0x80
#define PG_DATA 0x40   /* was made writable: no longer "code" for the kernel */
/* The protection the kernel has for the page, which it wants uniform over
 * the range of a call; a page just mapped has one of its own. */
#define PG_PERM 0x07
enum { P_FRESH, P_NONE, P_R, P_RW, P_RX };

static uint8_t *arena;
static size_t shared_budget;   /* what __libnx_initheap() left out of the heap */
/* What is known of each arena page, in leaves made as the arena fills: it is
 * tens of gigabytes of addresses, nearly all of them never used. */
#define LEAF_PAGES 1024
struct leaf {
	uint32_t src[LEAF_PAGES];      /* pool page behind each arena page */
	uint8_t flags[LEAF_PAGES];
};
static struct leaf **leaves;

static uint8_t flags_at(size_t p)
{
	struct leaf *l = leaves[p / LEAF_PAGES];

	return l ? l->flags[p % LEAF_PAGES] : 0;
}

static uint32_t src_at(size_t p)
{
	struct leaf *l = leaves[p / LEAF_PAGES];

	return l ? l->src[p % LEAF_PAGES] : 0;
}

static void set_flags(size_t p, size_t n, uint8_t flags)
{
	for (; n; p++, n--)
		if (leaves[p / LEAF_PAGES])
			leaves[p / LEAF_PAGES]->flags[p % LEAF_PAGES] = flags;
}

static int set_page(size_t p, uint32_t src, uint8_t flags)
{
	struct leaf **l = &leaves[p / LEAF_PAGES];

	if (!*l && !(*l = calloc(1, sizeof(**l))))
		return -1;
	(*l)->src[p % LEAF_PAGES] = src;
	(*l)->flags[p % LEAF_PAGES] = flags;
	return 0;
}
/*
 * The pool is pieces of 16 MB taken from the heap with memalign(), as many as
 * the heap has room for but what the host keeps (HEAP_KEPT). It grows by a
 * piece while the guest is short and the heap has more than HEAP_LEND_ABOVE
 * left after it, and gives back pieces it has wholly free when the heap is
 * short (HEAP_RECALL_BELOW): the guest's memory and Mesa's buffers come out
 * of one heap. A fixed share left one side out of memory while the other had
 * hundreds of MB free (runs 81-85). Pool page src is in piece src / 4096.
 */
#define POOL_CHUNK (16UL << 20)
#define POOL_CHUNK_PAGES (POOL_CHUNK / GX_PAGE)
#define HEAP_LEND_ABOVE (224UL << 20)   /* run 87: 384 left the pool empty with 374 MB of heap free */
#define HEAP_RECALL_BELOW (128UL << 20)
/* And what is lent comes from the heap's top, which malloc has not reached:
 * the only memory in one piece. Run 89 lent 10 pieces, and the heap's 234 MB
 * free were 70,000 crumbs; Mesa's next texture had no room, the GL context
 * was lost and the screen went black with the sound on. HEAP_TOP_KEPT of the
 * top stays whole; under half of it, the pool gives back what it can. */
#define HEAP_TOP_KEPT (128UL << 20)
#define POOL_GROW_AT ((96UL << 20) / GX_PAGE)     /* grown while it has less free */
#define POOL_KEEP_FREE ((64UL << 20) / GX_PAGE)   /* what a recall leaves it */
static uint8_t **pool_chunks;
static size_t pool_chunk_max, pool_chunks_now, pool_lent, pool_recalled;
static size_t pool_lendable;   /* pages the heap could lend now, as last found */
static size_t heap_given_to_shared;   /* see heap_give_to_shared() */
static int pool_elastic;       /* not with HEAP_KEPT_SMALL */
static struct gpool pages_of_pool;

/* nx/bigheap.c: the region for the host's large allocations. */
size_t bigheap_init(size_t size);
void bigheap_check(void);
void bigheap_usage(unsigned long *now_mb, unsigned long *peak_mb, unsigned long *size_mb,
		   unsigned long *count, unsigned long *fell);
void *__real_memalign(size_t a, size_t n);
#define BIGHEAP_SIZE (192UL << 20)   /* out of HEAP_KEPT */

static inline uint8_t *pool_addr(size_t src)
{
	return pool_chunks[src / POOL_CHUNK_PAGES] + src % POOL_CHUNK_PAGES * GX_PAGE;
}
static uint32_t *pool_owner;   /* see pool_complaint() */
static Handle self;

/*
 * Where the arena goes. The address space of the process is 512 GB with a
 * Homebrew Loader that asks for 39 bits (64 GB otherwise), but the kernel puts
 * the regions it keeps for the heap, the stacks and its aliases anywhere in
 * it, and things are mapped here and there: no single free run is sure to be
 * large enough for a program like Chromium. So the arena is a window of the
 * address space, the one with the most free addresses in it, and what is not
 * free in the window is reported to the core as holes.
 */
#define MAX_SPANS 64
#define SPAN_MARGIN (16UL << 20)   /* left free around what others mapped */
#define SPAN_MIN (256UL << 20)

static struct span {
	u64 start, end;
} spans[MAX_SPANS];                /* the free runs of the window, in order */
static int span_count;
static u64 window_start, window_end;

/* Lists the free runs of the address space where code memory may go. */
static void find_spans(void)
{
	enum { ALIAS, HEAP, STACK, ASLR, REGIONS };
	static const InfoType types[REGIONS][2] = {
		{ InfoType_AliasRegionAddress, InfoType_AliasRegionSize },
		{ InfoType_HeapRegionAddress, InfoType_HeapRegionSize },
		{ InfoType_StackRegionAddress, InfoType_StackRegionSize },
		{ InfoType_AslrRegionAddress, InfoType_AslrRegionSize },
	};
	u64 start[REGIONS] = { 0 }, len[REGIONS] = { 0 };
	u64 addr, end;

	for (int i = 0; i < REGIONS; i++) {
		svcGetInfo(&start[i], types[i][0], CUR_PROCESS_HANDLE, 0);
		svcGetInfo(&len[i], types[i][1], CUR_PROCESS_HANDLE, 0);
	}
	addr = start[ASLR];
	end = start[ASLR] + len[ASLR];
	while (addr < end) {
		MemoryInfo info;
		u32 page_info;
		u64 from, to;

		if (R_FAILED(svcQueryMemory(&info, &page_info, addr)) || !info.size)
			break;
		from = addr;
		to = info.addr + info.size < end ? info.addr + info.size : end;
		addr = info.addr + info.size;
		if (info.type != MemType_Unmapped)
			continue;
		/* The free block, cut at each region it runs into. */
		while (from < to) {
			u64 stop = to, next = to, lo, hi;

			for (int i = 0; i < ASLR; i++) {
				if (from >= start[i] && from < start[i] + len[i]) {
					stop = from;              /* inside one: skip it */
					next = start[i] + len[i];
				} else if (start[i] > from && start[i] < stop) {
					stop = start[i];
					next = start[i] + len[i];
				}
			}
			lo = (from + SPAN_MARGIN + 0x1fffff) & ~0x1fffffUL;
			hi = stop > SPAN_MARGIN ? (stop - SPAN_MARGIN) & ~0x1fffffUL : 0;
			if (hi > lo && hi - lo >= SPAN_MIN && span_count < MAX_SPANS) {
				spans[span_count].start = lo;
				spans[span_count].end = hi;
				span_count++;
			}
			from = next > from ? next : to;
		}
	}
}

/* Places of 32 GB, aligned and free (gmem.c's slots): what an allocator that
 * asks for 32 GB in one piece needs, Widevine's among them, which asks late
 * and fails for good if there is none left. */
#define PLACE (32UL << 30)

/* The places of [start, start + len) that lie whole in one free run. */
static int places_in(u64 start, u64 len)
{
	int n = 0;

	for (u64 a = (start + PLACE - 1) & ~(PLACE - 1); a + PLACE <= start + len; a += PLACE)
		for (int k = 0; k < span_count; k++)
			if (spans[k].start <= a && spans[k].end >= a + PLACE) {
				n++;
				break;
			}
	return n;
}

static u64 free_in(u64 start, u64 len)
{
	u64 total = 0;

	for (int k = 0; k < span_count; k++) {
		u64 from = spans[k].start > start ? spans[k].start : start;
		u64 to = spans[k].end < start + len ? spans[k].end : start + len;

		if (to > from)
			total += to - from;
	}
	return total;
}

/* Keeps the window of at most len bytes with the most whole places of 32 GB
 * (a hole of a page costs one, and the kernel's pages of thread-local
 * storage land anywhere), then the most free addresses. It starts at a free
 * run or at a place. */
static void choose_window(u64 len)
{
	u64 best_free = 0, best_start = 0, total = 0;
	int best_places = -1, kept = 0, places;

	for (int i = 0; i < span_count; i++) {
		/* The run's start, then each place in it. */
		for (u64 start = spans[i].start; start < spans[i].end;
		     start = (start + PLACE) & ~(PLACE - 1)) {
			u64 free_bytes = free_in(start, len);

			places = places_in(start, len);
			if (places > best_places || (places == best_places && free_bytes > best_free)) {
				best_places = places;
				best_free = free_bytes;
				best_start = start;
			}
		}
	}
	window_start = best_start;
	window_end = best_start;
	for (int i = 0; i < span_count; i++) {
		if (spans[i].end <= best_start || spans[i].start >= best_start + len)
			continue;
		spans[kept] = spans[i];
		if (spans[kept].start < best_start)
			spans[kept].start = best_start;
		if (spans[kept].end > best_start + len)
			spans[kept].end = best_start + len;
		window_end = spans[kept].end;
		total += spans[kept].end - spans[kept].start;
		kept++;
	}
	span_count = kept;
	host_log("gx: %lu GB of addresses free in %d runs, between %#lx and %#lx, %d whole places of 32 GB\n",
		 (unsigned long)(total >> 30), span_count, (unsigned long)window_start,
		 (unsigned long)window_end, places_in(window_start, window_end - window_start));
}

/* The holes are what lies between the free runs of the window. */
int host_reserved_hole(int index, void **addr, size_t *len)
{
	if (index + 1 >= span_count)
		return 0;
	*addr = (void *)spans[index].end;
	*len = spans[index + 1].start - spans[index].end;
	return 1;
}

static size_t heap_room(void);   /* below, with host_memory_low() */

void *host_reserve(size_t *len)
{
	extern char *fake_heap_start, *fake_heap_end;
	size_t kept = HEAP_KEPT;
	void *addr;

	pin_tls_pages();
	find_spans();
	choose_window(*len);
	if (!span_count)
		return NULL;
	/* So that libnx maps nothing of its own where the guest will be. */
	virtmemLock();
	for (int i = 0; i < span_count; i++)
		virtmemAddReservation((void *)spans[i].start, spans[i].end - spans[i].start);
	virtmemUnlock();
	addr = (void *)window_start;
	*len = window_end - window_start;
	arena = addr;
	leaves = calloc(*len / GX_PAGE / LEAF_PAGES + 1, sizeof(*leaves));

	/* The pool is all the heap but what the host keeps for itself, in
	 * pieces: see pool_grow(). */
	if (heap_room() < kept + POOL_WORTH_IT)
		kept = HEAP_KEPT_SMALL;
	pool_elastic = kept == HEAP_KEPT;
	/* The host's large allocations have a region of their own, part of
	 * what it keeps (nx/bigheap.c). */
	if (pool_elastic)
		kept -= bigheap_init(BIGHEAP_SIZE);
	pool_chunk_max = (size_t)(fake_heap_end - fake_heap_start) / POOL_CHUNK + 1;
	pool_chunks = calloc(pool_chunk_max, sizeof(*pool_chunks));
	if (!leaves || !pool_chunks || gpool_init_chunks(&pages_of_pool, pool_chunk_max, POOL_CHUNK_PAGES)) {
		host_log("gx: not enough memory for the guest\n");
		return NULL;
	}
	pool_owner = calloc(pool_chunk_max * POOL_CHUNK_PAGES, sizeof(*pool_owner));
	for (size_t c = 0; c < pool_chunk_max && heap_room() >= kept + POOL_CHUNK; c++) {
		if (!(pool_chunks[c] = __real_memalign(GX_PAGE, POOL_CHUNK)))
			break;
		gpool_add(&pages_of_pool, c);
		pool_chunks_now++;
	}
	if (pool_chunks_now * POOL_CHUNK < (32UL << 20)) {
		host_log("gx: not enough memory for the guest\n");
		return NULL;
	}
	self = envGetOwnProcessHandle();
	host_log("gx: %lu MB for the guest, %lu MB for shared memory; the host's heap: %lu MB free\n",
		 (unsigned long)(pool_chunks_now * POOL_CHUNK >> 20), (unsigned long)(shared_budget >> 20),
		 (unsigned long)(heap_room() >> 20));
	return addr;
}

static size_t page_of(void *addr) { return ((uint8_t *)addr - arena) / GX_PAGE; }

/*
 * Which arena page each pool page is mapped at (+1; 0: none), to catch the
 * pool's record going wrong: run 71 died zeroing a pool page that the pool
 * held free and the kernel held locked, the source of a mapping still there.
 * A page found so is said (with what each side holds of it), kept out of the
 * pool for good, and another taken: a leak of a page instead of the process.
 */
static int pool_said;

static void pool_complaint(const char *what, size_t src, size_t arena_page)
{
	if (pool_said++ >= 8)
		return;
	host_log("gx: pool: %s: pool page %#lx, arena page %#lx (the host's flags %#x, gmem's state %#x, "
		 "src there %#x), recorded owner %#x\n", what, (unsigned long)src, (unsigned long)arena_page,
		 flags_at(arena_page), gmem_page_state((u64)(arena + arena_page * GX_PAGE)), src_at(arena_page),
		 pool_owner ? pool_owner[src] : 0);
	sync_log();
}

static size_t pool_take(size_t n, size_t *first) { return gpool_take(&pages_of_pool, n, first); }
static void pool_give(size_t first, size_t n)
{
	for (size_t i = 0; pool_owner && i < n; i++)
		pool_owner[first + i] = 0;
	gpool_give(&pages_of_pool, first, n);
}

/* Whether the kernel has pool pages [src, src + n) as plain heap, free to
 * be written: not the locked source of a mapping. */
static int pool_pages_free(size_t src, size_t n)
{
	u64 addr = (u64)pool_addr(src), end = addr + n * GX_PAGE;

	while (addr < end) {
		MemoryInfo info = { 0 };
		u32 page_info;

		if (R_FAILED(svcQueryMemory(&info, &page_info, addr)) || !info.size ||
		    (info.attr & MemAttr_IsBorrowed) || info.perm != Perm_Rw)
			return 0;
		addr = info.addr + info.size;
	}
	return 1;
}

/* The pages from p on that share flags and are backed by consecutive pool
 * pages, n at most: what one call to the kernel can cover. */
static size_t run_of(size_t p, size_t n)
{
	size_t run = 1;

	while (run < n && flags_at(p + run) == flags_at(p) &&
	       src_at(p + run) == src_at(p) + run && (src_at(p) + run) % POOL_CHUNK_PAGES)
		run++;
	return run;
}

static volatile unsigned long kernel_blocks;   /* the kernel's records, counted below */

static int unmap_pages(size_t p, size_t n)
{
	while (n) {
		size_t run;
		Result rc;

		if (!(flags_at(p) & PG_MAPPED)) {
			p++;
			n--;
			continue;
		}
		run = run_of(p, n);
		rc = svcUnmapProcessCodeMemory(self, (u64)(arena + p * GX_PAGE),
					       (u64)pool_addr(src_at(p)),
					       run * GX_PAGE);
		if (R_FAILED(rc)) {
			host_log("gx: unmap of %p failed (%#x)\n", arena + p * GX_PAGE, rc);
			return -1;
		}
		for (size_t i = 0; pool_owner && i < run; i++)
			if (pool_owner[src_at(p) + i] != p + i + 1)
				pool_complaint("given back by another arena page", src_at(p) + i, p + i);
		pool_give(src_at(p), run);
		set_flags(p, run, 0);
		/* A run taken out of the middle of a block leaves the kernel
		 * two blocks and a gap: counted as the commits are, until the
		 * next count (report_kernel_use()). */
		kernel_blocks += 2;
		p += run;
		n -= run;
	}
	return 0;
}

/* A few words of a page, folded: enough to tell that it changed. */
static u64 page_signature(u64 addr)
{
	const volatile u64 *w = (const volatile u64 *)addr;
	u64 sig = 0;

	for (int i = 0; i < 8; i++)
		sig = (sig << 7 | sig >> 57) ^ w[i] ^ w[256 + i] ^ w[504 + i];
	return sig;
}

static int set_protection(size_t p, size_t n, int prot)
{
	int write = prot & GX_PROT_WRITE, exec = prot & GX_PROT_EXEC;
	u32 perm = write ? Perm_Rw : exec ? Perm_Rx : (prot & GX_PROT_READ) ? Perm_R : Perm_None;
	uint8_t code = write ? P_RW : exec ? P_RX : (prot & GX_PROT_READ) ? P_R : P_NONE;

	if (write && exec)
		return -1;
	while (n) {
		size_t run = run_of(p, n);
		u64 addr = (u64)(arena + p * GX_PAGE), len = run * GX_PAGE;
		u64 src = (u64)pool_addr(src_at(p));
		Result rc;

		if (!(flags_at(p) & PG_MAPPED))
			return -1;
		if ((flags_at(p) & PG_PERM) == code) {
			rc = 0;
		} else if (!(flags_at(p) & PG_DATA)) {
			rc = svcSetProcessMemoryPermission(self, addr, len, perm);
			if (R_SUCCEEDED(rc))
				set_flags(p, run, PG_MAPPED | (write ? PG_DATA : 0) | code);
		} else if (!exec) {
			rc = svcSetMemoryPermission((void *)addr, len, perm);
			if (R_SUCCEEDED(rc))
				set_flags(p, run, PG_MAPPED | PG_DATA | code);
		} else {
			/* Data to code: only a fresh mapping is code again
			 * (AliasCodeData has lost the kernel's mark of code).
			 * Each page's signature is read before and after: runs
			 * 72 and 75 ran into compiled code that was not what V8
			 * wrote, and this is where a page is not there for a
			 * while. */
			u64 before[64], held[64];
			uint8_t was = flags_at(p) & PG_PERM;
			size_t checked = (prot & GX_PROT_READ) && (was == P_RW || was == P_R) ? (run < 64 ? run : 64) : 0;

			/* Writers kept out first. V8 copies compiled code on its
			 * own threads, without gx's lock: the first store of a
			 * copy, the one that had made the unit writable, was not
			 * there after another thread had the unit made code again
			 * 0.2-0.3 ms later (runs 86, 95, 162: a function's first
			 * 4-12 bytes, what the copy's later stores do not cover,
			 * and a jump there faulted). Read-only, a thread still
			 * copying faults and waits for its turn (gmem.c's lock,
			 * which the turn holds) instead of storing into a page
			 * mapped anew. Hashing the pages whole showed none changed
			 * by the remapping itself (run 164); that and cleaning the
			 * data cache first made a turn cost four times as much. */
			rc = 0;
			if (was == P_RW) {
				rc = svcSetMemoryPermission((void *)addr, len, Perm_R);
				if (R_SUCCEEDED(rc))
					set_flags(p, run, PG_MAPPED | PG_DATA | P_R);
			}
			for (size_t i = 0; R_SUCCEEDED(rc) && i < checked; i++)
				before[i] = page_signature(addr + i * GX_PAGE);
			if (R_SUCCEEDED(rc))
				rc = svcUnmapProcessCodeMemory(self, addr, src, len);
			/* Unmapped, the pages are the pool's again and nobody else's:
			 * what they hold now is what is to be code; with the
			 * writers kept out, the same as before, or the kernel's
			 * remapping lost some of it. */
			for (size_t i = 0; R_SUCCEEDED(rc) && i < checked; i++)
				held[i] = page_signature(src + i * GX_PAGE);
			if (R_SUCCEEDED(rc))
				rc = svcMapProcessCodeMemory(self, addr, src, len);
			if (R_SUCCEEDED(rc)) {
				set_flags(p, run, PG_MAPPED | P_FRESH);
				rc = svcSetProcessMemoryPermission(self, addr, len, perm);
			}
			if (R_SUCCEEDED(rc)) {
				set_flags(p, run, PG_MAPPED | code);
				for (size_t i = 0; i < checked; i++) {
					u64 after = page_signature(addr + i * GX_PAGE);
					static int raced, lost;

					if (held[i] != before[i])
						raced++;   /* the writers kept out: changed by the remapping */
					if (after != held[i] && lost++ < 4) {
						const volatile u32 *w = (const volatile u32 *)(addr + i * GX_PAGE);
						unsigned zero = 0;

						for (int k = 0; k < GX_PAGE / 4; k++)
							zero += !w[k];
						host_log("gx: compiled code: page %#lx LOST when made code again: %#lx "
							 "in the pool, %#lx after, %u of %u words zero after (pool page "
							 "%#x; %d pages written meanwhile so far)\n",
							 (unsigned long)(addr + i * GX_PAGE), (unsigned long)held[i],
							 (unsigned long)after, zero, (unsigned)(GX_PAGE / 4),
							 src_at(p + i), raced);
						sync_log();
					}
				}
			}
		}
		if (R_FAILED(rc)) {
			host_log("gx: protection %d of %p+%#lx failed (%#x)\n", prot,
				 (void *)addr, (unsigned long)len, rc);
			return -1;
		}
		p += run;
		n -= run;
	}
	return 0;
}

/* The kernel's records of this process, as last counted (report_kernel_use()).
 * Past about ten thousand, the kernel stops serving the process: it cannot
 * even be told so, the calls to the SD card being the first to fail. Refusing
 * memory before that at least ends in a message. */
static volatile unsigned long kernel_blocks;
#define KERNEL_BLOCKS_MAX 8500

/* The kernel's records of this process, by kind: what report_kernel_use()
 * says, and what the guard of host_commit() goes by. */
struct kernel_use {
	unsigned long blocks, code, shared, heap;
	/* The guest's, by size (up to 16 KB, 256 KB, 2 MB, and above) and by
	 * what may be done with them (nothing, read, write, run). */
	unsigned long sizes[4], perms[4];
	/* And the small ones (up to 16 KB) by what gmem holds of their first
	 * page: compiled code (writable and executable by turns), other code,
	 * data with access, data without, and the rest (shared, images). */
	unsigned long small[5];
};

static void count_kernel_use(struct kernel_use *u);

/* What the heap could lend the pool now, in pages: pieces it has room for
 * past HEAP_LEND_ABOVE, as many as the pool has places for. */
/* The heap's top that malloc has not taken yet: in one piece. */
static size_t heap_top_room(void)
{
	extern char *fake_heap_end;
	char *brk = sbrk(0);

	return brk && brk < fake_heap_end ? (size_t)(fake_heap_end - brk) : 0;
}

static size_t lendable(void)
{
	size_t room = pool_elastic ? heap_room() : 0, top = pool_elastic ? heap_top_room() : 0;
	size_t pieces = room > HEAP_LEND_ABOVE ? (room - HEAP_LEND_ABOVE) / POOL_CHUNK : 0;
	size_t top_pieces = top > HEAP_TOP_KEPT ? (top - HEAP_TOP_KEPT) / POOL_CHUNK : 0;

	if (pieces > top_pieces)
		pieces = top_pieces;

	if (pieces > pool_chunk_max - pool_chunks_now)
		pieces = pool_chunk_max - pool_chunks_now;
	return pieces * POOL_CHUNK_PAGES;
}

/* mem_lock in hand: pieces from the heap until the pool has want pages free,
 * if the heap can spare them. Not tried again for 100 ms after the heap
 * could not (finding its room walks malloc's lists). */
static void pool_grow(size_t want)
{
	static u64 refused_at;

	if (pages_of_pool.free >= want || !pool_elastic)
		return;
	if (refused_at && armGetSystemTick() - refused_at < armNsToTicks(100000000ULL))
		return;
	while (pages_of_pool.free < want) {
		size_t c = 0;
		uint8_t *piece;

		while (c < pool_chunk_max && !gpool_chunk_absent(&pages_of_pool, c))
			c++;
		if (c == pool_chunk_max || !lendable() || !(piece = __real_memalign(GX_PAGE, POOL_CHUNK))) {
			refused_at = armGetSystemTick();
			break;
		}
		pool_chunks[c] = piece;
		gpool_add(&pages_of_pool, c);
		pool_chunks_now++;
		pool_lent++;
	}
	pool_lendable = lendable();
}

/* mem_lock in hand: pieces of the pool it has wholly free back to the heap
 * while the heap is short, the pool keeping POOL_KEEP_FREE. */
static void heap_take_back(void);

static void pool_recall(void)
{
	size_t room = pool_elastic ? heap_room() : HEAP_RECALL_BELOW;
	size_t top = pool_elastic ? heap_top_room() : HEAP_TOP_KEPT;

	if ((room < HEAP_RECALL_BELOW || top < HEAP_TOP_KEPT / 2) && heap_given_to_shared) {
		heap_take_back();
		room = heap_room();
		top = heap_top_room();
	}

	for (size_t c = pool_chunk_max; c-- > 0;) {
		if ((room >= HEAP_RECALL_BELOW && top >= HEAP_TOP_KEPT / 2) ||
		    pages_of_pool.free < POOL_KEEP_FREE + POOL_CHUNK_PAGES)
			break;
		if (!gpool_chunk_free(&pages_of_pool, c) || !pool_pages_free(c * POOL_CHUNK_PAGES, POOL_CHUNK_PAGES) ||
		    gpool_remove(&pages_of_pool, c))
			continue;
		free(pool_chunks[c]);
		pool_chunks[c] = NULL;
		pool_chunks_now--;
		pool_recalled++;
		room += POOL_CHUNK;
		top = heap_top_room();   /* larger if the piece was at the top */
		if (top < HEAP_TOP_KEPT / 2)
			top += POOL_CHUNK;   /* a whole piece free inside the heap does as well */
	}
	pool_lendable = lendable();
}

/* Every 30 s: how the pool's free pages lie. Each run of pool pages mapped
 * costs the kernel records on the heap's side too (3,400-4,100 in run 91,
 * more than the guest's own): the more the pool is cut up, the more. */
static void report_pool_pieces(void)
{
	size_t runs = 0, longest = 0, whole = 0, partial = 0;

	mutexLock(&mem_lock);
	for (size_t p = 0; p < pages_of_pool.pages;) {
		size_t q = p;

		if (pages_of_pool.used[p]) {
			p++;
			continue;
		}
		while (q < pages_of_pool.pages && !pages_of_pool.used[q] && (q == p || q % POOL_CHUNK_PAGES))
			q++;
		runs++;
		if (q - p > longest)
			longest = q - p;
		p = q;
	}
	for (size_t c = 0; c < pool_chunk_max; c++) {
		if (gpool_chunk_absent(&pages_of_pool, c))
			continue;
		if (gpool_chunk_free(&pages_of_pool, c))
			whole++;
		else
			partial++;
	}
	mutexUnlock(&mem_lock);
	host_log("gx: pool: %lu MB free in %lu runs, the longest %lu KB; pieces of 16 MB: %lu all free, %lu in use\n",
		 (unsigned long)(pages_of_pool.free >> 8), (unsigned long)runs, (unsigned long)(longest * 4),
		 (unsigned long)whole, (unsigned long)partial);
}

int host_commit(void *addr, size_t len, int prot)
{
	size_t first = page_of(addr), n = len / GX_PAGE, done = 0;
	int ret = 0;

	if (kernel_blocks > KERNEL_BLOCKS_MAX) {
		/* The number only grows between counts: count again before
		 * refusing, though not at every call (a count asks the kernel
		 * about every record). */
		static u64 counted_at;
		static int said;
		u64 now = armGetSystemTick();

		if (now - counted_at > armNsToTicks(100000000ULL)) {
			struct kernel_use u;

			counted_at = now;
			count_kernel_use(&u);
		}
		if (kernel_blocks > KERNEL_BLOCKS_MAX) {
			if (!said++)
				host_log("gx: the kernel is short of memory records (%lu): no more memory "
					 "for the guest\n", kernel_blocks);
			return -1;
		}
	}
	mutexLock(&mem_lock);
	pool_grow(n + POOL_GROW_AT);
	if (n > pages_of_pool.free) {
		host_log("gx: out of guest memory (%lu KB asked, %lu KB left)\n",
			 (unsigned long)(len >> 10), (unsigned long)(pages_of_pool.free * 4));
		ret = -1;
	}
	while (!ret && done < n) {
		size_t src = 0, run = pool_take(n - done, &src);
		Result rc;
		int bad = 0;

		for (size_t i = 0; pool_owner && i < run; i++)
			if (pool_owner[src + i]) {
				pool_complaint("taken while mapped", src + i, pool_owner[src + i] - 1);
				bad = 1;
			}
		if (!bad && run && !pool_pages_free(src, run)) {
			pool_complaint("taken while the kernel holds it", src, first + done);
			bad = 1;
		}
		if (bad) {
			/* Out of the pool for good, one page at a time: the
			 * pages that are fine go back. */
			for (size_t i = 0; i < run; i++)
				if (!(pool_owner && pool_owner[src + i]) && pool_pages_free(src + i, 1))
					pool_give(src + i, 1);
			if (!run || pages_of_pool.free < n - done) {
				ret = -1;
				break;
			}
			continue;
		}
		/* The pool is ordinary memory until it is mapped: zero it here. */
		memset(pool_addr(src), 0, run * GX_PAGE);
		rc = svcMapProcessCodeMemory(self, (u64)addr + done * GX_PAGE,
					     (u64)pool_addr(src), run * GX_PAGE);
		if (R_FAILED(rc)) {
			say_occupant("mapping guest memory", (uint8_t *)addr + done * GX_PAGE, run * GX_PAGE, rc);
			pool_give(src, run);
			ret = -1;
			break;
		}
		for (size_t i = 0; i < run; i++) {
			set_page(first + done + i, src + i, PG_MAPPED | P_FRESH);
			if (pool_owner)
				pool_owner[src + i] = first + done + i + 1;
		}
		/* Two more records for the kernel, until they are next counted:
		 * the guard at the top looks at this number. */
		kernel_blocks += 2;
		done += run;
	}
	if (!ret)
		ret = set_protection(first, n, prot);
	if (ret)
		unmap_pages(first, done);
	mutexUnlock(&mem_lock);
	return ret;
}

int host_protect(void *addr, size_t len, int prot)
{
	int ret;

	mutexLock(&mem_lock);
	ret = set_protection(page_of(addr), len / GX_PAGE, prot);
	mutexUnlock(&mem_lock);
	return ret;
}

int host_decommit(void *addr, size_t len)
{
	int ret;

	mutexLock(&mem_lock);
	ret = unmap_pages(page_of(addr), len / GX_PAGE);
	mutexUnlock(&mem_lock);
	return ret;
}

/*
 * Shared memory is the kernel's, the one kind of memory it maps at several
 * addresses of a process. It does not come out of the heap but out of what
 * the process has not claimed, and the Homebrew Menu claims everything for
 * the heap: __libnx_initheap() below gives some back.
 */
#define MAX_SHARED_HANDLES 512
static Handle shared_handles[MAX_SHARED_HANDLES];

/* The kernel has 80 shared memory objects for the whole console, and the
 * system uses some: Chromium alone makes fifty small ones. */
size_t host_shared_chunk(void) { return 16UL << 20; }

/*
 * Shared memory comes out of what the process has not given its heap, a fixed
 * SHARED_BUDGET at the start: run 87 had all of it in 25 pieces while Netflix
 * played, with 374 MB of heap free, and the next file mapped shared had all
 * its mappings at one address (gmem.c), which Chromium's SharedMemoryTracker
 * ends the process for. So the heap's top goes back to the system for it,
 * when malloc has not reached there and the heap keeps HEAP_LEND_ABOVE, as it
 * does for the pool; it comes back to the heap when the heap is short
 * (heap_take_back(), with pool_recall()). mem_lock in hand.
 */
static int heap_give_to_shared(size_t len)
{
	extern char *fake_heap_end;
	u64 region = 0;
	int ok = 0;

	len = (len + 0x1fffff) & ~(size_t)0x1fffff;
	if (!pool_elastic || heap_room() < HEAP_LEND_ABOVE + len || heap_top_room() < HEAP_TOP_KEPT + len ||
	    R_FAILED(svcGetInfo(&region, InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0)))
		return 0;
	__malloc_lock(_REENT);
	{
		char *brk = sbrk(0);
		void *base;

		if (brk && (u64)brk + len <= (u64)fake_heap_end && !(((u64)fake_heap_end - region) & 0x1fffff) &&
		    R_SUCCEEDED(svcSetHeapSize(&base, (u64)fake_heap_end - region - len))) {
			fake_heap_end -= len;
			heap_given_to_shared += len;
			ok = 1;
		}
	}
	__malloc_unlock(_REENT);
	return ok;
}

/* What heap_give_to_shared() gave, back to the heap while it is short, if the
 * system has it (shared memory let go of). mem_lock in hand. */
static void heap_take_back(void)
{
	extern char *fake_heap_end;
	u64 region = 0;

	if (!heap_given_to_shared || R_FAILED(svcGetInfo(&region, InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0)))
		return;
	__malloc_lock(_REENT);
	while (heap_given_to_shared) {
		size_t len = heap_given_to_shared < POOL_CHUNK ? heap_given_to_shared : POOL_CHUNK;
		void *base;

		if (R_FAILED(svcSetHeapSize(&base, (u64)fake_heap_end - region + len)))
			break;
		fake_heap_end += len;
		heap_given_to_shared -= len;
	}
	__malloc_unlock(_REENT);
}

int host_shared_new(size_t len)
{
	int slot = -1;

	if (!shared_budget)
		return -1;
	mutexLock(&mem_lock);
	for (int i = 0; i < MAX_SHARED_HANDLES && slot < 0; i++)
		if (!shared_handles[i])
			slot = i;
	if (slot >= 0) {
		Result rc = svcCreateSharedMemory(&shared_handles[slot], len, Perm_Rw, Perm_Rw);

		/* The process's memory is all given out: the heap's top, if
		 * nothing is there, makes room. */
		if (rc == 0x10801 && heap_give_to_shared(len))
			rc = svcCreateSharedMemory(&shared_handles[slot], len, Perm_Rw, Perm_Rw);
		if (R_FAILED(rc)) {
			host_log("gx: no shared memory of %lu KB (%#x)\n", (unsigned long)(len >> 10), rc);
			shared_handles[slot] = 0;
			slot = -1;
		}
	}
	mutexUnlock(&mem_lock);
	return slot;
}

/*
 * What the kernel has in a range of the arena that gmem holds as free. The
 * kernel maps the thread-local page of every sixteenth thread where it
 * likes within the address space, at random (ASLR), the arena included, and
 * tells nobody: run 63 had the shared memory of the browser's raster refused
 * 595 times at the one address gmem kept choosing (0xd401: not free), with
 * the page white and the video flashing green for want of it.
 */
int host_occupied_in(void *addr, size_t len, void **from, size_t *piece)
{
	u64 at = (u64)addr, end = at + len;

	while (at < end) {
		MemoryInfo info;
		u32 page_info;

		if (R_FAILED(svcQueryMemory(&info, &page_info, at)) || !info.size)
			return 0;
		if (info.type != MemType_Unmapped) {
			u64 to = info.addr + info.size < end ? info.addr + info.size : end;

			*from = (void *)(info.addr > at ? info.addr : at);
			*piece = to - (u64)*from;
			return 1;
		}
		at = info.addr + info.size;
	}
	return 0;
}

static void say_occupant(const char *what, void *addr, size_t len, Result rc)
{
	static int said;
	void *from = NULL;
	size_t piece = 0;

	if (said >= 4 || __atomic_fetch_add(&said, 1, __ATOMIC_SEQ_CST) >= 4)
		return;
	if (host_occupied_in(addr, len, &from, &piece)) {
		MemoryInfo info = { 0 };
		u32 page_info;

		svcQueryMemory(&info, &page_info, (u64)from);
		host_log("gx: %s at %p failed (%#x): the kernel has memory of type %#x there, %lu KB at %p\n",
			 what, addr, rc, info.type, (unsigned long)(piece >> 10), from);
	} else {
		host_log("gx: %s at %p failed (%#x)\n", what, addr, rc);
	}
}

/*
 * The kernel keeps a page of thread-local storage for every sixteen
 * threads, made when a thread needs a slot and none is free, at an address
 * of its own choosing (see above). Made now, before the arena is chosen,
 * they are holes of it: enough threads are started for eight pages, then
 * all but one per page are let go. The one keeps its page; the free slots
 * take the threads to come, and no page of the kernel's lands in the arena
 * until there are more than a hundred more threads than at start.
 */
#define TLS_PIN_THREADS 128
static struct {
	Thread thread;
	void *page;
	int keep;
} tls_pin[TLS_PIN_THREADS];
static Mutex tls_pin_lock;
static CondVar tls_pin_go, tls_pin_started;
static int tls_pin_count, tls_pin_decided;

static void tls_pin_thread(void *p)
{
	int i = (int)(uintptr_t)p;

	mutexLock(&tls_pin_lock);
	tls_pin[i].page = (void *)((u64)armGetTls() & ~(u64)0xfff);
	tls_pin_count++;
	condvarWakeAll(&tls_pin_started);
	while (!tls_pin_decided)
		condvarWait(&tls_pin_go, &tls_pin_lock);
	while (tls_pin[i].keep)
		condvarWait(&tls_pin_go, &tls_pin_lock);   /* for good */
	mutexUnlock(&tls_pin_lock);
}

static void pin_tls_pages(void)
{
	int made = 0, pages = 0;

	mutexInit(&tls_pin_lock);
	condvarInit(&tls_pin_go);
	condvarInit(&tls_pin_started);
	for (int i = 0; i < TLS_PIN_THREADS; i++) {
		if (R_FAILED(threadCreate(&tls_pin[i].thread, tls_pin_thread, (void *)(uintptr_t)i, NULL, 0x2000,
					  GUEST_PRIO, -2)) ||
		    R_FAILED(threadStart(&tls_pin[i].thread)))
			break;
		made++;
	}
	mutexLock(&tls_pin_lock);
	while (tls_pin_count < made)
		condvarWait(&tls_pin_started, &tls_pin_lock);
	for (int i = 0; i < made; i++) {
		int seen = 0;

		for (int k = 0; k < i && !seen; k++)
			seen = tls_pin[k].page == tls_pin[i].page;
		tls_pin[i].keep = !seen;
		pages += !seen;
	}
	tls_pin_decided = 1;
	condvarWakeAll(&tls_pin_go);
	mutexUnlock(&tls_pin_lock);
	for (int i = 0; i < made; i++)
		if (!tls_pin[i].keep) {
			threadWaitForExit(&tls_pin[i].thread);
			threadClose(&tls_pin[i].thread);
		}
	host_log("gx: %d pages of thread-local storage kept for the threads to come (%d threads started for them)\n",
		 pages, made);
}

int host_shared_map(int handle, void *addr, size_t len, int prot)
{
	Result rc;

	/* Always as it was created: the kernel refuses its owner any other
	 * permission, so a read-only view is only read-only by convention.
	 * Under the lock like every change to the address space: the console
	 * has been seen to fail to draw (twice, in runs that mapped shared
	 * memory) and it only draws with this lock held. */
	mutexLock(&mem_lock);
	rc = svcMapSharedMemory(shared_handles[handle], addr, len, Perm_Rw);
	mutexUnlock(&mem_lock);

	if (R_FAILED(rc))
		say_occupant("mapping shared memory", addr, len, rc);
	return R_FAILED(rc) ? -1 : 0;
}

void host_shared_unmap(int handle, void *addr, size_t len)
{
	mutexLock(&mem_lock);
	svcUnmapSharedMemory(shared_handles[handle], addr, len);
	mutexUnlock(&mem_lock);
}

void host_shared_free(int handle)
{
	svcCloseHandle(shared_handles[handle]);
	shared_handles[handle] = 0;
}

/* Replaces libnx's: the heap the Homebrew Menu hands over is all the memory
 * there is, and its top goes back to the system for shared memory. Leaving
 * through the Homebrew Menu is no longer possible after that (it believes the
 * heap is whole), which is why gx always ends the process. */
#define SHARED_BUDGET (384UL << 20)
#define HEAP_WORTH_SHARING (1UL << 30)

void __libnx_initheap(void)
{
	extern char *fake_heap_start, *fake_heap_end;
	u64 region = 0, total;
	void *addr = NULL;
	size_t size;

	if (envHasHeapOverride()) {
		addr = envGetHeapOverrideAddr();
		size = envGetHeapOverrideSize();
		svcGetInfo(&region, InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0);
		total = (u64)addr + size - region;
		/* Only when the numbers are what a heap looks like. */
		if (size >= HEAP_WORTH_SHARING && region && region <= (u64)addr &&
		    !(total & 0x1fffff)) {
			void *base;

			if (R_SUCCEEDED(svcSetHeapSize(&base, total - SHARED_BUDGET))) {
				size -= SHARED_BUDGET;
				shared_budget = SHARED_BUDGET;
			}
		}
	} else {
		u64 available = 0, used = 0;

		svcGetInfo(&available, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
		svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
		size = available > used + 0x200000 ? (available - used - 0x200000) & ~0x1fffffUL : 0;
		if (size >= HEAP_WORTH_SHARING) {
			size -= SHARED_BUDGET;
			shared_budget = SHARED_BUDGET;
		}
		if (!size)
			size = 0x2000000 * 16;
		if (R_FAILED(svcSetHeapSize(&addr, size)))
			diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_HeapAllocFailed));
	}
	fake_heap_start = addr;
	fake_heap_end = (char *)addr + size;
}

void host_flush_icache(void *addr, size_t len)
{
	/* The kernel flushes the instruction cache when it makes pages
	 * executable, which is the only way code appears here. */
}

/* ---------- threads ---------- */

struct start {
	Thread thread;         /* first: threadGetSelf() of the thread finds this */
	void (*fn)(void *);
	void *arg;
	struct start *next;    /* among the threads that ended */
};

/* A thread cannot give back its own stack and its record in the kernel; the
 * ones that ended wait here for another thread to do it. A browser playing a
 * video goes through hundreds of short-lived threads, a megabyte of stack
 * each, and the kernel counts the threads a process may have. */
static struct start *ended;
static Mutex ended_lock;

static void forget_thread(Handle handle);

static void bury_threads(void)
{
	struct start *s;

	mutexLock(&ended_lock);
	s = ended;
	ended = NULL;
	mutexUnlock(&ended_lock);
	while (s) {
		struct start *next = s->next;

		/* It is on its way out, if not out already. */
		threadWaitForExit(&s->thread);
		forget_thread(s->thread.handle);
		threadClose(&s->thread);
		free(s);
		s = next;
	}
}

/* The cores the loader lets this process have: 0-2 with the stock
 * capabilities, 0-3 with highest_cpu_id 3 in hbl.json (build-hbl.sh); the
 * fourth is the system's, shared with its services. Read at the start. */
static u32 core_mask = 0x7;
static int core_count = 3;
static int next_core;

/* Every thread of the process, by its handle: when everything stops, where
 * each of them is is all there is to go by (see report_stuck()). */
#define MAX_KNOWN 512
static struct {
	Handle handle;
	const char *what;
} known[MAX_KNOWN];
static int known_count;

static void know_thread(Handle handle, const char *what)
{
	int slot = __atomic_fetch_add(&known_count, 1, __ATOMIC_SEQ_CST);

	if (slot < MAX_KNOWN) {
		known[slot].what = what;
		known[slot].handle = handle;
	}
}

/* What a thread is known as, for nx_host.c's report of who held the kernel. */
const char *host_thread_known(uint64_t handle)
{
	for (int i = 0; i < known_count && i < MAX_KNOWN; i++)
		if (known[i].handle == (Handle)handle)
			return known[i].what;
	return "unknown";
}

/* A thread of ours says what it is for (the kernel made some of them). */
void host_thread_call_me(const char *what)
{
	Handle handle = threadGetCurHandle();

	for (int i = 0; i < known_count && i < MAX_KNOWN; i++)
		if (known[i].handle == handle) {
			known[i].what = what;
			return;
		}
	know_thread(handle, what);
}

/* The guest's threads by name: the sound's, the priority above. The
 * drawing ones are no longer here: the browser names them after it has
 * asked for their priority, and the name would undo the asking. */
void host_thread_named(uint64_t thread, const char *name)
{
	static const struct { const char *name; int prio; } named[] = {
		{ "AudioThread", AUDIO_PRIO }, { "AudioOutputDevi", AUDIO_PRIO },
		{ "Chrome_InProcRe", PAGE_PRIO },    /* the page's scripts: see PAGE_PRIO */
		/* Run 59, second play (shaders long compiled): pictures decoded and
		 * copied on time, the drawing threads all waiting, nothing on the
		 * screen for 60-95 ms. Between Viz and the page's compositor the
		 * frame's go-ahead (BeginFrame) travels as a message, dispatched
		 * on the I/O threads, which the browser does not ask anything for
		 * and so sat at the guest's priority, a slice at a time among the
		 * page's workers: a hop of the sliced kind in the middle of a
		 * chain that was raised above it. */
		{ "Chrome_IOThread", DISPLAY_PRIO }, { "Chrome_ChildIOT", DISPLAY_PRIO },
	};
	for (size_t i = 0; i < sizeof(named) / sizeof(named[0]); i++)
		if (!strcmp(name, named[i].name)) {
			nx_thread_base_priority((Handle)thread, named[i].prio);
			svcSetThreadPriority((Handle)thread, named[i].prio);
			return;
		}
}



void host_work_begin(void) { nx_thread_working(threadGetCurHandle(), 1); }
void host_work_end(void) { nx_thread_working(threadGetCurHandle(), 0); }
void host_hold_begin(int turn) { nx_thread_holding(threadGetCurHandle(), turn ? 2 : 1); }
/* The pool's free pages and what the heap could lend it: gmem gives back
 * what the guest let go of when that runs low. */
uint64_t host_free_pages(void)
{
	uint64_t n;

	mutexLock(&mem_lock);
	pool_grow(POOL_GROW_AT);
	n = pages_of_pool.free + pool_lendable;
	mutexUnlock(&mem_lock);
	return n;
}

/* Short of memory: the pool under 160 MB (the guest's turn to die: run
 * 70), or the host's own heap under 96 MB (Mesa's: runs 81 and 83). Both
 * numbers are what the report prints. */
/* The heap's room: what malloc holds free, and what it has not asked the
 * heap for yet (newlib grows it by sbrk() and gives it back; mallinfo()
 * counts only what it holds: run 85 said "1 MB free" of 640). */
static size_t heap_room(void)
{
	extern char *fake_heap_end;
	char *brk = sbrk(0);

	return (size_t)mallinfo().fordblks + (brk && brk < fake_heap_end ? (size_t)(fake_heap_end - brk) : 0);
}

int host_memory_low(unsigned *pool_mb, unsigned *heap_mb)
{
	/* Once a second (cdp.c): the heap gets back what the pool can spare. */
	mutexLock(&mem_lock);
	pool_recall();
	*pool_mb = (unsigned)((pages_of_pool.free + pool_lendable) >> 8);
	mutexUnlock(&mem_lock);
	/* What Mesa needs is the heap in one piece (run 89). */
	*heap_mb = (unsigned)(heap_top_room() >> 20);
	return *pool_mb < 160 || *heap_mb < 64;
}
void host_hold_end(void) { nx_thread_holding(threadGetCurHandle(), 0); }

void host_thread_drawing(void)
{
	nx_thread_base_priority(threadGetCurHandle(), DRAWING_PRIO);
	svcSetThreadPriority(threadGetCurHandle(), DRAWING_PRIO);
}

/* What the browser asks for a thread with setpriority(): a nice value, -8
 * for the threads the picture depends on (its display-critical ones), -10
 * for the sound, 10 for background work. Below zero is done: above the
 * page's threads, the sound above those. Not above zero: the guest's
 * priority is the lowest there is here. */
void host_thread_nice(uint64_t thread, const char *name, int nice)
{
	s32 prio = nice <= -10 ? AUDIO_PRIO : nice < 0 ? DISPLAY_PRIO : GUEST_PRIO;

	if (name && !strcmp(name, "Chrome_InProcRe"))
		prio = PAGE_PRIO;   /* see PAGE_PRIO */
	if (prio == GUEST_PRIO)
		return;
	nx_thread_base_priority((Handle)thread, prio);
	svcSetThreadPriority((Handle)thread, prio);
}

/* A thread that asks for real time (the browser does for its sound). */
void host_thread_scheduling(uint64_t thread, int policy)
{
	if (policy == 1 || policy == 2) {   /* SCHED_FIFO, SCHED_RR */
		nx_thread_base_priority((Handle)thread, AUDIO_PRIO);
		svcSetThreadPriority((Handle)thread, AUDIO_PRIO);
	}
}

/*
 * How long a thread of the guest's priority waits to run: one that sleeps
 * 10 ms at a time, and notes how late it wakes. Reported every 10 s.
 */
static u64 oversleep_worst_ns, oversleep_sum_ns, oversleeps;

/*
 * Hitches: a video is playing (a picture was handed out lately) and the
 * screen has not changed for 60 ms. Where the threads that draw are at that
 * moment, one look per hitch, the first few of every 10 s: in which system
 * call, or at what place of which image (gx.map, or Chromium's symbols, name
 * the place).
 */
extern char _start[];      /* where gx is loaded: offsets into gx.map */
static u64 gl_last_swap;   /* defined with the screen, below */
static u64 audio_last_write;
static u64 run_started;
#define HITCH_SAMPLES 10
static struct {
	u64 at, since_swap;
	char text[480];
} hitches[HITCH_SAMPLES];
static int hitch_count;
static u64 hitch_seen_swap;

/* The threads looked at when a picture is late, and how much each had run
 * when the last picture went out (noted within 10 ms of it, by the probe
 * thread): at the hitch, the difference says whether a thread in its own
 * code was running (busy with something) or waiting for a core. */
static const char *const drawing[] = { "Chrome_InProcGp", "VizCompositorTh", "Compositor", "Media", "Chrome_InProcRe" };
#define DRAWING_COUNT (sizeof(drawing) / sizeof(drawing[0]))
static struct { uint64_t host_id, cpu_ns; } drawing_at_swap[DRAWING_COUNT];
static u64 drawing_swap_seen;
/* And of every thread of the guest's, to say at a hitch which ran most. */
static struct { uint64_t host_id, cpu_ns; } all_at_swap[GX_MAX_THREADS];
static u64 all_at_swap_tick;

static struct gx_thread *thread_named(const char *name)
{
	for (int i = 0; i < GX_MAX_THREADS; i++) {
		struct gx_thread *t = gx_tp_tab[i].guest_tp != ~0UL ? gx_tp_tab[i].thread : NULL;

		if (t && t->host_id && !strcmp(t->name, name))
			return t;
	}
	return NULL;
}

static void note_drawing_cpu(void)
{
	u64 last = gl_last_swap;

	if (!last || last == drawing_swap_seen)
		return;
	drawing_swap_seen = last;
	for (size_t i = 0; i < DRAWING_COUNT; i++) {
		struct gx_thread *t = thread_named(drawing[i]);

		drawing_at_swap[i].host_id = t ? t->host_id : 0;
		drawing_at_swap[i].cpu_ns = t ? host_thread_cpu_ns(t->host_id) : 0;
	}
	/* All of them, for describe_busiest(): a system call per thread, so
	 * not at every picture, every 100 ms at most. */
	if (armTicksToNs(last - all_at_swap_tick) < 100000000ULL)
		return;
	all_at_swap_tick = last;
	for (int i = 0; i < GX_MAX_THREADS; i++) {
		struct gx_thread *t = gx_tp_tab[i].guest_tp != ~0UL ? gx_tp_tab[i].thread : NULL;

		all_at_swap[i].host_id = t && t->host_id ? t->host_id : 0;
		all_at_swap[i].cpu_ns = all_at_swap[i].host_id ? host_thread_cpu_ns(t->host_id) : 0;
	}
}

/* The threads that ran most since the last picture, up to five, 2 ms or
 * more: who had the cores while the picture waited. */
static void describe_busiest(char *out, size_t room)
{
	uint64_t ran[GX_MAX_THREADS];
	const char *names[GX_MAX_THREADS];
	size_t used = 0;

	for (int i = 0; i < GX_MAX_THREADS; i++) {
		struct gx_thread *t = gx_tp_tab[i].guest_tp != ~0UL ? gx_tp_tab[i].thread : NULL;

		ran[i] = t && t->host_id && t->host_id == all_at_swap[i].host_id ?
			 host_thread_cpu_ns(t->host_id) - all_at_swap[i].cpu_ns : 0;
		names[i] = t ? t->name : "-";
	}
	for (int n = 0; n < 5 && used < room - 1; n++) {
		int best = -1;

		for (int i = 0; i < GX_MAX_THREADS; i++)
			if (ran[i] >= 2000000ULL && (best < 0 || ran[i] > ran[best]))
				best = i;
		if (best < 0)
			break;
		used += snprintf(out + used, room - used, "%s%s/%lu", n ? " " : " busiest:",
				 names[best][0] ? names[best] : "-",
				 (unsigned long)(ran[best] / 1000000));
		ran[best] = 0;
	}
}

static void describe_thread(size_t which, char *out, size_t room)
{
	const char *name = drawing[which];
	struct gx_thread *t = thread_named(name);
	char ran[24] = "/?";

	if (!t)
		return;
	/* Only what the thread's own record says (its system call, if in
	 * one) and its processor time: reading its registers would pause
	 * it, a hitch of ours on top of the one looked at. */
	if (drawing_at_swap[which].host_id == t->host_id) {
		uint64_t cpu = host_thread_cpu_ns(t->host_id);

		snprintf(ran, sizeof(ran), "/%lu", (unsigned long)((cpu - drawing_at_swap[which].cpu_ns) / 1000000));
	}
	if (t->nr >= 0)
		snprintf(out, room, " %s:sys%ld%s", name, (long)t->nr, ran);
	else
		snprintf(out, room, " %s:own%s", name, ran);
}

static void sample_hitch(u64 now)
{
	int running = 0;

	if (!gx_diag)
		return;   /* its lines are diagnostics, and sampling has a cost */
	u64 last = gl_last_swap ? armTicksToNs(gl_last_swap) : 0;
	size_t used = 0;

	/* Playing: sound was written in the last second (a video decoded by
	 * the CDM itself never reaches video.c), or a picture was. */
	int playing = (audio_last_write && now - armTicksToNs(audio_last_write) < 1000000000ULL) ||
		      video_frame_interval(now);

	/* Once as the gap passes 60 ms, and again as it passes each of the
	 * marks below: the first sample shows how a stall begins, the later
	 * ones what the threads do in the middle of a long one (the stalls
	 * of run 57 were 300-560 ms, their first samples all at 60-90). */
	static const u64 marks[] = { 60, 150, 300, 600, 1200 };
	static unsigned stage;

	if (!last || !playing || hitch_count >= HITCH_SAMPLES)
		return;
	if (last != hitch_seen_swap) {
		hitch_seen_swap = last;
		stage = 0;
	}
	if (stage >= sizeof(marks) / sizeof(marks[0]) || now - last < marks[stage] * 1000000ULL)
		return;
	stage++;
	hitches[hitch_count].at = now - armTicksToNs(run_started);
	hitches[hitch_count].since_swap = now - last;
	hitches[hitch_count].text[0] = 0;
	for (size_t i = 0; i < DRAWING_COUNT && used < sizeof(hitches[0].text) - 1; i++) {
		describe_thread(i, hitches[hitch_count].text + used, sizeof(hitches[0].text) - used);
		used = strlen(hitches[hitch_count].text);
	}
	/* How many of the guest's threads are in their own code, running or
	 * waiting for a core: more than three and the drawing threads wait
	 * their turn, a slice at a time. And what the video's own path says. */
	for (int i = 0; i < GX_MAX_THREADS; i++) {
		struct gx_thread *t = gx_tp_tab[i].guest_tp != ~0UL ? gx_tp_tab[i].thread : NULL;

		if (t && t->host_id && t->nr < 0)
			running++;
	}
	if (used < sizeof(hitches[0].text) - 1) {
		snprintf(hitches[hitch_count].text + used, sizeof(hitches[0].text) - used, " running:%d", running);
		used = strlen(hitches[hitch_count].text);
	}
	if (used < sizeof(hitches[0].text) - 1) {
		describe_busiest(hitches[hitch_count].text + used, sizeof(hitches[0].text) - used);
		used = strlen(hitches[hitch_count].text);
	}
	if (used < sizeof(hitches[0].text) - 1) {
		nx_kernel_owner(hitches[hitch_count].text + used, sizeof(hitches[0].text) - used);
		used = strlen(hitches[hitch_count].text);
	}
	if (used < sizeof(hitches[0].text) - 1)
		video_describe(now, hitches[hitch_count].text + used, sizeof(hitches[0].text) - used);
	hitch_count++;
}

static void hitch_report(void)
{
	for (int i = 0; i < hitch_count; i++)
		host_log("gx: hitch at %lu.%lu s, %lu ms after the last picture, ms run since it after the slash:%s\n",
			 (unsigned long)(hitches[i].at / 1000000000), (unsigned long)(hitches[i].at / 100000000 % 10),
			 (unsigned long)(hitches[i].since_swap / 1000000), hitches[i].text);
	hitch_count = 0;
}

static u64 kernel_oversleep_worst_ns;

static void kernel_latency_probe(void *arg)
{
	struct __lkl__kernel_timespec ts = { .tv_sec = 0, .tv_nsec = 10000000 };

	while (!kernel_up)
		svcSleepThread(100000000ULL);
	for (;;) {
		u64 before = armGetSystemTick(), late;

		lkl_sys_nanosleep(&ts, NULL);
		late = armTicksToNs(armGetSystemTick() - before);
		late = late > 10000000ULL ? late - 10000000ULL : 0;
		if (late > kernel_oversleep_worst_ns)
			kernel_oversleep_worst_ns = late;
	}
}

static void latency_probe(void *arg)
{
	for (;;) {
		u64 before = armGetSystemTick(), late;

		svcSleepThread(10000000ULL);
		late = armTicksToNs(armGetSystemTick() - before) - 10000000ULL;
		if (late > oversleep_worst_ns)
			oversleep_worst_ns = late;
		oversleep_sum_ns += late;
		oversleeps++;
		note_drawing_cpu();
		sample_hitch(host_now_ns());
	}
}

static void latency_report(void)
{
	static u64 sum, count;

	if (oversleeps != count) {
		host_log("gx: scheduling: a thread of the guest's priority woke up to %lu ms late, %lu ms on average; through the kernel, up to %lu ms late\n",
			 (unsigned long)(oversleep_worst_ns / 1000000),
			 (unsigned long)((oversleep_sum_ns - sum) / (oversleeps - count) / 1000000),
			 (unsigned long)(kernel_oversleep_worst_ns / 1000000));
		kernel_oversleep_worst_ns = 0;
		sum = oversleep_sum_ns;
		count = oversleeps;
		oversleep_worst_ns = 0;
	}
}

static int count_threads(void)
{
	int count = 0;

	for (int i = 0; i < known_count && i < MAX_KNOWN; i++)
		count += known[i].handle != 0;
	return count;
}

static void forget_thread(Handle handle)
{
	for (int i = 0; i < known_count && i < MAX_KNOWN; i++)
		if (known[i].handle == handle)
			known[i].handle = 0;
	nx_thread_forget(handle);
}

/* For nx_host.c, when it closes a thread of the kernel's. */
void host_thread_forget(Handle handle) { forget_thread(handle); }

static void thread_start(void *p)
{
	struct start *s = p;

	s->fn(s->arg);
}

static int start_thread(void (*fn)(void *), void *arg, size_t stack)
{
	struct start *s = malloc(sizeof(*s));   /* lives as long as the thread */
	int core = __atomic_fetch_add(&next_core, 1, __ATOMIC_RELAXED) % core_count;
	Result rc;

	if (!s)
		return -1;
	bury_threads();
	s->fn = fn;
	s->arg = arg;
	rc = threadCreate(&s->thread, thread_start, s, NULL, stack, GUEST_PRIO, core);
	/* Horizon has a fixed number of threads for the whole process, and a
	 * browser of a few tabs with a site's workers can go past them:
	 * refused, its pthread_create() failed and it ended. Its pools give
	 * back the threads they no longer use: one of them is waited for, up
	 * to 10 s (from shodowlo/chromium-nx). */
	for (int tries = 0; rc == 0x10801 /* the kernel's LimitReached */ && tries < 100; tries++) {
		if (!tries)
			host_log("gx: no thread left (%d of them): waiting for one\n", count_threads());
		svcSleepThread(100000000ULL);
		bury_threads();
		rc = threadCreate(&s->thread, thread_start, s, NULL, stack, GUEST_PRIO, core);
		if (R_SUCCEEDED(rc))
			host_log("gx: a thread was free after %d ms\n", (tries + 1) * 100);
	}
	if (R_SUCCEEDED(rc)) {
		/* It starts on its core but may run on any of the three: a thread
		 * tied to one core waits for the others tied to it, a time slice
		 * at a time, while the other cores sit idle (Chromium ran at 28
		 * frames a second with no thread above 40% of a processor). */
		/* A core of their own for the video's threads was tried (run
		 * 42): no change, they were waiting for the kernel, not a core. */
		svcSetThreadCoreMask(s->thread.handle, core, core_mask);
		know_thread(s->thread.handle, "ours");
		nx_thread_register(s->thread.handle, GUEST_PRIO);
		rc = threadStart(&s->thread);
		if (R_FAILED(rc)) {
			forget_thread(s->thread.handle);
			threadClose(&s->thread);
		}
	}
	if (R_FAILED(rc)) {
		host_log("gx: cannot start a thread (%#x), with %d of them\n", rc, count_threads());
		free(s);
		return -1;
	}
	return 0;
}

int host_thread_start(void (*fn)(void *), void *arg)
{
	return start_thread(fn, arg, THREAD_STACK);
}

void host_thread_exit(void)
{
	struct start *s = (struct start *)threadGetSelf();

	mutexLock(&ended_lock);
	s->next = ended;
	ended = s;
	mutexUnlock(&ended_lock);
	threadExit();
	__builtin_unreachable();
}

void host_yield(void) { svcSleepThread(YieldType_WithCoreMigration); }

uint64_t host_thread_self(void) { return threadGetCurHandle(); }

uint64_t host_thread_cpu_ns(uint64_t thread)
{
	u64 ticks = 0;

	/* On every core (-1). */
	if (R_FAILED(svcGetInfo(&ticks, InfoType_ThreadTickCount, (Handle)thread, (u64)-1)))
		return 0;
	return armTicksToNs(ticks);
}

uint64_t host_thread_pc(uint64_t thread, uint64_t *lr)
{
	ThreadContext ctx;
	Result rc = 1;

	*lr = 0;
	if (R_FAILED(svcSetThreadActivity((Handle)thread, ThreadActivity_Paused)))
		return 0;
	/* Paused once it is off its core, which may take a moment. */
	for (int i = 0; i < 20 && R_FAILED(rc); i++) {
		rc = svcGetThreadContext3(&ctx, (Handle)thread);
		if (R_FAILED(rc))
			svcSleepThread(1000000ULL);
	}
	svcSetThreadActivity((Handle)thread, ThreadActivity_Runnable);
	if (R_FAILED(rc))
		return 0;
	*lr = ctx.lr;
	return ctx.pc.x;
}

static void export_file(void);

void host_exit(int code)
{
	export_file();
	gmem_report();
	host_log("\ngx: the program exited with code %d. Close it from the HOME menu.\n", code);
	sync_log();
	finished = 1;
	/* Other guest threads are left alone: Horizon cannot stop them, and
	 * quitting ends the whole process. */
	for (;;)
		svcSleepThread(1000000000ULL);
}

struct host_lock { Mutex m; };
struct host_cond { CondVar c; };

struct host_lock *host_lock_new(void)
{
	struct host_lock *l = malloc(sizeof(*l));

	mutexInit(&l->m);
	return l;
}

void host_lock_acquire(struct host_lock *l) { mutexLock(&l->m); }
void host_lock_release(struct host_lock *l) { mutexUnlock(&l->m); }

struct host_cond *host_cond_new(void)
{
	struct host_cond *c = malloc(sizeof(*c));

	condvarInit(&c->c);
	return c;
}

int host_cond_wait(struct host_cond *c, struct host_lock *l, int64_t ns)
{
	if (ns < 0) {
		condvarWait(&c->c, &l->m);
		return 0;
	}
	return R_FAILED(condvarWaitTimeout(&c->c, &l->m, ns));
}

void host_cond_signal(struct host_cond *c) { condvarWakeOne(&c->c); }
void host_cond_broadcast(struct host_cond *c) { condvarWakeAll(&c->c); }

/* ---------- the rest of the host interface ---------- */

void host_random(void *buf, size_t len) { randomGet(buf, len); }

uint64_t host_now_ns(void) { return armTicksToNs(armGetSystemTick()); }

/* Horizon's address arbiter is a futex: the kernel keeps the sleepers by
 * address and compares the word under them atomically with the sleeping. */
long host_futex_wait(uint32_t *addr, uint32_t val, int64_t ns)
{
	static int said;
	Result rc = svcWaitForAddress(addr, ArbitrationType_WaitIfEqual, (s64)(int32_t)val, ns < 0 ? -1 : ns);

	if (R_SUCCEEDED(rc))
		return 0;
	if (rc == KERNELRESULT(InvalidState))
		return -GX_EAGAIN;
	if (rc == KERNELRESULT(TimedOut))
		return -GX_ETIMEDOUT;
	if (said < 4 && ++said)
		host_log("gx: futex: the wait on %p was refused: %#x\n", addr, rc);
	return -GX_EINTR;
}

long host_futex_wake(uint32_t *addr, int n)
{
	static int said;
	Result rc;

	if (n <= 0)
		return 0;
	rc = svcSignalToAddress(addr, SignalType_Signal, 0, n == 0x7fffffff ? -1 : n);
	if (R_FAILED(rc) && said < 4 && ++said)
		host_log("gx: futex: the wake on %p was refused: %#x\n", addr, rc);
	/* How many woke up the kernel does not say; nothing of the guest's
	 * (glibc, the browser's own locks) reads it. */
	return 0;
}

uint64_t host_hwcap(int which)
{
	/* The Cortex-A57 of the Switch: fp, asimd, aes, pmull, sha1, sha2, crc32. */
	return which ? 0 : 0xfb;
}

/* ---------- host functions for the guest: EGL and GLES ---------- */

/* Every EGL and GLES function of the libraries linked in (Mesa), made by
 * build-nx.sh: there is no dlsym() here. */
extern const struct gx_gl_entry {
	const char *name;
	void (*fn)(void);
} gx_gl_table[];

static EGLDisplay gl_get_display(void *native)
{
	return eglGetDisplay(EGL_DEFAULT_DISPLAY);
}

static EGLDisplay gl_get_platform_display(EGLenum platform, void *native, const EGLAttrib *attribs)
{
	return eglGetDisplay(EGL_DEFAULT_DISPLAY);
}

static EGLSurface window_surface = EGL_NO_SURFACE;

static volatile unsigned gl_swaps;

/* A function of the EGL and GLES linked in, the real one, by its name. */
static void *gl_raw(const char *name)
{
	for (const struct gx_gl_entry *e = gx_gl_table; e->name; e++)
		if (!strcmp(name, e->name))
			return (void *)e->fn;
	return (void *)eglGetProcAddress(name);
}

/* The screen, for glwin.c, which the console gives up. */
static void *gl_screen(void *dpy, void *config)
{
	NWindow *win = nwindowGetDefault();
	/* In pixels: on a TV, 1.5 of them to the window's every unit (wl.h). */
	u32 w = (u32)(wl_width * wl_scale + 0.5f), h = (u32)(wl_height * wl_scale + 0.5f);

	console_off();
	/* Portrait: the window's pictures are as tall as the screen is wide.
	 * The screen is a square as long as that, so that they fit, and the
	 * console shows its top, as wide as the screen, where glwin.c lays the
	 * picture turned a quarter to the left (its top on the left of the
	 * screen). The console's own turning is not used: a TV shows nothing
	 * of a picture taller than itself. See host_input() for the touch
	 * screen. From shodowlo/chromium-nx. */
	nwindowReleaseBuffers(win);
	nwindowSetTransform(win, 0);
	if (wl_height > wl_width) {
		nwindowSetDimensions(win, h, h);
		nwindowSetCrop(win, 0, 0, h, w);
	} else {
		nwindowSetDimensions(win, w, h);
		nwindowSetCrop(win, 0, 0, w, h);
	}
	window_surface = eglCreateWindowSurface(dpy, config, win, NULL);
	/* Refused while the window's buffers are not all back from the old
	 * screen (the dock): a moment, and again. */
	for (int tries = 0; window_surface == EGL_NO_SURFACE && tries < 20; tries++) {
		host_log("gx: gl: the screen is refused (%#x), again in 50 ms\n", eglGetError());
		svcSleepThread(50000000ULL);
		nwindowReleaseBuffers(win);
		window_surface = eglCreateWindowSurface(dpy, config, win, NULL);
	}
	if (window_surface == EGL_NO_SURFACE)
		host_log("gx: gl: no window surface (%#x)\n", eglGetError());
	else
		host_log("gx: gl: the guest has the screen\n");
	return window_surface == EGL_NO_SURFACE ? NULL : window_surface;
}

/* And the longest wait between two pictures since the last report, with
 * when it ended (seconds into the run): a screen that freezes now and then
 * shows here, and the time says what it coincides with. */
static u64 gl_last_swap, gl_longest_gap_ns, gl_longest_gap_at;
/* And how the swaps are spaced, for a video that should come every 33 ms
 * (or 16, or 40): counts by interval, in steps of a refresh (16.7 ms): up to
 * 1, 2, 3, 4 refreshes, and longer. An even video is all in one bin. */
static unsigned gl_spacing[5];
static u64 run_started;   /* when the watchdog began counting */

static void gl_presented(void *dpy, void *screen)
{
	u64 now = armGetSystemTick(), gap;

	if (gl_last_swap) {
		gap = armTicksToNs(now - gl_last_swap);
		if (gap > gl_longest_gap_ns) {
			gl_longest_gap_ns = gap;
			gl_longest_gap_at = now;
		}
		/* Half a refresh of slack: a swap meant for the second refresh
		 * is counted there if it is within 8 ms of it. */
		unsigned bin = (gap + 8333333ULL) / 16666667ULL;
		gl_spacing[bin < 1 ? 0 : bin > 5 ? 4 : bin - 1]++;
	}
	gl_last_swap = now;
	gl_swaps++;
}

static const struct glwin_host gl_host = { gl_raw, gl_screen, gl_presented, overlay_picture };

/* The guest's windows are glwin.c's: it puts them together on the screen. */
static EGLSurface gl_create_window_surface(EGLDisplay dpy, EGLConfig config, void *window,
					   const void *attribs)
{
	void *surface = glwin_create(dpy, config, window);

	if (!surface)
		host_log("gx: gl: no surface for a window (%#x)\n", eglGetError());
	return surface ? surface : EGL_NO_SURFACE;
}

static EGLSurface gl_get_current_surface(EGLint which)
{
	return glwin_current_surface(which);
}

static EGLBoolean gl_surface_attrib(EGLDisplay dpy, EGLSurface surface, EGLint attribute, EGLint value)
{
	return eglSurfaceAttrib(dpy, glwin_surface(surface), attribute, value);
}

static EGLBoolean gl_destroy_surface(EGLDisplay dpy, EGLSurface surface)
{
	int done = glwin_destroy(dpy, surface);

	return done < 0 ? eglDestroySurface(dpy, surface) : done;
}

/* Mesa on the Switch says a window surface is 0 by 0 (seen on hardware, at
 * least before the first frame); the window knows better. */
static EGLBoolean gl_query_surface(EGLDisplay dpy, EGLSurface surface, EGLint attribute,
				   EGLint *value)
{
	EGLBoolean ret;
	u32 width = 0, height = 0;

	int done = glwin_query(dpy, surface, attribute, value);

	if (done >= 0)
		return done;
	ret = eglQuerySurface(dpy, surface, attribute, value);
	if (ret && value && *value <= 0 && surface == window_surface &&
	    (attribute == EGL_WIDTH || attribute == EGL_HEIGHT) &&
	    R_SUCCEEDED(nwindowGetDimensions(nwindowGetDefault(), &width, &height)))
		*value = attribute == EGL_WIDTH ? width : height;
	return ret;
}

static EGLBoolean gl_terminate(EGLDisplay dpy)
{
	EGLBoolean ret = eglTerminate(dpy);

	console_back();
	return ret;
}

/* What follows only watches: a guest that draws with the GPU (a Chromium told
 * to) says little about why it gave up, and the log is all there is to go by. */
/*
 * The GPU's timer queries, hidden from the guest. The browser times its
 * frames with them when it can (GL_EXT_disjoint_timer_query), and on this
 * GPU (nouveau) they are of no use: it has no clock to read (GL_TIMESTAMP
 * is refused, run 119), and the browser then counts no frame as presented.
 * Its notice of full screen is never "seen", and it leaves full screen 1.5 s
 * after it went there (its watchdog, runs 112-118). Without them it times
 * frames with fences, on the processor's clock, and stays (run 119).
 */
static int gl_hidden(const char *ext)
{
	return ext && (!strcmp(ext, "GL_EXT_disjoint_timer_query") || !strcmp(ext, "GL_EXT_timer_query") ||
		       !strcmp(ext, "GL_ARB_timer_query"));
}

static const GLubyte *gl_get_string(GLenum name)
{
	static char *filtered;
	const char *all = (const char *)glGetString(name);
	char *made;

	if (name != GL_EXTENSIONS || !all)
		return (const GLubyte *)all;
	/* Made whole before it is published: threads of two contexts ask. */
	if (!__atomic_load_n(&filtered, __ATOMIC_ACQUIRE) && (made = malloc(strlen(all) + 1))) {
		const char *p = all;
		char *out = made, *none = NULL;

		while (*p) {
			const char *end = strchr(p, ' ');
			size_t len = end ? (size_t)(end - p) : strlen(p);
			char word[96];

			snprintf(word, sizeof(word), "%.*s", (int)len, p);
			if (len && !gl_hidden(word)) {
				memcpy(out, p, len);
				out += len;
				*out++ = ' ';
			}
			p += len;
			while (*p == ' ')
				p++;
		}
		*out = 0;
		if (!__atomic_compare_exchange_n(&filtered, &none, made, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
			free(made);
	}
	made = __atomic_load_n(&filtered, __ATOMIC_ACQUIRE);
	return (const GLubyte *)(made ? made : all);
}

static const GLubyte *gl_get_stringi(GLenum name, GLuint index)
{
	const GLubyte *(*real)(GLenum, GLuint) = (const GLubyte *(*)(GLenum, GLuint))gl_raw("glGetStringi");
	const GLubyte *s = real ? real(name, index) : NULL;

	/* Kept in the count, under a name nobody knows. */
	return name == GL_EXTENSIONS && gl_hidden((const char *)s) ? (const GLubyte *)"GL_GX_hidden_timer_query" : s;
}

static EGLBoolean gl_swap_buffers(EGLDisplay dpy, EGLSurface surface)
{
	int done = glwin_swap(dpy, surface);

	return done < 0 ? eglSwapBuffers(dpy, surface) : done;
}

/* With the parts that changed: the whole of it is shown all the same. */
static EGLBoolean gl_swap_buffers_with_damage(EGLDisplay dpy, EGLSurface surface,
					      const EGLint *rects, EGLint count)
{
	return gl_swap_buffers(dpy, surface);
}

static EGLBoolean gl_initialize(EGLDisplay dpy, EGLint *major, EGLint *minor)
{
	EGLBoolean ret = eglInitialize(dpy, major, minor);

	if (!ret)
		host_log("gx: gl: eglInitialize failed (%#x)\n", eglGetError());
	else
		host_log("gx: gl: EGL %s, %s\n", eglQueryString(dpy, EGL_VERSION),
			 eglQueryString(dpy, EGL_EXTENSIONS));
	return ret;
}

static EGLBoolean gl_choose_config(EGLDisplay dpy, const EGLint *attribs, EGLConfig *configs,
				   EGLint size, EGLint *count)
{
	EGLBoolean ret = eglChooseConfig(dpy, attribs, configs, size, count);

	if (!ret || (count && !*count)) {
		host_log("gx: gl: eglChooseConfig found nothing (%#x) for", ret ? 0 : eglGetError());
		for (int i = 0; attribs && attribs[i] != EGL_NONE && i < 40; i += 2)
			host_log(" %#x=%#x", attribs[i], attribs[i + 1]);
		host_log("\n");
	}
	return ret;
}

static EGLContext gl_create_context(EGLDisplay dpy, EGLConfig config, EGLContext share,
				    const EGLint *attribs)
{
	EGLContext ret = eglCreateContext(dpy, config, share, attribs);

	if (ret == EGL_NO_CONTEXT) {
		host_log("gx: gl: eglCreateContext failed (%#x) for", eglGetError());
		for (int i = 0; attribs && attribs[i] != EGL_NONE && i < 40; i += 2)
			host_log(" %#x=%#x", attribs[i], attribs[i + 1]);
		host_log("\n");
	}
	return ret;
}

static EGLSurface gl_create_pbuffer_surface(EGLDisplay dpy, EGLConfig config, const EGLint *attribs)
{
	EGLSurface ret = eglCreatePbufferSurface(dpy, config, attribs);

	if (ret == EGL_NO_SURFACE)
		host_log("gx: gl: eglCreatePbufferSurface failed (%#x)\n", eglGetError());
	return ret;
}

static EGLBoolean gl_make_current(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext context)
{
	static int said, failures;
	EGLBoolean ret = glwin_make_current(dpy, draw, read, context) > 0;

	if (!ret && failures++ < 8) {
		host_log("gx: gl: eglMakeCurrent failed (%#x), surface %p, context %p\n",
			 eglGetError(), draw, context);
	} else if (ret && context != EGL_NO_CONTEXT && !said) {
		said = 1;
		/* (This Mesa, 20.1 as devkitPro builds it, has no program binary
		 * formats: the browser's cache on the profile's disk cannot keep
		 * compiled programs, and the video's shaders, ~130, are compiled
		 * again at every run, a second of this thread at the first video.
		 * A Mesa with its disk cache would mend that.) */
		host_log("gx: gl: %s, %s; the host's heap: %lu MB free\n", (const char *)glGetString(GL_RENDERER),
			 (const char *)glGetString(GL_VERSION), (unsigned long)(heap_room() >> 20));
	}
	return ret;
}

/* The driver would call the guest's function from the host's side of things,
 * which cannot be done (see gx_hostcall): it gets no messages. */
static void gl_debug_message_callback(void *callback, const void *param)
{
}

/* ---------- host functions for the guest: sound ---------- */

/*
 * What the guest's libasound (guest/asound.c) plays goes to the console's
 * audio output: 48000 frames a second of two samples of 16 bits, which is
 * also what a browser asks for. The guest's thread leaves the frames in a
 * ring; a thread of ours hands them to the system a chunk at a time, keeping
 * a couple of chunks ahead of what is being played.
 */
#define AUDIO_RING 16384                /* frames: a third of a second */
#define AUDIO_CHUNK 1024                /* frames: a page of memory, as the system wants */
#define AUDIO_CHUNKS 4
#define AUDIO_AHEAD 3

static Mutex audio_lock;
static s16 audio_ring[AUDIO_RING * 2];
static u64 audio_written, audio_taken;  /* frames into the ring, and out of it */
static volatile int audio_pending;      /* chunks the system has and has not played */
static int audio_started;
/* Gaps: the system had nothing left to play and the ring was empty, while a
 * sound was on (a gap shorter than a second; a longer one is a pause).
 * How many, and for how long in all, for audio_report(). */
static u64 audio_gaps, audio_gap_ns, audio_starved_since;
/* And how the player feeds the ring: writes since the last report, and the
 * longest wait between two of them. */
static u64 audio_writes, audio_last_write, audio_longest_wait_ns;
/* When the player last gave a sound (not only silence): while one plays, the
 * console neither dims the screen nor goes to sleep (run 112 slept in the
 * middle of an episode). A pause stops the writes, a muted video writes
 * zeroes: either lets it sleep again after AUDIO_AWAKE. */
#define AUDIO_AWAKE 10000000000ULL   /* ns */
static volatile u64 audio_sound_at;

/* From audio_feed(), now and then: the console told whether media plays. */
static void audio_keep_awake(void)
{
	static u64 checked;
	static int awake;
	u64 now = armGetSystemTick();
	int playing;

	if (checked && armTicksToNs(now - checked) < 1000000000ULL)
		return;
	checked = now;
	playing = audio_sound_at && armTicksToNs(now - audio_sound_at) < AUDIO_AWAKE;
	if (playing != awake && R_SUCCEEDED(appletSetMediaPlaybackState(playing))) {
		awake = playing;
		if (gx_diag)
			host_log("gx: audio: %s\n", playing ? "a sound plays: the console stays awake" :
				 "no sound: the console may sleep");
	}
}

static void audio_feed(void *arg)
{
	static AudioOutBuffer buffers[AUDIO_CHUNKS];
	AudioOutBuffer *released;
	u32 count;
	int next = 0;

	for (int i = 0; i < AUDIO_CHUNKS; i++)
		buffers[i].buffer = aligned_alloc(0x1000, AUDIO_CHUNK * 4);
	for (;;) {
		u64 have;
		s16 *out = buffers[next].buffer;

		count = 0;
		if (audio_pending && R_SUCCEEDED(audoutGetReleasedAudioOutBuffer(&released, &count)))
			audio_pending -= count;
		audio_keep_awake();
		mutexLock(&audio_lock);
		have = audio_written - audio_taken;
		/* A whole chunk, or what there is when nothing else is left to
		 * play (the end of a sound). */
		if (!out || !(have >= AUDIO_CHUNK || (have && !audio_pending))) {
			if (!have && !audio_pending && audio_taken && !audio_starved_since)
				audio_starved_since = armGetSystemTick();
			mutexUnlock(&audio_lock);
			svcSleepThread(2000000ULL);
			continue;
		}
		if (audio_starved_since) {
			u64 ns = armTicksToNs(armGetSystemTick() - audio_starved_since);

			if (ns < 1000000000ULL) {
				audio_gaps++;
				audio_gap_ns += ns;
			}
			audio_starved_since = 0;
		}
		if (have > AUDIO_CHUNK)
			have = AUDIO_CHUNK;
		for (u64 i = 0; i < have; i++)
			memcpy(out + i * 2, audio_ring + (audio_taken + i) % AUDIO_RING * 2, 4);
		memset(out + have * 2, 0, (AUDIO_CHUNK - have) * 4);
		audio_taken += have;
		mutexUnlock(&audio_lock);

		buffers[next].next = NULL;
		buffers[next].buffer_size = AUDIO_CHUNK * 4;
		buffers[next].data_size = AUDIO_CHUNK * 4;
		buffers[next].data_offset = 0;
		if (R_FAILED(audoutAppendAudioOutBuffer(&buffers[next]))) {
			svcSleepThread(10000000ULL);
			continue;
		}
		audio_pending++;
		next = (next + 1) % AUDIO_CHUNKS;
		while (audio_pending >= AUDIO_AHEAD) {
			count = 0;
			if (R_FAILED(audoutWaitPlayFinish(&released, &count, 100000000ULL)))
				break;
			audio_pending -= count;
		}
	}
}

/* For the report every 10 s: the gaps since the last one, if any. */
static void audio_report(void)
{
	static u64 gaps, gap_ns, writes;

	if (audio_writes != writes) {
		host_log("gx: audio: %lu writes in 10 s, the longest wait between two %lu ms; %lu gaps, %lu ms of silence\n",
			 (unsigned long)(audio_writes - writes), (unsigned long)(audio_longest_wait_ns / 1000000),
			 (unsigned long)(audio_gaps - gaps), (unsigned long)((audio_gap_ns - gap_ns) / 1000000));
		writes = audio_writes;
		gaps = audio_gaps;
		gap_ns = audio_gap_ns;
		audio_longest_wait_ns = 0;
	}
}

static long gx_audio_open(long rate, long channels)
{
	static Thread thread;
	Result rc = 0;

	if (rate != 48000 || channels != 2) {
		host_log("gx: audio: %ld Hz on %ld channels is not what the console plays\n", rate, channels);
		return -1;
	}
	mutexLock(&audio_lock);
	if (!audio_started) {
		rc = audoutInitialize();
		if (R_SUCCEEDED(rc))
			rc = audoutStartAudioOut();
		if (R_SUCCEEDED(rc))
			rc = threadCreate(&thread, audio_feed, NULL, NULL, 0x8000, 0x2B, -2);
		if (R_SUCCEEDED(rc)) {
			svcSetThreadCoreMask(thread.handle, -3, core_mask);
			know_thread(thread.handle, "audio");
			rc = threadStart(&thread);
		}
		audio_started = R_SUCCEEDED(rc);
	}
	mutexUnlock(&audio_lock);
	if (R_FAILED(rc))
		host_log("gx: audio: no output (%#x)\n", rc);
	else
		host_log("gx: audio: playing\n");
	return audio_started ? 0 : -1;
}

static long gx_audio_write(const s16 *frames, long count)
{
	u64 room;

	mutexLock(&audio_lock);
	{
		u64 now = armGetSystemTick(), wait;

		if (audio_last_write && (wait = armTicksToNs(now - audio_last_write)) > audio_longest_wait_ns)
			audio_longest_wait_ns = wait;
		audio_last_write = now;
		audio_writes++;
		for (long i = 0; i < count * 2; i++)
			if (frames[i]) {
				audio_sound_at = now;
				break;
			}
	}
	room = AUDIO_RING - (audio_written - audio_taken);
	if ((u64)count > room)
		count = room;
	for (long i = 0; i < count; i++)
		memcpy(audio_ring + (audio_written + i) % AUDIO_RING * 2, frames + i * 2, 4);
	audio_written += count;
	mutexUnlock(&audio_lock);
	return count;
}

static long gx_audio_queued(void)
{
	long queued;

	mutexLock(&audio_lock);
	queued = (long)(audio_written - audio_taken) + (long)audio_pending * AUDIO_CHUNK;
	mutexUnlock(&audio_lock);
	return queued;
}

/* What is not played yet is not to be: the ring is emptied, the chunks the
 * system has are short enough to let them go. */
static void gx_audio_drop(void)
{
	mutexLock(&audio_lock);
	audio_taken = audio_written;
	mutexUnlock(&audio_lock);
}

static void gx_audio_close(void)
{
	gx_audio_drop();
}

/* What making the pages' shaders costs the start (said with the first page
 * loaded, host_start_report()), and whether some come from a cache of
 * them instead. */
static u64 shader_ns, link_ns, binary_ns;
static unsigned shaders, links, binaries;
static void (*real_compile_shader)(GLuint);
static void (*real_link_program)(GLuint);
static void (*real_program_binary)(GLuint, GLenum, const void *, GLsizei);

static void gl_compile_shader(GLuint shader)
{
	u64 start = host_now_ns();

	if (!real_compile_shader)
		real_compile_shader = gl_raw("glCompileShader");
	real_compile_shader(shader);
	__atomic_add_fetch(&shader_ns, host_now_ns() - start, __ATOMIC_RELAXED);
	__atomic_add_fetch(&shaders, 1, __ATOMIC_RELAXED);
}

static void gl_link_program(GLuint program)
{
	u64 start = host_now_ns();

	if (!real_link_program)
		real_link_program = gl_raw("glLinkProgram");
	real_link_program(program);
	__atomic_add_fetch(&link_ns, host_now_ns() - start, __ATOMIC_RELAXED);
	__atomic_add_fetch(&links, 1, __ATOMIC_RELAXED);
}

static void gl_program_binary(GLuint program, GLenum format, const void *binary, GLsizei length)
{
	u64 start = host_now_ns();

	if (!real_program_binary)
		real_program_binary = gl_raw("glProgramBinary");
	if (!real_program_binary)
		real_program_binary = gl_raw("glProgramBinaryOES");
	real_program_binary(program, format, binary, length);
	__atomic_add_fetch(&binary_ns, host_now_ns() - start, __ATOMIC_RELAXED);
	__atomic_add_fetch(&binaries, 1, __ATOMIC_RELAXED);
}

void *host_symbol(const char *name)
{
	static const struct {
		const char *name;
		void *fn;
	} ours[] = {
		{ "eglGetDisplay", gl_get_display },
		{ "eglGetPlatformDisplay", gl_get_platform_display },
		{ "eglGetPlatformDisplayEXT", gl_get_platform_display },
		{ "eglCreateWindowSurface", gl_create_window_surface },
		{ "eglCreatePlatformWindowSurface", gl_create_window_surface },
		{ "eglCreatePlatformWindowSurfaceEXT", gl_create_window_surface },
		{ "eglQuerySurface", gl_query_surface },
		{ "eglTerminate", gl_terminate },
		{ "eglSwapBuffers", gl_swap_buffers },
		{ "eglDestroySurface", gl_destroy_surface },
		{ "eglGetCurrentSurface", gl_get_current_surface },
		{ "eglSurfaceAttrib", gl_surface_attrib },
		{ "eglSwapBuffersWithDamageKHR", gl_swap_buffers_with_damage },
		{ "eglSwapBuffersWithDamageEXT", gl_swap_buffers_with_damage },
		{ "eglInitialize", gl_initialize },
		{ "eglChooseConfig", gl_choose_config },
		{ "eglCreateContext", gl_create_context },
		{ "eglCreatePbufferSurface", gl_create_pbuffer_surface },
		{ "eglMakeCurrent", gl_make_current },
		{ "glDebugMessageCallback", gl_debug_message_callback },
		{ "glDebugMessageCallbackKHR", gl_debug_message_callback },
		{ "glGetString", gl_get_string },
		{ "glGetStringi", gl_get_stringi },
		{ "glCompileShader", gl_compile_shader },
		{ "glLinkProgram", gl_link_program },
		{ "glProgramBinary", gl_program_binary },
		{ "glProgramBinaryOES", gl_program_binary },
	};

	if (!strcmp(name, "gx_audio_open"))
		return gx_audio_open;
	if (!strcmp(name, "gx_audio_write"))
		return gx_audio_write;
	if (!strcmp(name, "gx_audio_queued"))
		return gx_audio_queued;
	if (!strcmp(name, "gx_audio_drop"))
		return gx_audio_drop;
	if (!strcmp(name, "gx_audio_close"))
		return gx_audio_close;
	if (!strncmp(name, "gx_video_", 9))
		return video_symbol(name);
	if (strncmp(name, "egl", 3) && strncmp(name, "gl", 2))
		return NULL;
	glwin_init(&gl_host);
	for (size_t i = 0; i < sizeof(ours) / sizeof(ours[0]); i++)
		if (!strcmp(name, ours[i].name))
			return ours[i].fn;
	for (const struct gx_gl_entry *e = gx_gl_table; e->name; e++)
		if (!strcmp(name, e->name))
			return (void *)e->fn;
	return (void *)eglGetProcAddress(name);
}

/* ---------- network ---------- */


/* The device has to exist before the kernel starts. Returns its id, or a
 * negative value: the guest then runs without a network. */
static int net_add(void)
{
	u32 addr = 0, mask = 0, gateway = 0, dns = 0, dns2 = 0;
	struct lkl_netdev_args args;
	struct lkl_netdev *nd;
	static uint8_t mac[6];
	int id;

	{
		/* More room than libnx asks for by default: the system gives
		 * out sockets from a store whose size comes from these numbers,
		 * and a browser wants a hundred where the default gave about
		 * twenty (ENOBUFS after that). Small buffers for each socket to
		 * start with, which the NAT's own make up for, and a store
		 * sized for large ones. */
		SocketInitConfig config = *socketGetDefaultInitConfig();
		Result rc;

		config.tcp_tx_buf_size = 0x4000;
		config.tcp_rx_buf_size = 0x8000;
		config.tcp_tx_buf_max_size = 0x100000;
		config.tcp_rx_buf_max_size = 0x100000;
		config.sb_efficiency = 8;
		rc = socketInitialize(&config);
		if (R_FAILED(rc)) {
			host_log("gx: no sockets with room for a browser (%#x): the usual ones\n", rc);
			rc = socketInitializeDefault();
		}
		if (R_FAILED(rc)) {
			host_log("gx: no sockets, no network\n");
			return -1;
		}
	}
	if (R_SUCCEEDED(nifmInitialize(NifmServiceType_User))) {
		nifmGetCurrentIpConfigInfo(&addr, &mask, &gateway, &dns, &dns2);
		nifmExit();
	}
	if (!dns)
		dns = inet_addr("1.1.1.1");
	nd = nat_create(dns, dns2, mac);
	memset(&args, 0, sizeof(args));
	args.mac = mac;
	id = nd ? lkl_netdev_add(nd, &args) : -1;
	host_log("gx: network device %d, resolver %s", id, inet_ntoa((struct in_addr){ dns }));
	host_log(" and %s\n", dns2 ? inet_ntoa((struct in_addr){ dns2 }) : "no other");
	return id;
}

static void net_up(int id)
{
	int ifindex = lkl_netdev_get_ifindex(id);
	int ret = ifindex < 0 ? ifindex : lkl_if_up(ifindex);

	lkl_if_up(1); /* lo */
	if (!ret)
		ret = lkl_if_set_ipv4(ifindex, htonl(NAT_GUEST), NAT_PREFIX);
	if (!ret)
		ret = lkl_set_ipv4_gateway(htonl(NAT_GATEWAY));
	if (ret)
		host_log("gx: cannot configure the network (%d)\n", ret);
}

/* ---------- crash report ---------- */

extern char _start[];   /* the first instruction of the NRO (libnx's crt0) */

/* Called by the exception entry (nx/exception.S) for an svc Horizon does not
 * have: one gx left in code that checks itself (gmem.c). The thread goes on
 * at its veneer, which comes back after the svc. pc is where the thread was
 * to go on from: after the svc, or at it. Returns 0 for any other svc. */
int gx_nx_svc(uint64_t *pc)
{
	uint64_t veneer = gmem_svc_veneer(*pc - 4);

	if (!veneer)
		veneer = gmem_svc_veneer(*pc);
	if (!veneer)
		return 0;
	*pc = veneer;
	return 1;
}

alignas(16) u8 __nx_exception_stack[0x8000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);

static void report_frames(u64 fp);

static void report_address(const char *label, uint64_t addr)
{
	uint64_t base = 0;
	int kind = gmem_describe(addr, &base);

	if (kind == 2)
		host_log("  %s %#lx (image at %#lx, offset %#lx)\n", label, (unsigned long)addr,
			 (unsigned long)base, (unsigned long)(addr - base));
	else
		host_log("  %s %#lx (%s)\n", label, (unsigned long)addr,
			 kind ? "guest memory" : "host");
}

/* Runs on the faulting thread, which never leaves: the screen and the log
 * stay readable until + is pressed. */
/* Called by the exception entry (nx/exception.S) for memory that refused a
 * jump or an access, on the stack of the thread it happened to: returns
 * whether the thread is to try again. */
/* What is at a page of compiled code the CPU would not run: the words around
 * addr, how much of its page is zeroes, and the pool page behind it. Run 72:
 * an instruction the CPU does not know (ESR class 0), in a page every side
 * holds executable: the code lost (zeroes) or never what it should be. */
static void report_code_at(u64 addr)
{
	MemoryInfo info = { 0 };
	u32 page_info;
	size_t p = page_of((void *)addr);

	if (gmem_page_state(addr) < 0 || R_FAILED(svcQueryMemory(&info, &page_info, addr)) || !(info.perm & Perm_R))
		return;   /* outside the arena (the host's), or not to be read */
	{
		const u32 *w = (const u32 *)((addr & ~3UL) - 64);
		const u32 *page = (const u32 *)(addr & ~(u64)(GX_PAGE - 1));
		unsigned zero = 0;
		char words[16 * 12];
		int used;

		for (int i = 0; i < GX_PAGE / 4; i++)
			zero += !page[i];
		/* 32 words around it, all of this page: the next may not be
		 * there, and a report that faults is lost. Run 84: the first
		 * four words of the page were zero, the rest code. */
		if ((u64)w < (u64)page)
			w = page;
		if ((u64)w + 128 > (u64)page + GX_PAGE)
			w = page + GX_PAGE / 4 - 32;
		host_log("  code at %#lx (%u of %u words of the page are zero; pool page %#x, owner %#x, arena page "
			 "%#lx):\n", (unsigned long)(addr & ~3UL), zero, (unsigned)(GX_PAGE / 4), src_at(p),
			 pool_owner ? pool_owner[src_at(p)] : 0, (unsigned long)p);
		for (int line = 0; line < 2; line++) {
			used = 0;
			for (int i = line * 16; i < line * 16 + 16; i++)
				used += snprintf(words + used, sizeof(words) - used,
						 (u64)&w[i] == (addr & ~3UL) ? " [%08x]" : " %08x", w[i]);
			host_log("    %#lx:%s\n", (unsigned long)&w[line * 16], words);
		}
	}
}

int gx_nx_fault(u64 addr, int exec, u32 esr, u64 pc, u64 lr)
{
	static int said, retried;
	static u64 last_addr;
	static int same;
	static const char *const names[] = { "a read", "a write", "a jump" };
	/* What the access was: a jump, or by the syndrome of a data abort
	 * (class 0x24) a write (WnR, bit 6) or a read; a write when the
	 * class says nothing (ThreadExceptionDesc_Other with some other). */
	int access = exec ? GX_FAULT_EXEC : (esr >> 26) == 0x24 && !(esr & 0x40) ? GX_FAULT_READ : GX_FAULT_WRITE;
	int fixed;

	/* An instruction the CPU does not know (class 0) where the kernel
	 * allows the jump already: nothing to turn around, for ever. */
	if (exec && !(esr >> 26)) {
		MemoryInfo info = { 0 };
		u32 page_info;

		if (R_SUCCEEDED(svcQueryMemory(&info, &page_info, addr)) && (info.perm & Perm_X)) {
			static int told;

			if (!__atomic_fetch_add(&told, 1, __ATOMIC_SEQ_CST)) {
				host_log("gx: compiled code: at %#lx an instruction the CPU does not know (esr %#x), "
					 "page state %#x, the host's flags %#x, for the kernel permission %#x\n",
					 (unsigned long)addr, esr, gmem_page_state(addr),
					 flags_at(page_of((void *)addr)), info.perm);
				report_code_at(addr);
				gmem_report_turns(addr);
				sync_log();
			}
			return 0;
		}
	}
	fixed = gmem_fault(addr, access, pc, lr);

	if (!fixed) {
		/* Not turned around: another thread may have done it between
		 * the fault and here (run 48: a jump refused into a page that
		 * was executable by the time it was reported). If the kernel
		 * allows the access now, the thread tries again rather than
		 * dies; not for ever at one address, should the fault not be
		 * about the protection. */
		MemoryInfo info = { 0 };
		u32 page_info;

		if (addr == last_addr)
			same++;
		else
			same = 0;
		last_addr = addr;
		/* Only a fault about the permission (status 0b0011xx): one about
		 * the alignment or the address itself would come back the same,
		 * for ever, with the counters above shared among threads. */
		if ((esr & 0x3c) == 0x0c && same < 16 && R_SUCCEEDED(svcQueryMemory(&info, &page_info, addr)) &&
		    (info.perm & (exec ? Perm_X : access == GX_FAULT_WRITE ? Perm_W : Perm_R))) {
			if (retried < 4 && __atomic_fetch_add(&retried, 1, __ATOMIC_SEQ_CST) < 4) {
				host_log("gx: compiled code: %s at %#lx was refused, and is allowed now: tried again\n",
					 names[access], (unsigned long)addr);
				sync_log();
			}
			fixed = 1;
		}
	}

	/* Turned around, and back at the same address over and over: the
	 * fault is not about what gmem_fault() changes (run 68: a thread went
	 * round 640,000 times a second, "made executable" each time, and the
	 * page never loaded). Said once, with what each side holds of the
	 * page, and the thread goes to the crash report instead of round. */
	if (fixed) {
		static u64 loop_addr, loop_since;
		static unsigned loop_count;
		static int loop_said, loop_access;
		u64 now = armGetSystemTick();

		/* The same kind of access, within a tenth of a second: a turn
		 * holds the lock 0.1 ms and more, so a thousand of them at one
		 * address that are legitimate (V8 patching a table, and a
		 * thread running it, by turns) take longer than that, while
		 * run 68's went round 640,000 times a second. */
		if (addr == loop_addr && access == loop_access && now - loop_since <= armNsToTicks(100000000ULL)) {
			loop_count++;
		} else {
			loop_addr = addr;
			loop_access = access;
			loop_since = now;
			loop_count = 0;
		}
		if (loop_count >= 1000) {
			if (!__atomic_fetch_add(&loop_said, 1, __ATOMIC_SEQ_CST)) {
				MemoryInfo info = { 0 };
				u32 page_info;

				svcQueryMemory(&info, &page_info, addr);
				host_log("gx: compiled code: %s at %#lx turned around %u times in 0.1 s and refused again: "
					 "esr %#x (class %#x, status %#x), page state %#x, the host's flags %#x, "
					 "for the kernel type %#x permission %#x at %#lx+%#lx\n",
					 names[access], (unsigned long)addr, loop_count, esr, esr >> 26,
					 esr & 0x3f, gmem_page_state(addr), flags_at(page_of((void *)addr)), info.type,
					 info.perm, (unsigned long)info.addr, (unsigned long)info.size);
				sync_log();
			}
			fixed = 0;
		}
	}

	/* The first ones, to tell in the log how far this got. */
	if (fixed && said < 4 && __atomic_fetch_add(&said, 1, __ATOMIC_SEQ_CST) < 4) {
		host_log("gx: compiled code: %s at %#lx\n", names[access],
			 (unsigned long)addr);
		sync_log();
	}
	return fixed;
}

void __libnx_exception_handler(ThreadExceptionDump *ctx)
{
	static int reported;

	/* The first few: a thread that dies here is parked and the others go
	 * on, and the next one to die says as much as the first. */
	if (__atomic_fetch_add(&reported, 1, __ATOMIC_SEQ_CST) < 4) {
		int locked = 0;

		/* The thread may have died holding the lock; after a second,
		 * do without it. */
		for (int i = 0; i < 100 && !(locked = mutexTryLock(&print_lock)); i++)
			svcSleepThread(10000000ULL);
		if (locked)
			mutexUnlock(&print_lock);
		else
			mutexInit(&print_lock);
		host_log("\ngx: fault, exception %#x%s\n", ctx->error_desc,
			 gmem_describe(ctx->pc.x, &(uint64_t){ 0 }) ? "" : " in the host");
		/* For addresses in the host: gx.map has them from this base. */
		host_log("  gx is loaded at %p\n", _start);
		report_address("pc ", ctx->pc.x);
		report_address("lr ", ctx->lr.x);
		host_log("  far %#lx\n  sp  %#lx\n  esr %#x (class %#x)\n", (unsigned long)ctx->far.x, (unsigned long)ctx->sp.x,
			 ctx->esr, ctx->esr >> 26);
		{
			/* What the guest's memory and the kernel each say of the
			 * page: a fault in memory that is writable and executable
			 * by turns should have been turned around. */
			MemoryInfo info = { 0 };
			u32 page_info;

			svcQueryMemory(&info, &page_info, ctx->far.x);
			host_log("  page state %#x; for the kernel, type %#x, permission %#x, %#lx+%#lx\n",
				 gmem_page_state(ctx->far.x), info.type, info.perm,
				 (unsigned long)info.addr, (unsigned long)info.size);
			if (gmem_page_state(ctx->far.x) >= 0)
				host_log("  the host's flags for the page %#x (80 mapped, 40 data, 1-4 none/r/rw/rx)\n",
					 flags_at(page_of((void *)ctx->far.x)));
		}
		{
			/* What gmem_fault() said of it, if it was asked. */
			int state = 0, access = 0;
			const char *why = gmem_fault_refused(ctx->far.x, &state, &access);

			if (why)
				host_log("  the %s was not turned around: %s (page state %#x at the time)\n",
					 access == GX_FAULT_EXEC ? "jump" : access == GX_FAULT_WRITE ? "write" : "read",
					 why, state);
			else
				host_log("  gmem_fault() was not asked about this address\n");
		}
		{
			/* The guest's memory around: what it asked of each page of
			 * the unit of compiled code the fault is in (80 = used,
			 * 40 = committed, 07 = read+write+exec, 00 = nothing). */
			char states[2 * 64 + 1];
			uint64_t unit = gmem_unit_states(ctx->far.x, states, sizeof(states));

			if (unit)
				host_log("  pages of the unit at %#lx: %s\n", (unsigned long)unit, states);
		}
		gmem_report_code_given_up(ctx->far.x);
		gmem_report_mappings(ctx->far.x);
		gmem_report_turns(ctx->far.x);
		report_code_at(ctx->pc.x);
		for (int i = 0; i < 29; i++)
			host_log("  x%d  %#lx\n", i, (unsigned long)ctx->cpu_gprs[i].x);
		host_log("  x29 %#lx\n", (unsigned long)ctx->fp.x);
		/* Which thread, and who called whom up to here. */
		for (int i = 0; i < GX_MAX_THREADS; i++)
			if (gx_tp_tab[i].guest_tp != ~0UL && gx_tp_tab[i].thread &&
			    gx_tp_tab[i].thread->host_id == threadGetCurHandle()) {
				const struct gx_thread *t = gx_tp_tab[i].thread;
				unsigned n = t->failed_n < 4 ? t->failed_n : 4;

				host_log("  thread %#x (%s)\n", threadGetCurHandle(), t->name);
				/* Its last failed syscalls, the oldest first: a
				 * program that ends itself for want of memory was
				 * refused something just before. */
				for (unsigned k = t->failed_n - n; k < t->failed_n; k++) {
					const struct gx_failed *e = &t->failed[k % 4];

					host_log("  failed syscall %ld(%#lx, %#lx) = %ld\n", e->nr,
						 (unsigned long)e->a0, (unsigned long)e->a1, e->ret);
				}
			}
		host_log("  guest pool: %lu MB free; the host's heap: %lu MB at its top (not malloc's count: it may be what broke)\n",
			 (unsigned long)(pages_of_pool.free >> 8), (unsigned long)(heap_top_room() >> 20));
		report_frames(ctx->fp.x);
		host_log("Close it from the HOME menu.\n");
		sync_log();
	}
	faulted = 1;
	for (;;)
		svcSleepThread(1000000000ULL);
}

/* ---------- the root filesystem ---------- */

/* An ext4 image on the SD card as a disk of the kernel. The root is one, too
 * big to copy into memory and only read; the profile is another, which is the
 * guest's /root and is written: what a browser keeps from one run to the
 * next. */
struct image {
	FILE *file;
	Mutex lock;
	int written;       /* since it was last committed to the card */
	const char *name;
	/* Time on the card since the last report, by kind of request: a
	 * request is served in the context of the kernel's thread that made
	 * it, the kernel's processor held meanwhile. */
	struct image_count { unsigned n; u64 ns, longest, bytes; } reads, writes, flushes;
};

static struct image root_image, profile_image;

/* The root's image read ahead (readahead.c), by positional reads of the card
 * that threads can make at once (stdio's are one at a time, by its seek). */
static struct ra_disk *root_ahead;
static FsFile root_fs_file;

static long root_read_at(void *handle, uint64_t off, void *buf, uint64_t len)
{
	u64 got = 0;

	if (R_FAILED(fsFileRead(&root_fs_file, off, buf, len, FsReadOption_None, &got)))
		return -5;   /* EIO */
	return got;
}

static void root_ahead_open(const char *path)
{
	FsFileSystem *sd = fsdevGetDeviceFileSystem("sdmc");
	const char *in_sd = strncmp(path, "sdmc:", 5) ? path : path + 5;

	if (!sd || R_FAILED(fsFsOpenFile(sd, in_sd, FsOpenMode_Read, &root_fs_file)))
		return;
	root_ahead = ra_new(root_read_at, NULL);
	if (!root_ahead)
		fsFileClose(&root_fs_file);
}

static void image_counted(struct image_count *c, u64 started, size_t bytes)
{
	u64 took = armTicksToNs(armGetSystemTick() - started);

	c->n++;
	c->ns += took;
	c->bytes += bytes;
	if (took > c->longest)
		c->longest = took;
}

/* Once, when the first page has loaded: what the start read from the card,
 * by the kernel (the root's disk) and by gx for mapped files. */
void host_start_report(void)
{
	uint64_t bytes, ns, worst_ns, worst_len;
	unsigned calls;
	struct image_count c = root_image.reads;

	gmem_file_reads(&bytes, &ns, &calls, &worst_ns, &worst_len);
	host_log("gx: start: the root's disk read %u times, %lu MB in %lu ms (%lu ms at most); "
		 "mapped files: %lu MB in %u reads, %lu ms (the longest %lu MB in %lu ms)\n",
		 c.n, (unsigned long)(c.bytes >> 20), (unsigned long)(c.ns / 1000000),
		 (unsigned long)(c.longest / 1000000), (unsigned long)(bytes >> 20), calls,
		 (unsigned long)(ns / 1000000), (unsigned long)(worst_len >> 20),
		 (unsigned long)(worst_ns / 1000000));
	ra_log(root_ahead);
	host_log("gx: start: the svcs found in the code in %lu ms\n", (unsigned long)(gmem_patch_ns() / 1000000));
	host_log("gx: start: shaders: %u compiled in %lu ms, %u programs linked in %lu ms, "
		 "%u from their binaries in %lu ms\n", shaders, (unsigned long)(shader_ns / 1000000),
		 links, (unsigned long)(link_ns / 1000000), binaries, (unsigned long)(binary_ns / 1000000));
}

static void image_report_one(struct image *image, char *text, size_t size)
{
	struct { const char *what; struct image_count *c; } kinds[] = {
		{ "reads", &image->reads }, { "writes", &image->writes }, { "flushes", &image->flushes },
	};
	size_t used = strlen(text);

	for (int i = 0; i < 3 && used < size; i++) {
		struct image_count *c = kinds[i].c;

		if (!c->n)
			continue;
		used += snprintf(text + used, size - used, " %u %s %lu KB in %lu ms (%lu at most),",
				 c->n, kinds[i].what, (unsigned long)(c->bytes >> 10),
				 (unsigned long)(c->ns / 1000000), (unsigned long)(c->longest / 1000000));
		memset(c, 0, sizeof(*c));
	}
}

/*
 * The profile's disk, in memory as it is used. Through the first minute of a
 * video Chromium reads and writes its profile (its caches, its databases and
 * their journals), and each read or write of the card was done by the
 * kernel's thread that asked for it, the kernel's one processor held
 * meanwhile: 600-900 ms per 10 s, 30 ms at a time (run 44), the stutter.
 * Here a request is served from memory, in pieces of 64 KB loaded from the
 * card the first time they are touched. What is written is kept and put on
 * the card by a thread of its own, in the order it was written (the
 * journal's blocks before the blocks they describe), and a flush is answered
 * at once: the card is a moment behind what the kernel takes to be on it,
 * and is brought up to date before the process ends.
 */
#define PIECE (64UL << 10)
#define PIECES_HEADROOM ((32UL << 20) / PIECE)   /* kept beyond what is in use */
#define PIECES_KEPT_LEAST ((96UL << 20) / PIECE)

struct piece {
	uint8_t *data;
	uint8_t dirty, queued;
	uint32_t queued_epoch;   /* the flushes seen when its entry was queued */
	unsigned queue_pos;      /* that entry */
};
/* An entry of the write queue: a piece, or a copy of what it held when a
 * flush came between its queuing and a rewrite (see the write path). */
struct queued { unsigned i; uint8_t *snapshot; };

static struct {
	struct image *image;
	off_t size;
	struct piece *pieces;
	unsigned count, loaded, dirty, kept;
	uint8_t *arena;            /* kept pieces, made before the pool is */
	uint8_t **free;            /* a stack of free pieces of the arena */
	unsigned free_count;
	struct queued *queue;      /* the dirty pieces in order: a ring of qsize */
	unsigned qsize, head, tail, hand;
	/* The flushes answered so far: a FLUSH is answered at once, so the
	 * card gets the writes in the order they were queued, and that order
	 * has to hold across a flush. A rewrite of a piece queued before the
	 * last flush (the journal's commit record, in the piece of its
	 * descriptor) would otherwise reach the card ahead of the blocks the
	 * flush was meant to put before it: its entry keeps a copy of what
	 * the piece held, and the rewrite queues the piece again. */
	uint32_t epoch;
	unsigned snapshots, snapshots_made;
	/* The pieces with blocks in use, by the filesystem's own bitmaps: the
	 * writer thread reads them in ahead of the browser (run 45: what the
	 * browser read for the first time still came from the card, in the
	 * kernel's context, 25-33 ms at a time). */
	uint8_t *wanted;
	unsigned wanted_count, next_wanted, ahead;
	u64 ahead_started;
	Mutex lock;
	CondVar more, done;
	int running, idle, overflow;
	struct image_count loads, stores, reads, writes, flushes;
} pcache;

static uint32_t le32_at(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t le16_at(const uint8_t *p) { return p[0] | p[1] << 8; }

/* The pieces that hold blocks in use, from the block bitmaps of the ext4
 * filesystem on the image: how many, and which (pcache.wanted). A bitmap
 * that could not be read marks nothing: a piece not marked is only read
 * when asked for. */
static unsigned profile_pieces_in_use(struct image *image)
{
	uint8_t sb[1024], *gdt, *bitmap;
	uint32_t block_size, per_group, first_data, blocks, groups, desc_size;
	unsigned marked = 0;
	int is64;

	if (fseeko(image->file, 1024, SEEK_SET) || fread(sb, 1, sizeof(sb), image->file) != sizeof(sb) ||
	    le16_at(sb + 56) != 0xEF53)
		return 0;
	block_size = 1024u << le32_at(sb + 24);
	per_group = le32_at(sb + 32);
	first_data = le32_at(sb + 20);
	blocks = le32_at(sb + 4);
	is64 = le32_at(sb + 96) & 0x80;
	desc_size = is64 ? le16_at(sb + 254) : 32;
	if (desc_size < 32 || !per_group || block_size > (1u << 16) || blocks <= first_data)
		return 0;
	groups = (blocks - first_data + per_group - 1) / per_group;
	gdt = malloc((size_t)groups * desc_size);
	bitmap = malloc(block_size);
	if (gdt && bitmap && !fseeko(image->file, (off_t)(first_data + 1) * block_size, SEEK_SET) &&
	    fread(gdt, 1, (size_t)groups * desc_size, image->file) == (size_t)groups * desc_size)
		for (uint32_t g = 0; g < groups; g++) {
			const uint8_t *desc = gdt + (size_t)g * desc_size;
			u64 at = le32_at(desc);
			uint32_t bits = blocks - first_data - g * per_group;

			if (le16_at(desc + 0x12) & 2)   /* EXT4_BG_BLOCK_UNINIT: nothing of it in use */
				continue;
			if (is64 && desc_size >= 64)
				at |= (u64)le32_at(desc + 0x20) << 32;
			if (bits > per_group)
				bits = per_group;
			if (fseeko(image->file, (off_t)(at * block_size), SEEK_SET) ||
			    fread(bitmap, 1, block_size, image->file) != block_size)
				break;
			for (uint32_t i = 0; i < bits; i++)
				if (bitmap[i / 8] & (1 << (i % 8))) {
					u64 piece = ((u64)(first_data + g * per_group + i) * block_size) / PIECE;

					if (piece < pcache.count && !pcache.wanted[piece]) {
						pcache.wanted[piece] = 1;
						marked++;
					}
				}
		}
	free(gdt);
	free(bitmap);
	return marked;
}

static unsigned piece_len(unsigned i)
{
	off_t at = (off_t)i * PIECE;

	return at + (off_t)PIECE <= pcache.size ? PIECE : (unsigned)(pcache.size - at);
}

/* A piece's memory: a free one of the arena, a clean one let go, malloc. */
static uint8_t *piece_memory(int may_wait)
{
	if (pcache.free_count)
		return pcache.free[--pcache.free_count];
	for (unsigned n = 0; n < pcache.count; n++) {
		struct piece *p = &pcache.pieces[pcache.hand];

		pcache.hand = (pcache.hand + 1) % pcache.count;
		if (p->data && !p->dirty) {
			uint8_t *data = p->data;

			p->data = NULL;
			pcache.loaded--;
			return data;
		}
	}
	/* Every piece in memory is dirty: the card is slower than the writes
	 * come. The writer thread is waited for, a while, rather than taking
	 * memory without end (the heap is what the browser's stacks and the
	 * decoder live on); the kernel's request waits with it, which is the
	 * price of a burst the card cannot keep up with. */
	for (int tries = 0; may_wait && tries < 20 && pcache.dirty; tries++) {
		condvarWaitTimeout(&pcache.done, &pcache.lock, 50000000ULL);
		for (unsigned n = 0; n < pcache.count; n++) {
			struct piece *p = &pcache.pieces[pcache.hand];

			pcache.hand = (pcache.hand + 1) % pcache.count;
			if (p->data && !p->dirty) {
				uint8_t *data = p->data;

				p->data = NULL;
				pcache.loaded--;
				return data;
			}
		}
	}
	pcache.overflow++;
	return malloc(PIECE);
}

/* The piece, loaded from the card unless it is about to be written whole.
 * With pcache.lock held: a load takes the card's time, and the writer thread
 * waits meanwhile, which is what it is for. */
static struct piece *piece_get(unsigned i, int whole_write)
{
	struct piece *p = &pcache.pieces[i];

	if (p->data)
		return p;
	p->data = piece_memory(1);
	if (!p->data)
		return NULL;
	pcache.loaded++;
	if (!whole_write) {
		struct image *image = pcache.image;
		u64 started = armGetSystemTick();
		unsigned len = piece_len(i);
		size_t done = 0;

		mutexLock(&image->lock);
		if (!fseeko(image->file, (off_t)i * PIECE, SEEK_SET))
			done = fread(p->data, 1, len, image->file);
		mutexUnlock(&image->lock);
		image_counted(&pcache.loads, started, len);
		if (done != len) {
			host_log("gx: the profile's disk could not be read at %lu KB\n",
				 (unsigned long)((u64)i * PIECE >> 10));
			if (pcache.free_count <= pcache.kept)
				pcache.free[pcache.free_count++] = p->data;
			else
				free(p->data);
			p->data = NULL;
			pcache.loaded--;
			return NULL;
		}
	}
	return p;
}

static int cached_request(struct lkl_blk_req *req)
{
	int status = LKL_DEV_BLK_STATUS_OK;
	u64 off = req->sector * 512, started = armGetSystemTick();
	size_t bytes = 0;

	if (req->type == LKL_DEV_BLK_TYPE_FLUSH || req->type == LKL_DEV_BLK_TYPE_FLUSH_OUT) {
		mutexLock(&pcache.lock);
		pcache.flushes.n++;
		pcache.epoch++;
		mutexUnlock(&pcache.lock);
		return status;
	}
	if (req->type != LKL_DEV_BLK_TYPE_READ && req->type != LKL_DEV_BLK_TYPE_WRITE)
		return LKL_DEV_BLK_STATUS_UNSUP;
	mutexLock(&pcache.lock);
	for (int v = 0; v < req->count && status == LKL_DEV_BLK_STATUS_OK; v++) {
		uint8_t *buf = req->buf[v].iov_base;
		size_t len = req->buf[v].iov_len;

		while (len) {
			unsigned i = off / PIECE, in = off % PIECE;
			size_t n = len < PIECE - in ? len : PIECE - in;
			struct piece *p;

			if (i >= pcache.count || (off_t)(off + n) > pcache.size) {
				status = LKL_DEV_BLK_STATUS_IOERR;
				break;
			}
			p = piece_get(i, req->type == LKL_DEV_BLK_TYPE_WRITE && !in && n == piece_len(i));
			if (!p) {
				status = LKL_DEV_BLK_STATUS_IOERR;
				break;
			}
			if (req->type == LKL_DEV_BLK_TYPE_READ) {
				memcpy(buf, p->data + in, n);
			} else {
				if (p->queued && p->queued_epoch != pcache.epoch) {
					/* Queued before a flush, rewritten after it: the
					 * card gets what it held first (pcache.epoch). */
					uint8_t *copy = malloc(piece_len(i));

					if (copy) {
						memcpy(copy, p->data, piece_len(i));
						pcache.queue[p->queue_pos].snapshot = copy;
						pcache.snapshots++;
						pcache.snapshots_made++;
						p->queued = 0;   /* a fresh entry follows */
					}
				}
				memcpy(p->data + in, buf, n);
				if (!p->queued) {
					/* Room in the ring: the writer makes it, an entry
					 * at a time, and says so (done). */
					while ((pcache.tail + 1) % pcache.qsize == pcache.head)
						condvarWait(&pcache.done, &pcache.lock);
					pcache.queue[pcache.tail].i = i;
					pcache.queue[pcache.tail].snapshot = NULL;
					p->queue_pos = pcache.tail;
					p->queued_epoch = pcache.epoch;
					pcache.tail = (pcache.tail + 1) % pcache.qsize;
					p->queued = 1;
					pcache.dirty++;
					condvarWakeOne(&pcache.more);
				}
				p->dirty = 1;
			}
			off += n;
			buf += n;
			len -= n;
			bytes += n;
		}
	}
	image_counted(req->type == LKL_DEV_BLK_TYPE_READ ? &pcache.reads : &pcache.writes, started, bytes);
	mutexUnlock(&pcache.lock);
	return status;
}

/*
 * Whether the profile is to be read ahead now: once the browser's first page
 * has loaded, or 30 s after the start if it never says so. Before that the
 * card is the browser's: run 138, the window came at 9.0 s while 231 MB of
 * profile were read ahead in 9.8 s, beside the browser's own program and
 * files being read from the same card (the browser reads what it needs of
 * its profile anyway, piece by piece, as it starts).
 */
static int read_ahead_now(void)
{
	static int started;

	if (started)
		return 1;
	if (!gx_first_page_loaded && host_now_ns() - gx_started_ns < 30000000000ULL)
		return 0;
	started = 1;
	pcache.ahead_started = armGetSystemTick();
	return 1;
}

/* The writer: the dirty pieces to the card, oldest first, and when there are
 * none for a second, the card's own buffers flushed. */
static void profile_writer(void *arg)
{
	host_thread_call_me("profile writer");
	static uint8_t bounce[PIECE];
	struct image *image = pcache.image;

	for (;;) {
		unsigned i, len;
		u64 started;

		mutexLock(&pcache.lock);
		while (pcache.head == pcache.tail && pcache.running) {
			pcache.idle = 1;
			condvarWakeAll(&pcache.done);
			if (pcache.next_wanted < pcache.count && read_ahead_now()) {
				/* Nothing to write: a piece in use read ahead. Off
				 * the lock while the card is read: the kernel's
				 * requests must not wait for it. */
				unsigned i = pcache.next_wanted++;
				size_t done = 0;

				if (!pcache.wanted[i] || pcache.pieces[i].data)
					continue;
				len = piece_len(i);
				mutexUnlock(&pcache.lock);
				mutexLock(&image->lock);
				if (!fseeko(image->file, (off_t)i * PIECE, SEEK_SET))
					done = fread(bounce, 1, len, image->file);
				mutexUnlock(&image->lock);
				mutexLock(&pcache.lock);
				if (done == len && !pcache.pieces[i].data) {
					uint8_t *data = piece_memory(0);   /* the writer itself: it cannot wait for itself */

					if (data) {
						memcpy(data, bounce, len);
						pcache.pieces[i].data = data;
						pcache.loaded++;
						pcache.ahead++;
					}
				}
				if (pcache.next_wanted == pcache.count) {
					unsigned ahead = pcache.ahead;
					u64 took = armTicksToNs(armGetSystemTick() - pcache.ahead_started);

					mutexUnlock(&pcache.lock);
					host_log("gx: the profile's disk is in memory: %u MB read ahead in %lu.%lu s\n",
						 (unsigned)((u64)ahead * PIECE >> 20), (unsigned long)(took / 1000000000),
						 (unsigned long)(took / 100000000 % 10));
					gx_mark("the profile is in memory");
					mutexLock(&pcache.lock);
				}
				continue;
			}
			if (R_FAILED(condvarWaitTimeout(&pcache.more, &pcache.lock, 1000000000ULL)) &&
			    pcache.head == pcache.tail && image->written) {
				/* A second with nothing to write: to the card for good. */
				mutexUnlock(&pcache.lock);
				mutexLock(&image->lock);
				started = armGetSystemTick();
				fflush(image->file);
				fsync(fileno(image->file));
				image->written = 0;
				image_counted(&image->flushes, started, 0);
				mutexUnlock(&image->lock);
				mutexLock(&pcache.lock);
			}
		}
		if (pcache.head == pcache.tail) {
			mutexUnlock(&pcache.lock);
			break;
		}
		pcache.idle = 0;
		i = pcache.queue[pcache.head].i;
		len = piece_len(i);
		if (pcache.queue[pcache.head].snapshot) {
			/* What the piece held before a later rewrite: the piece
			 * itself has a newer entry further on. */
			memcpy(bounce, pcache.queue[pcache.head].snapshot, len);
			free(pcache.queue[pcache.head].snapshot);
			pcache.queue[pcache.head].snapshot = NULL;
			pcache.snapshots--;
		} else {
			memcpy(bounce, pcache.pieces[i].data, len);
			pcache.pieces[i].dirty = 0;
			pcache.pieces[i].queued = 0;
		}
		pcache.head = (pcache.head + 1) % pcache.qsize;
		pcache.dirty--;
		condvarWakeAll(&pcache.done);   /* a clean piece, for piece_memory(), room in the ring */
		mutexUnlock(&pcache.lock);

		mutexLock(&image->lock);
		started = armGetSystemTick();
		if (fseeko(image->file, (off_t)i * PIECE, SEEK_SET) ||
		    fwrite(bounce, 1, len, image->file) != len)
			host_log("gx: the profile's disk could not be written at %lu KB\n",
				 (unsigned long)((u64)i * PIECE >> 10));
		image->written = 1;
		image_counted(&pcache.stores, started, len);
		mutexUnlock(&image->lock);
	}
}

static int profile_cache_init(struct image *image)
{
	mutexLock(&image->lock);
	fseeko(image->file, 0, SEEK_END);
	pcache.size = ftello(image->file);
	mutexUnlock(&image->lock);
	pcache.image = image;
	pcache.count = (pcache.size + PIECE - 1) / PIECE;
	pcache.pieces = calloc(pcache.count, sizeof(*pcache.pieces));
	pcache.qsize = pcache.count * 4;   /* entries: pieces, and copies across flushes */
	pcache.queue = calloc(pcache.qsize, sizeof(*pcache.queue));
	pcache.wanted = calloc(pcache.count, 1);
	if (pcache.count && pcache.pieces && pcache.queue && pcache.wanted) {
		mutexLock(&image->lock);
		pcache.wanted_count = profile_pieces_in_use(image);
		mutexUnlock(&image->lock);
	}
	/* Room for what is in use and some more; all of it for a small image. */
	pcache.kept = pcache.wanted_count + PIECES_HEADROOM;
	if (pcache.kept < PIECES_KEPT_LEAST)
		pcache.kept = PIECES_KEPT_LEAST;
	if (pcache.kept > pcache.count)
		pcache.kept = pcache.count;
	pcache.free = calloc(pcache.kept + 1, sizeof(*pcache.free));
	pcache.arena = memalign(GX_PAGE, (size_t)pcache.kept * PIECE);
	if (!pcache.count || !pcache.pieces || !pcache.queue || !pcache.wanted || !pcache.free || !pcache.arena) {
		host_log("gx: no memory for the profile's disk: it is read and written on the card\n");
		pcache.count = 0;
		return -1;
	}
	for (unsigned i = 0; i < pcache.kept; i++)
		pcache.free[pcache.free_count++] = pcache.arena + (size_t)i * PIECE;
	if (!pcache.wanted_count)
		pcache.next_wanted = pcache.count;   /* nothing known to read ahead */
	pcache.ahead_started = armGetSystemTick();
	mutexInit(&pcache.lock);
	condvarInit(&pcache.more);
	condvarInit(&pcache.done);
	pcache.running = 1;
	pcache.idle = 1;
	if (start_thread(profile_writer, NULL, 256UL << 10)) {
		host_log("gx: no thread for the profile's disk: it is read and written on the card\n");
		pcache.running = 0;
		pcache.count = 0;
		return -1;
	}
	host_log("gx: the profile's disk: %u of %u MB in use, served from memory (%u MB kept), read ahead and written behind\n",
		 (unsigned)((u64)pcache.wanted_count * PIECE >> 20), (unsigned)(pcache.size >> 20),
		 (unsigned)((u64)pcache.kept * PIECE >> 20));
	return 0;
}

/* Before the process ends: everything written is on the card. */
static void profile_cache_drain(unsigned ms)
{
	if (!pcache.count)
		return;
	mutexLock(&pcache.lock);
	while ((pcache.head != pcache.tail || !pcache.idle) && ms) {
		condvarWaitTimeout(&pcache.done, &pcache.lock, 10000000ULL);
		ms = ms > 10 ? ms - 10 : 0;
	}
	host_log("gx: the profile's disk: %u pieces still to write\n", pcache.dirty);
	mutexUnlock(&pcache.lock);
}

static void profile_cache_report(void)
{
	char text[240];
	size_t used;

	if (!pcache.count)
		return;
	mutexLock(&pcache.lock);
	used = snprintf(text, sizeof(text), "gx: disk: profile: %u reads %lu KB, %u writes %lu KB, %u flushes from memory; %u MB in memory;",
			pcache.reads.n, (unsigned long)(pcache.reads.bytes >> 10), pcache.writes.n,
			(unsigned long)(pcache.writes.bytes >> 10), pcache.flushes.n,
			(unsigned)((u64)pcache.loaded * PIECE >> 20));
	memset(&pcache.reads, 0, sizeof(pcache.reads));
	memset(&pcache.writes, 0, sizeof(pcache.writes));
	memset(&pcache.flushes, 0, sizeof(pcache.flushes));
	if (used >= sizeof(text))
		used = sizeof(text) - 1;
	if (pcache.loads.n) {
		used += snprintf(text + used, sizeof(text) - used, " %u pieces loaded in %lu ms (%lu at most),",
				 pcache.loads.n, (unsigned long)(pcache.loads.ns / 1000000),
				 (unsigned long)(pcache.loads.longest / 1000000));
		memset(&pcache.loads, 0, sizeof(pcache.loads));
		if (used >= sizeof(text))
			used = sizeof(text) - 1;
	}
	if (pcache.stores.n) {
		used += snprintf(text + used, sizeof(text) - used, " %u written behind in %lu ms (%lu at most),",
				 pcache.stores.n, (unsigned long)(pcache.stores.ns / 1000000),
				 (unsigned long)(pcache.stores.longest / 1000000));
		memset(&pcache.stores, 0, sizeof(pcache.stores));
		if (used >= sizeof(text))
			used = sizeof(text) - 1;
	}
	if (pcache.snapshots_made) {
		used += snprintf(text + used, sizeof(text) - used, " %u copies across flushes,", pcache.snapshots_made);
		pcache.snapshots_made = 0;
		if (used >= sizeof(text))
			used = sizeof(text) - 1;
	}
	if (pcache.overflow)
		snprintf(text + used, sizeof(text) - used, " %d pieces beyond the arena,", pcache.overflow);
	mutexUnlock(&pcache.lock);
	mutexLock(&pcache.image->lock);
	image_report_one(pcache.image, text, sizeof(text));
	mutexUnlock(&pcache.image->lock);
	if (used < sizeof(text) && text[strlen(text) - 1] == ',')
		text[strlen(text) - 1] = 0;
	host_log("%s\n", text);
}

static void disk_report(void)
{
	struct image *images[] = { &root_image, &profile_image };

	for (int i = 0; i < 2; i++) {
		char text[200];

		if (!images[i]->file)
			continue;
		if (images[i] == &profile_image && pcache.count) {
			profile_cache_report();
			continue;
		}
		snprintf(text, sizeof(text), "gx: disk: %s:", images[i]->name ? images[i]->name : "?");
		mutexLock(&images[i]->lock);
		image_report_one(images[i], text, sizeof(text));
		mutexUnlock(&images[i]->lock);
		if (text[strlen(text) - 1] == ',') {
			text[strlen(text) - 1] = '\n';
			host_log("%s", text);
		}
	}
}

static struct image root_image = { .name = "root" }, profile_image = { .name = "profile" };
static struct lkl_disk root_disk = { .handle = &root_image };
static struct lkl_disk profile_disk = { .handle = &profile_image };
static int profile_mounted;

static int image_capacity(struct lkl_disk disk, unsigned long long *res)
{
	struct image *image = disk.handle;

	mutexLock(&image->lock);
	fseeko(image->file, 0, SEEK_END);
	*res = ftello(image->file);
	mutexUnlock(&image->lock);
	return 0;
}

static int image_request(struct lkl_disk disk, struct lkl_blk_req *req)
{
	struct image *image = disk.handle;
	int status = LKL_DEV_BLK_STATUS_OK;

	if (image == &profile_image && pcache.count)
		return cached_request(req);
	if (req->type == LKL_DEV_BLK_TYPE_FLUSH || req->type == LKL_DEV_BLK_TYPE_FLUSH_OUT) {
		/* The kernel wants what it wrote to be safe: on the card, not in
		 * a buffer of ours. Its journal counts on it. */
		mutexLock(&image->lock);
		if (image->written) {
			u64 started = armGetSystemTick();

			if (fflush(image->file) || fsync(fileno(image->file)))
				status = LKL_DEV_BLK_STATUS_IOERR;
			image->written = 0;
			image_counted(&image->flushes, started, 0);
		}
		mutexUnlock(&image->lock);
		return status;
	}
	if (req->type != LKL_DEV_BLK_TYPE_READ &&
	    (req->type != LKL_DEV_BLK_TYPE_WRITE || image != &profile_image))
		return LKL_DEV_BLK_STATUS_UNSUP;
	if (image == &root_image && root_ahead) {
		u64 started = armGetSystemTick(), off = req->sector * 512;
		size_t bytes = 0;

		for (int i = 0; i < req->count && status == LKL_DEV_BLK_STATUS_OK; i++) {
			if (ra_read(root_ahead, off + bytes, req->buf[i].iov_base, req->buf[i].iov_len))
				status = LKL_DEV_BLK_STATUS_IOERR;
			bytes += req->buf[i].iov_len;
		}
		mutexLock(&image->lock);
		image_counted(&image->reads, started, bytes);
		mutexUnlock(&image->lock);
		return status;
	}
	mutexLock(&image->lock);
	u64 started = armGetSystemTick();
	size_t bytes = 0;

	if (fseeko(image->file, req->sector * 512, SEEK_SET))
		status = LKL_DEV_BLK_STATUS_IOERR;
	for (int i = 0; i < req->count && status == LKL_DEV_BLK_STATUS_OK; i++) {
		size_t len = req->buf[i].iov_len, done;

		if (req->type == LKL_DEV_BLK_TYPE_READ) {
			done = fread(req->buf[i].iov_base, 1, len, image->file);
		} else {
			done = fwrite(req->buf[i].iov_base, 1, len, image->file);
			image->written = 1;
		}
		bytes += len;
		if (done != len)
			status = LKL_DEV_BLK_STATUS_IOERR;
	}
	image_counted(req->type == LKL_DEV_BLK_TYPE_READ ? &image->reads : &image->writes, started, bytes);
	mutexUnlock(&image->lock);
	return status;
}

/* The profile, the first time: an empty filesystem cannot be made here, so one
 * comes packed next to the program (it packs to nothing) and is unpacked. */
static void unpack_profile(const char *path)
{
	static u8 buffer[1 << 20];
	char packed[520], part[520];
	gzFile in;
	FILE *out;
	int n, ok = 1;
	long total = 0;

	snprintf(packed, sizeof(packed), "%s.gz", path);
	in = gzopen(packed, "rb");
	if (!in)
		return;
	/* Under another name until it is whole: a run that ends half-way
	 * (power, a crash) must not leave a profile that is short. */
	snprintf(part, sizeof(part), "%s.part", path);
	out = fopen(part, "wb");
	host_log("gx: making %s, where the browser keeps what is to last (once, a moment)\n", path);
	while (out && (n = gzread(in, buffer, sizeof(buffer))) > 0) {
		if (fwrite(buffer, 1, n, out) != (size_t)n) {
			ok = 0;
			break;
		}
		total += n;
	}
	gzclose(in);
	if (out && fclose(out))
		ok = 0;
	if (out && ok && total && rename(part, path))
		ok = 0;
	if (!out || !ok || !total) {
		host_log("gx: could not make it (is the card full?)\n");
		remove(part);
	} else {
		host_log("gx: made it, %ld MB\n", total >> 20);
	}
}

/* A browser leaves these in its profile to say it is running, and takes them
 * away when it ends as it should; here it never does, it is ended. */
static void unlock_profile(void)
{
	lkl_sys_unlink("/root/profile/SingletonLock");
	lkl_sys_unlink("/root/profile/SingletonCookie");
	lkl_sys_unlink("/root/profile/SingletonSocket");
}

/* Under the name LKL's disk code looks for its default operations. */
struct lkl_dev_blk_ops lkl_dev_blk_ops = {
	.get_capacity = image_capacity,
	.request = image_request,
};

/* What a program expects around its files, whatever the root is made of. The
 * mount points have to exist already when the root is a read-only image. */
static void populate_root(void)
{
	static const char *const dirs[] = { "/proc", "/sys", "/dev", "/tmp", "/run", "/root" };
	static const struct {
		const char *path;
		int minor;
	} nodes[] = {
		{ "/dev/null", 3 }, { "/dev/zero", 5 }, { "/dev/full", 7 },
		{ "/dev/random", 8 }, { "/dev/urandom", 9 },
	};

	for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
		lkl_sys_mkdir(dirs[i], 0755);
	lkl_sys_mount("proc", "/proc", "proc", 0, NULL);
	lkl_sys_mount("sysfs", "/sys", "sysfs", 0, NULL);
	/* "tmpfs" is ramfs in a kernel without an MMU. */
	lkl_sys_mount("tmpfs", "/dev", "tmpfs", 0, NULL);
	lkl_sys_mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
	lkl_sys_mount("tmpfs", "/run", "tmpfs", 0, NULL);
	if (!profile_mounted)
		lkl_sys_mount("tmpfs", "/root", "tmpfs", 0, NULL);
	lkl_sys_mkdir("/dev/shm", 01777);
	for (size_t i = 0; i < sizeof(nodes) / sizeof(nodes[0]); i++)
		lkl_sys_mknod(nodes[i].path, LKL_S_IFCHR | 0666, 1 << 8 | nodes[i].minor);
	gx_seed_kernel_random();
}

/* ---------- files out of the guest ---------- */

/*
 * The screen once the console has given it up: one picture at a time, drawn
 * as a texture over the whole of it. With GLES like the guest's own graphics:
 * a plain libnx framebuffer made after the console is gone fails on its first
 * frame (seen on hardware). All of it happens on the thread that calls
 * screen_show() first.
 */
static EGLDisplay screen_display;
static EGLSurface screen_surface;
static GLint screen_blue_first;
static int screen_ready;

static int screen_open(void)
{
	static const char vertex_source[] =
		"attribute vec2 p; varying vec2 t;\n"
		"void main() { t = vec2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5); gl_Position = vec4(p, 0.0, 1.0); }\n";
	/* b is 1 for pixels that come blue first (a Wayland client's). */
	static const char fragment_source[] =
		"precision mediump float; uniform sampler2D s; uniform float b; varying vec2 t;\n"
		"void main() { vec4 c = texture2D(s, t); gl_FragColor = vec4(mix(c.rgb, c.bgr, b), 1.0); }\n";
	static const GLfloat corners[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
	static const EGLint config_attribs[] = {
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE,
	};
	static const EGLint context_attribs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	const char *sources[2] = { vertex_source, fragment_source };
	EGLContext context;
	EGLConfig config;
	EGLint count = 0;
	GLuint program, texture;

	console_off();

	screen_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (!eglInitialize(screen_display, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API) ||
	    !eglChooseConfig(screen_display, config_attribs, &config, 1, &count) || count < 1) {
		host_log("gx: no EGL for the screen (%#x)\n", eglGetError());
		return -1;
	}
	screen_surface = eglCreateWindowSurface(screen_display, config, nwindowGetDefault(), NULL);
	context = eglCreateContext(screen_display, config, EGL_NO_CONTEXT, context_attribs);
	if (screen_surface == EGL_NO_SURFACE || context == EGL_NO_CONTEXT ||
	    !eglMakeCurrent(screen_display, screen_surface, screen_surface, context)) {
		host_log("gx: no EGL surface for the screen (%#x)\n", eglGetError());
		return -1;
	}

	program = glCreateProgram();
	for (int i = 0; i < 2; i++) {
		GLuint shader = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);

		glShaderSource(shader, 1, &sources[i], NULL);
		glCompileShader(shader);
		glAttachShader(program, shader);
	}
	glBindAttribLocation(program, 0, "p");
	glLinkProgram(program);
	glUseProgram(program);
	screen_blue_first = glGetUniformLocation(program, "b");
	glGenTextures(1, &texture);
	glBindTexture(GL_TEXTURE_2D, texture);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, corners);
	glEnableVertexAttribArray(0);
	glViewport(0, 0, 1280, 720);
	return 0;
}

/* Shows pixels of four bytes, red first or blue first; twice when the picture
 * is to stay (there are two buffers, and the screen shows either). */
static void screen_show(const u8 *pixels, int width, int height, int blue_first, int passes)
{
	if (!screen_ready && screen_open())
		return;
	screen_ready = 1;
	glUniform1f(screen_blue_first, blue_first ? 1.0f : 0.0f);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
	for (int pass = 0; pass < passes; pass++) {
		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		eglSwapBuffers(screen_display, screen_surface);
	}
}

/* Puts a PNG on the screen in place of the console: the page a headless
 * Chromium drew when it was asked for a picture. The text that follows only
 * goes to the log. */
static void show_picture(const char *path)
{
	png_image image = { .version = PNG_IMAGE_VERSION };
	u8 *pixels;

	if (!png_image_begin_read_from_file(&image, path))
		return;
	image.format = PNG_FORMAT_RGBA;
	pixels = malloc(PNG_IMAGE_SIZE(image));
	if (!pixels || !png_image_finish_read(&image, NULL, pixels, 0, NULL)) {
		png_image_free(&image);
		free(pixels);
		return;
	}
	host_log("gx: showing %s (%ux%u); the rest is in the log\n", path, image.width, image.height);
	sync_log();
	screen_show(pixels, image.width, image.height, 0, 2);
	host_log("gx: shown (GL error %#x)\n", glGetError());
	free(pixels);
}

/* ---------- a screen and a user for Chromium (cdp.c) ---------- */

/* Writes a number in the top left corner of a picture: the pictures per
 * second, while smoothness is what is being worked on. */
static void draw_number(u8 *pixels, int width, int height, int number)
{
	/* Digits of 3 by 5 dots, a row per three bits, top row first. */
	static const u16 digits[10] = {
		075557, 026227, 071747, 071717, 055711, 074717, 074757, 071111, 075757, 075717,
	};
	enum { DOT = 6, GAP = 3 };
	char text[8];
	int count = snprintf(text, sizeof(text), "%d", number < 0 ? 0 : number > 999 ? 999 : number);
	int box_w = count * (3 * DOT + GAP) + GAP, box_h = 5 * DOT + 2 * GAP;

	if (box_w > width || box_h > height)
		return;
	for (int y = 0; y < box_h; y++)
		memset(pixels + (size_t)y * width * 4, 0, box_w * 4);
	for (int i = 0; i < count; i++) {
		u16 shape = digits[text[i] - '0'];

		for (int dot = 0; dot < 15; dot++) {
			int x0 = GAP + i * (3 * DOT + GAP) + dot % 3 * DOT, y0 = GAP + dot / 3 * DOT;

			if (!(shape >> (14 - dot) & 1))
				continue;
			for (int y = y0; y < y0 + DOT; y++)
				for (int x = x0; x < x0 + DOT; x++)
					memcpy(pixels + ((size_t)y * width + x) * 4, "\x30\xff\x30\xff", 4);
		}
	}
}

void host_frame(const uint8_t *jpeg, size_t len)
{
	static tjhandle decoder;
	static u8 *pixels;
	static int room, frames;
	int width = 0, height = 0, subsampling = 0, colorspace = 0;

	if (!decoder)
		decoder = tjInitDecompress();
	if (!decoder || tjDecompressHeader3(decoder, jpeg, len, &width, &height, &subsampling,
					    &colorspace) || width <= 0 || height <= 0)
		return;
	if (width * height * 4 > room) {
		free(pixels);
		room = width * height * 4;
		pixels = malloc(room);
	}
	if (!pixels || tjDecompress2(decoder, jpeg, len, pixels, width, 0, height, TJPF_RGBA,
				     TJFLAG_FASTDCT))
		return;
	if (!frames++)
		host_log("gx: first picture of the page (%dx%d); the rest is in the log\n", width, height);
	draw_number(pixels, width, height, cdp_frames_per_second);
	screen_show(pixels, width, height, 0, 1);
}

/* The window of a Chromium that has one (wl.c): its pixels as they are. */
void host_present(const uint8_t *pixels, int width, int height, int stride)
{
	static u8 *packed;
	static int room;

	/* The screen is the guest's own once it draws with the GPU. */
	if (window_surface != EGL_NO_SURFACE)
		return;
	if (stride != width * 4) {
		/* GLES 2 takes rows that follow each other. */
		if (width * height * 4 > room) {
			free(packed);
			room = width * height * 4;
			packed = malloc(room);
		}
		if (!packed)
			return;
		for (int y = 0; y < height; y++)
			memcpy(packed + (size_t)y * width * 4, pixels + (size_t)y * stride, width * 4);
		pixels = packed;
	}
	screen_show(pixels, width, height, 1, 1);
}

/*
 * The user: a finger on the screen is a finger on the page; the sticks
 * scroll; R is the Enter key and L the Backspace key. With the Chromium that
 * has a window (wl.c), the d-pad moves the focus about the page, A chooses
 * what has it (text gets the keyboard) and Y brings up the keyboard on the
 * address. With the headless one
 * (cdp.c), the d-pad scrolls too, A asks for text to type, B goes back, X
 * reloads and Y asks for an address. (+ quits, in main().)
 */
static int ask_text(const char *guide, const char *initial, char *out, size_t room)
{
	SwkbdConfig keyboard;
	Result rc = swkbdCreate(&keyboard, 0);

	out[0] = 0;
	if (R_FAILED(rc))
		return 0;
	swkbdConfigMakePresetDefault(&keyboard);
	swkbdConfigSetGuideText(&keyboard, guide);
	swkbdConfigSetInitialText(&keyboard, initial);
	rc = swkbdShow(&keyboard, out, room);
	swkbdClose(&keyboard);
	return R_SUCCEEDED(rc) && out[0];
}

static int wayland;   /* -w: the program wants a Wayland display (wl.c) */
static int stay_720p; /* -l: not 1080p on a TV (faster) */

/* 1920 x 1080 in the dock, 1280 x 720 out of it: said to wl.c when it
 * changes, which has Chromium draw at 1.5 times (wp_fractional_scale_v1) so
 * that pages are laid out as on the console's own screen, only sharper.
 * From shodowlo/chromium-nx. */
static void tv_screen(void)
{
	static int was = -1;
	int docked = appletGetOperationMode() == AppletOperationMode_Console;

	if (docked == was)
		return;
	was = docked;
	wl_set_screen(docked ? 1920 : 1280, docked ? 1080 : 720);
	host_log("gx: %s: %s\n", docked ? "on a TV" : "handheld", docked ? "1920 x 1080" : "1280 x 720");
}

int host_ask_text(char *text, size_t room)
{
	char initial[512];

	snprintf(initial, sizeof(initial), "%s", text);
	return ask_text("Text", initial, text, room);
}

/* The mouse's pointer, moved by the left stick: pixels per picture for how
 * far the stick is pushed, from 1 just past the middle to 15 at the edge. */
static int pointer_step(int stick)
{
	int far = abs(stick) <= 6000 ? 0 : (abs(stick) - 6000) * 100 / (32767 - 6000);
	int step = far ? 1 + far * far * 14 / 10000 : 0;

	return stick < 0 ? -step : step;
}

/*
 * A keyboard on the console (USB): its keys go to the window as they are, by
 * their Linux numbers, the modifiers with them (wl.c tells the client which
 * are held). HID usage to Linux key: the table of Linux's hid-input.c, up to
 * the keypad, then the modifiers. From shodowlo/chromium-nx.
 */
static const unsigned char hid_keys[0x70] = {
	  0,  0,  0,  0, 30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38,
	 50, 49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44,  2,  3,
	  4,  5,  6,  7,  8,  9, 10, 11, 28,  1, 14, 15, 57, 12, 13, 26,
	 27, 43, 43, 39, 40, 41, 51, 52, 53, 58, 59, 60, 61, 62, 63, 64,
	 65, 66, 67, 68, 87, 88, 99, 70,119,110,102,104,111,107,109,106,
	105,108,103, 69, 98, 55, 74, 78, 96, 79, 80, 81, 75, 76, 77, 71,
	 72, 73, 82, 83, 86,127,116,117,183,184,185,186,187,188,189,190,
};
static const unsigned char hid_modifier_keys[8] = { 29, 42, 56, 125, 97, 54, 100, 126 };

/* What the user did that is more than one event (a USB keyboard's keys, the
 * keyboard and mouse mode's), waiting for host_input() to hand it out one
 * at a time. */
#define QUEUED 64
static struct {
	int type, x, y;
} queued[QUEUED];
static int queue_head, queue_count;

static void push(int type, int x, int y)
{
	if (queue_count == QUEUED)
		return;
	queued[(queue_head + queue_count) % QUEUED].type = type;
	queued[(queue_head + queue_count) % QUEUED].x = x;
	queued[(queue_head + queue_count) % QUEUED].y = y;
	queue_count++;
}

static void keyboard_poll(void)
{
	static u64 was[4];
	static int ready;
	HidKeyboardState state;
	u64 keys[4];

	if (!ready) {
		hidInitializeKeyboard();
		ready = 1;
	}
	if (!hidGetKeyboardStates(&state, 1))
		return;
	memcpy(keys, state.keys, sizeof(keys));
	/* The modifiers held, also when only said apart from the keys. */
	if (state.modifiers & HidKeyboardModifier_Control)
		keys[3] |= 1ULL << (0xe0 - 0xc0);
	if (state.modifiers & HidKeyboardModifier_Shift)
		keys[3] |= 1ULL << (0xe1 - 0xc0);
	if (state.modifiers & HidKeyboardModifier_LeftAlt)
		keys[3] |= 1ULL << (0xe2 - 0xc0);
	if (state.modifiers & HidKeyboardModifier_Gui)
		keys[3] |= 1ULL << (0xe3 - 0xc0);
	if (state.modifiers & HidKeyboardModifier_RightAlt)
		keys[3] |= 1ULL << (0xe6 - 0xc0);
	/* Modifiers down first and up last, so that they are held around the
	 * keys that came with them. */
	for (int pass = 0; pass < 3; pass++)
		for (int usage = 4; usage < 256; usage++) {
			int modifier = usage >= 0xe0 && usage <= 0xe7;
			int now = (int)(keys[usage / 64] >> (usage % 64)) & 1;
			int before = (int)(was[usage / 64] >> (usage % 64)) & 1;
			int key = modifier ? hid_modifier_keys[usage - 0xe0] : usage < 0x70 ? hid_keys[usage] : 0;
			/* 0: modifiers down, 1: the other keys, 2: modifiers up */
			int its_pass = !modifier ? 1 : now ? 0 : 2;

			if (now == before || !key || pass != its_pass)
				continue;
			push(now ? CDP_KEY_DOWN : CDP_KEY_UP, key, 0);
		}
	memcpy(was, keys, sizeof(was));
}

/*
 * The keyboard and mouse mode (chosen in the overlay): the pad is a keyboard
 * and a mouse, for games made for them. What each input gives (keys.h) is
 * -K<key>,<key>,... in programs.txt, in the order of keys.h. From
 * shodowlo/chromium-nx.
 */
static const u64 game_buttons[GX_INPUTS] = {
	HidNpadButton_StickLUp, HidNpadButton_StickLDown, HidNpadButton_StickLLeft, HidNpadButton_StickLRight,
	HidNpadButton_A, HidNpadButton_B, HidNpadButton_X, HidNpadButton_Y,
	HidNpadButton_L, HidNpadButton_R, HidNpadButton_ZL, HidNpadButton_ZR,
	HidNpadButton_Up, HidNpadButton_Down, HidNpadButton_Left, HidNpadButton_Right,
	HidNpadButton_Minus, HidNpadButton_StickL, HidNpadButton_StickR,
};
static int game_bindings[GX_INPUTS];
static u64 game_held;

static void game_bindings_parse(const char *list)
{
	for (int i = 0; i < GX_INPUTS; i++)
		game_bindings[i] = gx_inputs[i].default_key;
	for (int i = 0; list && *list && i < GX_INPUTS; i++) {
		char *end;
		long key = strtol(list, &end, 0);

		if (end == list)
			break;
		game_bindings[i] = (int)key;
		list = *end == ',' ? end + 1 : end;
	}
}

static void game_key(int key, int down)
{
	if (!key)
		return;
	if (key == GX_WHEEL_UP || key == GX_WHEEL_DOWN) {
		/* A notch of the wheel for each press: 10 of Wayland's axis
		 * units, about 120 pixels (Chromium scrolls 12 a unit). */
		if (down)
			push(CDP_SCROLL, 0, key == GX_WHEEL_UP ? -10 : 10);
	} else if (key >= 0x110) {
		push(CDP_BUTTON, key, down);
	} else {
		push(down ? CDP_KEY_DOWN : CDP_KEY_UP, key, 0);
	}
}

/* Everything held is let go: when the overlay opens, or the mode changes. */
static void game_release(void)
{
	for (int i = 0; i < GX_INPUTS; i++)
		if (game_held & game_buttons[i])
			game_key(game_bindings[i], 0);
	game_held = 0;
}

static void game_input(PadState *pad)
{
	static u64 last;
	static float carry_x, carry_y;
	u64 held = padGetButtons(pad), now = armGetSystemTick();
	HidAnalogStickState stick = padGetStickPos(pad, 1);
	float seconds = armTicksToNs(now - last) / 1e9f, v[2] = { stick.x / 32767.0f, -stick.y / 32767.0f };

	for (int i = 0; i < GX_INPUTS; i++)
		if ((held ^ game_held) & game_buttons[i])
			game_key(game_bindings[i], !!(held & game_buttons[i]));
	game_held = held;
	/* The right stick moves the mouse: slowly near the middle, up to 1000
	 * units a second, however often the pad is looked at. */
	last = now;
	if (seconds > 0.05f)
		seconds = 0.05f;
	for (int i = 0; i < 2; i++) {
		float a = fabsf(v[i]);

		a = a < 0.12f ? 0 : (a - 0.12f) / 0.88f;
		v[i] = copysignf(a * a * 1000.0f * seconds, v[i]);
	}
	carry_x += v[0];
	carry_y += v[1];
	if ((int)carry_x || (int)carry_y) {
		push(CDP_MOTION, (int)carry_x, (int)carry_y);
		carry_x -= (int)carry_x;
		carry_y -= (int)carry_y;
	}
}

/*
 * The controller mode (chosen in the overlay): pages see a game controller
 * through the Gamepad API. Chromium finds controllers the way it does on any
 * Linux: devices of the input subsystem that udev says are joysticks. One is
 * made with the kernel's uinput: an Xbox 360 pad, with the buttons and axes
 * of Linux's driver for one, so that Chromium maps it to the standard layout;
 * the Switch's B is the Xbox's A, where the buttons are. From
 * shodowlo/chromium-nx.
 */
#define UI_DEV_CREATE 0x5501
#define UI_DEV_SETUP 0x405c5503
#define UI_ABS_SETUP 0x401c5504
#define UI_SET_EVBIT 0x40045564
#define UI_SET_KEYBIT 0x40045565
#define UI_SET_ABSBIT 0x40045567
#define EV_SYN 0
#define EV_KEY 1
#define EV_ABS 3

static int gamepad_fd = -1;

/* Linux's buttons of an Xbox 360 pad, in the order joydev numbers them, and
 * the Switch buttons that press them (0: none, the Xbox button). */
static const struct {
	int code;
	u64 button;
} gamepad_buttons[] = {
	{ 0x130, HidNpadButton_B },       /* BTN_A */
	{ 0x131, HidNpadButton_A },       /* BTN_B */
	{ 0x133, HidNpadButton_Y },       /* BTN_X */
	{ 0x134, HidNpadButton_X },       /* BTN_Y */
	{ 0x136, HidNpadButton_L },       /* BTN_TL */
	{ 0x137, HidNpadButton_R },       /* BTN_TR */
	{ 0x13a, HidNpadButton_Minus },   /* BTN_SELECT */
	{ 0x13b, 0 },                     /* BTN_START: + let go quickly, see gamepad_input() */
	{ 0x13c, 0 },                     /* BTN_MODE */
	{ 0x13d, HidNpadButton_StickL },  /* BTN_THUMBL */
	{ 0x13e, HidNpadButton_StickR },  /* BTN_THUMBR */
};
/* Its axes: the sticks, the triggers (0 to 255), the d-pad (-1 to 1). */
enum { AX_X, AX_Y, AX_Z, AX_RX, AX_RY, AX_RZ, AX_HAT_X, AX_HAT_Y, AXES };
static const int gamepad_axis_codes[AXES] = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x10, 0x11 };
static int gamepad_state[sizeof(gamepad_buttons) / sizeof(gamepad_buttons[0]) + AXES];

static void read_small_file(const char *path, char *out, size_t room)
{
	int fd = lkl_sys_open(path, LKL_O_RDONLY, 0);
	long n = fd >= 0 ? lkl_sys_read(fd, out, room - 1) : 0;

	out[n > 0 ? n : 0] = 0;
	if (fd >= 0)
		lkl_sys_close(fd);
}

static void write_small_file(const char *path, const char *text)
{
	int fd = lkl_sys_open(path, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0644);

	if (fd >= 0) {
		lkl_sys_write(fd, text, strlen(text));
		lkl_sys_close(fd);
	}
}

/* Before the browser looks for controllers, which it does once. */
static void gamepad_create(void)
{
	struct {
		uint16_t bustype, vendor, product, version;
		char name[80];
		uint32_t ff_effects_max;
	} setup = { 0x03, 0x045e, 0x028e, 0x0114, "Microsoft X-Box 360 pad", 0 };
	struct {
		uint16_t code, pad;
		int32_t value, minimum, maximum, fuzz, flat, resolution;
	} axis;
	char path[64], dev[32];
	int fd;

	lkl_sys_mknod("/dev/uinput", LKL_S_IFCHR | 0600, 10 << 8 | 223);
	fd = lkl_sys_open("/dev/uinput", LKL_O_WRONLY | LKL_O_NONBLOCK, 0);
	if (fd < 0) {
		host_log("gx: no controller for pages: no uinput (%d)\n", fd);
		return;
	}
	lkl_sys_ioctl(fd, UI_SET_EVBIT, EV_KEY);
	for (size_t i = 0; i < sizeof(gamepad_buttons) / sizeof(gamepad_buttons[0]); i++)
		lkl_sys_ioctl(fd, UI_SET_KEYBIT, gamepad_buttons[i].code);
	lkl_sys_ioctl(fd, UI_SET_EVBIT, EV_ABS);
	for (int i = 0; i < AXES; i++) {
		memset(&axis, 0, sizeof(axis));
		axis.code = gamepad_axis_codes[i];
		axis.minimum = i == AX_Z || i == AX_RZ ? 0 : i >= AX_HAT_X ? -1 : -32768;
		axis.maximum = i == AX_Z || i == AX_RZ ? 255 : i >= AX_HAT_X ? 1 : 32767;
		lkl_sys_ioctl(fd, UI_SET_ABSBIT, axis.code);
		lkl_sys_ioctl(fd, UI_ABS_SETUP, (long)&axis);
	}
	if (lkl_sys_ioctl(fd, UI_DEV_SETUP, (long)&setup) < 0 || lkl_sys_ioctl(fd, UI_DEV_CREATE, 0) < 0) {
		host_log("gx: no controller for pages: uinput said no\n");
		lkl_sys_close(fd);
		return;
	}
	gamepad_fd = fd;
	/* Its nodes in /dev, and udev's word that they are a joystick. */
	lkl_sys_mkdir("/dev/input", 0755);
	lkl_sys_mkdir("/run/udev", 0755);
	lkl_sys_mkdir("/run/udev/data", 0755);
	for (int kind = 0; kind < 2; kind++)
		for (int n = 0; n < 8; n++) {
			unsigned major, minor;

			snprintf(path, sizeof(path), "/sys/class/input/%s%d/dev", kind ? "event" : "js", n);
			read_small_file(path, dev, sizeof(dev));
			if (sscanf(dev, "%u:%u", &major, &minor) != 2)
				continue;
			snprintf(path, sizeof(path), "/dev/input/%s%d", kind ? "event" : "js", n);
			lkl_sys_mknod(path, LKL_S_IFCHR | 0666, major << 8 | minor);
			snprintf(path, sizeof(path), "/run/udev/data/c%u:%u", major, minor);
			write_small_file(path, "I:1000000\nE:ID_INPUT=1\nE:ID_INPUT_JOYSTICK=1\n"
					       "E:ID_BUS=usb\nE:ID_VENDOR_ID=045e\nE:ID_MODEL_ID=028e\n");
			host_log("gx: a controller for pages: /dev/input/%s%d (%u:%u)\n", kind ? "event" : "js", n,
				 major, minor);
		}
}

static void gamepad_send(int type, int code, int value)
{
	struct {
		int64_t seconds, microseconds;
		uint16_t type, code;
		int32_t value;
	} event = { 0, 0, (uint16_t)type, (uint16_t)code, value };

	lkl_sys_write(gamepad_fd, (const char *)&event, sizeof(event));
}

/* The pad as it is now (neutral: nothing pressed), to Chromium. + pressed
 * and let go within half a second is Start, held longer the overlay
 * (plus_held()). */
static u64 gamepad_start_until;   /* Start is pressed until then (plus_held()) */

static void gamepad_input(PadState *pad, int neutral)
{
	const int buttons = sizeof(gamepad_buttons) / sizeof(gamepad_buttons[0]);
	u64 held = neutral ? 0 : padGetButtons(pad), now = armGetSystemTick();
	HidAnalogStickState left = neutral ? (HidAnalogStickState){ 0 } : padGetStickPos(pad, 0);
	HidAnalogStickState right = neutral ? (HidAnalogStickState){ 0 } : padGetStickPos(pad, 1);
	int state[sizeof(gamepad_state) / sizeof(gamepad_state[0])], changed = 0;

	if (gamepad_fd < 0)
		return;
	for (int i = 0; i < buttons; i++)
		state[i] = gamepad_buttons[i].button && (held & gamepad_buttons[i].button);
	state[7] = !neutral && gamepad_start_until && now < gamepad_start_until;   /* Start */
	if (!state[7])
		gamepad_start_until = 0;
	state[buttons + AX_X] = left.x;
	state[buttons + AX_Y] = -left.y;
	state[buttons + AX_RX] = right.x;
	state[buttons + AX_RY] = -right.y;
	state[buttons + AX_Z] = held & HidNpadButton_ZL ? 255 : 0;
	state[buttons + AX_RZ] = held & HidNpadButton_ZR ? 255 : 0;
	state[buttons + AX_HAT_X] = (held & HidNpadButton_Right ? 1 : 0) - (held & HidNpadButton_Left ? 1 : 0);
	state[buttons + AX_HAT_Y] = (held & HidNpadButton_Down ? 1 : 0) - (held & HidNpadButton_Up ? 1 : 0);
	for (int i = 0; i < buttons + AXES; i++) {
		if (state[i] == gamepad_state[i])
			continue;
		if (i < buttons)
			gamepad_send(EV_KEY, gamepad_buttons[i].code, state[i]);
		else
			gamepad_send(EV_ABS, gamepad_axis_codes[i - buttons], state[i]);
		gamepad_state[i] = state[i];
		changed = 1;
	}
	if (changed)
		gamepad_send(EV_SYN, 0, 0);
}

/* +, in every mode: 1 when it has been held long enough to open the overlay
 * (the user: the same in all of them, as the controller mode needs it); let
 * go sooner, it is nothing, or Start for a tenth of a second in controller
 * mode. */
static int plus_held(PadState *pad, u64 down)
{
	static u64 since;
	static int used;
	u64 now = armGetSystemTick();

	if (padGetButtons(pad) & HidNpadButton_Plus) {
		/* Only a press seen from its start: not the + that closed the
		 * overlay, still held. */
		if (!since && !(down & HidNpadButton_Plus))
			return 0;
		if (!since) {
			since = now;
			used = 0;
		}
		if (!used && armTicksToNs(now - since) > 500000000ULL) {
			used = 1;
			return 1;
		}
		return 0;
	}
	if (since && !used && overlay_mode() == OVERLAY_CONTROLLER)
		gamepad_start_until = now + armNsToTicks(100000000ULL);
	since = 0;
	return 0;
}

static int quit_wanted;   /* Quit, chosen in the overlay */
static int to_menu;       /* and the menu after (the overlay's Menu) */

/* A file chosen in the picker (overlay.c), for the page that asked: copied
 * to the browser's temporary folder on the card, which the guest sees
 * (gfuse.c), rather than the whole card shown to it. The copy is a thread of
 * its own, a large file taking a while on the card: the browser goes on, with
 * a bar over the page (overlay_busy()) that host_input() draws and where B
 * stops it. */
static struct {
	Thread thread;
	char from[1024], to[1200], guest[1200], name[256];
	long long size, done;   /* done: written so far (atomic) */
	int state;              /* 0 none, 1 copying, 2 done, 3 failed (atomic) */
	int stop;               /* B (atomic) */
} upload;

static void upload_copy(void *arg)
{
	enum { CHUNK = 1 << 18 };
	char *buf = malloc(CHUNK);
	FILE *in = buf ? fopen(upload.from, "rb") : NULL;
	FILE *out = in ? fopen(upload.to, "wb") : NULL;
	int ok = out != NULL;
	size_t n;

	(void)arg;
	while (ok && (n = fread(buf, 1, CHUNK, in)) > 0) {
		if (fwrite(buf, 1, n, out) != n || __atomic_load_n(&upload.stop, __ATOMIC_SEQ_CST))
			ok = 0;
		else
			__atomic_add_fetch(&upload.done, (long long)n, __ATOMIC_SEQ_CST);
	}
	if (in && ferror(in))
		ok = 0;
	if (out && fclose(out))
		ok = 0;
	if (in)
		fclose(in);
	free(buf);
	if (!ok)
		remove(upload.to);
	__atomic_store_n(&upload.state, ok ? 2 : 3, __ATOMIC_SEQ_CST);
}

static void file_chosen(const char *host_path)
{
	const char *name = strrchr(host_path, '/');
	struct stat st;

	if (__atomic_load_n(&upload.state, __ATOMIC_SEQ_CST))
		return;   /* one at a time */
	name = name ? name + 1 : host_path;
	snprintf(upload.from, sizeof(upload.from), "%s", host_path);
	snprintf(upload.name, sizeof(upload.name), "%s", name);
	snprintf(upload.to, sizeof(upload.to), GX_DIR "/tmp/%s", name);
	snprintf(upload.guest, sizeof(upload.guest), GFUSE_TMPDIR "/%s", name);
	upload.size = stat(host_path, &st) ? 0 : (long long)st.st_size;
	upload.done = 0;
	upload.stop = 0;
	upload.state = 1;
	/* Below the drawing chain and the page (0x3A, 0x3B): the card's share
	 * of a turn, not the browser's. */
	if (R_FAILED(threadCreate(&upload.thread, upload_copy, NULL, NULL, 0x4000, 0x3C, -2))) {
		host_log("gx: the file is copied for the page without a thread of its own\n");
		upload_copy(NULL);
		upload.thread.handle = 0;
	} else if (R_FAILED(threadStart(&upload.thread))) {
		threadClose(&upload.thread);
		upload_copy(NULL);
		upload.thread.handle = 0;
	}
	overlay_busy(upload.name, 0, upload.size);
}

/* The copy's bar, about ten times a second, and its end: the file given to
 * the page, or not. From host_input(). */
static void upload_poll(u64 down)
{
	static u64 drawn_at;
	u64 now = armGetSystemTick();
	int state = __atomic_load_n(&upload.state, __ATOMIC_SEQ_CST);

	if (!state)
		return;
	if (state == 1) {
		if (down & HidNpadButton_B)
			__atomic_store_n(&upload.stop, 1, __ATOMIC_SEQ_CST);
		if (armTicksToNs(now - drawn_at) > 100000000ULL) {
			drawn_at = now;
			overlay_busy(upload.name, __atomic_load_n(&upload.done, __ATOMIC_SEQ_CST), upload.size);
		}
		return;
	}
	if (upload.thread.handle) {
		threadWaitForExit(&upload.thread);
		threadClose(&upload.thread);
		upload.thread.handle = 0;
	}
	overlay_busy_end();
	if (state == 2)
		cdp_file_chosen(upload.guest);
	else
		host_log("gx: the file chosen was not given to the page (%s)\n",
			 __atomic_load_n(&upload.stop, __ATOMIC_SEQ_CST) ? "stopped" : "it could not be copied");
	__atomic_store_n(&upload.state, 0, __ATOMIC_SEQ_CST);
}

/* What was chosen in the overlay; it closes. 1 if in is to be acted on. */
static int overlay_chose(int what, struct cdp_input *in)
{
	if (what == OVERLAY_NONE)
		return 0;
	overlay_close();
	switch (what) {
	case OVERLAY_FULL_SCREEN:
		in->type = CDP_KEY;
		in->x = 87;   /* F11 */
		return 1;
	case OVERLAY_ORIENTATION:
		wl_set_portrait(!wl_portrait());
		return 0;
	case OVERLAY_COPY:
	case OVERLAY_PASTE:
		in->type = CDP_CONTROL_KEY;
		in->x = what == OVERLAY_COPY ? 46 /* C */ : 47 /* V */;
		return 1;
	case OVERLAY_PICKED:
		file_chosen(overlay_picked());
		return 0;
	case OVERLAY_KEYBOARD:
		if (ask_text("Text to type", "", in->text, sizeof(in->text))) {
			in->type = CDP_TEXT;
			return 1;
		}
		return 0;
	case OVERLAY_LAUNCHER:
		to_menu = 1;
		/* fall through */
	case OVERLAY_QUIT:
		__atomic_store_n(&quit_wanted, 1, __ATOMIC_SEQ_CST);
		return 0;
	}
	return 0;
}

int host_input(struct cdp_input *in)
{
	static PadState pad;
	static int ready, touching, last_x, last_y, overlay_finger;
	static int pointer_x = WL_SCREEN_WIDTH / 2, pointer_y = WL_SCREEN_HEIGHT / 2;
	static u64 last_scroll;
	HidTouchScreenState touch = { 0 };
	HidAnalogStickState left, right;
	u64 down, now = armGetSystemTick();
	int dy;

	if (!ready) {
		padInitializeDefault(&pad);
		hidInitializeTouchScreen();
		ready = 1;
	}
	memset(in, 0, sizeof(*in));
	if (wayland) {
		/* A page wants a file: the picker (overlay.c), over anything. */
		if (cdp_file_wanted()) {
			overlay_close();
			game_release();
			overlay_picker_open();
		}
		/* The page drawn at every frame while the overlay is open. */
		cdp_repaint(overlay_is_open() || __atomic_load_n(&upload.state, __ATOMIC_SEQ_CST));
		/* A USB keyboard's keys, but not into the overlay. */
		if (!queue_count && !overlay_is_open())
			keyboard_poll();
	}
	/* What is waiting first, one a call. */
	if (queue_count) {
		in->type = queued[queue_head].type;
		in->x = queued[queue_head].x;
		in->y = queued[queue_head].y;
		queue_head = (queue_head + 1) % QUEUED;
		queue_count--;
		return 1;
	}

	if (hidGetTouchScreenStates(&touch, 1) && touch.count) {
		int x = touch.touches[0].x, y = touch.touches[0].y;

		/* Portrait: the picture's top is on the screen's left (gl_screen()). */
		if (wayland && wl_portrait()) {
			int t = x;

			x = WL_SCREEN_HEIGHT - 1 - y;
			y = t;
		}
		/* A finger put down while the overlay is open is the overlay's,
		 * and so is the rest of it until it is lifted. */
		if (wayland && !touching && overlay_is_open()) {
			if (!overlay_finger) {
				overlay_finger = 1;
				return overlay_chose(overlay_touch(x, y), in);
			}
			return 0;
		}
		if (overlay_finger)
			return 0;

		if (!touching || abs(x - last_x) + abs(y - last_y) >= 2) {
			in->type = touching ? CDP_TOUCH_MOVE : CDP_TOUCH_DOWN;
			in->x = last_x = x;
			in->y = last_y = y;
			touching = 1;
			return 1;
		}
		return 0;
	}
	overlay_finger = 0;
	if (touching) {
		touching = 0;
		in->type = CDP_TOUCH_UP;
		in->x = last_x;
		in->y = last_y;
		return 1;
	}

	padUpdate(&pad);
	down = padGetButtonsDown(&pad);
	/* A file being copied for the page: its bar, and B stops it. */
	if (wayland && upload.state) {
		upload_poll(down);
		down &= ~(u64)HidNpadButton_B;
	}
	/* + held opens the overlay (overlay.c), which has the pad until it
	 * closes. */
	if (wayland && !overlay_is_open() && plus_held(&pad, down)) {
		game_release();
		gamepad_input(&pad, 1);
		overlay_open(wl_full_screen());
		return 0;
	}
	if (wayland && overlay_is_open()) {
		overlay_full_screen(wl_full_screen());
		return overlay_chose(overlay_pad(down), in);
	}
	if (wayland && overlay_mode() == OVERLAY_KEYBOARD_MOUSE) {
		game_input(&pad);
		return 0;
	}
	if (game_held)
		game_release();
	if (wayland && overlay_mode() == OVERLAY_CONTROLLER) {
		gamepad_input(&pad, 0);
		return 0;
	}
	if (down & HidNpadButton_B) {
		in->type = CDP_BACK;
	} else if (down & HidNpadButton_X) {
		in->type = CDP_RELOAD;
	} else if (down & HidNpadButton_R) {
		in->type = CDP_ENTER;
	} else if (down & HidNpadButton_L) {
		in->type = CDP_BACKSPACE;
	} else if (wayland && (down & HidNpadButton_A)) {
		/* What has the focus is chosen: a link is followed, a button
		 * pressed, and text gets the keyboard. */
		in->type = CDP_ACTIVATE;
	} else if (wayland && (down & HidNpadButton_Y)) {
		/* The keyboard, on the address of the window; in an app
		 * (Netflix), which has none, the site's front page. */
		in->type = CDP_KEYBOARD;
	} else if (wayland && (down & HidNpadButton_Minus)) {
		/* Full screen and back: F11, the browser's own key for it,
		 * which also takes a page's video out of full screen. */
		in->type = CDP_KEY;
		in->x = 87;
	} else if (wayland && (down & (HidNpadButton_Up | HidNpadButton_Down | HidNpadButton_Left |
				       HidNpadButton_Right))) {
		/* The arrow keys, which move the focus from one thing of the
		 * page to the next in that direction (Chromium is started with
		 * --enable-spatial-navigation). */
		in->type = CDP_KEY;
		in->x = (down & HidNpadButton_Up) ? 103 : (down & HidNpadButton_Down) ? 108 :
			(down & HidNpadButton_Left) ? 105 : 106;
	} else if (wayland && (down & (HidNpadButton_ZL | HidNpadButton_ZR))) {
		/* The mouse's buttons, where its pointer is: ZR the left one,
		 * ZL the right one (a page's menu), as in the keyboard and
		 * mouse mode (keys.h; the user, 14 December). */
		in->type = (down & HidNpadButton_ZR) ? CDP_CLICK : CDP_RIGHT_CLICK;
		in->x = pointer_x;
		in->y = pointer_y;
	} else if (wayland && (down & (HidNpadButton_B | HidNpadButton_X))) {
		/* Nothing: the window has buttons of its own for those. */
	} else if (down & HidNpadButton_Y) {
		if (ask_text("Address", "https://", in->text, sizeof(in->text)))
			in->type = CDP_NAVIGATE;
	} else if (down & HidNpadButton_A) {
		if (ask_text("Text to type", "", in->text, sizeof(in->text)))
			in->type = CDP_TEXT;
	} else if (down & (HidNpadButton_Up | HidNpadButton_Down)) {
		in->type = CDP_SCROLL;
		in->y = (down & HidNpadButton_Down) ? 240 : -240;
	} else if (armTicksToNs(now - last_scroll) > 16000000ULL) {
		/* The sticks, sixty times a second while they are pushed: at
		 * most one step per picture the screen can show. */
		left = padGetStickPos(&pad, 0);
		right = padGetStickPos(&pad, 1);
		if (wayland && (pointer_step(left.x) || pointer_step(left.y))) {
			/* With a window, the left stick is the mouse and the
			 * right one scrolls. */
			last_scroll = now;
			pointer_x += pointer_step(left.x);
			pointer_y -= pointer_step(left.y);
			pointer_x = pointer_x < 0 ? 0 : pointer_x >= wl_width ? wl_width - 1 : pointer_x;
			pointer_y = pointer_y < 0 ? 0 : pointer_y >= wl_height ? wl_height - 1 : pointer_y;
			in->type = CDP_POINTER;
			in->x = pointer_x;
			in->y = pointer_y;
			return 1;
		}
		dy = wayland || abs(left.y) <= abs(right.y) ? right.y : left.y;
		if (wayland) {
			/* A turn of a wheel: Chromium scrolls 12 pixels for
			 * each unit (measured). From 1 pixel a picture just
			 * past the middle to 25 at the edge, 60 to 1500 a
			 * second; at 5 to 27 units a picture it ran away
			 * (run 152: the end of a page at a touch). What is
			 * short of a unit waits for the next picture. */
			static int unsent;   /* pixels */
			int far = abs(dy) <= 6000 ? 0 : (abs(dy) - 6000) * 100 / (32767 - 6000);

			if (!far) {
				unsent = 0;
			} else {
				last_scroll = now;
				unsent += (1 + far * far * 24 / 10000) * (dy > 0 ? -1 : 1);
				if (unsent / 12) {
					in->type = CDP_SCROLL;
					in->y = unsent / 12;
					unsent -= in->y * 12;
				}
			}
		} else if (abs(dy) > 6000) {
			last_scroll = now;
			in->type = CDP_SCROLL;
			in->y = -dy / 1200;
		}
	}
	return in->type != CDP_NONE;
}

static const char *export_path;   /* a guest file to copy to sdmc:/gx when the guest exits */

static void export_file(void)
{
	static char buf[1 << 16];
	const char *name = export_path ? strrchr(export_path, '/') : NULL;
	char host[512];
	FILE *out;
	long n;
	int in;

	if (!name)
		return;
	in = lkl_sys_open(export_path, LKL_O_RDONLY, 0);
	if (in < 0) {
		host_log("gx: the guest left no %s\n", export_path);
		return;
	}
	snprintf(host, sizeof(host), GX_DIR "%s", name);
	out = fopen(host, "wb");
	while (out && (n = lkl_sys_read(in, buf, sizeof(buf))) > 0)
		fwrite(buf, 1, n, out);
	if (out)
		fclose(out);
	host_log("gx: %s copied to %s\n", export_path, host);
	if (strlen(host) > 4 && !strcmp(host + strlen(host) - 4, ".png"))
		show_picture(host);
}

/* ---------- aborts ---------- */

extern char _start[];

/* These replace libnx's and newlib's, which end the process on the spot: an
 * abort of host code (libnx, Mesa, newlib) would otherwise leave no trace. */
static void report_kernel_use(void);

/* Only the thread that aborted stops: the others may still say something. */
static void stop_here(void)
{
	report_kernel_use();
	stopped = 1;
	host_log("This thread stops here. Close it from the HOME menu.\n");
	sync_log();
	for (;;)
		svcSleepThread(1000000000ULL);
}

void diagAbortWithResult(Result res)
{
	/* Not on the screen if it is the console that fails: this very thread
	 * is the one that would have shown it. */
	if (res == MAKERESULT(Module_Libnx, LibnxError_BadGfxDequeueBuffer))
		console_on = 0;
	if (screen_owner == threadGetCurHandle()) {
		/* Inside the console (a print, or the display's update): the
		 * console is done for, the lock goes back. */
		console_on = 0;
		screen_owner = 0;
		mutexUnlock(&screen_lock);
	}
	if (print_owner == threadGetCurHandle()) {
		/* Inside a write of ours (the console failed under it): the lock
		 * cannot be taken again, and kept it would stop every other
		 * thread at its next line. The file gets the word, the lock
		 * goes back, this thread alone stops. */
		if (log_file) {
			fprintf(log_file, "\ngx: the host aborted with result %#x (module %u, description %u)"
				" inside a write to the console, called from %p (gx is at %p)\n",
				res, R_MODULE(res), R_DESCRIPTION(res), __builtin_return_address(0), _start);
			fflush(log_file);
			fsync(fileno(log_file));
		}
		print_stage = 0;
		print_owner = 0;
		mutexUnlock(&print_lock);
		stop_here();
		__builtin_unreachable();
	}
	{
		/* The thread may hold screen_lock (the display thread, in
		 * consoleUpdate()) while a writer holds print_lock waiting for
		 * screen_lock: no waiting for print_lock beyond a second, the
		 * file gets the word either way. */
		int locked = 0;

		for (int i = 0; i < 100 && !(locked = mutexTryLock(&print_lock)); i++)
			svcSleepThread(10000000ULL);
		if (log_file) {
			fprintf(log_file, "\ngx: the host aborted with result %#x (module %u, description %u), called from %p"
				" (gx is at %p)%s\n",
				res, R_MODULE(res), R_DESCRIPTION(res), __builtin_return_address(0), _start,
				locked ? "" : " (the log was busy)");
			fflush(log_file);
			fsync(fileno(log_file));
		}
		if (locked)
			mutexUnlock(&print_lock);
	}
	stop_here();
	__builtin_unreachable();
}

void abort(void)
{
	host_log("\ngx: the host called abort(), from %p\n", __builtin_return_address(0));
	stop_here();
	__builtin_unreachable();
}

/* ---------- sysroot import ---------- */

static int import_tree(const char *host, const char *guest)
{
	static char buf[1 << 16];
	DIR *d = opendir(host);
	struct dirent *e;

	if (!d) {
		host_log("gx: cannot read %s\n", host);
		return -1;
	}
	while ((e = readdir(d))) {
		char hp[768], gp[768];
		struct stat st;

		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		snprintf(hp, sizeof(hp), "%s/%s", host, e->d_name);
		snprintf(gp, sizeof(gp), "%s/%s", guest, e->d_name);
		if (stat(hp, &st))
			continue;
		if (S_ISDIR(st.st_mode)) {
			lkl_sys_mkdir(gp, 0755);
			import_tree(hp, gp);
		} else if (S_ISREG(st.st_mode)) {
			FILE *in = fopen(hp, "rb");
			int out = lkl_sys_open(gp, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0755);
			size_t n;

			if (!in || out < 0) {
				host_log("gx: cannot import %s (%d)\n", hp, out);
				if (in)
					fclose(in);
				continue;
			}
			while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
				lkl_sys_write(out, buf, n);
			fclose(in);
			lkl_sys_close(out);
		}
	}
	closedir(d);
	return 0;
}

/* ---------- the menu and the run ---------- */

#define MAX_COMMANDS 32
/* The browser's entries have over 32 words: at 32 the last one, the page to
 * open or Netflix's --app, was dropped (runs 150-151). gx_exec() takes 256
 * with the environment. */
#define MAX_ARGS 128
/* A line of programs.txt: Chromium's is over 1000 characters. At 1024 the
 * end of it, its V8 and GPU limits and the address, was cut off and became
 * a command of its own, never run (runs 121-149). */
#define COMMAND_SIZE 4096

/* The last one is for the app chosen, made from app_template. */
static char commands[MAX_COMMANDS + 1][COMMAND_SIZE];
static int commands_cut;                /* lines too long, left out: said in the log */
static int always_menu;                /* programs.txt has a line "#menu" */
/* The apps the user adds from the menu: a site in a window of its own, the
 * entry of programs.txt's line "#app <gx's options and the program>" with
 * --app=<address> after it. They are kept in apps.txt, a line each: the
 * address, a space, the name. programs.txt is the user's and gx never
 * writes it. */
#define MAX_APPS 32
#define APPS_FILE GX_DIR "/apps.txt"
static char app_template[COMMAND_SIZE];
static struct { char name[64], address[1024]; } apps[MAX_APPS];
static int app_count;
/* And "#cpu 1785", "#gpu 921", "#mem 1600" (MHz) ask for the clocks: the
 * three cores run at 1020 MHz by default, the most is what a game may ask
 * for (what RetroArch and sys-clk set). The nearest rate the system offers
 * is taken. The system sets the clocks for the next program by itself. */
static struct { const char *name; PcvModuleId module; unsigned most, asked; ClkrstSession session; int open; } clocks[] = {
	{ "cpu", PcvModuleId_CpuBus, 1785 }, { "gpu", PcvModuleId_GPU, 921 }, { "mem", PcvModuleId_EMC, 1600 },
};
#define CLOCK_COUNT (sizeof(clocks) / sizeof(clocks[0]))
static int clocks_known;

/* The clocks as they are now (a plugin may change them under us): with the
 * thread table, every 30 s. */
static void report_clocks(void)
{
	char text[120];
	size_t used = 0;

	if (!clocks_known)
		return;
	for (size_t i = 0; i < CLOCK_COUNT && used < sizeof(text) - 1; i++) {
		u32 hz = 0;

		if (clocks[i].open && R_SUCCEEDED(clkrstGetClockRate(&clocks[i].session, &hz)))
			used += snprintf(text + used, sizeof(text) - used, " %s %u MHz", clocks[i].name, hz / 1000000);
	}
	host_log("gx: clocks:%s\n", text);
}
static const char *root_image_name;   /* @<image>: an ext4 image next to the program as the root */
static const char *profile_name;      /* =<image>: one that is the guest's /root, and written */
static int browser;                   /* -b: the program is a Chromium to drive (cdp.c) */
static int zoom_percent;              /* -Z<percent>: its app's site zoomed (cdp_zoom_profile()) */
static int cpu_count;                 /* -c<n>: processors the guest is told about */
static int command_count;

/* The next word of a command line, cut at spaces unless within double
 * quotes, which are dropped; NULL at the end. The text is cut in place. */
static char *next_word(char **cursor)
{
	char *p = *cursor, *out, *start;

	while (*p == ' ')
		p++;
	if (!*p)
		return NULL;
	start = out = p;
	while (*p && *p != ' ') {
		if (*p == '"') {
			for (p++; *p && *p != '"'; p++)
				*out++ = *p;
			if (*p == '"')
				p++;
		} else {
			*out++ = *p++;
		}
	}
	*cursor = *p ? p + 1 : p;
	*out = 0;
	return start;
}
static char *guest_argv[MAX_ARGS + 1];
static int guest_argc;

static void read_commands(void)
{
	FILE *f = fopen(GX_DIR "/programs.txt", "r");
	char line[COMMAND_SIZE];

	while (f && command_count < MAX_COMMANDS && fgets(line, sizeof(line), f)) {
		if (!strchr(line, '\n') && !feof(f)) {
			int c;

			while ((c = fgetc(f)) != EOF && c != '\n')
				;
			commands_cut++;
			continue;
		}
		line[strcspn(line, "\r\n")] = 0;
		if (!strcmp(line, "#menu"))
			always_menu = 1;
		else if (!strcmp(line, "#diag"))
			gx_diag = 1;
		else if (!strncmp(line, "#app ", 5))
			strcpy(app_template, line + 5);
		else if (line[0] == '#') {
			for (size_t i = 0; i < CLOCK_COUNT; i++)
				if (!strncmp(line + 1, clocks[i].name, 3) && line[4] == ' ')
					clocks[i].asked = atoi(line + 5);
		} else if (line[0])
			strcpy(commands[command_count++], line);
	}
	if (f)
		fclose(f);
	/* No list: no menu either, see main(). */
	if (!command_count)
		strcpy(commands[0], DEFAULT_COMMAND);
}

/* apps.txt, or what was being written in its place should the last save
 * have stopped between the two (save_apps()). */
static void read_apps(void)
{
	FILE *f = fopen(APPS_FILE, "r");
	char line[1200];

	if (!f)
		f = fopen(APPS_FILE ".new", "r");
	while (f && app_count < MAX_APPS && fgets(line, sizeof(line), f)) {
		char *name;

		line[strcspn(line, "\r\n")] = 0;
		name = strchr(line, ' ');
		if (!name || name == line || !name[1] || name - line >= (int)sizeof(apps[0].address))
			continue;
		*name++ = 0;
		snprintf(apps[app_count].address, sizeof(apps[0].address), "%s", line);
		snprintf(apps[app_count].name, sizeof(apps[0].name), "%s", name);
		app_count++;
	}
	if (f)
		fclose(f);
}

/* Written whole to apps.txt.new, which then takes apps.txt's place: the
 * card's renames do not replace a file, so apps.txt is removed first, and
 * read_apps() reads the new one if the start stopped in between. */
static int save_apps(void)
{
	FILE *f = fopen(APPS_FILE ".new", "w");
	int ok = f != NULL;

	for (int i = 0; ok && i < app_count; i++)
		ok = fprintf(f, "%s %s\n", apps[i].address, apps[i].name) > 0;
	if (f && fclose(f))
		ok = 0;
	if (ok) {
		remove(APPS_FILE);
		ok = !rename(APPS_FILE ".new", APPS_FILE);
	}
	return ok;
}

/* The clocks programs.txt asks for, through clkrst as a game does; the
 * ones found are logged in any case. */
static void set_clocks(void)
{
	char text[200];
	size_t used = 0;
	Result rc = clkrstInitialize();

	if (R_FAILED(rc)) {
		host_log("gx: clocks: clkrst is not to be had (%#x)\n", rc);
		return;
	}
	for (size_t i = 0; i < CLOCK_COUNT && used < sizeof(text) - 1; i++) {
		ClkrstSession s;
		u32 hz = 0, after = 0, rates[32];
		PcvClockRatesListType type;
		s32 count = 0;
		unsigned asked = clocks[i].asked > clocks[i].most ? clocks[i].most : clocks[i].asked;

		if (R_FAILED(rc = clkrstOpenSession(&s, clocks[i].module, 3))) {
			used += snprintf(text + used, sizeof(text) - used, " %s unknown (%#x)", clocks[i].name, rc);
			continue;
		}
		clocks[i].session = s;
		clocks[i].open = 1;
		clocks_known = 1;
		clkrstGetClockRate(&s, &hz);
		if (!asked) {
			used += snprintf(text + used, sizeof(text) - used, " %s %u MHz", clocks[i].name, hz / 1000000);
		} else {
			u32 want = asked * 1000000, best = 0;

			/* The nearest of the rates offered, if they can be asked. */
			if (R_SUCCEEDED(clkrstGetPossibleClockRates(&s, rates, 32, &type, &count)))
				for (s32 r = 0; r < count && r < 32; r++) {
					u32 off = rates[r] > want ? rates[r] - want : want - rates[r];
					u32 best_off = best > want ? best - want : want - best;

					if (!best || off < best_off)
						best = rates[r];
				}
			if (best)
				want = best;
			rc = clkrstSetClockRate(&s, want);
			clkrstGetClockRate(&s, &after);
			used += snprintf(text + used, sizeof(text) - used, " %s %u MHz asked, %u set%s", clocks[i].name,
					 asked, after / 1000000, R_FAILED(rc) ? " (refused)" : "");
		}
	}
	/* The sessions stay open, for report_clocks(). */
	host_log("gx: clocks:%s\n", text);
}

/* A name and an address asked for with the system's keyboard, and the app
 * added to the menu and to apps.txt; 0 if B left either keyboard. The
 * address is asked for again until it is a whole one, without spaces or
 * quotes, which would cut the command line. */
static int apps_unsaved;   /* apps.txt could not be written: said in the log */

static int add_app(void)
{
	char name[64], address[1024], *p;
	const char *guide = "Full URL (https://...)";

	if (!ask_text("App name", "", name, sizeof(name)))
		return 0;
	/* A ] would end the label of its entry ("[name] command"). */
	for (p = name; *p; p++)
		if (*p == ']' || *p == '\n' || *p == '\r')
			*p = ')';
	for (p = name; *p == ' '; p++)
		;
	memmove(name, p, strlen(p) + 1);
	for (p = name + strlen(name); p > name && p[-1] == ' ';)
		*--p = 0;
	if (!name[0])
		return 0;
	address[0] = 0;
	for (;;) {
		char typed[sizeof(address)];

		if (!ask_text(guide, address, typed, sizeof(typed)))
			return 0;
		snprintf(address, sizeof(address), "%s", typed);
		if ((!strncmp(address, "https://", 8) && address[8]) || (!strncmp(address, "http://", 7) && address[7])) {
			if (!strpbrk(address, " \"\t\r\n"))
				break;
			guide = "No spaces or quotes in the URL";
		} else {
			guide = "The URL starts with https://";
		}
	}
	snprintf(apps[app_count].name, sizeof(apps[0].name), "%s", name);
	snprintf(apps[app_count].address, sizeof(apps[0].address), "%s", address);
	app_count++;
	if (!save_apps())
		apps_unsaved = 1;
	return 1;
}

static void remove_app(int i)
{
	memmove(&apps[i], &apps[i + 1], (app_count - i - 1) * sizeof(apps[0]));
	app_count--;
	if (!save_apps())
		apps_unsaved = 1;
}

/* How long A or a finger is held on an app for it to be removed. */
#define LONG_PRESS_NS 800000000ULL
/* How far a finger moves for it to scroll the tiles instead of touching one. */
#define DRAG_PIXELS 24

/* Returns the tile chosen with the d-pad and A, or touched, or -1 if the
 * HOME menu asked to close or + was pressed: programs.txt's entries first,
 * then the apps (command_count and on). The last tile, a +, adds an app
 * (add_app()); A held or a finger held on an app asks whether to remove it.
 * The menu is tiles drawn in a framebuffer of its own (nx/menu.c): the
 * console has the screen before and after it. */
static int menu(PadState *pad)
{
	const char *labels[MAX_COMMANDS + MAX_APPS + 1];
	int lengths[MAX_COMMANDS + MAX_APPS + 1];
	struct menu m = { labels, lengths };
	int drawn[6] = { -1 }, choice = -1;
	int removing = -1;         /* the app asked about, over the tiles */
	/* A finger: the tile it came down on, where and when, and whether it
	 * scrolls. One already there when the menu came, or when a keyboard
	 * went, does nothing until it leaves. */
	int ignored = 1, held = -1, dragging = 0, from_x = 0, from_y = 0, from_scroll = 0, last_x = 0, last_y = 0;
	int touching = 0;
	int show_lit = 0;          /* the tiles scrolled to the lit one, after the d-pad or an app added */
	int a_tile = -1;           /* the tile A came down on, until it is let go */
	u64 a_since = 0, touch_since = 0;
	/* The line about updates (nx/update.c), looked for meanwhile. */
	char notice[96], notice_drawn[96] = "";
	int notice_held = 0;
	Framebuffer fb;

	consoleExit(NULL);
	if (R_FAILED(framebufferCreate(&fb, nwindowGetDefault(), 1280, 720, PIXEL_FORMAT_RGBA_8888, 2))) {
		consoleInit(NULL);
		return 0;
	}
	framebufferMakeLinear(&fb);
	hidInitializeTouchScreen();
	m.button = 1;
	update_check();
	while (choice < 0 && appletMainLoop()) {
		HidTouchScreenState touch = { 0 };
		u64 now = armGetSystemTick(), down, up;
		int act = -1;   /* a tile touched or chosen with A: opened, or the + adds */
		int finger;

		m.count = 0;
		for (int i = 0; i < command_count; i++) {
			/* "[label] command" shows as its label. */
			char *end = commands[i][0] == '[' ? strchr(commands[i], ']') : NULL;

			labels[m.count] = commands[i] + (end ? 1 : 0);
			lengths[m.count++] = end ? (int)(end - commands[i] - 1) : (int)strcspn(commands[i], " ");
		}
		for (int i = 0; i < app_count; i++) {
			labels[m.count] = apps[i].name;
			lengths[m.count++] = strlen(apps[i].name);
		}
		m.plus = app_template[0] && app_count < MAX_APPS ? m.count++ : -1;
		if (m.lit >= m.count)
			m.lit = m.count - 1;
		m.removing = removing >= 0 ? apps[removing].name : NULL;
		m.removing_length = removing >= 0 ? (int)strlen(apps[removing].name) : 0;
		m.hint = removing >= 0 ? "A: choose    B: keep" : !m.count ? "+: quit" :
			 m.lit == m.plus ? "A: add an app    +: quit" :
			 m.lit >= command_count ? "A: open   Hold A: remove   +: quit" :
			 "A: open    D-pad: choose    +: quit";
		update_line(notice, sizeof(notice));
		if (strcmp(notice, notice_drawn)) {
			snprintf(notice_drawn, sizeof(notice_drawn), "%s", notice);
			memset(drawn, -1, sizeof(drawn));
		}
		m.notice = notice;
		if (update_restart_wanted()) {
			framebufferClose(&fb);
			update_restart();
		}
		m.scroll = menu_scroll(1280, 720, &m, show_lit);
		show_lit = 0;
		{
			int now_drawn[6] = { m.lit, m.pressed, m.scroll, m.count, removing, m.button };

			if (memcmp(drawn, now_drawn, sizeof(drawn))) {
				u32 stride;
				u32 *pixels = framebufferBegin(&fb, &stride);

				menu_draw(pixels, stride / sizeof(u32), 1280, 720, default_font_bin, &m);
				framebufferEnd(&fb);
				memcpy(drawn, now_drawn, sizeof(drawn));
			}
		}
		padUpdate(pad);
		down = padGetButtonsDown(pad);
		up = padGetButtonsUp(pad);
		if (down & HidNpadButton_Plus)
			break;
		finger = hidGetTouchScreenStates(&touch, 1) && touch.count;
		if (finger) {
			last_x = touch.touches[0].x;
			last_y = touch.touches[0].y;
		}

		if (removing >= 0) {
			/* The question: Remove or Keep, with the d-pad and A, B, or
			 * a finger let go on the button it came down on. */
			int answer = -1;

			if (finger && !touching && !ignored)
				held = menu_button_at(1280, 720, last_x, last_y);
			else if (!finger && touching && held >= 0 && menu_button_at(1280, 720, last_x, last_y) == held)
				answer = held;
			if (!finger)
				ignored = 0, held = -1;
			touching = finger;
			if (down & (HidNpadButton_AnyLeft | HidNpadButton_AnyRight))
				m.button = !m.button;
			if (down & HidNpadButton_A)
				answer = m.button;
			if (down & HidNpadButton_B)
				answer = 1;
			if (answer == 0)
				remove_app(removing);
			if (answer >= 0) {
				removing = -1;
				m.button = 1;
				a_tile = -1;
			}
			svcSleepThread(16666666ULL);
			continue;
		}

		if (down & HidNpadButton_X)
			update_act();
		/* A finger on a tile lights it, and opens it when it leaves the
		 * screen there; one that moves scrolls the tiles. A finger let go
		 * on the notice is X. */
		if (finger && ignored) {
			/* Not ours. */
		} else if (finger && !touching) {
			held = menu_tile_at(1280, 720, &m, last_x, last_y);
			notice_held = menu_notice_at(1280, 720, last_x, last_y);
			from_x = last_x;
			from_y = last_y;
			from_scroll = m.scroll;
			touch_since = now;
			dragging = 0;
			if (held >= 0) {
				m.lit = held;
				m.pressed = 1;
			}
		} else if (finger) {
			if (!dragging && (abs(last_x - from_x) > DRAG_PIXELS || abs(last_y - from_y) > DRAG_PIXELS)) {
				dragging = 1;
				held = -1;
				m.pressed = 0;
			}
			if (dragging) {
				m.scroll = from_scroll - (last_y - from_y);
				m.scroll = menu_scroll(1280, 720, &m, 0);
			} else if (held >= 0) {
				m.pressed = menu_tile_at(1280, 720, &m, last_x, last_y) == held;
				if (m.pressed && held >= command_count && held != m.plus &&
				    armTicksToNs(now - touch_since) >= LONG_PRESS_NS) {
					removing = held - command_count;
					held = -1;
					m.pressed = 0;
				}
			}
		} else {
			if (held >= 0 && m.pressed)
				act = held;
			if (notice_held && !dragging && menu_notice_at(1280, 720, last_x, last_y))
				update_act();
			notice_held = 0;
			held = -1;
			m.pressed = 0;
			ignored = 0;
		}
		touching = finger;

		/* A opens the tile when let go; held on an app, it asks
		 * whether to remove it. */
		if (down & HidNpadButton_A) {
			a_tile = m.lit;
			a_since = now;
			m.pressed = 1;
		}
		if (a_tile >= 0 && a_tile >= command_count && a_tile != m.plus &&
		    armTicksToNs(now - a_since) >= LONG_PRESS_NS) {
			removing = a_tile - command_count;
			a_tile = -1;
			m.pressed = 0;
		}
		if (up & HidNpadButton_A) {
			if (a_tile >= 0)
				act = a_tile;
			a_tile = -1;
			m.pressed = 0;
		}
		if (a_tile < 0) {
			int moved = m.lit;

			if (down & HidNpadButton_AnyRight)
				m.lit = menu_move(m.count, m.lit, 1, 0);
			if (down & HidNpadButton_AnyLeft)
				m.lit = menu_move(m.count, m.lit, -1, 0);
			if (down & HidNpadButton_AnyDown)
				m.lit = menu_move(m.count, m.lit, 0, 1);
			if (down & HidNpadButton_AnyUp)
				m.lit = menu_move(m.count, m.lit, 0, -1);
			show_lit = m.lit != moved;
		}

		if (act >= 0 && act == m.plus) {
			/* The keyboard is an applet over us; what was pressed
			 * on it is not the menu's. */
			if (add_app())
				m.lit = command_count + app_count - 1;
			padUpdate(pad);
			ignored = 1;
			a_tile = -1;
			memset(drawn, -1, sizeof(drawn));
			show_lit = 1;
		} else if (act >= 0) {
			choice = act;
		}
		svcSleepThread(16666666ULL);
	}
	framebufferClose(&fb);
	consoleInit(NULL);
	return choice;
}

static void kernel_print(const char *str, int len)
{
	host_console_write(2, str, len);
}

/* Lets a thread run on any of the three cores, keeping the one it prefers.
 * Horizon does not share a core between threads of one priority: whoever runs
 * keeps it until it waits for something, and the others tied to that core
 * wait for as long. A start that hung now and then, + doing nothing, was
 * that: the main thread, the kernel's threads and ours were all tied to one
 * core. */
static void free_cores(Handle thread)
{
	svcSetThreadCoreMask(thread, -3, core_mask);
}

static lkl_thread_t (*kernel_thread_create)(void (*)(void *), void *);

static lkl_thread_t create_kernel_thread(void (*fn)(void *), void *arg)
{
	lkl_thread_t t = kernel_thread_create(fn, arg);

	/* What nx_host.c hands out is a Thread of libnx. */
	if (t) {
		free_cores(((Thread *)t)->handle);
		know_thread(((Thread *)t)->handle, "kernel");
	}
	return t;
}

/*
 * The console's time zone as its settings have it ("Europe/Rome"), for the
 * browser's TZ. Without one it was UTC: the pages showed the wrong hours, and
 * YouTube, which holds a browser in UTC from an Italian address for a robot,
 * stopped every video after its first minute (14 December 2026: the same
 * Chromium on the PC stopped at 60 s in UTC and played on in Europe/Rome).
 * The zones' rules are in the root (build-chromium.sh).
 */
static void console_time_zone(char *tz, size_t size)
{
	TimeLocationName name = { 0 };
	Result rc = timeInitialize();
	int ok;

	if (R_SUCCEEDED(rc)) {
		rc = timeGetDeviceLocationName(&name);
		timeExit();
	}
	name.name[sizeof(name.name) - 1] = 0;
	ok = R_SUCCEEDED(rc) && name.name[0];
	for (const char *c = name.name; ok && *c; c++)
		ok = isalnum((unsigned char)*c) || strchr("/_+-", *c);
	if (ok)
		snprintf(tz, size, "TZ=%s", name.name);
	host_log("gx: the time zone is %s\n", ok ? name.name : "UTC (the console gave none)");
}

static void run(void *arg)
{
	static char guest_tz[48] = "TZ=UTC";
	static char *guest_env[] = {
		"PATH=/bin:/usr/bin", "HOME=/root", "LD_LIBRARY_PATH=/lib", "TMPDIR=/tmp",
		/* No PulseAudio here: said so, its library gives up at once
		 * instead of looking for a server and trying to start one (a
		 * process, which gx cannot make), and the browser goes to ALSA
		 * (gx's): 2 s of its start on the bench. */
		"PULSE_SERVER=unix:/run/no-pulseaudio",
		/* A browser's H.264 goes to the console's decoder (guest/video.c);
		 * a root without the library says so and goes on. */
		"LD_PRELOAD=/lib/libgxvideo.so",
		/* Where wl.c is, for the programs that look for a display. */
		"XDG_RUNTIME_DIR=/run", "WAYLAND_DISPLAY=wayland-0",
		guest_tz,   /* console_time_zone() */
		NULL,
	};
	struct __lkl__kernel_timespec now = { .tv_sec = time(NULL) };
	long params[6] = { LKL_CLOCK_REALTIME, (long)&now };
	int ret, net_id = -1, disk_id = -1, profile_id = -1;

	gx_started_ns = host_now_ns();
	console_time_zone(guest_tz, sizeof(guest_tz));
	host_log("gx: starting the kernel (%s)\n", KERNEL_ARGS);
	/* Where LKL's virtio devices tell the kernel they exist. */
	lkl_host_ops.virtio_devices = lkl_virtio_devs;
	/* The kernel's messages go where ours do. The function nx_host.c has
	 * for them writes to the console whether there is one or not, and the
	 * console's memory is gone once a program has the screen: a kernel
	 * warning in the middle of a web page then stopped everything. */
	lkl_host_ops.print = kernel_print;
	kernel_thread_create = lkl_host_ops.thread_create;
	lkl_host_ops.thread_create = create_kernel_thread;
	ret = lkl_init(&lkl_host_ops);
	if (!ret)
		net_id = net_add();
	if (!ret && root_image_name) {
		char path[512];

		snprintf(path, sizeof(path), GX_DIR "/%s", root_image_name);
		root_image.file = fopen(path, "rb");
		if (root_image.file) {
			/* The SD card is slow by small pieces, but a megabyte
			 * takes it 40 ms, and the kernel's processor is held for
			 * every read (the browser's program is faulted in by
			 * pages: run 42 stuttered on it). 64 KB is a few ms. */
			setvbuf(root_image.file, NULL, _IOFBF, 1 << 16);
			root_ahead_open(path);
			disk_id = lkl_disk_add(&root_disk);
		}
		if (disk_id < 0) {
			host_log("gx: cannot use %s as a disk (%d)\n", path, disk_id);
			host_exit(1);
		}
	}
	if (!ret && profile_name && disk_id >= 0) {
		char path[512];

		snprintf(path, sizeof(path), GX_DIR "/%s", profile_name);
		profile_image.file = fopen(path, "r+b");
		if (!profile_image.file) {
			unpack_profile(path);
			profile_image.file = fopen(path, "r+b");
		}
		if (profile_image.file) {
			setvbuf(profile_image.file, NULL, _IOFBF, 1 << 16);
			profile_cache_init(&profile_image);
			profile_id = lkl_disk_add(&profile_disk);
		}
		if (profile_id < 0)
			host_log("gx: cannot use %s as a disk: nothing will be kept\n", path);
	}
	if (!ret)
		ret = lkl_start_kernel(KERNEL_ARGS);
	if (ret) {
		host_log("gx: the kernel did not start (%d)\n", ret);
		host_exit(1);
	}
	kernel_up = 1;
	gx_mark("the kernel runs");
	/* The kernel has no clock to read the date from and starts in 1970. */
	lkl_syscall(__lkl__NR_clock_settime, params);
	if (net_id >= 0)
		net_up(net_id);

	if (disk_id >= 0) {
		static const char node[] = "/gx-root-disk", mnt[] = "/gx-root";
		long mknod_args[6] = { LKL_AT_FDCWD, (long)node, LKL_S_IFBLK | 0600 };
		uint32_t dev = 0;

		/* By hand rather than with lkl_mount_dev(): LKL's wrappers pass
		 * the device number as a dev_t, which is 16 bits here and loses
		 * the major number of virtio disks. */
		ret = lkl_get_virtio_blkdev(disk_id, 0, &dev);
		mknod_args[3] = dev;
		if (!ret)
			ret = lkl_syscall(__lkl__NR_mknodat, mknod_args);
		if (!ret)
			ret = lkl_sys_mkdir(mnt, 0755);
		/* Packed (squashfs, see build-chromium.sh) or not. */
		if (!ret && lkl_sys_mount((char *)node, (char *)mnt, "squashfs", LKL_MS_RDONLY, NULL))
			ret = lkl_sys_mount((char *)node, (char *)mnt, "ext4", LKL_MS_RDONLY, NULL);
		if (!ret && profile_id >= 0) {
			/* Before the root is the root: its /root is where the
			 * profile goes, and the device's name cannot be made on a
			 * root that is read-only. */
			static const char profile_node[] = "/gx-profile-disk";
			long args[6] = { LKL_AT_FDCWD, (long)profile_node, LKL_S_IFBLK | 0600 };
			int err = lkl_get_virtio_blkdev(profile_id, 0, &dev);

			args[3] = dev;
			if (!err)
				err = lkl_syscall(__lkl__NR_mknodat, args);
			if (!err)
				err = lkl_sys_mount((char *)profile_node, "/gx-root/root", "ext4", 0, NULL);
			if (err)
				host_log("gx: cannot mount %s (%d): nothing will be kept\n", profile_name, err);
			else
				host_log("gx: what is to last is kept in %s\n", profile_name);
			profile_mounted = !err;
		}
		if (!ret)
			ret = lkl_sys_chroot(mnt);
		if (!ret)
			ret = lkl_sys_chdir("/");
		if (ret) {
			host_log("gx: cannot mount %s (%d)\n", root_image_name, ret);
			host_exit(1);
		}
		host_log("gx: root is %s\n", root_image_name);
		gx_mark("the disks are mounted");
	} else {
		host_log("gx: copying %s\n", GX_DIR "/sysroot");
		if (import_tree(GX_DIR "/sysroot", ""))
			host_exit(1);
	}
	populate_root();
	if (wayland) {
		gamepad_create();
		overlay_bindings(game_bindings);
	}
	for (int i = 0; i < guest_argc; i++)
		if (!strncmp(guest_argv[i], "--app=", 6))
			cdp_app_url = guest_argv[i] + 6;
	if (profile_mounted)
		unlock_profile();
	if (browser && profile_mounted)
		cdp_zoom_profile(zoom_percent);
	/* The browser's downloads, extensions and temporary files on the
	 * card, in the homebrew's folder: the profile's disk is small, and kept in memory. */
	if (browser && profile_mounted && !gfuse_browser_folders(GX_DIR))
		guest_env[3] = "TMPDIR=" GFUSE_TMPDIR;
	else if (browser && profile_mounted)
		gfuse_browser_folders_off();
	if (cpu_count)
		gx_set_cpus(cpu_count);
	/* Descriptors 0-2 are the console; keep the kernel from handing those
	 * numbers out. */
	for (int i = 0; i < 3; i++)
		lkl_sys_open("/tmp/.stdio", LKL_O_RDWR | LKL_O_CREAT, 0644);

	if (gmem_init()) {
		host_log("gx: cannot set up the guest address space\n");
		host_exit(1);
	}
	/* The pipe first: it wants the descriptors Chromium knows it by. */
	if (browser && cdp_start(wayland))
		host_log("gx: cannot set up the pipe to Chromium\n");
	if (wayland && !stay_720p)
		tv_screen();
	if (wayland && wl_start())
		host_log("gx: cannot open the Wayland display\n");
	host_log("gx: running %s\n\n", guest_argv[0]);
	gx_mark("the program starts");
	gx_exec(guest_argv[0], guest_argc, guest_argv, guest_env);
	host_exit(1);
}

/* What the process costs the kernel: it keeps a record per run of pages that
 * are mapped alike, out of a store that every program on the console shares,
 * and things start failing (IPC first) when the store runs dry. */
static void count_kernel_use(struct kernel_use *u)
{
	u64 addr = 0, end = 0, size = 0;

	memset(u, 0, sizeof(*u));
	svcGetInfo(&addr, InfoType_AslrRegionAddress, CUR_PROCESS_HANDLE, 0);
	svcGetInfo(&size, InfoType_AslrRegionSize, CUR_PROCESS_HANDLE, 0);
	end = addr + size;
	while (addr < end) {
		MemoryInfo info;
		u32 page_info;

		if (R_FAILED(svcQueryMemory(&info, &page_info, addr)) || !info.size)
			break;
		addr = info.addr + info.size;
		if (info.type == MemType_Unmapped || info.type == MemType_Reserved)
			continue;
		u->blocks++;
		if (info.type == MemType_ModuleCodeStatic || info.type == MemType_ModuleCodeMutable) {
			u->code++;
			u->sizes[info.size <= 0x4000 ? 0 : info.size <= 0x40000 ? 1 : info.size <= 0x200000 ? 2 : 3]++;
			u->perms[(info.perm & Perm_X) ? 3 : (info.perm & Perm_W) ? 2 : (info.perm & Perm_R) ? 1 : 0]++;
			if (info.size <= 0x4000) {
				int st = gmem_page_state(info.addr);

				u->small[st < 0 || (st & 0x38) ? 4 : (st & 7) == 7 ? 0 : (st & 4) ? 1 : (st & 7) ? 2 : 3]++;
			}
		} else if (info.type == MemType_SharedMem)
			u->shared++;
		else if (info.type == MemType_Heap)
			u->heap++;
	}
	kernel_blocks = u->blocks;
}

static void report_kernel_use(void)
{
	struct kernel_use u;
	int handles = 0;

	count_kernel_use(&u);
	for (int i = 0; i < MAX_SHARED_HANDLES; i++)
		handles += shared_handles[i] != 0;
	host_log("gx: kernel memory blocks: %lu (%lu guest, %lu shared, %lu heap); "
		 "%d shared objects; %lu MB of the pool free\n",
		 u.blocks, u.code, u.shared, u.heap, handles, (unsigned long)(pages_of_pool.free >> 8));
	if (gx_diag)
		host_log("gx: guest blocks by size: %lu up to 16 KB, %lu to 256 KB, %lu to 2 MB, %lu larger; "
		 "by use: %lu nothing, %lu read, %lu write, %lu run; the small ones: %lu compiled code, %lu other "
		 "code, %lu data, %lu data without access, %lu other\n",
		 u.sizes[0], u.sizes[1], u.sizes[2], u.sizes[3], u.perms[0], u.perms[1], u.perms[2], u.perms[3],
		 u.small[0], u.small[1], u.small[2], u.small[3], u.small[4]);
}

/* Who called whom, as far as the frames of the stack tell from fp. */
static void report_frames(u64 fp)
{
	for (int depth = 0; depth < 10; depth++) {
		MemoryInfo info;
		u32 page_info;
		u64 next, lr;

		if (!fp || (fp & 15) || R_FAILED(svcQueryMemory(&info, &page_info, fp)) ||
		    !(info.perm & Perm_R) || fp + 16 > info.addr + info.size)
			break;
		next = ((u64 *)fp)[0];
		lr = ((u64 *)fp)[1];
		if (!lr)
			break;
		report_address("  from", lr);
		if (next <= fp)
			break;
		fp = next;
	}
}

/* Where one thread is: paused for the time it takes to read its registers. */
static void report_where(Handle handle, const char *what)
{
	ThreadContext ctx;
	const char *name = "";
	Result rc;

	if (R_FAILED(svcSetThreadActivity(handle, ThreadActivity_Paused)))
		return;
	rc = svcGetThreadContext3(&ctx, handle);
	svcSetThreadActivity(handle, ThreadActivity_Runnable);
	if (R_FAILED(rc))
		return;
	for (int i = 0; i < GX_MAX_THREADS; i++)
		if (gx_tp_tab[i].guest_tp != ~0UL && gx_tp_tab[i].thread &&
		    gx_tp_tab[i].thread->host_id == handle)
			name = gx_tp_tab[i].thread->name;
	host_log(" thread %#x (%s%s%s)\n", handle, what, name[0] ? " " : "", name);
	report_address("pc", ctx.pc.x);
	report_address("lr", ctx.lr);
	report_frames(ctx.fp);
}

/* Everything has stopped: where every thread is, for gx.map to give names to
 * the addresses in the host (they are counted from where gx is loaded). */
static void report_stuck(void)
{
	Handle self = threadGetCurHandle();

	host_log("gx: where the threads are (gx is loaded at %p):\n", _start);
	for (int i = 0; i < known_count && i < MAX_KNOWN; i++)
		if (known[i].handle && known[i].handle != self)
			report_where(known[i].handle, known[i].what);
	host_log("gx: that was all of them\n");
	sync_log();
}

/* Asks the kernel how its memory is, when the watchdog says so: on a thread
 * of its own, since a kernel that has stopped never answers and whoever asks
 * waits with it. */
static volatile int kernel_asked, leaving, left;

/* The start, until the first page is loaded (40 s at most): every 2 s, the
 * threads that had the cores, by name (the kernel's together), and all of
 * them together. On the bench everything is qemu's: only here does it say
 * where the start's 14 s between the window and the first picture go. */
static struct { Handle handle; u64 ns; } boot_cpu[MAX_KNOWN];
static volatile int boot_sampled;   /* the start is over: see kernel_probe() */

static const char *boot_thread_name(int i)
{
	if (gx_main_thread && gx_main_thread->host_id == known[i].handle)
		return "main";
	for (int j = 0; j < GX_MAX_THREADS; j++) {
		struct gx_thread *t = gx_tp_tab[j].guest_tp != ~0UL ? gx_tp_tab[j].thread : NULL;

		if (t && t->host_id == known[i].handle && t->name[0])
			return t->name;
	}
	return known[i].what;
}

int main(int argc, char **argv);

/* The host's frame records from fp on, as offsets from main() (the host's
 * code, the kernel's included: gx.elf says what they are), each read only
 * if the host's memory there is readable. */
static size_t host_callers(u64 fp, char *out, size_t room)
{
	size_t used = 0;

	out[0] = 0;
	for (int i = 0; i < 14 && fp && !(fp & 7) && used + 24 < room; i++) {
		MemoryInfo info;
		u32 page;

		if (R_FAILED(svcQueryMemory(&info, &page, fp)) || !(info.perm & Perm_R) ||
		    fp + 16 > info.addr + info.size)
			break;
		used += snprintf(out + used, room - used, " %+lx",
				 (long)(((const u64 *)fp)[1] - (u64)(uintptr_t)main));
		if (((const u64 *)fp)[0] <= fp)
			break;
		fp = ((const u64 *)fp)[0];
	}
	return used;
}

/* Where a thread that had a core to itself for most of the 2 s is: in a
 * system call (which, on what file, and who called it), and where its
 * processor is (in the guest's code, or in the host's, the kernel's
 * included, with the callers). Pausing it costs a few ms, once per 2 s. */
static void boot_hot_where(Handle h, const char *name, u64 ran)
{
	static u64 syscalls_then;
	static Handle seen;
	struct gx_thread *t = gx_main_thread && gx_main_thread->host_id == h ? gx_main_thread : NULL;
	char text[700], from[240];
	size_t used;
	ThreadContext ctx;
	Result rc = 1;
	u64 base = 0;

	for (int j = 0; j < GX_MAX_THREADS && !t; j++)
		if (gx_tp_tab[j].guest_tp != ~0UL && gx_tp_tab[j].thread &&
		    gx_tp_tab[j].thread->host_id == h)
			t = gx_tp_tab[j].thread;
	used = snprintf(text, sizeof(text), "gx: start: %s ran %lu ms:", name, (unsigned long)(ran / 1000000));
	/* Its system calls since the last time: many, a call that returns at
	 * once and is made again; none, one that does not return. */
	if (t) {
		u64 n = t->syscalls;

		if (seen == h)
			used += snprintf(text + used, sizeof(text) - used, " %lu syscalls,",
					 (unsigned long)(n - syscalls_then));
		seen = h;
		syscalls_then = n;
	}
	if (t && t->nr >= 0) {
		long nr = t->nr;

		used += snprintf(text + used, sizeof(text) - used, " in syscall %ld(%#lx, %#lx, %#lx)", nr,
				 (unsigned long)t->args[0], (unsigned long)t->args[1], (unsigned long)t->args[2]);
		/* The calls on a file: which (run 145: a read of 4 bytes). */
		if (nr == 63 || nr == 64 || nr == 67 || nr == 68 || nr == 17 || nr == 25 || nr == 29 ||
		    nr == 62 || nr == 80 || nr == 82 || nr == 83)
			used += snprintf(text + used, sizeof(text) - used, " on %s", gmem_fd_name((long)t->args[0]));
		if (gx_callers(t->guest_fp, 8, from, sizeof(from)))
			used += snprintf(text + used, sizeof(text) - used, " from%s", from);
	}
	/* Where the host has it now: in the guest's code, or in the host's
	 * (gx, the kernel), with the host's callers then. */
	if (R_SUCCEEDED(svcSetThreadActivity(h, ThreadActivity_Paused))) {
		for (int i = 0; i < 20 && R_FAILED(rc); i++) {
			rc = svcGetThreadContext3(&ctx, h);
			if (R_FAILED(rc))
				svcSleepThread(1000000ULL);
		}
		svcSetThreadActivity(h, ThreadActivity_Runnable);
	}
	if (R_FAILED(rc)) {
		used += snprintf(text + used, sizeof(text) - used, " not seen");
	} else if (gmem_describe(ctx.pc.x, &base) == 2) {
		u64 lr_base = 0;

		used += snprintf(text + used, sizeof(text) - used, " own code at %#lx, lr %#lx",
				 (unsigned long)(ctx.pc.x - base),
				 (unsigned long)(gmem_describe(ctx.lr, &lr_base) == 2 ? ctx.lr - lr_base : ctx.lr));
		if (gx_callers(ctx.fp, 8, from, sizeof(from)))
			used += snprintf(text + used, sizeof(text) - used, " from%s", from);
	} else {
		used += snprintf(text + used, sizeof(text) - used, " host at %+lx, lr %+lx (from main)",
				 (long)(ctx.pc.x - (u64)(uintptr_t)main), (long)(ctx.lr - (u64)(uintptr_t)main));
		if (host_callers(ctx.fp, from, sizeof(from)))
			used += snprintf(text + used, sizeof(text) - used, " from%s", from);
	}
	/* And who has the kernel's processor now, and who had it most in
	 * the 2 s (run 144: the hot thread was in its scheduler). */
	nx_kernel_owner(text + used, sizeof(text) - used);
	host_log("%s\n", text);
	nx_report_holds();
}

static void boot_cpu_sample(void)
{
	static u64 last;
	static int done;
	struct { const char *name; u64 ns; } by[32];
	int names = 0, count = known_count < MAX_KNOWN ? known_count : MAX_KNOWN;
	u64 now = host_now_ns(), total = 0, hot_ran = 0;
	Handle hot = 0;
	const char *hot_name = NULL;
	char text[320];
	size_t used;

	if (done || !gx_started_ns || now - last < 2000000000ULL)
		return;
	for (int i = 0; i < count; i++) {
		Handle h = known[i].handle;
		u64 cpu = h ? host_thread_cpu_ns(h) : 0;
		u64 ran = boot_cpu[i].handle == h && cpu > boot_cpu[i].ns ? cpu - boot_cpu[i].ns : 0;
		const char *name;
		int k;

		/* A thread new since the last time ran all its time in it. */
		if (h && boot_cpu[i].handle != h && last)
			ran = cpu;
		boot_cpu[i].handle = h;
		boot_cpu[i].ns = cpu;
		if (!ran)
			continue;
		total += ran;
		name = boot_thread_name(i);
		if (ran > hot_ran) {
			hot_ran = ran;
			hot = h;
			hot_name = name;
		}
		for (k = 0; k < names && strcmp(by[k].name, name); k++)
			;
		if (k == names) {
			if (names == 32)
				continue;   /* the total has it */
			by[names].name = name;
			by[names++].ns = 0;
		}
		by[k].ns += ran;
	}
	if (!last) {
		last = now;
		return;
	}
	used = snprintf(text, sizeof(text), "gx: start: %lu-%lu s, %lu ms of the cores':",
			(unsigned long)((last - gx_started_ns) / 1000000000ULL),
			(unsigned long)((now - gx_started_ns) / 1000000000ULL),
			(unsigned long)(total / 1000000));
	for (int n = 0; n < 6 && used < sizeof(text) - 1; n++) {
		int best = -1;

		for (int k = 0; k < names; k++)
			if (by[k].ns >= 50000000ULL && (best < 0 || by[k].ns > by[best].ns))
				best = k;
		if (best < 0)
			break;
		used += snprintf(text + used, sizeof(text) - used, " %s/%lu", by[best].name,
				 (unsigned long)(by[best].ns / 1000000));
		by[best].ns = 0;
	}
	host_log("%s\n", text);
	/* Most of the time on one core (run 143: 10 s of the browser's main
	 * thread after the window, run 142 not): where it is. */
	if (hot && hot_ran * 10 >= (now - last) * 6)
		boot_hot_where(hot, hot_name, hot_ran);
	last = now;
	done = gx_first_page_loaded || now - gx_started_ns > 40000000000ULL;
	boot_sampled = done;
}

static void kernel_probe(void *arg)
{
	for (;;) {
		boot_cpu_sample();
		/* Not before the kernel runs: its locks are not there yet, and
		 * asking took this thread down while the profile was still
		 * being unpacked. */
		if (kernel_asked && kernel_up) {
			/* Not while the start is sampled: asking waits for the
			 * kernel, and the samples with it (run 143: 8 s). */
			if (boot_sampled)
				gx_report_kernel_memory();
			kernel_asked = 0;
		}
		if (leaving && !left) {
			/* The user quits: what the kernel still has in memory of
			 * the profile goes to its image first. Asked here because
			 * the main thread cannot ask the kernel anything. */
			long none[6] = { 0 };

			if (profile_mounted)
				lkl_syscall(__lkl__NR_sync, none);
			left = 1;
		}
		svcSleepThread(100000000ULL);
	}
}

/* Every so often, says in the log where the guest's threads are and what the
 * process costs: a guest that hangs leaves nothing else to go by. Nothing
 * here may wait on the kernel or, for long, on the lock of the log: those
 * are what hangs. */
static void watchdog(void *arg)
{
	unsigned swaps = 0;
	int told = 0;

	run_started = armGetSystemTick();
	for (int seconds = 10;; seconds += 10) {
		int locked = 0;

		svcSleepThread(10000000000ULL);
		if (finished)
			break;
		for (int i = 0; i < 300 && !(locked = mutexTryLock(&print_lock)); i++)
			svcSleepThread(10000000ULL);
		if (locked) {
			mutexUnlock(&print_lock);
		} else {
			/* Its holder is not coming back: without it then. */
			int stage = print_stage;

			mutexInit(&print_lock);
			console_on = 0;
			host_log("\ngx: a thread kept the log to itself for 3 s, at stage %d\n", stage);
			if (!told++)
				report_stuck();
		}
		u64 report_started = armGetSystemTick();

		bury_threads();
		/* Without gx_diag, the state of things every 30 s only: what a
		 * hang or a crash later needs to be read against. */
		if (!gx_diag && seconds % 30) {
			/* The kernel is still asked every 10 s (see below). */
			if (kernel_up && kernel_asked) {
				host_log("gx: the kernel has not answered for 10 s\n");
				if (!told++)
					report_stuck();
			} else {
				kernel_asked = kernel_up;
			}
			continue;
		}
		host_log("gx: after %d s\n", seconds);
		if (gx_diag) {
			video_report();
			audio_report();
			latency_report();
			hitch_report();
			gx_report_calls();
			nx_report_holds();
			disk_report();
			nat_report();
			wl_report();
		}
		/* The card's folders (gfuse.c): one line, when they were used. */
		gfuse_report();
		{
			/* The process's memory as the kernel counts it, and the heap
			 * that is left to the host itself (Mesa's textures and the
			 * video's pictures come out of it): run 81 ended in Skia's
			 * out-of-memory when the video started. */
			u64 total = 0, used = 0;
			struct mallinfo mi = mallinfo();
			unsigned long big_now, big_peak, big_size, big_count, big_fell;

			bigheap_check();
			bigheap_usage(&big_now, &big_peak, &big_size, &big_count, &big_fell);

			svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
			svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
			host_log("gx: memory: %lu MB used of %lu MB; the host's heap: %lu MB free (%lu MB of it held by "
				 "malloc in %lu pieces, of %lu MB taken); the guest's pool: %lu MB, %lu MB free, "
				 "%lu pieces lent by the heap and %lu given back so far; %lu MB of the heap given to "
				 "shared memory; %lu MB at the heap's top; large allocations %lu MB (%lu at most) of %lu, "
				 "%lu so far, %lu went to the heap\n",
				 (unsigned long)(used >> 20), (unsigned long)(total >> 20),
				 (unsigned long)(heap_room() >> 20), (unsigned long)((size_t)mi.fordblks >> 20),
				 (unsigned long)mi.ordblks, (unsigned long)((size_t)mi.arena >> 20),
				 (unsigned long)(pool_chunks_now * POOL_CHUNK >> 20),
				 (unsigned long)(pages_of_pool.free >> 8), (unsigned long)pool_lent,
				 (unsigned long)pool_recalled, (unsigned long)(heap_given_to_shared >> 20),
				 (unsigned long)(heap_top_room() >> 20), big_now, big_peak, big_size, big_count, big_fell);
		}
		gmem_report();
		if (gx_diag && gl_swaps != swaps) {
			host_log("gx: gl: %u pictures in 10 s, the longest wait between two %lu ms, ending at %lu.%lu s\n",
				 gl_swaps - swaps, (unsigned long)(gl_longest_gap_ns / 1000000),
				 (unsigned long)(armTicksToNs(gl_longest_gap_at - run_started) / 1000000000),
				 (unsigned long)(armTicksToNs(gl_longest_gap_at - run_started) / 100000000 % 10));
			host_log("gx: gl: spaced 1 refresh: %u, 2: %u, 3: %u, 4: %u, more: %u\n",
				 gl_spacing[0], gl_spacing[1], gl_spacing[2], gl_spacing[3], gl_spacing[4]);
			memset(gl_spacing, 0, sizeof(gl_spacing));
			swaps = gl_swaps;
			gl_longest_gap_ns = 0;
		}
		/* The long part, every 30 s: the lines take time on the card,
		 * lock in hand. */
		if (seconds % 30 == 0) {
			report_kernel_use();
			if (gx_diag) {
				report_pool_pieces();
				gmem_report_shared();
				host_log("gx: host threads: %d\n", count_threads() + 1);   /* and this one */
				report_clocks();
				gx_report_threads();
			}
		}
		if (!kernel_up) {
			host_log("gx: the kernel has not started yet\n");
		} else if (kernel_asked) {
			host_log("gx: the kernel has not answered for 10 s\n");
			if (!told++)
				report_stuck();
		} else {
			kernel_asked = 1;
		}
		{
			/* The sync of the log is the card's time, not this report's
			 * (run 79: 15-720 ms, unrelated to the lines written). */
			u64 reported = armGetSystemTick(), synced;

			sync_log();
			synced = armGetSystemTick();
			if (gx_diag)
				host_log("gx: this report took %lu ms, and %lu ms more to sync the log on the card\n",
					 (unsigned long)(armTicksToNs(reported - report_started) / 1000000),
					 (unsigned long)(armTicksToNs(synced - reported) / 1000000));
		}
	}
}

/* The screen's refreshes, as far as the host can tell: the browser's swaps
 * of its window, each of which completes at a refresh (the window's swap
 * interval is 1), with when the last one did (gl_presented()). The display's
 * own vsync event is not to be had: libnx keeps the display it opened to
 * itself, and a second opening is refused (0x1272). */
uint64_t host_vblank(uint64_t *when)
{
	*when = gl_last_swap ? armTicksToNs(gl_last_swap) : 0;
	return gl_swaps;
}

/* The only thread that draws: consoleUpdate() is not thread-safe, and the
 * console may stop for good in there (see console_off()). */
static void display(void *arg)
{
	int dots = -1;

	for (;;) {
		if (loading && (finished || faulted || stopped))
			loading_to_console();
		mutexLock(&screen_lock);
		screen_owner = threadGetCurHandle();
		if (console_on) {
			consoleUpdate(NULL);
		} else if (loading && dots != (int)(armTicksToNs(armGetSystemTick()) / 400000000ULL % 4)) {
			/* Drawn only when a dot comes or goes: the start needs
			 * the processor more. */
			u32 stride;
			u32 *pixels = framebufferBegin(&loading_fb, &stride);

			dots = (int)(armTicksToNs(armGetSystemTick()) / 400000000ULL % 4);
			menu_loading(pixels, stride / sizeof(u32), 1280, 720, default_font_bin,
				     loading_label, loading_length, dots);
			framebufferEnd(&loading_fb);
		}
		screen_owner = 0;
		mutexUnlock(&screen_lock);
		svcSleepThread(16666666ULL);
	}
}

/* Chromium reserves more addresses than a program started the usual way has:
 * the Homebrew Loader gives its programs 36 bits of them (64 GB), and a
 * program installed as a title of its own can be given 39 (512 GB). Says so
 * and waits for + if this is the small kind; returns whether it is large. */
static int enough_addresses(PadState *pad)
{
	u64 size = 0;

	svcGetInfo(&size, InfoType_AslrRegionSize, CUR_PROCESS_HANDLE, 0);
	if (size >= (256ULL << 30))
		return 1;
	printf("Chromium NX\n\n"
	       "Chromium needs a 39-bit address space, and this one is smaller\n"
	       "(%lu GB of addresses, 512 GB are needed).\n\n"
	       "Install Chromium NX as a forwarder with Sphaira, choosing a\n"
	       "39-bit address space for it, then start it from the HOME menu.\n\n"
	       "Close it from the HOME menu.\n", (unsigned long)(size >> 30));
	while (appletMainLoop()) {
		consoleUpdate(NULL);
		svcSleepThread(16666666ULL);
	}
	return 0;
}

int main(int argc, char **argv)
{
	static Thread display_thread, watchdog_thread, probe_thread;
	PadState pad;
	int choice;

	consoleInit(NULL);
	padConfigureInput(1, HidNpadStyleSet_NpadStandard);
	padInitializeDefault(&pad);
	if (!enough_addresses(&pad)) {
		consoleExit(NULL);
		svcExitProcess();   /* see __libnx_initheap() */
	}
	mkdir(GX_DIR, 0777);
	read_commands();
	read_apps();
	/* The first command runs straight away; the others are a menu, shown
	 * when L or R is held as the program starts, or always with "#menu".
	 * With an app template there is always something more: its + tile. */
	padUpdate(&pad);
	/* And when the browser's files are missing: the menu offers them
	 * (nx/update.c). */
	choice = ((command_count > 1 || app_template[0]) && (always_menu ||
		  padGetButtons(&pad) & (HidNpadButton_L | HidNpadButton_R))) || update_files_missing() ? menu(&pad) : 0;
	if (choice < 0) {
		consoleExit(NULL);
		svcExitProcess();   /* see __libnx_initheap() */
	}
	/* An app is its template with the address, in the last command. */
	int entry = choice, entries = command_count + app_count;

	if (choice >= command_count) {
		snprintf(commands[MAX_COMMANDS], COMMAND_SIZE, "[%s] %s --app=%s", apps[choice - command_count].name,
			 app_template, apps[choice - command_count].address);
		choice = MAX_COMMANDS;
	}
	consoleClear();
	/* The last run's log stays, as chromium-nx-prev.log: run 97 started the
	 * browser after a test, and the test's log was gone. */
	remove(GX_DIR "/chromium-nx-prev.log");
	rename(GX_DIR "/chromium-nx.log", GX_DIR "/chromium-nx-prev.log");
	log_file = fopen(GX_DIR "/chromium-nx.log", "w");
	{
		/* The menu's updates let go of the network, for the browser's. */
		unsigned waited = update_exit();

		if (waited > 500)
			host_log("gx: the updates took %u ms to stop\n", waited);
	}
	if (commands_cut)
		host_log("gx: %d lines of programs.txt are longer than %d characters, and were left out\n",
			 commands_cut, COMMAND_SIZE - 2);
	if (apps_unsaved)
		host_log("gx: the apps could not be written to %s\n", APPS_FILE);
	{
		const char *end = commands[choice][0] == '[' ? strchr(commands[choice], ']') : NULL;

		host_log("gx: the menu's entry %d of %d runs: %.*s\n", entry + 1, entries,
			 end ? (int)(end - commands[choice] - 1) : 60, commands[choice] + (end ? 1 : 0));
	}
	set_clocks();
	{
		u64 mask = 0;

		if (R_SUCCEEDED(svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) && (mask & 0xf)) {
			core_mask = (u32)(mask & 0xf);
			core_count = __builtin_popcount(core_mask);
		}
		host_log("gx: cores: %d (mask %#x)\n", core_count, core_mask);
	}

	/* A browser with a label has a loading screen (after the words below,
	 * which say whether it is a browser; the label is gone by then). */
	char label[64] = "";

	if (commands[choice][0] == '[' && strchr(commands[choice], ']'))
		snprintf(label, sizeof(label), "%.*s", (int)(strchr(commands[choice], ']') - commands[choice] - 1),
			 commands[choice] + 1);
	if (commands[choice][0] == '[' && strchr(commands[choice], ']'))
		memmove(commands[choice], strchr(commands[choice], ']') + 1,
			strlen(strchr(commands[choice], ']')));
	/* Words are cut at spaces; a word in double quotes may have spaces in
	 * it (a user agent, say), and loses the quotes. */
	char *cursor = commands[choice];
	int words_left_out = 0;

	game_bindings_parse(NULL);   /* the keyboard and mouse mode's keys, unless -K says */
	for (char *word; (word = next_word(&cursor));) {
		/* Before the program: -t, -b, @<root image>, ><guest file to copy out>. */
		if (!guest_argc && !strcmp(word, "-t"))
			gx_trace = 1;
		else if (!guest_argc && !strcmp(word, "-b"))
			browser = 1;
		else if (!guest_argc && !strcmp(word, "-w"))
			wayland = 1;
		else if (!guest_argc && !strcmp(word, "-P"))
			cdp_no_previews = 1;
		else if (!guest_argc && !strcmp(word, "-l"))
			stay_720p = 1;
		else if (!guest_argc && !strcmp(word, "-R"))
			wl_set_portrait(1);   /* in portrait from the start */
		else if (!guest_argc && !strncmp(word, "-M", 2))
			overlay_set_mode(atoi(word + 2));   /* the pad's mode from the start (overlay.h) */
		else if (!guest_argc && !strncmp(word, "-K", 2))
			game_bindings_parse(word + 2);   /* the keyboard and mouse mode's keys (keys.h) */
		else if (!guest_argc && !strncmp(word, "-Z", 2))
			zoom_percent = atoi(word + 2);
		else if (!guest_argc && !strcmp(word, "-Xs"))
			cdp_test_no_script = 1;   /* an experiment: no script given to pages */
		else if (!guest_argc && !strcmp(word, "-Xa"))
			cdp_test_no_attach = 1;   /* an experiment: no page attached at all */
		else if (!guest_argc && !strcmp(word, "-Xe"))
			cdp_test_errors = 1;   /* an experiment: the pages' errors logged */
		else if (!guest_argc && !strncmp(word, "-A", 2)) {
			int l, t, r, b;   /* -A<left>,<top>,<right>,<bottom>: the address bar */

			if (sscanf(word + 2, "%d,%d,%d,%d", &l, &t, &r, &b) == 4)
				wl_address_bar(l, t, r, b);
		}
		else if (!guest_argc && !strncmp(word, "-c", 2) && word[2])
			cpu_count = atoi(word + 2);
		else if (!guest_argc && word[0] == '@')
			root_image_name = word + 1;
		else if (!guest_argc && word[0] == '=')
			profile_name = word + 1;
		else if (!guest_argc && word[0] == '>')
			export_path = word + 1;
		else if (guest_argc < MAX_ARGS)
			guest_argv[guest_argc++] = word;
		else
			words_left_out++;
	}
	if (words_left_out)
		host_log("gx: the command has more than %d words: %d left out\n", MAX_ARGS, words_left_out);
	if (!guest_argc)
		guest_argv[guest_argc++] = "/bin/hello";
	if (browser && label[0])
		loading_on(label, strlen(label));

	/* Everything runs on created threads: on the main thread of a homebrew,
	 * threadGetSelf() is not what LKL needs it to be (see nro/source/main.c). */
	free_cores(CUR_THREAD_HANDLE);
	know_thread(envGetMainThreadHandle(), "main");
	if (R_SUCCEEDED(threadCreate(&display_thread, display, NULL, NULL, 0x8000, 0x2C, -2))) {
		free_cores(display_thread.handle);
		know_thread(display_thread.handle, "display");
		threadStart(&display_thread);
	}
	/* These two at the guest's priority, the lowest: what they do every ten
	 * seconds (asking the kernel about every block of memory, writing the
	 * log to the card) took the processor from the guest's threads for as
	 * long, and a video being played stopped for a moment each time. */
	if (R_SUCCEEDED(threadCreate(&watchdog_thread, watchdog, NULL, NULL, 0x10000, GUEST_PRIO, -2))) {
		free_cores(watchdog_thread.handle);
		threadStart(&watchdog_thread);
	}
	{
		static Thread latency_thread;

		static Thread kernel_latency_thread;

		if (R_SUCCEEDED(threadCreate(&latency_thread, latency_probe, NULL, NULL, 0x4000, GUEST_PRIO, -2))) {
			free_cores(latency_thread.handle);
			know_thread(latency_thread.handle, "latency");
			threadStart(&latency_thread);
		}
		if (R_SUCCEEDED(threadCreate(&kernel_latency_thread, kernel_latency_probe, NULL, NULL, 0x8000, GUEST_PRIO, -2))) {
			free_cores(kernel_latency_thread.handle);
			know_thread(kernel_latency_thread.handle, "kernel latency");
			threadStart(&kernel_latency_thread);
		}
	}
	if (R_SUCCEEDED(threadCreate(&probe_thread, kernel_probe, NULL, NULL, 0x10000, GUEST_PRIO, -2))) {
		free_cores(probe_thread.handle);
		know_thread(probe_thread.handle, "probe");
		threadStart(&probe_thread);
	}
	if (start_thread(run, NULL, MAIN_STACK))
		printf("gx: cannot start\n");

	/* Closed from the HOME menu (appletMainLoop() says so) or with +: the
	 * system is asked to wait for the browser to write its things down
	 * (appletLockExit(): some 15 s at most) rather than end the process
	 * at once. */
	appletLockExit();
	/* Only the HOME menu ends this (appletMainLoop() says so): no button of
	 * ours, as with any application. */
	while (appletMainLoop()) {
		if (wayland && !stay_720p)
			tv_screen();
		/* Quit, or Menu, chosen in the overlay: as from the HOME menu. */
		if (__atomic_load_n(&quit_wanted, __ATOMIC_SEQ_CST))
			break;
		svcSleepThread(16666666ULL);
	}
	if (__atomic_load_n(&quit_wanted, __ATOMIC_SEQ_CST))
		host_log("gx: the overlay asks to close%s\n", to_menu ? ", and the menu after" : "");
	else
		host_log("gx: the HOME menu asks to close\n");
	sync_log();
	/* Kernel and guest threads cannot be stopped one by one; ending the
	 * process is the only clean way out (back to the HOME menu). */
	/* A browser first: asked to close, it writes what it was keeping in
	 * memory (cookies among it) and ends by itself. */
	/* The system's patience is some 15 s in all (appletLockExit()): the
	 * browser gets 8 s to close by itself, the profile 4 s to unmount. */
	u64 exit_started = armGetSystemTick();
	s64 left_ms;

	if (wayland) {
		wl_close();
		for (int i = 0; i < 800 && !finished && !faulted && !wl_closed(); i++)
			svcSleepThread(10000000ULL);
		host_log("gx: the browser %s\n", finished ? "ended" : wl_closed() ? "closed by itself" :
			 faulted ? "stopped on a fault" : "did not close in 8 s");
		sync_log();
		svcSleepThread(200000000ULL);
	}
	leaving = 1;
	for (int i = 0; i < 400 && profile_mounted && !left; i++)
		svcSleepThread(10000000ULL);   /* four seconds at most: the kernel may be stuck */
	host_log("gx: the profile %s\n", left ? "is unmounted" : profile_mounted ? "did not unmount in 4 s" : "was not mounted");
	sync_log();
	/* What is in the files' buffers goes to the card; the files are not
	 * closed: other threads (the kernel's, the disk's) may still be in
	 * them, and a closed file under a thread is a crash with no report.
	 * Ending the process closes them. */
	/* What the kernel wrote to the profile's disk is in memory until the
	 * writer thread has put it on the card: three seconds for it. Before
	 * print_lock is taken: it logs. */
	left_ms = 14000 - (s64)(armTicksToNs(armGetSystemTick() - exit_started) / 1000000);
	profile_cache_drain(left_ms < 500 ? 500 : left_ms > 3000 ? 3000 : left_ms);
	sync_log();
	for (int i = 0; i < 100 && !mutexTryLock(&print_lock); i++)
		svcSleepThread(10000000ULL);   /* not for ever: its holder may be stuck */
	if (log_file) {
		fflush(log_file);
		fsync(fileno(log_file));
	}
	if (profile_image.file && mutexTryLock(&profile_image.lock)) {
		fflush(profile_image.file);
		fsync(fileno(profile_image.file));
	}
	/* The way an application ends, not a crash: the system is told the
	 * exit may go on, the services are closed as libnx closes them when
	 * main() returns (appletExit() among them: without it the system
	 * reports "closed because an error occurred"), and then the process
	 * ends. Not through the Homebrew Loader: the threads cannot be stopped,
	 * and would run on in whatever it loaded next. */
	/* Every other thread paused first: none is then inside a service as
	 * the services are closed. */
	for (int i = 0; i < known_count && i < MAX_KNOWN; i++)
		if (known[i].handle != threadGetCurHandle())
			svcSetThreadActivity(known[i].handle, ThreadActivity_Paused);
	for (int i = 0; i < GX_MAX_THREADS; i++)
		if (gx_tp_tab[i].guest_tp != ~0UL && gx_tp_tab[i].thread && gx_tp_tab[i].thread->host_id &&
		    gx_tp_tab[i].thread->host_id != threadGetCurHandle())
			svcSetThreadActivity((Handle)gx_tp_tab[i].thread->host_id, ThreadActivity_Paused);
	/* Back to the menu (the overlay's Menu): the program started again,
	 * as its title does it. Only a title can (a forwarder); from the
	 * album, it closes. */
	if (to_menu && (appletGetAppletType() == AppletType_Application ||
			appletGetAppletType() == AppletType_SystemApplication) &&
	    R_SUCCEEDED(appletRestartProgram(NULL, 0)))
		svcSleepThread(5000000000ULL);   /* the system ends this process meanwhile */
	appletUnlockExit();
	__appExit();
	svcExitProcess();
	return 0;
}
