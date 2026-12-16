/*
 * gsys.c - what a guest syscall becomes.
 *
 * Memory, threads, futexes and process exit are handled here, because LKL has
 * no MMU, no user processes and is built without futexes. Everything else
 * (files, pipes, sockets, time) goes to the kernel through lkl_syscall().
 */
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <lkl.h>
#include "gx.h"
#include "cdp.h"


#define CLONE_VM 0x100
#define CLONE_THREAD 0x10000
#define CLONE_SETTLS 0x80000
#define CLONE_PARENT_SETTID 0x100000
#define CLONE_CHILD_CLEARTID 0x200000
#define CLONE_CHILD_SETTID 0x1000000

#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_REQUEUE 3
#define FUTEX_CMP_REQUEUE 4
#define FUTEX_WAIT_BITSET 9
#define FUTEX_WAKE_BITSET 10
#define FUTEX_CLOCK_REALTIME 256

struct gx_tp_slot gx_tp_tab[GX_MAX_THREADS] = {
	[0 ... GX_MAX_THREADS - 1] = { ~0UL, NULL },
};
struct gx_thread *gx_main_thread;
int gx_trace;
int gx_diag;
uint64_t gx_started_ns;
volatile int gx_first_page_loaded;

__attribute__((weak)) void host_start_report(void)
{
}

void gx_mark(const char *what)
{
	uint64_t ms = (host_now_ns() - gx_started_ns) / 1000000;

	host_log("gx: start: %s at %lu.%lu s\n", what, (unsigned long)(ms / 1000), (unsigned long)(ms / 100 % 10));
}

static int cpus = 1;

/* Programs size their thread pools on this. The kernel has one processor of
 * its own, so what it shows in /sys is covered with what we want read there;
 * the threads are the host's to schedule either way. */
void gx_set_cpus(int count)
{
	static const char dir[] = "/sys/devices/system/cpu";
	static const char *const files[] = { "online", "possible", "present" };
	char path[64], range[16];
	int len = 0;

	if (count < 1 || count > 64 || lkl_sys_mount("tmpfs", (char *)dir, "tmpfs", 0, NULL))
		return;
	cpus = count;
	range[len++] = '0';
	if (count > 1) {
		range[len++] = '-';
		if (count > 10)
			range[len++] = '0' + (count - 1) / 10;
		range[len++] = '0' + (count - 1) % 10;
	}
	range[len++] = '\n';
	for (int i = 0; i < 3; i++) {
		int fd;

		strcpy(path, dir);
		strcat(path, "/");
		strcat(path, files[i]);
		fd = lkl_sys_open(path, LKL_O_WRONLY | LKL_O_CREAT, 0444);
		if (fd >= 0) {
			lkl_sys_write(fd, range, len);
			lkl_sys_close(fd);
		}
	}
	for (int i = 0; i < count; i++) {
		int at;

		strcpy(path, dir);
		strcat(path, "/cpu");
		at = strlen(path);
		if (i >= 10)
			path[at++] = '0' + i / 10;
		path[at++] = '0' + i % 10;
		path[at] = 0;
		lkl_sys_mkdir(path, 0555);
	}
}

static struct gx_thread threads[GX_MAX_THREADS];
static uint64_t threads_first_seen;   /* when the first guest thread came: for the first table */
static int thread_used[GX_MAX_THREADS];
static int next_tid = 101;
static int live_threads = 1;
static struct host_lock *big_lock;
static struct host_lock *long_file_lock;   /* the long file calls, below */

static void lock(void)
{
	if (!big_lock) {
		/* Still single-threaded the first time: clone() takes it first. */
		big_lock = host_lock_new();
		long_file_lock = host_lock_new();
	}
	host_lock_acquire(big_lock);
}

static void unlock(void) { host_lock_release(big_lock); }

/* ---------- futexes ---------- */

struct waiter {
	uint32_t *addr;
	uint32_t bitset;
	int woken;
	struct host_cond *cond;
	struct waiter *next;
};
static struct waiter *waiters;

/*
 * clock_gettime() without the kernel. Linux programs read the clock all the
 * time (Chromium, tens of thousands of times a second) because it costs them
 * nothing there: the kernel answers in the program's own memory, without a
 * syscall. Here every syscall is a real one and they all take turns on the
 * one processor the kernel has. The kernel's clocks are the host's clock plus
 * a constant, measured once per clock.
 */
#define CLOCKS 12

static int64_t clock_offset[CLOCKS];
static int clock_known[CLOCKS];

static long fast_clock_gettime(long id, struct lkl_timespec *ts)
{
	uint64_t ns;

	if (id == 3 /* CLOCK_THREAD_CPUTIME_ID */) {
		ns = host_thread_cpu_ns(host_thread_self());
	} else if (id == 0 || id == 1 || (id >= 4 && id <= 7) /* real, monotonic, coarse, boot */) {
		if (!__atomic_load_n(&clock_known[id], __ATOMIC_ACQUIRE)) {
			struct lkl_timespec kernel;
			long params[6] = { id, (long)&kernel };
			uint64_t before = host_now_ns();
			long ret = lkl_syscall(__lkl__NR_clock_gettime, params);

			if (ret)
				return ret;
			/* Against the middle of the time the question took. */
			clock_offset[id] = (int64_t)kernel.tv_sec * 1000000000LL + kernel.tv_nsec -
					   (int64_t)(before + (host_now_ns() - before) / 2);
			__atomic_store_n(&clock_known[id], 1, __ATOMIC_RELEASE);
		}
		ns = host_now_ns() + clock_offset[id];
	} else {
		return 1;   /* the kernel's to answer */
	}
	ts->tv_sec = ns / 1000000000ULL;
	ts->tv_nsec = ns % 1000000000ULL;
	return 0;
}

static int64_t timeout_ns(const struct lkl_timespec *ts, int absolute, int clock)
{
	int64_t ns;

	if (!ts)
		return -1;
	ns = (int64_t)ts->tv_sec * 1000000000LL + ts->tv_nsec;
	if (absolute) {
		/* The deadline is on the clock the guest reads. */
		struct lkl_timespec now;

		if (fast_clock_gettime(clock, &now) == 0)
			ns -= (int64_t)now.tv_sec * 1000000000LL + now.tv_nsec;
	}
	return ns < 0 ? 0 : ns;
}

/*
 * The host's kernel does them where it can (host_futex_wait/wake: Horizon's
 * address arbiter, Linux's futex): keyed by address, no lock of ours.
 * The list below, under big_lock, was what they went through before, and
 * on the console it was a hitch of its own: Horizon hands a mutex over to
 * the thread it wakes, so after every futex_wake and every condvar signal
 * big_lock belonged to a thread not yet running, and at the guest's
 * priority on three full cores that is up to a rotation of 10 ms per
 * runnable thread (run 55: 35-80 ms). Every thread doing anything with a
 * futex meanwhile waited for it: the whole browser, one convoy per wake.
 * A bitset other than "any" is not told apart (nothing here uses one), a
 * requeue wakes the ones it would have moved: they go back to sleep on the
 * other address by themselves.
 */
