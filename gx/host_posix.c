/*
 * host_posix.c - the host layer and entry point for an aarch64 Linux host
 * (qemu-user on a PC). This is the development loop: the same core is meant
 * to run on Horizon with another host layer.
 *
 * usage: gx [-t] [-n] [-b] [-o <guest file>=<host file>] <sysroot> <program> [args...]
 *   <sysroot> is a host directory copied to the root of the LKL filesystem,
 *   or an ext4 image mounted read-only as that root (what a large sysroot
 *   needs: a copy lives in memory); <program> is a path inside it.
 *   -t traces the guest's syscalls; -n gives the kernel a network (nat.c);
 *   -o <guest file>=<host file> copies a file out when the guest exits;
 *   -c <n> tells the guest it has n processors (one otherwise);
 *   -e <name>=<value> adds a variable to the guest's environment;
 *   -w is a Wayland display for a Chromium with a window (wl.c), shown and
 *   used the way -b is;
 *   -b drives a headless Chromium (cdp.c): the pictures of the page go to the
 *   directory GX_FRAMES as JPEG files, and the user is the script GX_INPUT.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/syscall.h>
#include <linux/futex.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include <lkl.h>
#include <lkl_host.h>
#include "gx.h"
#include "nat.h"
#include "cdp.h"
#include "wl.h"
#include "glwin.h"
#include "video.h"
#include "gfuse.h"

static void export_file(void);
static const char *export_spec;

/* ---------- memory ---------- */

static char *reserved;
static size_t reserved_len;
static void records_init(void);

int host_occupied_in(void *addr, size_t len, void **from, size_t *piece)
{
	(void)addr; (void)len; (void)from; (void)piece;
	return 0;   /* mmap keeps the kernel out of a reserved range */
}

/* None here, unless GX_HOLES asks for the kind the Switch has, to try them:
 * 4 GB taken out at 6 GB, and 30 GB at 40 GB. */
int host_reserved_hole(int index, void **addr, size_t *len)
{
	static const size_t holes[][2] = { { 6UL << 30, 4UL << 30 }, { 40UL << 30, 30UL << 30 } };

	if (!getenv("GX_HOLES") || index >= 2)
		return 0;
	*addr = reserved + holes[index][0];
	*len = holes[index][1];
	return 1;
}

