/*
 * gx - guest executor: runs dynamically linked, multi-threaded aarch64 Linux
 * programs on top of LKL, in one address space and without a host MMU API
 * richer than reserve/commit/protect.
 *
 * The core (gmem.c, gelf.c, gsys.c, tramp.S) only talks to the host through
 * the host_* functions below, so the same code runs under qemu-user on a PC
 * (host_posix.c) and, later, on Horizon.
 */
#ifndef GX_H
#define GX_H

#include <stddef.h>
#include <stdint.h>

#define GX_PAGE 0x1000UL
#define GX_PAGE_UP(x) (((uint64_t)(x) + GX_PAGE - 1) & ~(GX_PAGE - 1))
#define GX_PAGE_DOWN(x) ((uint64_t)(x) & ~(GX_PAGE - 1))

/* Linux aarch64 values, as the guest passes them. */
#define GX_PROT_READ 1
#define GX_PROT_WRITE 2
#define GX_PROT_EXEC 4
#define GX_MAP_SHARED 0x01
#define GX_MAP_PRIVATE 0x02
#define GX_MAP_FIXED 0x10
#define GX_MAP_ANONYMOUS 0x20
#define GX_MAP_FIXED_NOREPLACE 0x100000
#define GX_MAP_STACK 0x20000

#define GX_ENOENT 2
#define GX_EINTR 4
#define GX_EAGAIN 11
#define GX_ENOMEM 12
#define GX_EFAULT 14
#define GX_EINVAL 22
#define GX_ENOTTY 25
#define GX_ENOSYS 38
#define GX_ETIMEDOUT 110

/* The guest state the trampoline saves at every syscall (tramp.S). */
struct gx_frame {
	uint64_t x[16];       /*   0: x0-x15 */
	uint64_t x18, x30;    /* 128 */
	uint64_t exit, gtp;   /* 144: where to resume, guest TPIDR_EL0 */
	uint64_t nzcv, fpcr;  /* 160 */
	uint64_t fpsr, x19;   /* 176 */
	uint64_t x20, x21;    /* 192 */
	uint64_t result, ctx; /* 208 */
	uint8_t q[32][16];    /* 224 */
	uint64_t x22_29[8];   /* 736 */
};                            /* 800 */
#define GX_FRAME_SIZE 800

/* One per guest thread. The trampoline reads the first two fields. */
struct gx_thread {
	uint64_t host_tp;     /*  0 */
	uint64_t host_sp;     /*  8 */
	int tid;
	int *clear_tid;
	struct gx_frame *start;
	struct host_cond *cond;   /* what this thread sleeps on in futex_wait */
	/* The syscall the thread is in (-1: it is running guest code) and its
	 * first arguments, for gx_report_threads(). */
	volatile long nr;
	volatile uint64_t args[4];
	volatile uint64_t guest_fp;   /* its x29 then: who called, for the report */
	/* For the same report: what the host knows the thread as, the name the
	 * guest gave it, and what it had used when last reported. */
	uint64_t host_id;
	char name[16];
	uint64_t syscalls, reported_syscalls, reported_cpu_ns;
	/* The last syscalls of this thread that failed (gsys.c), for the
	 * report of a thread that dies: run 82's browser ended itself for
	 * want of memory, and the log had no refusal of gx's to show for it.
	 * The errors that are a way of life (EAGAIN, EINTR, ENOENT...) are
	 * left out. */
	struct gx_failed { long nr, ret; uint64_t a0, a1; } failed[4];
	unsigned failed_n;
	/* What this thread lost to the guest's memory (gmem.c): waits for
	 * its lock, and the turns of compiled code it took; for the report
	 * of the page's thread, whose time is what the user waits for. */
	uint64_t lock_wait_ns, turn_ns, turns, turn_worst_ns;
	uint64_t reported_lock_wait_ns, reported_turn_ns, reported_turns;
	uint64_t fault_retried;   /* the address of a fault tried again (gmem_fault()) */
	uint64_t stack_lo, stack_top, stack_ready;   /* see gmem_stack_syscall() */
};

#define GX_MAX_THREADS 256
struct gx_tp_slot {
	uint64_t guest_tp;
	struct gx_thread *thread;
};
extern struct gx_tp_slot gx_tp_tab[GX_MAX_THREADS];
extern struct gx_thread *gx_main_thread;

/* Syscalls of gx itself, for guest libraries that forward to the host
 * (guest/hostlib.c). */