static int host_futexes = -1;   /* -1: not asked yet */

static int host_has_futexes(void)
{
	if (host_futexes < 0) {
		uint32_t probe = 1;

		host_futexes = host_futex_wake(&probe, 0) != -GX_ENOSYS;
	}
	return host_futexes;
}

static long futex_wait(struct gx_thread *self, uint32_t *addr, uint32_t val, int64_t ns,
		       uint32_t bitset)
{
	struct waiter w = { addr, bitset, 0, NULL, NULL }, **p;
	long ret = 0;

	if (host_has_futexes()) {
		static int said;

		if (bitset != ~0u && !said++)
			host_log("gx: futex: a wait with a bitset of %#x is taken as any\n", bitset);
		return host_futex_wait(addr, val, ns);
	}
	lock();
	if (__atomic_load_n(addr, __ATOMIC_SEQ_CST) != val) {
		unlock();
		return -GX_EAGAIN;
	}
	if (!self->cond)
		self->cond = host_cond_new();
	w.cond = self->cond;
	w.next = waiters;
	waiters = &w;
	while (!w.woken) {
		if (host_cond_wait(w.cond, big_lock, ns)) {
			ret = w.woken ? 0 : -GX_ETIMEDOUT;
			break;
		}
	}
	for (p = &waiters; *p; p = &(*p)->next) {
		if (*p == &w) {
			*p = w.next;
			break;
		}
	}
	unlock();
	return ret;
}

/* Wakes up to n waiters on addr and moves up to n2 of the others to addr2. */
static long futex_wake(uint32_t *addr, int n, uint32_t bitset, uint32_t *addr2, int n2)
{
	long count = 0;

	if (host_has_futexes()) {
		static int said;

		if ((bitset != ~0u || addr2) && !said++)
			host_log("gx: futex: a wake with a bitset of %#x%s is taken as plain\n", bitset,
				 addr2 ? " and a requeue" : "");
		if (addr2 && n2 > 0 && n < 0x7fffffff - n2)
			n += n2;
		return host_futex_wake(addr, n);
	}
	lock();
	for (struct waiter *w = waiters; w; w = w->next) {
		if (w->addr != addr || w->woken || !(w->bitset & bitset))
			continue;
		if (count < n) {
			w->woken = 1;
			host_cond_signal(w->cond);
			count++;
		} else if (addr2 && n2 > 0) {
			w->addr = addr2;
			n2--;
			count++;
		}
	}
	unlock();
	return count;
}

static long do_futex(struct gx_frame *f, struct gx_thread *self)
{
	uint32_t *addr = (uint32_t *)f->x[0];
	int op = (int)f->x[1], cmd = op & 0x7f;
	uint32_t val = (uint32_t)f->x[2];
	int clock = (op & FUTEX_CLOCK_REALTIME) ? 0 : 1;

	switch (cmd) {
	case FUTEX_WAIT:
		return futex_wait(self, addr, val, timeout_ns((void *)f->x[3], 0, clock), ~0u);
	case FUTEX_WAIT_BITSET:
		return futex_wait(self, addr, val, timeout_ns((void *)f->x[3], 1, clock),
				  (uint32_t)f->x[5]);
	case FUTEX_WAKE:
		return futex_wake(addr, (int)val, ~0u, NULL, 0);
	case FUTEX_WAKE_BITSET:
		return futex_wake(addr, (int)val, (uint32_t)f->x[5], NULL, 0);
	case FUTEX_CMP_REQUEUE:
		if (__atomic_load_n(addr, __ATOMIC_SEQ_CST) != (uint32_t)f->x[5])
			return -GX_EAGAIN;
		/* fall through */
	case FUTEX_REQUEUE:
		return futex_wake(addr, (int)val, ~0u, (uint32_t *)f->x[4], (int)f->x[3]);
	}
	return -GX_ENOSYS;
}

/* ---------- threads ---------- */

static void thread_main(void *arg)
{
	struct gx_thread *t = arg;

	gx_enter_frame(t->start, t);
}

static long do_clone(struct gx_frame *f)
{
	uint64_t flags = f->x[0], stack = f->x[1], tls = f->x[3];
	int *ptid = (int *)f->x[2], *ctid = (int *)f->x[4];
	struct gx_thread *t = NULL;
	struct gx_frame *child;
	int slot = -1;

	if (!(flags & CLONE_VM) || !(flags & CLONE_THREAD) || !stack) {
		host_log("gx: clone(%#lx) asks for a process, which is not supported\n",
			 (unsigned long)flags);
		return -GX_ENOSYS;
	}
	lock();
	for (int i = 0; i < GX_MAX_THREADS; i++) {
		if (!thread_used[i]) {
			thread_used[i] = 1;
			if (!threads_first_seen)
				threads_first_seen = host_now_ns();
			t = &threads[i];
			slot = i;
			break;
		}
	}
	if (!t) {
		unlock();
		return -GX_EAGAIN;
	}
	t->clear_tid = NULL;
	t->stack_lo = t->stack_top = t->stack_ready = 0;   /* a slot of a thread that went */
	t->fault_retried = 0;
	t->nr = -1;
	t->host_id = 0;
	t->name[0] = 0;
	t->syscalls = t->reported_syscalls = t->reported_cpu_ns = 0;
	/* And what gmem.c counts, or the report's differences go negative
	 * (run 156: "18446744073709546032 turns"). */
	t->lock_wait_ns = t->turn_ns = t->turns = t->turn_worst_ns = 0;
	t->reported_lock_wait_ns = t->reported_turn_ns = t->reported_turns = 0;
	t->tid = next_tid++;
	live_threads++;
	unlock();

	/* The child resumes after the same svc as its parent: its frame is a copy
	 * of the parent's, placed under the two words the exit veneer pops. */
	stack &= ~15UL;
	memcpy((void *)(stack - 16), (uint8_t *)f + GX_FRAME_SIZE, 16);
	child = (struct gx_frame *)(stack - 16 - GX_FRAME_SIZE);
	memcpy(child, f, GX_FRAME_SIZE);
	child->result = 0;
	if (flags & CLONE_SETTLS)
		child->gtp = tls;
	t->start = child;
	if (flags & CLONE_PARENT_SETTID)
		*ptid = t->tid;
	if (flags & CLONE_CHILD_SETTID)
		*ctid = t->tid;
	if (flags & CLONE_CHILD_CLEARTID)
		t->clear_tid = ctid;
	gx_tp_tab[slot].thread = t;
	__atomic_store_n(&gx_tp_tab[slot].guest_tp, child->gtp, __ATOMIC_SEQ_CST);

	if (host_thread_start(thread_main, t)) {
		lock();
		gx_tp_tab[slot].guest_tp = ~0UL;
		thread_used[slot] = 0;
		live_threads--;
		unlock();
		return -GX_EAGAIN;
	}
	return t->tid;
}