void *host_reserve(size_t *len)
{
	/* GX_ARENA_GB makes the arena smaller, to see how a program takes a
	 * host with less address space (the Switch). */
	const char *limit = getenv("GX_ARENA_GB");
	void *p;

	if (limit && (size_t)atol(limit) << 30 < *len)
		*len = (size_t)atol(limit) << 30;
	p = mmap(NULL, *len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	reserved = p == MAP_FAILED ? NULL : p;
	reserved_len = *len;
	records_init();
	return reserved;
}

/* Linux would allow it, Horizon does not: refusing it here too keeps what
 * runs on the PC honest about what can run on the Switch. */
static int writable_and_executable(int prot)
{
	return (prot & (PROT_WRITE | PROT_EXEC)) == (PROT_WRITE | PROT_EXEC);
}

/*
 * GX_RECORDS=<MB>: the Switch's pool of that size, counted. Each committed
 * page is given a page of the pool as host_nx.c gives it (gpool.c), and the
 * records the console's kernel would keep are what GX_MEM_REPORT shows: one
 * per run of pages mapped alike by the same call, and one per run of the
 * pool's pages that one call mapped, or that are free: the kernel merges none
 * of what separate calls mapped. Memory past the pool is refused, as there.
 */
static struct gpool records_pool;
static uint32_t *records_src;   /* page of the pool + 1, per page of the arena */
static uint8_t *records_prot;
static uint32_t *records_piece, *records_pool_piece, records_calls;   /* the call that mapped it */
static size_t records_lo = SIZE_MAX, records_hi, records_peak;
static pthread_mutex_t records_lock = PTHREAD_MUTEX_INITIALIZER;

static void records_init(void)
{
	const char *mb = getenv("GX_RECORDS");
	size_t pages = reserved_len / GX_PAGE;

	if (!mb || !reserved)
		return;
	records_src = calloc(pages, sizeof(*records_src));
	records_prot = calloc(pages, 1);
	records_piece = calloc(pages, sizeof(*records_piece));
	records_pool_piece = calloc(((size_t)atol(mb) << 20) / GX_PAGE, sizeof(*records_pool_piece));
	if (!records_src || !records_prot || !records_piece || !records_pool_piece ||
	    gpool_init(&records_pool, ((size_t)atol(mb) << 20) / GX_PAGE)) {
		records_src = NULL;
		return;
	}
}

static size_t records_count(size_t *guest, size_t *heap)
{
	size_t runs = 0, pool_runs = 0;

	for (size_t p = records_lo; p < records_hi; p++)
		runs += records_src[p] && (!p || records_piece[p] != records_piece[p - 1] ||
					   records_prot[p] != records_prot[p - 1]);
	for (size_t p = 0; p < records_pool.pages; p++)
		pool_runs += !p || records_pool_piece[p] != records_pool_piece[p - 1];
	*guest = runs;
	*heap = pool_runs;
	/* GX_RECORDS_SIZES: and of what they are. */
	if (getenv("GX_RECORDS_SIZES")) {
		/* By size (pages: 1, 2-15, 16-63, 64-255, 256 and more) and protection. */
		unsigned long by[5][8] = { { 0 } };

		for (size_t p = records_lo, q; p < records_hi; p = q) {
			for (q = p + 1; q < records_hi && records_src[q] && records_piece[q] == records_piece[p] &&
					records_prot[q] == records_prot[p]; q++)
				;
			if (!records_src[p])
				continue;
			by[q - p == 1 ? 0 : q - p < 16 ? 1 : q - p < 64 ? 2 : q - p < 256 ? 3 : 4][records_prot[p] & 7]++;
		}
		for (int i = 0; i < 5; i++)
			host_log("gx:   records of %s pages: none %lu, r %lu, rw %lu, rx %lu\n",
				 (const char *[]){ "1", "2-15", "16-63", "64-255", "256+" }[i],
				 by[i][0], by[i][1], by[i][3], by[i][5]);
	}
	return runs + pool_runs;
}

static int records_commit(void *addr, size_t len, int prot)
{
	size_t first = ((char *)addr - reserved) / GX_PAGE, n = len / GX_PAGE, done = 0;

	pthread_mutex_lock(&records_lock);
	if (n > records_pool.free) {
		pthread_mutex_unlock(&records_lock);
		host_log("gx: out of guest memory (%lu KB asked, %lu KB left)\n",
			 (unsigned long)(len >> 10), (unsigned long)(records_pool.free * 4));
		return -1;
	}
	while (done < n) {
		size_t src = 0, run = gpool_take(&records_pool, n - done, &src);

		records_calls++;
		for (size_t i = 0; i < run; i++) {
			/* What the console's kernel refuses or the pool gets
			 * wrong (run 71: a page of the pool zeroed while it was
			 * still mapped): said, a few times. */
			static int said;

			if ((records_src[first + done + i] || records_pool_piece[src + i]) && said++ < 8)
				host_log("gx: records: %s at arena page %#lx (pool page %#lx)\n",
					 records_src[first + done + i] ? "commit over a mapped page"
								       : "a pool page taken while mapped",
					 (unsigned long)(first + done + i), (unsigned long)(src + i));
			records_src[first + done + i] = src + i + 1;
			records_prot[first + done + i] = prot;
			records_piece[first + done + i] = records_calls;
			records_pool_piece[src + i] = records_calls;
		}
		done += run;
	}
	if (first < records_lo)
		records_lo = first;
	if (first + n > records_hi)
		records_hi = first + n;
	pthread_mutex_unlock(&records_lock);
	return 0;
}

static void records_protect(void *addr, size_t len, int prot)
{
	size_t first = ((char *)addr - reserved) / GX_PAGE;

	memset(&records_prot[first], prot, len / GX_PAGE);
}

static void records_decommit(void *addr, size_t len)
{
	size_t first = ((char *)addr - reserved) / GX_PAGE, n = len / GX_PAGE;

	pthread_mutex_lock(&records_lock);
	for (size_t p = first; p < first + n; p++) {
		if (records_src[p]) {
			gpool_give(&records_pool, records_src[p] - 1, 1);
			records_pool_piece[records_src[p] - 1] = 0;
			records_src[p] = 0;
			records_piece[p] = 0;
		}
	}
	pthread_mutex_unlock(&records_lock);
}

int host_commit(void *addr, size_t len, int prot)
{
	if (writable_and_executable(prot))
		return -1;
	if (records_src && records_commit(addr, len, prot))
		return -1;
	return mprotect(addr, len, prot);
}

int host_protect(void *addr, size_t len, int prot)
{
	if (writable_and_executable(prot))
		return -1;
	if (records_src)
		records_protect(addr, len, prot);
	return mprotect(addr, len, prot);
}

int host_decommit(void *addr, size_t len)
{
	/* A fresh mapping drops the pages, so the next commit reads zeroes. */
	void *p = mmap(addr, len, PROT_NONE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);

	if (records_src)
		records_decommit(addr, len);
	return p == MAP_FAILED ? -1 : 0;
}

/* Linux has no need of them, but the Switch does and what runs here should
 * run there: the same size, unless GX_SHARED_CHUNK_MB says otherwise (0 gives
 * each file its own piece). */
size_t host_shared_chunk(void)
{
	const char *mb = getenv("GX_SHARED_CHUNK_MB");

	return mb ? (size_t)atol(mb) << 20 : 16UL << 20;
}

int host_shared_new(size_t len)
{
	int fd = memfd_create("gx-shared", MFD_CLOEXEC);

	if (fd >= 0 && ftruncate(fd, len)) {
		close(fd);
		fd = -1;
	}
	return fd;
}

int host_shared_map(int handle, void *addr, size_t len, int prot)
{
	return mmap(addr, len, prot, MAP_SHARED | MAP_FIXED, handle, 0) == MAP_FAILED ? -1 : 0;
}

void host_shared_unmap(int handle, void *addr, size_t len) { host_decommit(addr, len); }

void host_shared_free(int handle) { close(handle); }

void host_flush_icache(void *addr, size_t len)
{
	__builtin___clear_cache((char *)addr, (char *)addr + len);
}

/* ---------- threads ---------- */

struct start {
	void (*fn)(void *);
	void *arg;
};

/* The fault handler runs on a stack of its own: a guest's thread may fault
 * because its stack grows into pages gmem commits when first touched, and
 * the handler on that same stack would fault again. */
static void own_signal_stack(void)
{
	stack_t ss = { .ss_size = 64 << 10 };

	ss.ss_sp = malloc(ss.ss_size);
	if (ss.ss_sp)
		sigaltstack(&ss, NULL);
}

static void *thread_start(void *p)
{
	struct start s = *(struct start *)p;

	free(p);
	own_signal_stack();
	s.fn(s.arg);
	return NULL;
}

int host_thread_start(void (*fn)(void *), void *arg)
{
	struct start *s = malloc(sizeof(*s));
	pthread_attr_t attr;
	pthread_t t;
	int ret;

	s->fn = fn;
	s->arg = arg;
	pthread_attr_init(&attr);
	/* Host functions called for the guest (a GL driver) run on it too. */
	pthread_attr_setstacksize(&attr, 8 << 20);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	ret = pthread_create(&t, &attr, thread_start, s);
	pthread_attr_destroy(&attr);
	return ret;
}

void host_thread_exit(void) { pthread_exit(NULL); }
void host_yield(void) { sched_yield(); }

/* The console gives its threads priorities by name (host_nx.c); here the
 * kernel's scheduler is fair enough. */
void host_thread_named(uint64_t thread, const char *name) {}
void host_thread_scheduling(uint64_t thread, int policy) {}
void host_thread_nice(uint64_t thread, const char *name, int nice) {}
void host_work_begin(void) {}
void host_work_end(void) {}
void host_hold_begin(int turn) { (void)turn; }
/* The pool is the Switch's measure of memory (below); the PC's own heap is
 * never short. GX_PRESSURE_TEST=1 says the memory is low at every check, to
 * see what Chromium does when told. */
int host_memory_low(unsigned *pool_mb, unsigned *heap_mb)
{
	uint64_t host_free_pages(void);
	uint64_t pages = host_free_pages();

	int unlimited = pages >= (1UL << 40);   /* no pool: see host_free_pages() */

	*pool_mb = unlimited ? 0 : (unsigned)(pages >> 8);
	*heap_mb = 0;
	return getenv("GX_PRESSURE_TEST") != NULL || (!unlimited && *pool_mb < 160);
}

/* No pool here but GX_RECORDS's; GX_POOL_MB makes one up otherwise, to try
 * what a Switch runs into. */
uint64_t host_free_pages(void)
{
	static uint64_t limit = 1;

	if (records_src)
		return records_pool.free;   /* the console's pool, counted (GX_RECORDS) */
	if (limit == 1) {
		const char *mb = getenv("GX_POOL_MB");

		limit = mb ? (uint64_t)atol(mb) << 8 : 0;
	}
	if (!limit)
		return ~0UL >> 1;
	return gmem_committed_pages() < limit ? limit - gmem_committed_pages() : 0;
}
void host_hold_end(void) {}
void host_thread_call_me(const char *what) {}
void host_thread_drawing(void) {}

uint64_t host_thread_self(void) { return (uint64_t)pthread_self(); }

uint64_t host_thread_cpu_ns(uint64_t thread)
{
	struct timespec ts = { 0 };
	clockid_t clock;

	if (pthread_getcpuclockid((pthread_t)thread, &clock) || clock_gettime(clock, &ts))
		return 0;
	return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

/* A thread's pc, read by a signal sent to it: under qemu-user the handler is
 * given the guest's registers, those of the code the thread was running. */
static volatile uint64_t sampled_pc, sampled_lr;
static volatile int sampled;

static void sample_registers(int sig, siginfo_t *info, void *context)
{
	ucontext_t *uc = context;

	(void)sig;
	(void)info;
	sampled_pc = uc->uc_mcontext.pc;
	sampled_lr = uc->uc_mcontext.regs[30];
	__atomic_store_n(&sampled, 1, __ATOMIC_SEQ_CST);
}

uint64_t host_thread_pc(uint64_t thread, uint64_t *lr)
{
	static int installed;
	struct timespec ms = { 0, 1000000 };

	*lr = 0;
	if (!installed++) {
		struct sigaction sa = { 0 };

		sa.sa_sigaction = sample_registers;
		sa.sa_flags = SA_SIGINFO | SA_RESTART;
		sigaction(SIGUSR2, &sa, NULL);
	}
	__atomic_store_n(&sampled, 0, __ATOMIC_SEQ_CST);
	if (pthread_kill((pthread_t)thread, SIGUSR2))
		return 0;
	for (int i = 0; i < 200 && !__atomic_load_n(&sampled, __ATOMIC_SEQ_CST); i++)
		nanosleep(&ms, NULL);
	if (!sampled)
		return 0;
	*lr = sampled_lr;
	return sampled_pc;
}

static int profile_mounted;

void host_exit(int code)
{
	export_file();
	if (profile_mounted) {
		/* What is still in the kernel's memory goes to the image. */
		long none[6] = { 0 };

		lkl_syscall(__lkl__NR_sync, none);
	}
	fflush(NULL);
	_exit(code);
}

struct host_lock { pthread_mutex_t m; };
struct host_cond { pthread_cond_t c; };

struct host_lock *host_lock_new(void)
{
	struct host_lock *l = malloc(sizeof(*l));

	pthread_mutex_init(&l->m, NULL);
	return l;
}

void host_lock_acquire(struct host_lock *l) { pthread_mutex_lock(&l->m); }
void host_lock_release(struct host_lock *l) { pthread_mutex_unlock(&l->m); }

struct host_cond *host_cond_new(void)
{
	struct host_cond *c = malloc(sizeof(*c));
	pthread_condattr_t attr;

	pthread_condattr_init(&attr);
	pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	pthread_cond_init(&c->c, &attr);
	return c;
}

int host_cond_wait(struct host_cond *c, struct host_lock *l, int64_t ns)
{
	struct timespec ts;

	if (ns < 0)
		return pthread_cond_wait(&c->c, &l->m) ? 1 : 0;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	ts.tv_sec += ns / 1000000000LL;
	ts.tv_nsec += ns % 1000000000LL;
	if (ts.tv_nsec >= 1000000000L) {
		ts.tv_sec++;
		ts.tv_nsec -= 1000000000L;
	}
	return pthread_cond_timedwait(&c->c, &l->m, &ts) == ETIMEDOUT;
}

void host_cond_signal(struct host_cond *c) { pthread_cond_signal(&c->c); }
void host_cond_broadcast(struct host_cond *c) { pthread_cond_broadcast(&c->c); }

/* ---------- console, logging ---------- */

void host_console_write(int fd, const void *buf, size_t len)
{
	const char *p = buf;

	while (len) {
		ssize_t n = write(fd, p, len);

		if (n <= 0)
			break;
		p += n;
		len -= n;
	}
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

void host_random(void *buf, size_t len)
{
	for (size_t done = 0; done < len;) {
		ssize_t n = getrandom((char *)buf + done, len - done, 0);

		if (n > 0)
			done += n;
	}
}

/* No screen here: refreshes made up at 60 a second, on the clock. */
uint64_t host_vblank(uint64_t *when)
{
	uint64_t now = host_now_ns(), count = now / 16666667ULL;

	*when = count * 16666667ULL;
	return count;
}

/* The same thing on Linux, which the guest would have done itself. */
long host_futex_wait(uint32_t *addr, uint32_t val, int64_t ns)
{
	struct timespec ts = { ns / 1000000000LL, ns % 1000000000LL };

	if (syscall(SYS_futex, addr, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, val, ns < 0 ? NULL : &ts, NULL, 0) == 0)
		return 0;
	return errno == EAGAIN ? -GX_EAGAIN : errno == ETIMEDOUT ? -GX_ETIMEDOUT : -GX_EINTR;
}

long host_futex_wake(uint32_t *addr, int n)
{
	if (n <= 0)
		return 0;
	return syscall(SYS_futex, addr, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, n, NULL, NULL, 0) < 0 ? 0 : 0;
}

uint64_t host_now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

uint64_t host_hwcap(int which)
{
	/* HWCAP_CPUID (bit 11) would make glibc read ID registers with mrs,
	 * which only a kernel that emulates them can answer. */
	return which ? getauxval(AT_HWCAP2) : (getauxval(AT_HWCAP) & ~(1UL << 11));
}

/* ---------- host functions for the guest: EGL and GLES ---------- */

/*
 * The guest's libEGL and libGLESv2 are thunks (guest/hostlib.c) to the host's.
 * Here the host's are Mesa, without a window system: the window surface of
 * the guest becomes an off-screen buffer of the size of the Switch's screen,
 * and GX_FRAME=<file> saves each frame the guest presents as a PPM image.
 */
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#define EGL_SURFACE_TYPE 0x3033
#define EGL_PBUFFER_BIT 0x0001
#define EGL_WINDOW_BIT 0x0004
#define EGL_NONE 0x3038
#define EGL_HEIGHT 0x3056
#define EGL_WIDTH 0x3057
#define GL_RGBA 0x1908
#define GL_UNSIGNED_BYTE 0x1401
#define GL_FRAMEBUFFER 0x8D40
#define GL_FRAMEBUFFER_BINDING 0x8CA6
#define SCREEN_WIDTH 1280
#define SCREEN_HEIGHT 720

static pthread_once_t gl_once = PTHREAD_ONCE_INIT;
static void *egl_lib, *gles_lib;

static void gl_open(void)
{
	egl_lib = dlopen("libEGL.so.1", RTLD_NOW | RTLD_GLOBAL);
	gles_lib = dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_GLOBAL);
	if (!egl_lib || !gles_lib)
		fprintf(stderr, "gx: no EGL or GLES on this host (%s)\n", dlerror());
}

static void *gl_real(const char *name)
{
	void *fn = egl_lib ? dlsym(egl_lib, name) : NULL;

	return fn || !gles_lib ? fn : dlsym(gles_lib, name);
}

static void *gl_get_display(void *native)
{
	void *(*get)(unsigned, void *, const intptr_t *) = gl_real("eglGetPlatformDisplay");

	return get(EGL_PLATFORM_SURFACELESS_MESA, NULL, NULL);
}

static void *gl_get_platform_display(unsigned platform, void *native, const intptr_t *attribs)
{
	return gl_get_display(NULL);
}

/* The guest asks for configurations it can make a window with. */
static unsigned gl_choose_config(void *dpy, const int32_t *attribs, void **configs,
				 int32_t size, int32_t *count)
{
	unsigned (*choose)(void *, const int32_t *, void **, int32_t, int32_t *) =
		gl_real("eglChooseConfig");
	int32_t copy[128];
	int n = 0;

	for (; attribs && attribs[n] != EGL_NONE && n < 126; n += 2) {
		copy[n] = attribs[n];
		copy[n + 1] = attribs[n + 1];
		if (copy[n] == EGL_SURFACE_TYPE && (copy[n + 1] & EGL_WINDOW_BIT))
			copy[n + 1] = (copy[n + 1] & ~EGL_WINDOW_BIT) | EGL_PBUFFER_BIT;
	}
	copy[n] = EGL_NONE;
	return choose(dpy, copy, configs, size, count);
}

/* And when it asks what a configuration can do, one that can make an
 * off-screen buffer can make "a window", since that is what a window is here. */
static unsigned gl_get_config_attrib(void *dpy, void *config, int32_t attribute, int32_t *value)
{
	unsigned (*get)(void *, void *, int32_t, int32_t *) = gl_real("eglGetConfigAttrib");
	unsigned ret = get(dpy, config, attribute, value);

	if (ret && attribute == EGL_SURFACE_TYPE && (*value & EGL_PBUFFER_BIT))
		*value |= EGL_WINDOW_BIT;
	return ret;
}

static void save_frame(const char *path, void *dpy, void *surface);

/* The screen, for glwin.c: an off-screen buffer of its size, wl_scale times
 * the console's with GX_TV=1 (a console in its dock). */
static void *gl_screen(void *dpy, void *config)
{
	const int32_t screen[] = {
		EGL_WIDTH, (int32_t)(SCREEN_WIDTH * wl_scale + 0.5f),
		EGL_HEIGHT, (int32_t)(SCREEN_HEIGHT * wl_scale + 0.5f), EGL_NONE,
	};
	void *(*create)(void *, void *, const int32_t *) = gl_real("eglCreatePbufferSurface");

	return create(dpy, config, screen);
}

static void gl_presented(void *dpy, void *screen)
{
	const char *path = getenv("GX_FRAME");

	if (path)
		save_frame(path, dpy, screen);
}

static const struct glwin_host gl_host = { gl_real, gl_screen, gl_presented };

/* The guest's windows are glwin.c's: it puts them together on the screen, and
 * the surfaces the guest has for them are its names for that. */
static void *gl_create_window_surface(void *dpy, void *config, void *window, const void *attribs)
{
	return glwin_create(dpy, config, window);
}

static unsigned gl_make_current(void *dpy, void *draw, void *read, void *ctx)
{
	return glwin_make_current(dpy, draw, read, ctx) > 0;
}

static void *gl_get_current_surface(int32_t which)
{
	return glwin_current_surface(which);
}

static unsigned gl_surface_attrib(void *dpy, void *surface, int32_t attribute, int32_t value)
{
	unsigned (*set)(void *, void *, int32_t, int32_t) = gl_real("eglSurfaceAttrib");

	return set(dpy, glwin_surface(surface), attribute, value);
}

static unsigned gl_destroy_surface(void *dpy, void *surface)
{
	unsigned (*destroy)(void *, void *) = gl_real("eglDestroySurface");
	int done = glwin_destroy(dpy, surface);

	return done < 0 ? destroy(dpy, surface) : (unsigned)done;
}

static unsigned gl_query_surface(void *dpy, void *surface, int32_t attribute, int32_t *value)
{
	unsigned (*query)(void *, void *, int32_t, int32_t *) = gl_real("eglQuerySurface");
	int done = glwin_query(dpy, surface, attribute, value);

	return done < 0 ? query(dpy, surface, attribute, value) : (unsigned)done;
}

static void save_frame(const char *path, void *dpy, void *surface)
{
	unsigned (*query)(void *, void *, int32_t, int32_t *) = gl_real("eglQuerySurface");
	void (*get_integer)(unsigned, int32_t *) = gl_real("glGetIntegerv");
	void (*bind)(unsigned, unsigned) = gl_real("glBindFramebuffer");
	void (*read_pixels)(int32_t, int32_t, int32_t, int32_t, unsigned, unsigned, void *) =
		gl_real("glReadPixels");
	int32_t width = 0, height = 0, bound = 0;
	char tmp[1024];
	uint8_t *pixels;
	FILE *f;

	if (!query(dpy, surface, EGL_WIDTH, &width) || !query(dpy, surface, EGL_HEIGHT, &height) ||
	    width <= 0 || height <= 0 || !(pixels = malloc((size_t)width * height * 4)))
		return;
	get_integer(GL_FRAMEBUFFER_BINDING, &bound);
	bind(GL_FRAMEBUFFER, 0);
	read_pixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
	bind(GL_FRAMEBUFFER, bound);

	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	f = fopen(tmp, "wb");
	if (f) {
		fprintf(f, "P6\n%d %d\n255\n", width, height);
		for (int y = height - 1; y >= 0; y--)   /* GL rows go upwards */
			for (int x = 0; x < width; x++)
				fwrite(pixels + ((size_t)y * width + x) * 4, 1, 3, f);
		fclose(f);
		rename(tmp, path);
	}
	free(pixels);
}

/* The driver would call the guest's function from the host's side of things,
 * which cannot be done (see gx_hostcall): it gets no messages. */
static void gl_debug_message_callback(void *callback, const void *param)
{
}

static unsigned gl_swap_buffers(void *dpy, void *surface)
{
	unsigned (*swap)(void *, void *) = gl_real("eglSwapBuffers");
	int done = glwin_swap(dpy, surface);

	return done < 0 ? swap(dpy, surface) : (unsigned)done;
}

static unsigned gl_swap_buffers_with_damage(void *dpy, void *surface, const int32_t *rects, int32_t count)
{
	return gl_swap_buffers(dpy, surface);
}

/* ---------- host functions for the guest: sound ---------- */

/*
 * What the guest's libasound (guest/asound.c) plays. There is nothing to hear
 * here: the samples go to the file GX_AUDIO names, if it names one, and are
 * counted as played at the pace a sound card would play them.
 */
static pthread_mutex_t audio_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *audio_file;
static long audio_rate;
static uint64_t audio_written, audio_loud, audio_start_ns;

static long audio_queued_locked(void)
{
	uint64_t played = audio_rate ? (host_now_ns() - audio_start_ns) * audio_rate / 1000000000ULL : 0;

	if (played >= audio_written) {
		/* All of it is played: what comes next starts from now. */
		audio_start_ns = host_now_ns() - audio_written * 1000000000ULL / (audio_rate ? audio_rate : 1);
		return 0;
	}
	return audio_written - played;
}

static long gx_audio_open(long rate, long channels)
{
	const char *path = getenv("GX_AUDIO");

	if (channels != 2 || rate <= 0)
		return -1;
	pthread_mutex_lock(&audio_lock);
	audio_rate = rate;
	audio_written = 0;
	audio_start_ns = host_now_ns();
	if (path && !audio_file)
		audio_file = fopen(path, "wb");
	pthread_mutex_unlock(&audio_lock);
	fprintf(stderr, "gx: audio: %ld Hz\n", rate);
	return 0;
}

static long gx_audio_write(const int16_t *frames, long count)
{
	pthread_mutex_lock(&audio_lock);
	audio_queued_locked();
	audio_written += count;
	for (long i = 0; i < count * 2; i++)
		audio_loud += frames[i] > 256 || frames[i] < -256;
	if (audio_file)
		fwrite(frames, 4, count, audio_file);
	pthread_mutex_unlock(&audio_lock);
	return count;
}

static long gx_audio_queued(void)
{
	long queued;

	pthread_mutex_lock(&audio_lock);
	queued = audio_queued_locked();
	pthread_mutex_unlock(&audio_lock);
	return queued;
}

static void gx_audio_drop(void)
{
	pthread_mutex_lock(&audio_lock);
	audio_start_ns = host_now_ns() - audio_written * 1000000000ULL / (audio_rate ? audio_rate : 1);
	pthread_mutex_unlock(&audio_lock);
}

static void gx_audio_close(void)
{
	pthread_mutex_lock(&audio_lock);
	if (audio_file)
		fflush(audio_file);
	pthread_mutex_unlock(&audio_lock);
	fprintf(stderr, "gx: audio: closed after %lu frames, %lu samples that were not silence\n",
		(unsigned long)audio_written, (unsigned long)audio_loud);
}

static void *audio_symbol(const char *name)
{
	static const struct {
		const char *name;
		void *fn;
	} ours[] = {
		{ "gx_audio_open", gx_audio_open },   { "gx_audio_write", gx_audio_write },
		{ "gx_audio_queued", gx_audio_queued }, { "gx_audio_drop", gx_audio_drop },
		{ "gx_audio_close", gx_audio_close },
	};

	for (size_t i = 0; i < sizeof(ours) / sizeof(ours[0]); i++)
		if (!strcmp(name, ours[i].name))
			return ours[i].fn;
	return NULL;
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
		{ "eglChooseConfig", gl_choose_config },
		{ "eglGetConfigAttrib", gl_get_config_attrib },
		{ "eglCreateWindowSurface", gl_create_window_surface },
		{ "eglCreatePlatformWindowSurface", gl_create_window_surface },
		{ "eglCreatePlatformWindowSurfaceEXT", gl_create_window_surface },
		{ "eglSwapBuffers", gl_swap_buffers },
		{ "eglSwapBuffersWithDamageKHR", gl_swap_buffers_with_damage },
		{ "eglSwapBuffersWithDamageEXT", gl_swap_buffers_with_damage },
		{ "eglDestroySurface", gl_destroy_surface },
		{ "eglQuerySurface", gl_query_surface },
		{ "eglMakeCurrent", gl_make_current },
		{ "eglGetCurrentSurface", gl_get_current_surface },
		{ "eglSurfaceAttrib", gl_surface_attrib },
		{ "glDebugMessageCallback", gl_debug_message_callback },
		{ "glDebugMessageCallbackKHR", gl_debug_message_callback },
	};
	void *(*get_proc)(const char *);
	void *fn;

	if (!strncmp(name, "gx_audio_", 9))
		return audio_symbol(name);
	if (!strncmp(name, "gx_video_", 9))
		return video_symbol(name);
	if (strncmp(name, "egl", 3) && strncmp(name, "gl", 2))
		return NULL;
	pthread_once(&gl_once, gl_open);
	glwin_init(&gl_host);
	if (!egl_lib || !gles_lib)
		return NULL;
	for (size_t i = 0; i < sizeof(ours) / sizeof(ours[0]); i++)
		if (!strcmp(name, ours[i].name))
			return ours[i].fn;
	fn = gl_real(name);
	if (!fn && (get_proc = dlsym(egl_lib, "eglGetProcAddress")))
		fn = get_proc(name);
	return fn;
}

/* ---------- files out of the guest ---------- */

/* export_spec is the argument of -o: <guest file>=<host file>. */

/* The guest's files live in the kernel and die with it: this is how one of
 * them (a screenshot) gets out. */
static void export_file(void)
{
	static char buf[1 << 16];
	char guest[512];
	const char *eq = export_spec ? strchr(export_spec, '=') : NULL;
	int in, out;
	long n;

	if (!eq || (size_t)(eq - export_spec) >= sizeof(guest))
		return;
	memcpy(guest, export_spec, eq - export_spec);
	guest[eq - export_spec] = 0;
	in = lkl_sys_open(guest, LKL_O_RDONLY, 0);
	if (in < 0) {
		fprintf(stderr, "gx: the guest left no %s\n", guest);
		return;
	}
	out = open(eq + 1, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	while (out >= 0 && (n = lkl_sys_read(in, buf, sizeof(buf))) > 0)
		if (write(out, buf, n) != n)
			break;
	if (out >= 0)
		close(out);
}

/* Once, when the first page has loaded: what mapping files read (gmem.c). */
static struct ra_disk *root_ahead;   /* see root_request() */

void host_start_report(void)
{
	uint64_t bytes, ns, worst_ns, worst_len;
	unsigned calls;

	gmem_file_reads(&bytes, &ns, &calls, &worst_ns, &worst_len);
	host_log("gx: start: mapped files: %lu MB in %u reads, %lu ms (the longest %lu MB in %lu ms)\n",
		 (unsigned long)(bytes >> 20), calls, (unsigned long)(ns / 1000000),
		 (unsigned long)(worst_len >> 20), (unsigned long)(worst_ns / 1000000));
	ra_log(root_ahead);
	host_log("gx: start: the svcs found in the code in %lu ms\n", (unsigned long)(gmem_patch_ns() / 1000000));
}

/* ---------- a screen and a user for Chromium (cdp.c) ---------- */

/* There is no screen here: each picture becomes a file, which is enough to
 * see what a Switch would show. */
void host_frame(const uint8_t *jpeg, size_t len)
{
	static int count;
	const char *dir = getenv("GX_FRAMES");
	char path[1024];
	FILE *f;

	count++;
	if (count % 50 == 0 && getenv("GX_REPORT"))
		gx_report_threads();
	if (!dir)
		return;
	snprintf(path, sizeof(path), "%s/frame-%04d.jpg", dir, count);
	f = fopen(path, "wb");
	if (f) {
		fwrite(jpeg, 1, len, f);
		fclose(f);
	}
}

/* The on-screen keyboard: here it says what it was given to edit, and always
 * answers the words of GX_TEXT. */
int host_ask_text(char *text, size_t room)
{
	const char *answer = getenv("GX_TEXT");

	fprintf(stderr, "gx: keyboard asked to edit \"%s\"\n", text);
	if (!answer)
		return 0;
	snprintf(text, room, "%s", answer);
	return 1;
}

/* The same for the window of a Chromium that has one (wl.c): the pixels as
 * they are, in files a viewer opens (PPM). Not all of them: they are large;
 * but one at least every 2 s, or a dialog that is drawn a few times only
 * (an extension's "Add ...?") would never be seen. */
void host_present(const uint8_t *pixels, int width, int height, int stride)
{
	static int count;
	static uint64_t saved;
	const char *dir = getenv("GX_FRAMES");
	char path[1024];
	FILE *f;

	count++;
	if (!dir || (count > 40 && count % 20 && host_now_ns() - saved < 2000000000ULL))
		return;
	saved = host_now_ns();
	snprintf(path, sizeof(path), "%s/frame-%04d.ppm", dir, count);
	f = fopen(path, "wb");
	if (!f)
		return;
	fprintf(f, "P6\n%d %d\n255\n", width, height);
	for (int y = 0; y < height; y++) {
		const uint8_t *row = pixels + (size_t)y * stride;

		for (int x = 0; x < width; x++) {
			fputc(row[x * 4 + 2], f);
			fputc(row[x * 4 + 1], f);
			fputc(row[x * 4], f);
		}
	}
	fclose(f);
}

/*
 * The user is a script, one action per line, each with the time it happens
 * at in milliseconds after the first look:
 *   <ms> tap <x> <y> | drag <x1> <y1> <x2> <y2> | scroll <dy> | back | reload
 *   <ms> down <x> <y> | up <x> <y> (a finger held: a long press)
 *   <ms> nav <url> | text <words> | enter | quit
 *   <ms> move <x> <y> | click <x> <y> | rclick <x> <y> (the mouse: the left
 *        stick, ZL and ZR on the console)
 *   <ms> key <n> (a key by Linux's number: 103 up, 108 down) | activate (A) | edit (Y)
 */
int host_input(struct cdp_input *in)
{
	static struct cdp_input queue[16];
	static int queued, next, done;
	static FILE *script;
	static struct timespec start;
	static long due = -1;
	static char action[600];
	struct timespec now;
	long elapsed;
	int x1, y1, x2, y2;

	if (next < queued) {
		*in = queue[next++];
		return 1;
	}
	if (done)
		return 0;
	if (!script) {
		const char *path = getenv("GX_INPUT");

		script = path ? fopen(path, "r") : NULL;
		if (!script) {
			done = 1;
			return 0;
		}
		clock_gettime(CLOCK_MONOTONIC, &start);
	}
	if (due < 0) {
		char line[700];

		if (!fgets(line, sizeof(line), script)) {
			done = 1;
			return 0;
		}
		line[strcspn(line, "\r\n")] = 0;
		if (sscanf(line, "%ld %599[^\n]", &due, action) != 2) {
			due = -1;
			return 0;
		}
	}
	clock_gettime(CLOCK_MONOTONIC, &now);
	elapsed = (now.tv_sec - start.tv_sec) * 1000 + (now.tv_nsec - start.tv_nsec) / 1000000;
	if (elapsed < due)
		return 0;
	due = -1;
	queued = next = 0;
	memset(queue, 0, sizeof(queue));
	if (sscanf(action, "tap %d %d", &x1, &y1) == 2) {
		queue[queued++] = (struct cdp_input){ CDP_TOUCH_DOWN, x1, y1, "" };
		queue[queued++] = (struct cdp_input){ CDP_TOUCH_UP, x1, y1, "" };
	} else if (sscanf(action, "down %d %d", &x1, &y1) == 2) {
		queue[queued++] = (struct cdp_input){ CDP_TOUCH_DOWN, x1, y1, "" };
	} else if (sscanf(action, "up %d %d", &x1, &y1) == 2) {
		queue[queued++] = (struct cdp_input){ CDP_TOUCH_UP, x1, y1, "" };
	} else if (sscanf(action, "drag %d %d %d %d", &x1, &y1, &x2, &y2) == 4) {
		queue[queued++] = (struct cdp_input){ CDP_TOUCH_DOWN, x1, y1, "" };
		for (int i = 1; i <= 8; i++)
			queue[queued++] = (struct cdp_input){ CDP_TOUCH_MOVE, x1 + (x2 - x1) * i / 8,
							      y1 + (y2 - y1) * i / 8, "" };
		queue[queued++] = (struct cdp_input){ CDP_TOUCH_UP, x2, y2, "" };
	} else if (sscanf(action, "move %d %d", &x1, &y1) == 2) {
		queue[queued++] = (struct cdp_input){ CDP_POINTER, x1, y1, "" };
	} else if (sscanf(action, "click %d %d", &x1, &y1) == 2) {
		queue[queued++] = (struct cdp_input){ CDP_CLICK, x1, y1, "" };
	} else if (sscanf(action, "rclick %d %d", &x1, &y1) == 2) {
		queue[queued++] = (struct cdp_input){ CDP_RIGHT_CLICK, x1, y1, "" };
	} else if (sscanf(action, "scroll %d", &y1) == 1) {
		queue[queued++] = (struct cdp_input){ CDP_SCROLL, 0, y1, "" };
	} else if (!strcmp(action, "back")) {
		queue[queued++].type = CDP_BACK;
	} else if (!strcmp(action, "reload")) {
		queue[queued++].type = CDP_RELOAD;
	} else if (sscanf(action, "key %d", &x1) == 1) {
		queue[queued++] = (struct cdp_input){ CDP_KEY, x1, 0, "" };
	} else if (!strcmp(action, "activate")) {
		queue[queued++].type = CDP_ACTIVATE;
	} else if (!strcmp(action, "enter")) {
		queue[queued++].type = CDP_ENTER;
	} else if (!strcmp(action, "edit")) {
		queue[queued++].type = CDP_KEYBOARD;
	} else if (!strcmp(action, "backspace")) {
		queue[queued++].type = CDP_BACKSPACE;
	} else if (!strcmp(action, "quit")) {
		queue[queued++].type = CDP_QUIT;
	} else if (!strncmp(action, "nav ", 4) || !strncmp(action, "text ", 5)) {
		int nav = action[0] == 'n';

		queue[queued].type = nav ? CDP_NAVIGATE : CDP_TEXT;
		strncpy(queue[queued].text, action + (nav ? 4 : 5), sizeof(queue[queued].text) - 1);
		queued++;
	}
	return host_input(in);
}

/* ---------- crash report ---------- */

static void put_hex(const char *label, uint64_t v)
{
	char buf[64];
	int n = 0;

	while (label[n]) {
		buf[n] = label[n];
		n++;
	}
	for (int shift = 60; shift >= 0; shift -= 4)
		buf[n++] = "0123456789abcdef"[(v >> shift) & 15];
	buf[n++] = '\n';
	write(2, buf, n);
}

/* A read or a write, by the syndrome register the kernel leaves with the
 * context (an ESR_MAGIC record among the reserved words); a write when it is
 * not there (qemu-user may not give it). Counted for the report. */
static unsigned faults_with_esr, faults_without_esr;

static int fault_access(const ucontext_t *uc)
{
	const uint8_t *p = (const uint8_t *)uc->uc_mcontext.__reserved;
	const uint8_t *end = p + sizeof(uc->uc_mcontext.__reserved);

	while (p + 16 <= end) {
		uint32_t magic, size;
		uint64_t esr;

		memcpy(&magic, p, 4);
		memcpy(&size, p + 4, 4);
		if (!magic || size < 8)
			break;
		if (magic == 0x45535201) {   /* ESR_MAGIC */
			memcpy(&esr, p + 8, 8);
			faults_with_esr++;
			return (esr >> 26) == 0x24 && !(esr & 0x40) ? GX_FAULT_READ : GX_FAULT_WRITE;
		}
		p += size;
	}
	faults_without_esr++;
	return GX_FAULT_WRITE;
}

/* The PC's report of them: a line when the counts changed. */
static void faults_report(void)
{
	static unsigned said_with, said_without;

	if (faults_with_esr != said_with || faults_without_esr != said_without)
		host_log("gx: faults: %u with the syndrome register, %u without (taken as writes)\n",
			 faults_with_esr, faults_without_esr);
	said_with = faults_with_esr;
	said_without = faults_without_esr;
}

/* Runs on a guest thread pointer: nothing here may touch host TLS. */
static uint64_t host_main_tp;   /* the host's thread pointer of the first thread */
static pid_t host_main_tid;

/* Without the thread pointer (it may be the guest's): by the kernel's id. */
static int pthread_self_is_main(void)
{
	return (pid_t)syscall(SYS_gettid) == host_main_tid;
}

static void on_fault(int sig, siginfo_t *info, void *uctx)
{
	ucontext_t *uc = uctx;
	uint64_t pc = uc->uc_mcontext.pc, base = 0;
	int kind = gmem_describe(pc, &base);

	if (sig == SIGSEGV) {
		/* Memory that is writable or executable by turns (gmem.c)? On
		 * the host's thread pointer to find out: this may be the guest
		 * running. */
		uint64_t tp, addr = (uint64_t)info->si_addr;
		int fixed, access = addr == pc ? GX_FAULT_EXEC : fault_access(uc);

		int known = 0;

		__asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp));
		for (int i = 0; i < GX_MAX_THREADS; i++)
			if (gx_tp_tab[i].guest_tp == tp) {
				__asm__ volatile("msr tpidr_el0, %0" : : "r"(gx_tp_tab[i].thread->host_tp));
				known = 1;
			}
		/* The guest's first thread before it has said its thread pointer
		 * (ld.so sets it after its first instructions): only a page
		 * touched for the first time faults there (GX_TOUCH). */
		if (!known && tp != host_main_tp && pthread_self_is_main())
			__asm__ volatile("msr tpidr_el0, %0" : : "r"(host_main_tp));
		{
			extern uint64_t gmem_touch_fp;

			gmem_touch_fp = uc->uc_mcontext.regs[29];
		}
		fixed = gmem_fault(addr, access, pc, uc->uc_mcontext.regs[30]);
		__asm__ volatile("msr tpidr_el0, %0" : : "r"(tp));
		if (fixed)
			return;
	}
	put_hex("gx: fault, signal ", sig);
	put_hex("  address ", (uint64_t)info->si_addr);
	{
		int state = 0, access = 0;
		const char *why = gmem_fault_refused((uint64_t)info->si_addr, &state, &access);

		if (why) {
			write(2, "  refused: ", 11);
			write(2, why, strlen(why));
			put_hex(", page state ", (uint64_t)state);
		}
	}
	put_hex("  pc      ", pc);
	if (kind) {
		put_hex(kind == 2 ? "  image   " : "  arena   ", base);
		put_hex("  offset  ", pc - base);
	} else {
		write(2, "  (pc is in the host)\n", 22);
	}
	put_hex("  lr      ", uc->uc_mcontext.regs[30]);
	if (gmem_describe(uc->uc_mcontext.regs[30], &base) == 2)
		put_hex("  lr off  ", uc->uc_mcontext.regs[30] - base);
	put_hex("  sp      ", uc->uc_mcontext.sp);
	for (int i = 0; i < 9; i++)
		put_hex("  x       ", uc->uc_mcontext.regs[i]);
	{
		/* The calls that led there, by the frame records (x29), as the
		 * console's report has them; only from pages the guest has and
		 * may read (committed, readable: gmem's state 0xc1), where a
		 * load cannot fault again in here. */
		uint64_t fp = uc->uc_mcontext.regs[29];

		for (int i = 0; i < 12 && fp && !(fp & 7); i++) {
			int st = gmem_page_state(fp), st2 = gmem_page_state(fp + 8);
			uint64_t next, ret, ret_base = 0;

			if (st < 0 || st2 < 0 || (st & 0xc1) != 0xc1 || (st2 & 0xc1) != 0xc1) {
				put_hex("    (frame record not readable, page state ", (uint64_t)st);
				break;
			}
			next = ((uint64_t *)fp)[0];
			ret = ((uint64_t *)fp)[1] & 0xffffffffffffULL;   /* without its signature (PAC) */
			if (!ret)
				break;
			put_hex("    from   ", ret);
			if (gmem_describe(ret, &ret_base) == 2)
				put_hex("      off  ", ret - ret_base);
			if (next <= fp)
				break;
			fp = next;
		}
	}
	if (kind) {
		/* Who last gave up code around pc: with put_hex(), like the rest
		 * here (host_log() formats and takes a lock, and this is a
		 * signal handler on the guest's thread pointer). */
		uint64_t from, len, gpc, glr;

		if (gmem_code_given_up_last(pc, &from, &len, &gpc, &glr)) {
			put_hex("  code given up there, from ", from);
			put_hex("    length ", len);
			put_hex("    by pc  ", gpc);
			put_hex("    lr     ", glr);
		} else {
			write(2, "  no code given up there\n", 25);
		}
	}
	if (kind && export_spec) {
		/* The guest died in its own code, so the kernel is in order:
		 * back on this thread's host thread pointer, what the guest
		 * was asked to leave can still be fetched. */
		struct gx_thread *self = gx_main_thread;
		uint64_t guest_tp;

		__asm__ volatile("mrs %0, tpidr_el0" : "=r"(guest_tp));
		for (int i = 0; i < GX_MAX_THREADS; i++)
			if (gx_tp_tab[i].guest_tp == guest_tp)
				self = gx_tp_tab[i].thread;
		__asm__ volatile("msr tpidr_el0, %0" : : "r"(self->host_tp));
		export_file();
	}
	_exit(128 + sig);
}