#define GX_SYS_HOST_SYMBOL 0x47580001 /* (name): address of a host function, or 0 */
#define GX_SYS_HOSTCALL 0x47580002    /* (0): gx_hostcall; (1): what to call for a missing function */

/* tramp.S */
void gx_svc_trampoline(void);
void gx_hostcall(void);
void gx_enter_frame(struct gx_frame *frame, struct gx_thread *self) __attribute__((noreturn));

/* gmem.c */
int gmem_init(void);
/* from: the syscall that asks, for the record of code given up (NULL: gx's own). */
long gmem_mmap(uint64_t addr, uint64_t len, int prot, int flags, int fd, uint64_t off,
	       const struct gx_frame *from);
long gmem_munmap(uint64_t addr, uint64_t len, const struct gx_frame *from);
long gmem_mprotect(uint64_t addr, uint64_t len, int prot);
long gmem_brk(uint64_t addr);
long gmem_madvise(uint64_t addr, uint64_t len, int advice, const struct gx_frame *from);
/* Whether the guest may read (or write) all of [addr, addr+len). */
int gmem_accessible(uint64_t addr, uint64_t len, int write);
int gmem_in_memory_fs(int fd);
/* Where the contents of a file the guest has shared mappings of are, for a
 * host that shows them (wl.c): NULL if it has none. */
uint8_t *gmem_shared_peek(int fd, uint64_t *size);
void gmem_set_brk(uint64_t start);
/* Reserves room for an ELF image plus the veneers its syscalls will need. */
long gmem_reserve_image(uint64_t span);
int gmem_describe(uint64_t addr, uint64_t *base);
/* The code mapped from this file keeps its svcs (see gmem.c), until it is
 * closed. And the veneer for such an svc, 0 if it has none. */
void gmem_leave_unpatched(long fd);
void gmem_fd_closed(long fd);
/* The path of an open file, for the name of an image mapped from it; and the
 * guest's memory as /proc/self/maps shows it (malloc'd text, its length). */
void gmem_fd_path(long fd, const char *path);
long gmem_maps_text(char **out);
uint64_t gmem_svc_veneer(uint64_t site);
uint64_t gmem_unpatched_site(uint64_t exit);
void gmem_report(void);

/* For the host to call when the guest's memory at addr refused an access (a
 * read, a write or a jump; a read is not turned around unless the page is not
 * there yet): returns whether the access is one to try again. See gmem.c on
 * memory writable and executable. */
#define GX_FAULT_READ 0
#define GX_FAULT_WRITE 1
#define GX_FAULT_EXEC 2
int gmem_fault(uint64_t addr, int access, uint64_t pc, uint64_t lr);
/* For a crash report: the last turns of the unit of compiled code around addr. */
void gmem_report_turns(uint64_t addr);
size_t gx_callers(uint64_t fp, int depth, char *out, size_t room);
const char *gmem_fd_name(long fd);   /* the path it was opened by, or "?" */
/* Every 30 s: the files with shared mappings and their memory. */
void gmem_report_shared(void);
/* Before a syscall: see gmem.c. */
void gmem_stack_syscall(uint64_t sp, struct gx_thread *t);
uint64_t gmem_unit_states(uint64_t addr, char *text, size_t room);
int gmem_page_state(uint64_t addr);
const char *gmem_fault_refused(uint64_t addr, int *state, int *access);   /* why the last one was not turned around */
void gmem_report_code_given_up(uint64_t addr);   /* who last unmapped code around addr */
void gmem_report_mappings(uint64_t addr);        /* the large mappings around where the guest has nothing */
/* The code last given up around addr, for a report that may neither take a
 * lock nor format text: whether there is one, and what it was. */
int gmem_code_given_up_last(uint64_t addr, uint64_t *from, uint64_t *len, uint64_t *pc, uint64_t *lr);

/* gelf.c */
struct gx_image {
	uint64_t base, entry, phdr, end;
	int phnum, phent;
	char interp[256];
};
int gelf_load(const char *path, struct gx_image *img);
int gx_exec(const char *path, int argc, char **argv, char **envp);
extern char gx_exe_path[256];   /* what /proc/self/exe points to */

/* gsys.c */
long gx_do_syscall(struct gx_frame *frame);
/* Says where every guest thread is: what a host shows when the guest seems
 * stuck. */