static void do_exit_thread(struct gx_thread *t, int code)
{
	int last;

	if (t->clear_tid) {
		*t->clear_tid = 0;
		futex_wake((uint32_t *)t->clear_tid, 1, ~0u, NULL, 0);
	}
	lock();
	last = --live_threads == 0;
	if (t != gx_main_thread) {
		int slot = t - threads;

		gx_tp_tab[slot].guest_tp = ~0UL;
		thread_used[slot] = 0;
	}
	unlock();
	if (last)
		host_exit(code);
	host_thread_exit();
}

/* ---------- everything else ---------- */

static long translate_open_flags(long af)
{
	long lf = af & 03;

	if (af & 0100) lf |= 0100;        /* O_CREAT */
	if (af & 0200) lf |= 0200;        /* O_EXCL */
	if (af & 0400) lf |= 0400;        /* O_NOCTTY */
	if (af & 01000) lf |= 01000;      /* O_TRUNC */
	if (af & 02000) lf |= 02000;      /* O_APPEND */
	if (af & 04000) lf |= 04000;      /* O_NONBLOCK */
	if (af & 040000) lf |= 0200000;   /* O_DIRECTORY */
	if (af & 0100000) lf |= 0400000;  /* O_NOFOLLOW */
	if (af & 0200000) lf |= 040000;   /* O_DIRECT */
	if (af & 0400000) lf |= 0100000;  /* O_LARGEFILE */
	if (af & 02000000) lf |= 02000000; /* O_CLOEXEC */
	if (af & 010000000) lf |= 010000000; /* O_PATH */
	return lf;
}

struct gx_iovec { void *base; uint64_t len; };

static void hostcall_missing(void)
{
	host_log("gx: the guest called a host function that the host does not have\n");
	host_exit(127);
}

/* /proc/self/maps, /proc/<pid>/maps or /proc/self/task/<tid>/maps: all the
 * same here, there being one process. */
static int is_maps_path(const char *path)
{
	const char *p = path;

	if (strncmp(p, "/proc/", 6))
		return 0;
	p += 6;
	if (!strncmp(p, "self", 4))
		p += 4;
	else if (*p >= '0' && *p <= '9')
		while (*p >= '0' && *p <= '9')
			p++;
	else
		return 0;
	if (!strncmp(p, "/task/", 6)) {
		p += 6;
		if (*p < '0' || *p > '9')
			return 0;
		while (*p >= '0' && *p <= '9')
			p++;
	}
	return !strcmp(p, "/maps");
}

/* An unlinked file of the memory filesystem with the guest's memory map in it
 * (gmem_maps_text()), open for reading from the start. -1 if it cannot be. */
static long open_maps(void)
{
	static int serial;
	char name[48], *text = NULL;
	long fd, len, done = 0;

	snprintf(name, sizeof(name), "/tmp/.gx-maps.%d", __atomic_add_fetch(&serial, 1, __ATOMIC_RELAXED));
	fd = lkl_sys_open(name, LKL_O_RDWR | LKL_O_CREAT | LKL_O_EXCL | LKL_O_CLOEXEC, 0600);
	if (fd < 0)
		return -1;
	lkl_sys_unlink(name);
	len = gmem_maps_text(&text);
	while (len > 0 && done < len) {
		long n = lkl_sys_write(fd, text + done, len - done);

		if (n <= 0)
			break;
		done += n;
	}
	free(text);
	if (len < 0 || done < len || lkl_sys_lseek(fd, 0, 0) != 0) {
		lkl_sys_close(fd);
		return -1;
	}
	return fd;
}

/* A line of the guest's that says nothing new, every few seconds: Chromium's
 * complaints that there is no D-Bus, and that its memory dumps cannot count
 * resident pages (some 450 of the 470 lines it wrote in run 108). Kept with
 * gx_diag. The rest of what it writes goes to the log as it is. */
static int guest_noise(const char *buf, size_t len)
{
	static const char *const noise[] = {
		"dbus/bus.cc", "dbus/object_proxy.cc", "process_memory_dump.cc", "font_unique_name_lookup",
	};
	size_t n = len < 160 ? len : 160;

	if (gx_diag)
		return 0;
	for (size_t i = 0; i < sizeof(noise) / sizeof(noise[0]); i++) {
		size_t k = strlen(noise[i]);

		for (size_t at = 0; at + k <= n; at++)
			if (buf[at] == noise[i][0] && !memcmp(buf + at, noise[i], k))
				return 1;
	}
	return 0;
}