/* ---------- sysroot import ---------- */

static int import_tree(const char *host, const char *guest)
{
	DIR *d = opendir(host);
	struct dirent *e;
	static char buf[1 << 16];

	if (!d) {
		fprintf(stderr, "gx: cannot read %s\n", host);
		return -1;
	}
	while ((e = readdir(d))) {
		char hp[1024], gp[1024];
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
			int in = open(hp, O_RDONLY);
			int out = lkl_sys_open(gp, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0755);
			ssize_t n;

			if (in < 0 || out < 0) {
				fprintf(stderr, "gx: cannot import %s (%d)\n", hp, out);
				if (in >= 0)
					close(in);
				continue;
			}
			while ((n = read(in, buf, sizeof(buf))) > 0)
				lkl_sys_write(out, buf, n);
			close(in);
			lkl_sys_close(out);
		}
	}
	closedir(d);
	return 0;
}

/* ---------- network ---------- */

/* The first IPv4 resolver of the host, for the NAT to forward DNS to. */
static uint32_t host_resolver(void)
{
	FILE *f = fopen("/etc/resolv.conf", "r");
	struct in_addr addr = { 0 };
	char line[256], text[64];

	while (f && fgets(line, sizeof(line), f))
		if (sscanf(line, "nameserver %63s", text) == 1 && inet_aton(text, &addr))
			break;
	if (f)
		fclose(f);
	return addr.s_addr ? addr.s_addr : inet_addr("8.8.8.8");
}