void gx_report_threads(void);
void gx_report_calls(void);   /* the calls that held the kernel longest */
/* Says how the kernel's own memory is doing (its /proc/meminfo, in short):
 * files of its memory filesystems and its network buffers all come out of
 * what it was started with, and it panics when that is gone. */
void gx_report_kernel_memory(void);
void gx_seed_kernel_random(void);   /* after /dev/random is there */
extern int gx_trace;
/* The log's details (each 10 s: video, audio, the kernel's calls, the
 * pictures' hitches, the threads...; Chromium's measures over DevTools):
 * off unless asked for ("#diag" in programs.txt, GX_DIAG=1 on the PC). What
 * a crash or a hang needs to be told is said whatever this is. */
extern int gx_diag;
/* How the start goes: gx_started_ns is when the program began (host_now_ns();
 * on the console, once it was chosen in the menu), and gx_mark() logs one
 * line "gx: start: <what> at <s>" for each step, once. */
extern uint64_t gx_started_ns;
void gx_mark(const char *what);
/* Set by cdp.c when the browser's first page has loaded: what can wait until
 * the start is over waits for it (the profile's read ahead). */
extern volatile int gx_first_page_loaded;
/* The browser asked to end as at SIGTERM (see gsys.c); 0 if it was. */
int gx_end_session(void);
/* What reading mapped files cost so far (gmem.c), and the host's report of
 * the start, logged once the first page has loaded (none on some hosts). */
void gmem_file_reads(uint64_t *bytes, uint64_t *ns, unsigned *calls, uint64_t *worst_ns, uint64_t *worst_len);
uint64_t gmem_patch_ns(void);   /* finding the svcs in the code mapped, in all */
void host_start_report(void);
/* How many processors the guest is told about; to be called once the kernel
 * runs and its /sys is mounted, before the guest starts. One by default. */
void gx_set_cpus(int count);

/* Host layer. */
/* A host may refuse memory that is writable and executable at once (Horizon
 * does); the core never asks for it on its own account. */
/* Reserves *len bytes of addresses, or the most there is if that is less;
 * *len becomes what was reserved. The reservation may have holes, ranges the
 * host could not get: host_reserved_hole() gives them one by one, and returns
 * 0 when index is past the last. */
void *host_reserve(size_t *len);
int host_reserved_hole(int index, void **addr, size_t *len);
/* Whether the host's kernel has something of its own in a range the guest
 * holds as free (Horizon puts the thread-local pages of new threads at
 * addresses of its choosing, anywhere): the first such piece, clipped to the
 * range. Those pages become holes of the arena. */
int host_occupied_in(void *addr, size_t len, void **from, size_t *piece);
int host_commit(void *addr, size_t len, int prot);   /* zero-filled */
int host_protect(void *addr, size_t len, int prot);
int host_decommit(void *addr, size_t len);
void host_flush_icache(void *addr, size_t len);
/* Memory that can be mapped at several addresses of the arena at once, for
 * shared file mappings; always all of it (len is its size), which is the only
 * way Horizon has. A host without such memory returns -1 from
 * host_shared_new(). */
int host_shared_new(size_t len);
/* The size of the pieces to put small shared files together in, for a host
 * that is short of pieces; 0 gives each file its own. At most 16 MB. */
size_t host_shared_chunk(void);
int host_shared_map(int handle, void *addr, size_t len, int prot);
void host_shared_unmap(int handle, void *addr, size_t len);
void host_shared_free(int handle);
int host_thread_start(void (*fn)(void *), void *arg);
void host_thread_exit(void) __attribute__((noreturn));
void host_yield(void);
/* The calling thread, as something host_thread_cpu_ns() takes from any
 * thread: the processor time the thread has used. */
uint64_t host_thread_self(void);
/* A guest thread told its name (prctl), or asked for a scheduling class
 * (sched_setscheduler: policy 1 FIFO, 2 RR): the host may give it a
 * priority of its own. */
void host_thread_named(uint64_t thread, const char *name);
void host_thread_scheduling(uint64_t thread, int policy);
void host_thread_nice(uint64_t thread, const char *name, int nice);   /* setpriority(): the browser's own asking */
/* The host's own work on a guest thread (the video's decode and copy): at
 * the host's priority while it lasts, not the guest's. */
void host_work_begin(void);
void host_work_end(void);
/* The lock of the guest's memory (gmem.c) taken and let go: held above the
 * time-sliced guest, so that its holder is not left waiting for a slice while
 * every thread that touches memory waits for it; a turn of compiled code at
 * the host's work's priority. */