static long dispatch(struct gx_frame *f, struct gx_thread *self)
{
	long nr = f->x[8];
	long params[6] = { f->x[0], f->x[1], f->x[2], f->x[3], f->x[4], f->x[5] };
	int fd = (int)f->x[0];

	/* The kernel has no MMU to stop it at memory the guest cannot use, and
	 * programs do probe memory with these (Chromium reads into a page it
	 * made read-only). */
	switch (nr) {
	case 63: case 67: case 207:        /* read, pread64, recvfrom */
		if (!gmem_accessible(f->x[1], f->x[2], 1))
			return -GX_EFAULT;
		break;
	case 64: case 68: case 206:        /* write, pwrite64, sendto */
		if (!gmem_accessible(f->x[1], f->x[2], 0))
			return -GX_EFAULT;
		break;
	case 261:                          /* prlimit64: the old limit */
		if (f->x[3] && !gmem_accessible(f->x[3], 16, 1))
			return -GX_EFAULT;
		break;
	case 113: {                        /* clock_gettime */
		long ret;

		if (!gmem_accessible(f->x[1], 16, 1))
			return -GX_EFAULT;
		ret = fast_clock_gettime(f->x[0], (struct lkl_timespec *)f->x[1]);
		if (ret <= 0)
			return ret;
		break;
	}
	case 169: {                        /* gettimeofday: the same clock, in microseconds */
		struct lkl_timespec now;
		int64_t *tv = (int64_t *)f->x[0];

		/* Run 76: 10,000-26,000 a 10 s, 150-570 ms of the kernel's one
		 * processor at 1 GHz. The browser asks for the time zone too
		 * (run 77, which still went to the kernel): the kernel's is
		 * UTC, minutes west 0 and no daylight saving, never set here. */
		int32_t *tz = (int32_t *)f->x[1];

		if ((tv && !gmem_accessible(f->x[0], 16, 1)) || (tz && !gmem_accessible(f->x[1], 8, 1)) ||
		    fast_clock_gettime(0, &now))
			break;
		if (tv) {
			tv[0] = now.tv_sec;
			tv[1] = now.tv_nsec / 1000;
		}
		if (tz)
			tz[0] = tz[1] = 0;
		return 0;
	}
	case 114:                          /* clock_settime: the constants are no more */
		memset(clock_known, 0, sizeof(clock_known));
		break;
	}

	switch (nr) {
	case 222: {
		long ret = gmem_mmap(f->x[0], f->x[1], (int)f->x[2], (int)f->x[3], (int)f->x[4], f->x[5], f);
		static int said;

		/* A program that is refused memory seldom says so before it
		 * stops: the first few refusals are worth a line. (Not those of
		 * hundreds of gigabytes of addresses: a browser tries sizes.) */
		if (ret < 0 && ret > -4096 && ret != -19 && f->x[1] < (1UL << 30) && said < 12 && ++said)
			host_log("gx: mmap of %lu KB (protection %d, flags %#x, file %d) refused: %ld\n",
				 (unsigned long)(f->x[1] >> 10), (int)f->x[2], (int)f->x[3], (int)f->x[4], ret);
		return ret;
	}
	case 215: return gmem_munmap(f->x[0], f->x[1], f);
	case 226: return gmem_mprotect(f->x[0], f->x[1], (int)f->x[2]);
	case 214: return gmem_brk(f->x[0]);
	case 216: return -GX_ENOMEM;       /* mremap: glibc falls back to malloc+copy */
	case 233: return gmem_madvise(f->x[0], f->x[1], (int)f->x[2], f);
	case 232:
		/* mincore: which pages are in memory, for Chromium's measures of
		 * itself (CountResidentBytes), which logged an error at each one
		 * without it: 119 lines on the card while a video played (14
		 * December 2026). gx never puts a page out of memory, so as far
		 * as it knows every one is in. */
		if (f->x[0] & 4095)
			return -GX_EINVAL;
		memset((void *)f->x[2], 1, (f->x[1] + 4095) >> 12);
		return 0;
	case 160: {
		/* uname: the kernel is LKL, whose machine is "lkl", and the
		 * guest's programs run on an arm64 processor. Chromium took
		 * "lkl" for an unknown 32-bit one and told every site so (its
		 * client hints: architecture "", bitness "32", 16 December
		 * 2026). The machine is the fifth of the structure's six
		 * fields of 65 bytes. */
		long ret = lkl_syscall(nr, params);

		if (!ret)
			strcpy((char *)f->x[0] + 4 * 65, "aarch64");
		return ret;
	}

	case GX_SYS_HOST_SYMBOL: {
		void *fn = host_symbol((const char *)f->x[0]);

		if (!fn && gx_trace)
			host_log("gx: no host function %s\n", (const char *)f->x[0]);
		return (long)fn;
	}
	case GX_SYS_HOSTCALL:
		return f->x[0] ? (long)hostcall_missing : (long)gx_hostcall;

	case 220: return do_clone(f);
	case 435: return -GX_ENOSYS;       /* clone3: glibc falls back to clone */
	case 98:  return do_futex(f, self);
	case 93:  do_exit_thread(self, (int)f->x[0]); return 0;
	case 94:
		if (gx_trace) {
			gmem_report();
			gx_report_kernel_memory();
		}
		host_exit((int)f->x[0]);
		return 0;
	case 96:  self->clear_tid = (int *)f->x[0]; return self->tid;
	case 178: return self->tid;        /* gettid */
	case 172: return 100;              /* getpid */
	case 173: return 1;                /* getppid */
	case 99:  return 0;                /* set_robust_list */
	case 293: return -GX_ENOSYS;       /* rseq */
	case 124: host_yield(); return 0;  /* sched_yield */
	/* The kernel does not know the guest's threads by the ids they have
	 * here: scheduling is the host's business. */
	case 118: case 119: case 122:      /* sched_setparam, _setscheduler, _setaffinity */
		return 0;
	case 120: return 0;                /* sched_getscheduler: SCHED_OTHER */
	case 121:                          /* sched_getparam */
		*(int *)f->x[1] = 0;
		return 0;
	case 123:                          /* sched_getaffinity */
		if (f->x[1] < 8)
			return -GX_EINVAL;
		*(uint64_t *)f->x[2] = cpus >= 64 ? ~0UL : (1UL << cpus) - 1;
		return 8;

	case 134:                          /* rt_sigaction */
	case 135:                          /* rt_sigprocmask */
	case 132:                          /* sigaltstack */
		return 0;
	case 129: case 130: case 131:      /* kill, tkill, tgkill */
		host_log("gx: the guest raised signal %ld\n",
			 nr == 131 ? (long)f->x[2] : (long)f->x[1]);
		host_exit(128 + (int)(nr == 131 ? f->x[2] : f->x[1]));
		return 0;

	case 78:                           /* readlinkat */
		if (!strcmp((const char *)f->x[1], "/proc/self/exe")) {
			size_t len = strlen(gx_exe_path);

			if (len > f->x[3])
				len = f->x[3];
			memcpy((void *)f->x[2], gx_exe_path, len);
			return len;
		}
		break;
	case 279: {                        /* memfd_create */
		/* The kernel has none without an MMU: an unlinked file of the
		 * memory filesystem is the same thing. */
		static int serial;
		char path[64] = "/dev/shm/gx-memfd-";
		int n = __atomic_add_fetch(&serial, 1, __ATOMIC_SEQ_CST), at = strlen(path);
		long mfd;

		if (f->x[1] & ~0x1fUL)     /* programs test for memfd with bad flags */
			return -GX_EINVAL;
		for (int digit = 100000000; digit; digit /= 10)
			path[at++] = '0' + n / digit % 10;
		path[at] = 0;
		mfd = lkl_sys_open(path, LKL_O_RDWR | LKL_O_CREAT | LKL_O_EXCL |
				   ((f->x[1] & 1) ? LKL_O_CLOEXEC : 0), 0600);
		if (mfd >= 0)
			lkl_sys_unlink(path);
		return mfd;
	}
	case 46: {                         /* ftruncate */
		/* The memory filesystem of a kernel without an MMU wants one
		 * block of memory for a file that grows from nothing: it
		 * refuses large ones, and fills the others for nothing when
		 * the file is shared memory, which lives in gmem.c. Growing
		 * the file by a write of its last byte does neither. */
		struct lkl_stat st;
		long ret;

		if ((long)f->x[1] > 0 && !lkl_sys_fstat(fd, &st) && !st.st_size &&
		    (st.st_mode & LKL_S_IFMT) == LKL_S_IFREG && gmem_in_memory_fs(fd) &&
		    lkl_sys_pwrite64(fd, "", 1, f->x[1] - 1) == 1)
			return 0;
		ret = lkl_syscall(nr, params);

		if ((ret == -27 /* EFBIG */ || ret == -GX_ENOMEM) && (long)f->x[1] > 0 &&
		    lkl_sys_pwrite64(fd, "", 1, f->x[1] - 1) == 1)
			ret = 0;
		if (ret < 0) {
			static int said;

			if (said < 12 && ++said)
				host_log("gx: a file could not be made %lu KB long: %ld\n",
					 (unsigned long)(f->x[1] >> 10), ret);
		}
		return ret;
	}
	case 25:                           /* fcntl */
		if (f->x[1] == 1033 /* F_ADD_SEALS */ || f->x[1] == 1034 /* F_GET_SEALS */)
			return 0;              /* only memfd has seals */
		break;

	case 278:                          /* getrandom */
		/* From the host: the kernel has no source of entropy of its own
		 * and would make callers wait for some. */
		host_random((void *)f->x[0], f->x[1]);
		return f->x[1];

	case 179: {                        /* sysinfo */
		/* The RAM: what the guest holds and can still be given (the
		 * pool, and what the host's heap could lend it), not the
		 * kernel's own few hundred MB. Chromium sizes by it, V8 its JS
		 * heap among others (about half of it: run 92 died at the 272 MB
		 * that 512 MB gave), unless --enable-low-end-device-mode, which
		 * makes it 512 MB whatever is said here. A host without a pool
		 * leaves it alone. */
		uint64_t free_pages = host_free_pages();
		long ret;

		if (!gmem_accessible(f->x[0], 112, 1))
			return -GX_EFAULT;
		ret = lkl_syscall(nr, params);
		if (!ret && free_pages < (1UL << 40)) {
			uint64_t *info = (uint64_t *)f->x[0];
			uint32_t unit = *(uint32_t *)(f->x[0] + 104);   /* mem_unit */

			if (!unit)
				unit = 1;
			info[4] = (gmem_committed_pages() + free_pages) * GX_PAGE / unit;   /* totalram */
			info[5] = free_pages * GX_PAGE / unit;                               /* freeram */
		}
		return ret;
	}

	case 261:                          /* prlimit64 */
		if (f->x[1] == 3 /* RLIMIT_STACK */ && !f->x[2] && f->x[3]) {
			uint64_t *lim = (uint64_t *)f->x[3];

			/* Also the default size of thread stacks, which have to be
			 * committed in full on a host that cannot do it lazily. */
			lim[0] = 2UL << 20;
			lim[1] = ~0UL;
			return 0;
		}
		break;

	case 64:                           /* write */
		if (fd == 1 || fd == 2) {
			if (!guest_noise((const char *)f->x[1], f->x[2]))
				host_console_write(fd, (void *)f->x[1], f->x[2]);
			return f->x[2];
		}
		break;
	case 66:                           /* writev */
		if (fd == 1 || fd == 2) {
			struct gx_iovec *iov = (struct gx_iovec *)f->x[1];
			long total = 0;

			for (int i = 0; i < (int)f->x[2]; i++) {
				if (!guest_noise(iov[i].base, iov[i].len))
					host_console_write(fd, iov[i].base, iov[i].len);
				total += iov[i].len;
			}
			return total;
		}
		break;
	case 80:                           /* fstat */
		if (fd >= 0 && fd <= 2) {
			memset((void *)f->x[1], 0, 128);
			*(uint32_t *)(f->x[1] + 16) = 0020000 | 0666; /* a tty */
			return 0;
		}
		break;
	case 79:                           /* newfstatat with AT_EMPTY_PATH */
		if (fd >= 0 && fd <= 2 && (f->x[3] & 0x1000)) {
			memset((void *)f->x[2], 0, 128);
			*(uint32_t *)(f->x[2] + 16) = 0020000 | 0666;
			return 0;
		}
		break;
	case 29:                           /* ioctl */
		if (fd >= 0 && fd <= 2)
			return f->x[1] == 0x5401 /* TCGETS */ ? -GX_ENOTTY : 0;
		break;
	case 57:                           /* close */
		if (fd >= 0 && fd <= 2)
			return 0;
		gmem_fd_closed(fd);
		break;
	case 56: {                         /* openat */
		const char *path = (const char *)params[1];
		long opened;

		/* /proc/self/maps: the kernel knows nothing of the guest's
		 * memory, so gx writes what it would say (gmem.c) into an
		 * unlinked file of the memory filesystem and gives that. */
		if (path && is_maps_path(path) && (opened = open_maps()) >= 0)
			return opened;
		params[2] = translate_open_flags(params[2]);
		opened = lkl_syscall(nr, params);
		if (opened >= 0 && path) {
			gmem_fd_path(opened, path);
			/* Widevine checks its own code and has to find it as it
			 * was: its svcs are left alone (gmem.c), and on the console
			 * the exception handler takes them to their veneers
			 * (nx/exception.S). */
			if (strstr(path, "libwidevinecdm.so") || strstr(path, "libgx-unpatched.so"))
				gmem_leave_unpatched(opened);
		}
		return opened;
	}
	}
	return lkl_syscall(nr, params);
}