/* The device has to exist before the kernel starts. */
static int net_add(void)
{
	uint8_t mac[6];
	struct lkl_netdev *nd = nat_create(host_resolver(), 0, mac);
	struct lkl_netdev_args args = { .mac = mac };
	int id = nd ? lkl_netdev_add(nd, &args) : -1;

	if (id < 0)
		fprintf(stderr, "gx: cannot add the network device (%d)\n", id);
	return id;
}

static int net_up(int id)
{
	int ifindex = lkl_netdev_get_ifindex(id);
	int ret;

	lkl_if_up(1); /* lo */
	if (ifindex < 0)
		return ifindex;
	ret = lkl_if_up(ifindex);
	if (!ret)
		ret = lkl_if_set_ipv4(ifindex, htonl(NAT_GUEST), NAT_PREFIX);
	if (!ret)
		ret = lkl_set_ipv4_gateway(htonl(NAT_GATEWAY));
	return ret;
}

/* ---------- the root filesystem ---------- */

static struct lkl_disk root_disk;

/* The root's image read ahead (readahead.c), as on the console: the same
 * code tried here first. GX_NO_READAHEAD=1: LKL's own reading. */
static long root_read_at(void *handle, uint64_t off, void *buf, uint64_t len)
{
	uint64_t done = 0;

	while (done < len) {
		ssize_t n = pread(root_disk.fd, (char *)buf + done, len - done, off + done);

		if (n < 0)
			return -errno;
		if (!n)
			break;
		done += n;
	}
	return done;
}