void host_hold_begin(int turn);
void host_hold_end(void);
/* Pages the host can still commit for the guest (gmem.c gives back what it
 * can when they run low). */
uint64_t host_free_pages(void);
uint64_t gmem_committed_pages(void);   /* for a host that only counts */
void host_thread_call_me(const char *what);   /* a thread of the host's says what it is for */
/* The calling host thread is on the drawing path (the Wayland loop grants
 * the browser its frames): the priority of what draws, above the guest's. */
void host_thread_drawing(void);
/* For the host's report every 10 s: how late the frames were granted. */
void wl_report(void);
uint64_t host_thread_cpu_ns(uint64_t thread);
/* Where a thread of the guest is, for reports: its pc and lr, the thread paused
 * for the moment it takes to read them. 0 if the host cannot tell. */
uint64_t host_thread_pc(uint64_t thread, uint64_t *lr);
void host_exit(int code) __attribute__((noreturn));
void host_console_write(int fd, const void *buf, size_t len);
uint64_t host_hwcap(int which);
uint64_t host_now_ns(void);   /* a clock that only goes forward */
/* The host's own futex, where its kernel has one: sleep while *addr == val
 * (ns < 0: without end; 0, -GX_EAGAIN, -GX_ETIMEDOUT, -GX_EINTR) and wake up
 * to n sleepers on addr (0, or -GX_ENOSYS where there is no such thing and
 * gsys.c keeps its own list). */
long host_futex_wait(uint32_t *addr, uint32_t val, int64_t ns);
long host_futex_wake(uint32_t *addr, int n);
/* The screen's refreshes so far, and when the last one was (host_now_ns()):
 * 0 where the host has no such thing, and frames go on a timer. */
uint64_t host_vblank(uint64_t *when);
void host_random(void *buf, size_t len);
/* A host function the guest may call through gx_hostcall (EGL, GLES), or NULL. */
void *host_symbol(const char *name);
void host_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* gpool.c: the pages a host maps into the arena, one byte each, set when
 * mapped. Large pieces are GPOOL_LARGE pages or more: the unit data is
 * committed by (gmem.c). */
#define GPOOL_LARGE 64
struct gpool {
	uint8_t *used;
	size_t pages, free, hint;
	size_t chunk;   /* pages of a piece: see gpool_init_chunks() */
};
int gpool_init(struct gpool *pool, size_t pages);
/* A pool of up to chunks pieces of chunk_pages each, none there yet: pieces
 * come and go by gpool_add() and gpool_remove() (only when all of it is free). */
int gpool_init_chunks(struct gpool *pool, size_t chunks, size_t chunk_pages);
void gpool_add(struct gpool *pool, size_t c);
int gpool_remove(struct gpool *pool, size_t c);
int gpool_chunk_free(const struct gpool *pool, size_t c);
int gpool_chunk_absent(const struct gpool *pool, size_t c);
size_t gpool_take(struct gpool *pool, size_t n, size_t *first);
void gpool_give(struct gpool *pool, size_t first, size_t n);

struct host_lock;
struct host_cond;
struct host_lock *host_lock_new(void);
void host_lock_acquire(struct host_lock *l);
void host_lock_release(struct host_lock *l);
struct host_cond *host_cond_new(void);
/* Waits at most ns nanoseconds (forever if ns < 0). Returns 0, or 1 on timeout. */
int host_cond_wait(struct host_cond *c, struct host_lock *l, int64_t ns);
void host_cond_signal(struct host_cond *c);
void host_cond_broadcast(struct host_cond *c);

/* readahead.c: a read-only disk read ahead. read_at reads len bytes at off
 * into buf, returns how many (short at the end) or < 0. */
typedef long (*ra_read_fn)(void *handle, uint64_t off, void *buf, uint64_t len);
struct ra_disk;
struct ra_counts {
	uint64_t reads, bytes, ns;   /* of the card, ahead included */
	uint64_t hits, direct, ahead, waits, wait_ns, used;
};
struct ra_disk *ra_new(ra_read_fn read_at, void *handle);
long ra_read(struct ra_disk *d, uint64_t off, void *dst, uint64_t len);   /* 0, or < 0 */
void ra_get_counts(struct ra_disk *d, struct ra_counts *c);
void ra_log(struct ra_disk *d);   /* one line in the log, nothing for NULL */

#endif