static uint64_t syscall_count;

static uint64_t reported_at;

/* One line per thread that did something since the last report: how much of
 * a processor it used, how many syscalls it made, and where it is now. */
static void report_thread(struct gx_thread *t, uint64_t elapsed)
{
	uint64_t cpu = t->host_id ? host_thread_cpu_ns(t->host_id) : 0;
	uint64_t used = cpu - t->reported_cpu_ns, calls = t->syscalls - t->reported_syscalls;
	long nr = t->nr;

	t->reported_cpu_ns = cpu;
	t->reported_syscalls = t->syscalls;
	if (elapsed && used * 100 / elapsed < 1 && !calls)
		return;
	host_log("  [%d] %-15s %3lu%% of a processor, %6lu syscalls, now in ", t->tid,
		 t->name[0] ? t->name : "-", elapsed ? (unsigned long)(used * 100 / elapsed) : 0,
		 (unsigned long)calls);
	if (nr < 0) {
		uint64_t pc = 0, lr = 0, base = 0;

		/* A thread that spends its time there: where. */
		if (t->host_id && elapsed && used * 2 > elapsed)
			pc = host_thread_pc(t->host_id, &lr);
		if (!pc)
			host_log("its own code\n");
		else if (gmem_describe(pc, &base) == 2)
			host_log("its own code at %#lx (image at %#lx, offset %#lx), lr %#lx\n",
				 (unsigned long)pc, (unsigned long)base, (unsigned long)(pc - base),
				 (unsigned long)lr);
		else
			host_log("its own code at %#lx, lr %#lx\n", (unsigned long)pc, (unsigned long)lr);
	}
	else
		host_log("syscall %ld(%#lx, %#lx, %#lx)\n", nr, (unsigned long)t->args[0],
			 (unsigned long)t->args[1], (unsigned long)t->args[2]);
	if (gx_diag && nr >= 0) {
		/* Who called, for a thread that waits. */
		char line[400];

		if (gx_callers(t->guest_fp, 10, line, sizeof(line)))
			host_log("       called from (offsets in their image):%s\n", line);
	}
}

/* Who called, by the guest's frame records from fp on (up to depth), from
 * pages the guest has and may read: " <offset in its image>..." in out. */