static int root_capacity(struct lkl_disk disk, unsigned long long *res)
{
	struct stat st;

	if (fstat(disk.fd, &st))
		return -1;
	*res = st.st_size;
	return 0;
}

static int root_request(struct lkl_disk disk, struct lkl_blk_req *req)
{
	uint64_t off = req->sector * 512;

	if (req->type == LKL_DEV_BLK_TYPE_FLUSH || req->type == LKL_DEV_BLK_TYPE_FLUSH_OUT)
		return LKL_DEV_BLK_STATUS_OK;
	if (req->type != LKL_DEV_BLK_TYPE_READ)
		return LKL_DEV_BLK_STATUS_UNSUP;
	for (int i = 0; i < req->count; i++) {
		if (ra_read(root_ahead, off, req->buf[i].iov_base, req->buf[i].iov_len))
			return LKL_DEV_BLK_STATUS_IOERR;
		off += req->buf[i].iov_len;
	}
	return LKL_DEV_BLK_STATUS_OK;
}

static struct lkl_dev_blk_ops root_ops = { .get_capacity = root_capacity, .request = root_request };

/* -p <image>: an ext4 image that is the guest's /root, where what a program
 * keeps from one run to the next goes (a browser's profile). Read and
 * written, unlike the root. */
static struct lkl_disk profile_disk;
static const char *profile_path;