size_t gx_callers(uint64_t fp, int depth, char *out, size_t room)
{
	size_t used = 0;

	out[0] = 0;
	for (int i = 0; i < depth && fp && !(fp & 7); i++) {
		int st = gmem_page_state(fp), st2 = gmem_page_state(fp + 8);
		uint64_t ret, base = 0;

		if (st < 0 || st2 < 0 || (st & 0xc1) != 0xc1 || (st2 & 0xc1) != 0xc1)
			break;
		ret = ((const uint64_t *)fp)[1] & 0xffffffffffffULL;   /* without its signature (PAC) */
		if (!ret || used + 24 > room)
			break;
		used += snprintf(out + used, room - used, " %#lx",
				 (unsigned long)(gmem_describe(ret, &base) == 2 ? ret - base : ret));
		if (((const uint64_t *)fp)[0] <= fp)
			break;
		fp = ((const uint64_t *)fp)[0];
	}
	return used;
}

/*
 * The kernel's random numbers seeded from the host's, with the credit that
 * makes them ready. Unseeded, the first read of /dev/urandom (the browser's,
 * of 4 bytes, right after its window) makes the kernel gather the jitter of
 * its own timer for some, in a loop around its scheduler that holds the
 * kernel's one processor: 10 s of the start on the console in runs 140-145,
 * 0.7 s in run 142 when other interrupts had brought enough by then.
 */
static void say_random_bits(const char *when)
{
	char text[16] = "?";
	int fd = lkl_sys_open("/proc/sys/kernel/random/entropy_avail", LKL_O_RDONLY, 0);
	long n = fd < 0 ? -1 : lkl_sys_read(fd, text, sizeof(text) - 1);

	if (fd >= 0)
		lkl_sys_close(fd);
	text[n > 0 ? n : 1] = 0;
	host_log("gx: the kernel's random bits %s seeding: %s", when, text);
}

void gx_seed_kernel_random(void)
{
	struct {
		int entropy_count;   /* bits */
		int buf_size;        /* bytes */
		uint8_t buf[64];
	} seed;
	int fd;
	long ret;

	if (gx_diag || getenv("GX_DIAG"))   /* the bench says it later */
		say_random_bits("before");
	fd = lkl_sys_open("/dev/random", LKL_O_WRONLY, 0);

	seed.entropy_count = sizeof(seed.buf) * 8;
	seed.buf_size = sizeof(seed.buf);
	host_random(seed.buf, sizeof(seed.buf));
	ret = fd < 0 ? fd : lkl_sys_ioctl(fd, 0x40085203 /* RNDADDENTROPY */, (long)&seed);
	if (fd >= 0)
		lkl_sys_close(fd);
	memset(&seed, 0, sizeof(seed));
	if (ret < 0)
		host_log("gx: the kernel's random numbers are not seeded (%ld)\n", ret);
	if (gx_diag || getenv("GX_DIAG"))
		say_random_bits("after");
}

void gx_report_kernel_memory(void)
{
	static const char *const wanted[] = { "MemTotal", "MemFree", "Cached", "Unevictable", "Slab", "Shmem" };
	char text[2048], line[160] = "gx: kernel memory:";
	long free_kb = 0, cached_kb = 0;
	int fd = lkl_sys_open("/proc/meminfo", LKL_O_RDONLY, 0);
	long n = fd < 0 ? -1 : lkl_sys_read(fd, text, sizeof(text) - 1);

	if (fd >= 0)
		lkl_sys_close(fd);
	if (n <= 0)
		return;
	text[n] = 0;
	for (unsigned i = 0; i < sizeof(wanted) / sizeof(wanted[0]); i++) {
		const char *at = text;
		size_t len = strlen(wanted[i]);

		/* The line that starts with the name: "Cached:      1234 kB". */
		while (at && (strncmp(at, wanted[i], len) || at[len] != ':')) {
			at = strchr(at, '\n');
			if (at)
				at++;
		}
		if (at) {
			long kb = 0;

			for (at += len + 1; *at == ' '; at++)
				;
			for (; *at >= '0' && *at <= '9'; at++)
				kb = kb * 10 + *at - '0';
			if (i == 1)
				free_kb = kb;
			else if (i == 2)
				cached_kb = kb;
			if (strlen(line) < sizeof(line) - 40) {
				char *end = line + strlen(line);
				char digits[16];
				int d = 0;

				*end++ = ' ';
				strcpy(end, wanted[i]);
				end += len;
				*end++ = ' ';
				kb >>= 10;
				do
					digits[d++] = '0' + kb % 10;
				while (kb /= 10);
				while (d)
					*end++ = digits[--d];
				strcpy(end, " MB,");
			}
		}
	}
	line[strlen(line) - 1] = '\n';
	if (gx_diag)
		host_log("%s", line);
	/* The kernel keeps what it read of files in its memory, all of it it
	 * can. It was told to let go whenever less than 160 MB was free, so
	 * that what needs a piece of some size (shared memory, a socket's
	 * buffer) found one: but the browser's program is faulted in through
	 * that cache, a page at a time, and dropped it was read from the card
	 * again at every fault, the kernel held for each read (run 42: the
	 * first minute of a video stuttered on sys67). Now only when the
	 * kernel is nearly out, and the kernel is given room for the program
	 * (host_nx.c, KERNEL_ARGS). */
	if (free_kb < (48 << 10) && cached_kb > (32 << 10)) {
		static int said;
		int drop = lkl_sys_open("/proc/sys/vm/drop_caches", LKL_O_WRONLY, 0);

		if (drop >= 0) {
			lkl_sys_write(drop, "1\n", 2);
			lkl_sys_close(drop);
		} else if (!said++) {
			host_log("gx: the kernel cannot be told to drop what it cached (%d)\n", drop);
		}
	}
	/* And how many tasks it has, its own threads and the guest's: each of
	 * its own is a thread of the host, which may have few to give. The
	 * fourth word of /proc/loadavg is "running/all". */
	fd = lkl_sys_open("/proc/loadavg", LKL_O_RDONLY, 0);
	n = fd < 0 ? -1 : lkl_sys_read(fd, text, sizeof(text) - 1);
	if (fd >= 0)
		lkl_sys_close(fd);
	if (n > 0) {
		const char *slash;

		text[n] = 0;
		slash = strchr(text, '/');
		if (slash)
			if (gx_diag)
				host_log("gx: kernel tasks: %ld\n", strtol(slash + 1, NULL, 10));
	}
	/* GX_KERNEL_THREADS: which of them are its own (no command line). */
	if (getenv("GX_KERNEL_THREADS")) {
		int err;
		struct lkl_dir *dir = lkl_opendir("/proc", &err);
		struct lkl_linux_dirent64 *e;
		char names[1024] = "";
		int count = 0;

		while (dir && (e = lkl_readdir(dir))) {
			char path[64], comm[32];

			if (e->d_name[0] < '0' || e->d_name[0] > '9')
				continue;
			snprintf(path, sizeof(path), "/proc/%s/cmdline", e->d_name);
			fd = lkl_sys_open(path, LKL_O_RDONLY, 0);
			n = fd < 0 ? -1 : lkl_sys_read(fd, text, 1);
			if (fd >= 0)
				lkl_sys_close(fd);
			if (n != 0)
				continue;
			snprintf(path, sizeof(path), "/proc/%s/comm", e->d_name);
			fd = lkl_sys_open(path, LKL_O_RDONLY, 0);
			n = fd < 0 ? -1 : lkl_sys_read(fd, comm, sizeof(comm) - 1);
			if (fd >= 0)
				lkl_sys_close(fd);
			if (n <= 0)
				continue;
			comm[n - 1] = 0;
			count++;
			if (strlen(names) + strlen(comm) + 3 < sizeof(names)) {
				strcat(names, " ");
				strcat(names, comm);
			}
		}
		if (dir)
			lkl_closedir(dir);
		host_log("gx: the kernel's own threads (%d):%s\n", count, names);
	}
}

#define LONGEST_CALLS 512
static uint64_t longest_call_ns[LONGEST_CALLS];

/* The calls on files that took longest, and which file: run 43 kept the
 * kernel's cache and the browser's program in it, and pread still held the
 * kernel 30-40 ms at a time through the first minute of a video. */
#define LONG_FILE_CALLS 4
#define LONG_FILE_CALL_NS 10000000ULL
static struct long_file_call {
	uint64_t took;
	long nr, len;
	int fd;
	char path[96];
} long_file_calls[LONG_FILE_CALLS];

static int is_file_call(long nr)
{
	return nr == 56 || nr == 63 || nr == 64 || nr == 67 || nr == 68 || nr == 82 ||
	       nr == 83 || nr == 79 || nr == 48 || nr == 61 || nr == 35 || nr == 38;
}

static void note_file_call(struct gx_thread *self, long nr, uint64_t took)
{
	char path[256] = "";
	int slot = 0;

	if (!long_file_lock)
		return;
	for (int i = 1; i < LONG_FILE_CALLS; i++)
		if (long_file_calls[i].took < long_file_calls[slot].took)
			slot = i;
	if (took <= long_file_calls[slot].took)
		return;
	/* The path: from the call itself when it names one, from the
	 * kernel's table otherwise. */
	if (nr == 56 || nr == 79 || nr == 48 || nr == 35 || nr == 38) {
		if (self->args[1])
			strncpy(path, (const char *)self->args[1], sizeof(path) - 1);
	} else {
		char link[32];
		long n;

		snprintf(link, sizeof(link), "/proc/self/fd/%d", (int)self->args[0]);
		n = lkl_sys_readlinkat(LKL_AT_FDCWD, link, path, sizeof(path) - 1);
		if (n > 0)
			path[n] = 0;
		else
			snprintf(path, sizeof(path), "fd %d (%ld)", (int)self->args[0], n);
		/* A pipe or a socket waits by nature: not a file call. */
		if (n > 0 && path[0] != '/')
			return;
	}
	host_lock_acquire(long_file_lock);
	slot = 0;
	for (int i = 1; i < LONG_FILE_CALLS; i++)
		if (long_file_calls[i].took < long_file_calls[slot].took)
			slot = i;
	if (took > long_file_calls[slot].took) {
		struct long_file_call *c = &long_file_calls[slot];
		size_t len = strlen(path);

		c->took = took;
		c->nr = nr;
		c->fd = (int)self->args[0];
		c->len = (nr == 63 || nr == 64 || nr == 67 || nr == 68) ? (long)self->args[2] : 0;
		/* The end of a long path: the name is what tells. */
		if (len >= sizeof(c->path))
			snprintf(c->path, sizeof(c->path), "...%s", path + len - (sizeof(c->path) - 4));
		else
			strcpy(c->path, path);
	}
	host_lock_release(long_file_lock);
}

static void report_file_calls(void)
{
	if (!long_file_lock)
		return;
	host_lock_acquire(long_file_lock);
	for (int i = 0; i < LONG_FILE_CALLS; i++) {
		struct long_file_call *c = &long_file_calls[i];

		if (!c->took)
			continue;
		if (c->len)
			host_log("gx: kernel: a long file call: sys%ld %lu ms, %ld KB of %s\n", c->nr,
				 (unsigned long)(c->took / 1000000), c->len >> 10, c->path);
		else
			host_log("gx: kernel: a long file call: sys%ld %lu ms, %s\n", c->nr,
				 (unsigned long)(c->took / 1000000), c->path);
	}
	memset(long_file_calls, 0, sizeof(long_file_calls));
	host_lock_release(long_file_lock);
}

/* The five kinds of call that held the kernel longest since the last report. */
void gx_report_calls(void)
{
	char text[200] = "";
	size_t used = 0;

	for (int n = 0; n < 5; n++) {
		long best = -1;

		for (long nr = 0; nr < LONGEST_CALLS; nr++)
			if (longest_call_ns[nr] > 2000000ULL && (best < 0 || longest_call_ns[nr] > longest_call_ns[best]))
				best = nr;
		if (best < 0)
			break;
		used += snprintf(text + used, sizeof(text) - used, " sys%ld %lu ms", best,
				 (unsigned long)(longest_call_ns[best] / 1000000));
		longest_call_ns[best] = 0;
		if (used >= sizeof(text) - 1)
			break;
	}
	memset(longest_call_ns, 0, sizeof(longest_call_ns));
	if (text[0])
		host_log("gx: kernel: the longest calls:%s\n", text);
	report_file_calls();
}

/*
 * Tells the browser that the session is ending, as SIGTERM would: Chromium's
 * handler only writes the signal's number into a pipe, which its thread
 * "CrShutdownDetector" reads, and it then saves what it must (preferences,
 * cookies, "exited cleanly") and ends at once (chrome::SessionEnding()),
 * without taking itself apart. Its own way of closing does not get that far
 * in one process: it stops on a CHECK or a freed record of the extensions'
 * (run 139: what the user changed in the last seconds was lost, an extension
 * removed came back). gx delivers no signals; it writes into the pipe. The
 * pipe's other end is found by its name in /proc/self/fd. Returns 0 if told.
 */
int gx_end_session(void)
{
	char want[64], link[64], path[32];
	int sig = 15, read_fd = -1;

	for (int i = 0; i < GX_MAX_THREADS && read_fd < 0; i++)
		if (thread_used[i] && !strncmp(threads[i].name, "CrShutdownDetec", 15) && threads[i].nr == 63)
			read_fd = (int)threads[i].args[0];
	if (read_fd < 0)
		return -1;
	snprintf(path, sizeof(path), "/proc/self/fd/%d", read_fd);
	long n = lkl_sys_readlink(path, want, sizeof(want) - 1);

	if (n <= 0)
		return -1;
	want[n] = 0;
	for (int fd = 0; fd < 1024; fd++) {
		if (fd == read_fd)
			continue;
		snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
		n = lkl_sys_readlink(path, link, sizeof(link) - 1);
		if (n <= 0)
			continue;
		link[n] = 0;
		if (strcmp(link, want) || (lkl_sys_fcntl(fd, LKL_F_GETFL, 0) & LKL_O_ACCMODE) != LKL_O_WRONLY)
			continue;
		cdp_session_ends();   /* no window opened again from now on */
		if (lkl_sys_write(fd, (char *)&sig, sizeof(sig)) != sizeof(sig))
			return -1;
		host_log("gx: the browser is told that the session ends (SIGTERM, fd %d)\n", fd);
		return 0;
	}
	return -1;
}