/* A browser leaves these in its profile to say it is running, and takes them
 * away when it ends as it should; here it never does, it is ended. */
static void unlock_profile(void)
{
	lkl_sys_unlink("/root/profile/SingletonLock");
	lkl_sys_unlink("/root/profile/SingletonCookie");
	lkl_sys_unlink("/root/profile/SingletonSocket");
}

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

/* GX_MEM_REPORT=<seconds>: the guest's memory in the log every so often, and
 * what this process holds of the machine's (with qemu-user, its own too). */
static void *report_memory(void *arg)
{
	unsigned seconds = (unsigned)(long)arg;

	for (;;) {
		long pages = 0, resident = 0;
		FILE *f = fopen("/proc/self/statm", "r");

		sleep(seconds);
		if (f) {
			if (fscanf(f, "%ld %ld", &pages, &resident) != 2)
				resident = 0;
			fclose(f);
		}
		host_log("gx: process: %ld MB resident\n", resident * (sysconf(_SC_PAGESIZE) >> 10) >> 10);
		gfuse_report();
		/* And the threads: where each is, for a browser that has stopped
		 * drawing (the report with the pictures never comes then). */
		gx_report_threads();
		if (records_src) {
			size_t guest, heap, all;

			pthread_mutex_lock(&records_lock);
			all = records_count(&guest, &heap);
			if (all > records_peak)
				records_peak = all;
			host_log("gx: kernel records, as on the Switch: %lu (%lu guest, %lu heap), %lu at most; "
				 "%lu MB of the pool free\n", (unsigned long)all, (unsigned long)guest,
				 (unsigned long)heap, (unsigned long)records_peak,
				 (unsigned long)(records_pool.free >> 8));
			pthread_mutex_unlock(&records_lock);
		}
		gmem_report();
		faults_report();
		gx_report_kernel_memory();
		gx_report_threads();
	}
	return NULL;
}

/*
 * The PC's time zone ("TZ=Europe/Rome"): TZ if it names a zone, or where
 * /etc/localtime points. 0 without one: the guest is in UTC then.
 */
static int host_time_zone(char *tz, size_t size)
{
	char link[256] = "";
	const char *name = getenv("TZ"), *zone;

	if (name && *name == ':')
		name++;
	if (!name || !*name) {
		ssize_t n = readlink("/etc/localtime", link, sizeof(link) - 1);

		if (n <= 0)
			return 0;
		link[n] = 0;
		zone = strstr(link, "zoneinfo/");
		if (!zone)
			return 0;
		name = zone + 9;
	}
	for (const char *c = name; *c; c++)
		if (!isalnum((unsigned char)*c) && !strchr("/_+-", *c))
			return 0;
	snprintf(tz, size, "TZ=%s", name);
	return 1;
}

int main(int argc, char **argv)
{
	static char *guest_env[32] = {
		"PATH=/bin:/usr/bin", "HOME=/root", "LD_LIBRARY_PATH=/lib", "TMPDIR=/tmp",
		"PULSE_SERVER=unix:/run/no-pulseaudio",   /* see host_nx.c */
	};
	int env_count = 5;
	struct sigaction sa = { 0 };

	gx_started_ns = host_now_ns();
	struct stat root;
	int disk_id = -1, profile_id = -1;
	int arg = 1, net = 0, net_id = -1, browser = 0, wayland = 0, cpu_count = 0, zoom_percent = 0, ret;

	for (; arg < argc && argv[arg][0] == '-'; arg++) {
		if (!strcmp(argv[arg], "-t"))
			gx_trace = 1;
		else if (!strcmp(argv[arg], "-n"))
			net = 1;
		else if (!strcmp(argv[arg], "-b"))
			browser = 1;
		else if (!strcmp(argv[arg], "-w"))
			wayland = 1;
		else if (!strcmp(argv[arg], "-P"))
			cdp_no_previews = 1;
		else if (!strncmp(argv[arg], "-Z", 2))
			zoom_percent = atoi(argv[arg] + 2);
		else if (!strcmp(argv[arg], "-p") && arg + 1 < argc)
			profile_path = argv[++arg];
		else if (!strcmp(argv[arg], "-A") && arg + 1 < argc) {
			int l, t, r, b;

			if (sscanf(argv[++arg], "%d,%d,%d,%d", &l, &t, &r, &b) == 4)
				wl_address_bar(l, t, r, b);
		}
		else if (!strcmp(argv[arg], "-e") && arg + 1 < argc && env_count < 31)
			guest_env[env_count++] = argv[++arg];
		else if (!strcmp(argv[arg], "-c") && arg + 1 < argc)
			cpu_count = atoi(argv[++arg]);
		else if (!strcmp(argv[arg], "-o") && arg + 1 < argc)
			export_spec = argv[++arg];
		else
			break;
	}
	if (argc < arg + 2 || argv[arg][0] == '-') {
		fprintf(stderr, "usage: gx [-t] [-n] [-b] [-o <guest file>=<host file>] <sysroot> <program> [args...]\n");
		return 2;
	}
	/* The PC's time zone, as the console's is given (console_time_zone()
	 * in host_nx.c), unless -e gave one. */
	{
		static char tz[96];
		int given = 0;

		for (int i = 0; i < env_count; i++)
			given |= !strncmp(guest_env[i], "TZ=", 3);
		if (!given && env_count < 31 && host_time_zone(tz, sizeof(tz)))
			guest_env[env_count++] = tz;
	}

	if (stat(argv[arg], &root)) {
		fprintf(stderr, "gx: cannot read %s\n", argv[arg]);
		return 1;
	}
	if (getenv("GX_MEM_REPORT")) {
		pthread_t reporter;

		pthread_create(&reporter, NULL, report_memory, (void *)(long)atoi(getenv("GX_MEM_REPORT")));
	}
	ret = lkl_init(&lkl_host_ops);
	if (!ret && net && (net_id = net_add()) < 0)
		return 1;
	if (!ret && S_ISREG(root.st_mode)) {
		root_disk.fd = open(argv[arg], O_RDONLY);
		if (root_disk.fd >= 0 && !getenv("GX_NO_READAHEAD") &&
		    (root_ahead = ra_new(root_read_at, NULL)))
			root_disk.ops = &root_ops;
		disk_id = root_disk.fd < 0 ? -1 : lkl_disk_add(&root_disk);
		if (disk_id < 0) {
			fprintf(stderr, "gx: cannot use %s as a disk (%d)\n", argv[arg], disk_id);
			return 1;
		}
	}
	if (!ret && profile_path) {
		profile_disk.fd = open(profile_path, O_RDWR);
		profile_id = profile_disk.fd < 0 ? -1 : lkl_disk_add(&profile_disk);
		if (profile_id < 0)
			fprintf(stderr, "gx: cannot use %s as a disk: nothing will be kept\n", profile_path);
	}
	if (!ret)
		ret = lkl_start_kernel("mem=512M loglevel=0");
	if (!ret)
		gx_mark("the kernel runs");
	if (ret) {
		fprintf(stderr, "gx: the kernel did not start (%d)\n", ret);
		return 1;
	}
	/* The kernel has no clock to read the date from and starts in 1970,
	 * which no TLS certificate survives. */
	{
		struct timespec now;
		struct __lkl__kernel_timespec kts;
		long params[6] = { LKL_CLOCK_REALTIME, (long)&kts };

		clock_gettime(CLOCK_REALTIME, &now);
		kts.tv_sec = now.tv_sec;
		kts.tv_nsec = now.tv_nsec;
		ret = lkl_syscall(__lkl__NR_clock_settime, params);
		if (ret)
			fprintf(stderr, "gx: cannot set the kernel clock (%s)\n", lkl_strerror(ret));
	}
	if (net && (ret = net_up(net_id))) {
		fprintf(stderr, "gx: cannot configure the network (%s)\n", lkl_strerror(ret));
		return 1;
	}
	if (disk_id >= 0) {
		char mnt[64];

		/* Packed (squashfs, see build-chromium.sh) or not. */
		ret = lkl_mount_dev(disk_id, 0, "squashfs", LKL_MS_RDONLY, NULL, mnt, sizeof(mnt));
		if (ret)
			ret = lkl_mount_dev(disk_id, 0, "ext4", LKL_MS_RDONLY, NULL, mnt, sizeof(mnt));
		if (!ret && profile_id >= 0) {
			/* Before the root is the root: its /root is where the
			 * profile goes, and the device's name cannot be made on a
			 * root that is read-only. */
			static const char node[] = "/gx-profile-disk";
			char target[96];
			uint32_t dev = 0;
			int err = lkl_get_virtio_blkdev(profile_id, 0, &dev);

			snprintf(target, sizeof(target), "%s/root", mnt);
			if (!err)
				err = lkl_sys_mknod(node, LKL_S_IFBLK | 0600, dev);
			if (!err)
				err = lkl_sys_mount((char *)node, target, "ext4", 0, NULL);
			if (err)
				fprintf(stderr, "gx: cannot mount %s (%s): nothing will be kept\n",
					profile_path, lkl_strerror(err));
			profile_mounted = !err;
		}
		if (!ret)
			ret = lkl_sys_chroot(mnt);
		if (!ret)
			ret = lkl_sys_chdir("/");
		if (ret) {
			fprintf(stderr, "gx: cannot mount %s (%s)\n", argv[arg], lkl_strerror(ret));
			return 1;
		}
	} else if (import_tree(argv[arg], "")) {
		return 1;
	}
	populate_root();
	for (int i = arg + 1; i < argc; i++)
		if (!strncmp(argv[i], "--app=", 6))
			cdp_app_url = argv[i] + 6;
	if (profile_mounted)
		unlock_profile();
	if (browser && profile_mounted)
		cdp_zoom_profile(zoom_percent);
	/* The browser's downloads, extensions and temporary files in the
	 * folder GX_SD names, if it does: the card's on the console. */
	if (browser && profile_mounted && getenv("GX_SD") && getenv("GX_SD")[0] &&
	    !gfuse_browser_folders(getenv("GX_SD")))
		guest_env[3] = "TMPDIR=" GFUSE_TMPDIR;
	else if (browser && profile_mounted)
		gfuse_browser_folders_off();
	if (cpu_count)
		gx_set_cpus(cpu_count);
	/* Descriptors 0-2 are the host console; keep the kernel from handing
	 * those numbers out. */
	for (int i = 0; i < 3; i++)
		lkl_sys_open("/tmp/.stdio", LKL_O_RDWR | LKL_O_CREAT, 0644);

	if (gmem_init()) {
		fprintf(stderr, "gx: cannot reserve the guest address space\n");
		return 1;
	}
	/* The pipe first: it wants the descriptors Chromium knows it by. */
	if (browser && cdp_start(wayland)) {
		fprintf(stderr, "gx: cannot set up the pipe to Chromium\n");
		return 1;
	}
	/* GX_TV=1: as a console in its dock, 1920 x 1080 (wl.h). */
	if (wayland && getenv("GX_TV"))
		wl_set_screen(1920, 1080);
	if (wayland && wl_start()) {
		fprintf(stderr, "gx: cannot open the Wayland display\n");
		return 1;
	}
	__asm__ volatile("mrs %0, tpidr_el0" : "=r"(host_main_tp));
	host_main_tid = (pid_t)syscall(SYS_gettid);
	own_signal_stack();
	gx_diag = getenv("GX_DIAG") || getenv("GX_MEM_REPORT");
	sa.sa_sigaction = on_fault;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGILL, &sa, NULL);
	sigaction(SIGTRAP, &sa, NULL);

	fflush(NULL);
	gx_mark("the program starts");
	gx_exec(argv[arg + 1], argc - arg - 1, argv + arg + 1, guest_env);
	return 1;
}