void gx_report_threads(void)
{
	/* The first table: since the first thread. */
	uint64_t now = host_now_ns(), elapsed = reported_at ? now - reported_at : now - threads_first_seen;

	reported_at = now;
	host_log("gx: %lu syscalls so far, %d threads; the busy ones:\n",
		 (unsigned long)__atomic_load_n(&syscall_count, __ATOMIC_RELAXED), live_threads);
	if (gx_main_thread)
		report_thread(gx_main_thread, elapsed);
	for (int i = 0; i < GX_MAX_THREADS; i++)
		if (thread_used[i])
			report_thread(&threads[i], elapsed);
}

static uint8_t said_enosys[512];
static int unpatched_logged;

long gx_do_syscall(struct gx_frame *f)
{
	struct gx_thread *self = (struct gx_thread *)f->ctx;
	long ret;

	/* The frame is on the guest's stack: its address is the thread's sp. */
	gmem_stack_syscall((uint64_t)f, self);
	for (int i = 0; i < 4; i++)
		self->args[i] = f->x[i];
	self->nr = f->x[8];
	/* tramp.S keeps x29 past the frame (736 + 56 bytes in). */
	self->guest_fp = *(const uint64_t *)((const char *)f + 792);
	self->syscalls++;
	if (!self->host_id)
		self->host_id = host_thread_self();
	if (f->x[8] == 167 && f->x[0] == 15 /* prctl(PR_SET_NAME) */ && f->x[1]) {
		strncpy(self->name, (const char *)f->x[1], sizeof(self->name) - 1);
		self->name[sizeof(self->name) - 1] = 0;
		host_thread_named(self->host_id, self->name);
	}
	if (f->x[8] == 119 && (f->x[0] == 0 || (int)f->x[0] == self->tid))   /* sched_setscheduler, itself */
		host_thread_scheduling(self->host_id, (int)f->x[1]);
	if (f->x[8] == 140 && f->x[0] == 0) {   /* setpriority(PRIO_PROCESS, a thread or 0, nice) */
		struct gx_thread *t = f->x[1] == 0 || (int)f->x[1] == self->tid ? self : NULL;

		for (int i = 0; !t && i < GX_MAX_THREADS; i++)
			if (thread_used[i] && threads[i].tid == (int)f->x[1])
				t = &threads[i];
		if (!t && gx_main_thread && gx_main_thread->tid == (int)f->x[1])
			t = gx_main_thread;
		if (t && t->host_id)
			host_thread_nice(t->host_id, t->name, (int)f->x[2]);
	}
	__atomic_add_fetch(&syscall_count, 1, __ATOMIC_RELAXED);
	{
		/* How long the longest call of each kind took, for the report:
		 * what holds the kernel (its one processor) holds everyone.
		 * Calls that wait by nature (futex, poll, sleeps, receives,
		 * reads of pipes and sockets) are not counted. */
		uint64_t started = host_now_ns(), took;
		long nr = f->x[8];

		ret = dispatch(f, self);
		took = host_now_ns() - started;
		if (ret < 0 && ret > -4096 && ret != -2 && ret != -4 && ret != -11 && ret != -17 && ret != -32 &&
		    ret != -38 && ret != -110 && ret != -115) {
			struct gx_failed *e = &self->failed[self->failed_n++ % 4];

			e->nr = nr;
			e->ret = ret;
			e->a0 = f->x[0];
			e->a1 = f->x[1];
		}
		if (nr >= 0 && nr < LONGEST_CALLS && nr != 22 && nr != 73 && nr != 98 && nr != 101 &&
		    nr != 115 && nr != 63 && nr != 207 && nr != 212 && nr != 260 && nr != 203 &&
		    took > longest_call_ns[nr])
			longest_call_ns[nr] = took;
		if (took > LONG_FILE_CALL_NS && is_file_call(nr))
			note_file_call(self, nr, took);
	}
	self->nr = -1;

	/* The first syscalls from code whose svcs were left as they are
	 * (Widevine, gmem.c): on the console each comes through an exception,
	 * and this is the only account of whether the registers survive it.
	 * The path of an openat is in the clear, to tell what the code probes. */
	if (unpatched_logged < 12) {
		uint64_t site = gmem_unpatched_site(f->exit), base = 0;

		if (site && __atomic_fetch_add(&unpatched_logged, 1, __ATOMIC_RELAXED) < 12) {
			if (gmem_describe(site, &base) == 2)
				site -= base;
			if (f->x[8] == 56 || f->x[8] == 48 || f->x[8] == 78)
				host_log("gx: unpatched svc at offset %#lx: sys %ld(%ld, \"%s\", %#lx) = %ld\n",
					 (unsigned long)site, (long)f->x[8], (long)f->x[0],
					 f->x[1] ? (const char *)f->x[1] : "", (unsigned long)f->x[2], ret);
			else
				host_log("gx: unpatched svc at offset %#lx: sys %ld(%#lx, %#lx, %#lx, %#lx) = %#lx\n",
					 (unsigned long)site, (long)f->x[8], (unsigned long)f->x[0],
					 (unsigned long)f->x[1], (unsigned long)f->x[2],
					 (unsigned long)f->x[3], (unsigned long)ret);
		}
	}

	/* What no one here does: worth a line, as the program may not say. */
	if (ret == -GX_ENOSYS && f->x[8] != 293 && f->x[8] != 435 && f->x[8] < 512 &&
	    !__atomic_exchange_n(&said_enosys[f->x[8]], 1, __ATOMIC_RELAXED))
		host_log("gx: syscall %ld(%#lx, %#lx, %#lx) is not done here\n", (long)f->x[8],
			 (unsigned long)f->x[0], (unsigned long)f->x[1], (unsigned long)f->x[2]);

	if (gx_trace) {
		if (f->x[8] == 56 || f->x[8] == 48 || f->x[8] == 78)
			host_log("[%d] sys %ld(%ld, \"%s\", %#lx) = %ld\n", self->tid,
				 (long)f->x[8], (long)f->x[0], (char *)f->x[1],
				 (unsigned long)f->x[2], ret);
		else
			host_log("[%d] sys %ld(%#lx, %#lx, %#lx, %#lx, %#lx, %#lx) = %#lx\n",
				 self->tid, (long)f->x[8], (unsigned long)f->x[0],
				 (unsigned long)f->x[1], (unsigned long)f->x[2],
				 (unsigned long)f->x[3], (unsigned long)f->x[4],
				 (unsigned long)f->x[5], (unsigned long)ret);
	}
	return ret;
}
