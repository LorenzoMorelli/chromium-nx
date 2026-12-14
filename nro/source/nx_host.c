/*
 * nx_host.c - LKL host operations para Horizon OS (Nintendo Switch, libnx)
 *
 * Implementa struct lkl_host_operations usando primitivas do libnx:
 * threads/semáforos/mutex/condvar do kernel Horizon, ticks ARM para tempo,
 * console framebuffer para print.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
const char *host_thread_known(uint64_t handle);   /* host_nx.c: what a thread is known as */
void host_thread_forget(unsigned int handle);    /* host_nx.c: a thread closed (a Handle) */
#include <malloc.h>

#include <switch.h>

#include <lkl_host.h>
#include "gx.h"
#include "iomem.h"
#include "jmp_buf.h"

#define NX_THREAD_STACK  0x40000  /* 256 KB por thread do kernel */
#define NX_THREAD_PRIO   0x2C
/* The host's work on a guest thread (the video's decode and copy, video.c):
 * below the kernel and the sound, above anything the browser asks for. */
#define NX_WORK_PRIO     0x30
/* The lock of the guest's memory held for anything but a turn of compiled
 * code (gmem.c): above the time-sliced guest, where its holder waited for
 * its slice behind the workers with every thread that touches memory behind
 * it (run 73: held 102 ms, ran 3.4 of it); level with what draws, which it
 * then never takes a core from (at the work's priority it did, run 70). */
#define NX_HOLD_PRIO     0x3A
#define NX_THREAD_CORE   (-2)

/* ---------- print / panic ---------- */

/*
 * Regra: SO a thread de display (nx_display_thread, em main.c) chama
 * consoleUpdate(). consoleUpdate submete o framebuffer via libnx e NAO e
 * thread-safe entre threads concorrentes — o print roda em qualquer thread do
 * kernel, entao chamar consoleUpdate aqui (como no v6) causa race na submissao
 * grafica e trava o boot. nx_print apenas escreve no buffer de texto do console
 * (barato, sob mutex) e no log do SD; a thread de display faz o flush.
 */
static Mutex print_mutex;
static FILE *boot_log;

static void nx_print(const char *str, int len)
{
	mutexLock(&print_mutex);
	if (!boot_log)
		boot_log = fopen("sdmc:/lkl-boot.log", "w");
	if (boot_log) {
		fwrite(str, 1, len, boot_log);
		fflush(boot_log);
	}
	fwrite(str, 1, len, stdout); /* escreve no buffer do console, sem flush GPU */
	mutexUnlock(&print_mutex);
}

static void nx_panic(void)
{
	const char msg[] = "\n*** LKL KERNEL PANIC (aperte HOME para sair) ***\n";

	nx_print(msg, sizeof(msg) - 1);
	/* a thread de display continua fazendo o flush; so dormimos aqui */
	while (1)
		svcSleepThread(100000000ULL); /* 100 ms */
}

/* ---------- semáforos ---------- */

/*
 * Semaforo de CONTAGEM com mutex+condvar (espelha o pthread do POSIX host, que
 * funciona). O Semaphore do libnx tinha semantica que nao batia com o que o LKL
 * espera: sem_up que chega antes do sem_down precisa ACUMULAR (count++), senao a
 * thread dorme pra sempre — deadlock classico de porte de LKL, e a causa do
 * travamento no fim do boot (a sinalizacao do /init se perdia).
 */
struct lkl_sem {
	Mutex m;
	CondVar cv;
	int count;
};

static struct lkl_sem *nx_sem_alloc(int count)
{
	struct lkl_sem *s = malloc(sizeof(*s));

	if (!s)
		return NULL;
	mutexInit(&s->m);
	condvarInit(&s->cv);
	s->count = count;
	return s;
}

static void nx_sem_free(struct lkl_sem *s)
{
	free(s);
}

static void nx_sem_up(struct lkl_sem *s)
{
	mutexLock(&s->m);
	s->count++;
	condvarWakeOne(&s->cv);
	mutexUnlock(&s->m);
}

static void nx_sem_down(struct lkl_sem *s)
{
	mutexLock(&s->m);
	while (s->count == 0)
		condvarWait(&s->cv, &s->m);
	s->count--;
	mutexUnlock(&s->m);
}

/* ---------- mutex ---------- */

struct lkl_mutex {
	int recursive;
	Mutex m;
	RMutex rm;
};

static struct lkl_mutex *nx_mutex_alloc(int recursive)
{
	struct lkl_mutex *mx = malloc(sizeof(*mx));

	if (!mx)
		return NULL;
	mx->recursive = recursive;
	if (recursive)
		rmutexInit(&mx->rm);
	else
		mutexInit(&mx->m);
	return mx;
}

static void nx_mutex_free(struct lkl_mutex *mx)
{
	free(mx);
}

static void nx_mutex_lock(struct lkl_mutex *mx)
{
	if (mx->recursive)
		rmutexLock(&mx->rm);
	else
		mutexLock(&mx->m);
}

static void nx_mutex_unlock(struct lkl_mutex *mx)
{
	if (mx->recursive)
		rmutexUnlock(&mx->rm);
	else
		mutexUnlock(&mx->m);
}

/* ---------- threads ---------- */

/*
 * gx: the kernel is one processor, taken and given back by host threads
 * (arch/lkl/kernel/cpu.c, with gx's lkl-cpu-priority.patch calling here).
 * A holder that waits for a core of the console, behind threads of the
 * guest's priority, holds every thread that needs the kernel: so a holder
 * runs at the priority of the kernel's own threads for as long as it holds,
 * and gets its own back when it lets go.
 */
#define MAX_BOOSTED 512
static struct {
	Handle handle;
	s32 base;        /* the thread's own priority, read once */
	s32 current;     /* the priority set last, by this table or told to it */
	int boosted;
	int working;     /* in the host's work: NX_WORK_PRIO unless boosted */
	int holding;     /* holding the lock of the guest's memory (gmem.c): NX_HOLD_PRIO, or the work's */
	char comm[16];   /* the kernel task it runs, as last told */
	u64 cpu_at_got;  /* its processor time when it got the kernel's processor */
	u64 got_at;      /* when it got the kernel's processor, while it has it */
} boosted[MAX_BOOSTED];
static Mutex boost_lock;

static int boost_slot(Handle handle)
{
	int free = -1;

	for (int i = 0; i < MAX_BOOSTED; i++) {
		if (boosted[i].handle == handle)
			return i;
		if (free < 0 && !boosted[i].handle)
			free = i;
	}
	if (free >= 0) {
		s32 prio;

		if (R_FAILED(svcGetThreadPriority(&prio, handle)))
			return -1;
		boosted[free].handle = handle;
		boosted[free].base = prio;
		boosted[free].current = prio;
		boosted[free].boosted = 0;
	}
	return free;
}

/* What the thread should be at, from its slot: the kernel's priority while
 * it holds the kernel, the work's while in the host's work, its own else;
 * never lower than its own. */
static s32 due_priority(int i)
{
	s32 prio = boosted[i].base;

	if (boosted[i].boosted && NX_THREAD_PRIO < prio)
		prio = NX_THREAD_PRIO;
	else if ((boosted[i].working || boosted[i].holding == 2) && NX_WORK_PRIO < prio)
		prio = NX_WORK_PRIO;
	else if (boosted[i].holding == 1 && NX_HOLD_PRIO < prio)
		prio = NX_HOLD_PRIO;
	return prio;
}

/* The priority the slot is due, if it is not the one set last; -1 if it is.
 * The call to the kernel is spared when nothing changes: the turns of
 * compiled code (run 78: 1,500 in 10 s) take and let go of the lock of the
 * guest's memory at the work's priority, which the thread is at already
 * while it is in the host's work. */
static s32 due_change(int i)
{
	s32 prio = due_priority(i);

	if (prio == boosted[i].current)
		return -1;
	boosted[i].current = prio;
	return prio;
}

static void boost(Handle handle)
{
	int i;
	s32 prio = -1;

	mutexLock(&boost_lock);
	i = boost_slot(handle);
	if (i >= 0 && !boosted[i].boosted) {
		boosted[i].boosted = 1;
		prio = due_change(i);
	}
	mutexUnlock(&boost_lock);
	if (prio >= 0)
		svcSetThreadPriority(handle, prio);
}

static void unboost(Handle handle)
{
	int i;
	s32 prio = -1;

	mutexLock(&boost_lock);
	i = boost_slot(handle);
	if (i >= 0 && boosted[i].boosted) {
		boosted[i].boosted = 0;
		prio = due_change(i);
	}
	mutexUnlock(&boost_lock);
	if (prio >= 0)
		svcSetThreadPriority(handle, prio);
}

/* The host's work on a guest thread begins (working = 1) or ends. */
void nx_thread_working(Handle handle, int working)
{
	int i;
	s32 prio = -1;

	mutexLock(&boost_lock);
	i = boost_slot(handle);
	if (i >= 0 && boosted[i].working != working) {
		boosted[i].working = working;
		prio = due_change(i);
	}
	mutexUnlock(&boost_lock);
	if (prio >= 0)
		svcSetThreadPriority(handle, prio);
}

/* The lock of the guest's memory taken (holding = 1, or 2 for a turn of
 * compiled code: at the work's priority) or let go (0). A thread of
 * the guest's priority that holds it is time-sliced like any other, and
 * every thread that touches memory waits behind it while it waits for its
 * slice (run 69: a hold of 0.1 ms on average reached 149 ms, and threads
 * waited 0.8-2 s every 10 s). Held at the host's work's priority, it lets
 * go in what its own work takes. A flag of its own, not the work's: the
 * video's work must not end when its thread lets the lock go. */
void nx_thread_holding(Handle handle, int holding)
{
	int i;
	s32 prio = -1;

	mutexLock(&boost_lock);
	i = boost_slot(handle);
	if (i >= 0 && boosted[i].holding != holding) {
		boosted[i].holding = holding;
		prio = due_change(i);
	}
	mutexUnlock(&boost_lock);
	if (prio >= 0)
		svcSetThreadPriority(handle, prio);
}

/*
 * A thread made, with the priority it was made at, and a thread closed. The
 * table is by handle, and Horizon gives a closed thread's handle to the
 * next thread made: without this, a worker of the browser made after a
 * kernel thread (a kworker) had gone found the kworker's slot, base 0x2C,
 * and the first unboost put it at 0x2C for good, where it is not
 * time-sliced and nothing of the kernel's, at the same priority, could
 * take its core from it (run 56: three such workers, 300 ms each, the
 * kernel and every other thread waiting the whole while). The lazy slot
 * (boost_slot) reads a priority that may be an inherited one at the time,
 * so what is known is said outright.
 */
void nx_thread_register(Handle handle, s32 base)
{
	int i;

	mutexLock(&boost_lock);
	i = boost_slot(handle);
	if (i >= 0) {
		boosted[i].base = base;
		boosted[i].current = base;
		boosted[i].boosted = 0;
		boosted[i].working = 0;
		boosted[i].holding = 0;
		boosted[i].got_at = 0;
		boosted[i].comm[0] = 0;
	}
	mutexUnlock(&boost_lock);
}

/* A thread whose own priority the host changes (host_nx.c, by name): the
 * table has to know, or it would put the old one back. */
void nx_thread_base_priority(Handle handle, s32 prio)
{
	int i;

	mutexLock(&boost_lock);
	i = boost_slot(handle);
	if (i >= 0)
		boosted[i].base = boosted[i].current = prio;   /* the host sets it right after */
	mutexUnlock(&boost_lock);
}

/*
 * gx: how long the kernel's processor is held, and by what: the holder's
 * system call (gx's record of the thread, gx.h) when it lets go, the
 * longest and the sum per call, for the host's report every 10 s. A guest
 * thread that holds it long holds every thread that needs the kernel.
 */
#define HOLD_CALLS 512
static struct {
	u64 longest, total;
	unsigned count;
} holds[HOLD_CALLS];
static u64 hold_kernel_longest, hold_kernel_total;   /* the kernel's own threads */
/* Those by the thread, for the report to name them (host_nx.c knows the
 * threads it started, and the kernel's by their making). */
#define OWN_HOLDERS 64
static struct {
	Handle handle;
	u64 longest, total;
	u64 ran, longest_ran;   /* processor time within: work, or waiting */
	unsigned count;
	char comm[16];   /* the kernel's name for what ran there last */
} own_holds[OWN_HOLDERS];
/* Who has the kernel's processor now, for the host's hitch samples. */
static Handle owner_now;
static char owner_comm[16];
static u64 owner_since;

/* nx_thread_register()'s other half: the handle is about to be closed. */
void nx_thread_forget(Handle handle)
{
	mutexLock(&boost_lock);
	for (int i = 0; i < MAX_BOOSTED; i++)
		if (boosted[i].handle == handle)
			memset(&boosted[i], 0, sizeof(boosted[i]));
	if (owner_now == handle)
		owner_now = 0;
	for (int k = 0; k < OWN_HOLDERS; k++)
		if (own_holds[k].handle == handle)
			memset(&own_holds[k], 0, sizeof(own_holds[k]));
	mutexUnlock(&boost_lock);
}


static u64 thread_ticks(Handle handle)
{
	u64 ticks = 0;

	svcGetInfo(&ticks, InfoType_ThreadTickCount, handle, (u64)-1);
	return ticks;
}

/* "held by <what> <task> for N ms" or "free", into out. */
void nx_kernel_owner(char *out, size_t room)
{
	Handle handle;
	u64 since;
	char comm[16];

	mutexLock(&boost_lock);
	handle = owner_now;
	since = owner_since;
	strncpy(comm, owner_comm, sizeof(comm) - 1);
	comm[sizeof(comm) - 1] = 0;
	mutexUnlock(&boost_lock);
	if (!handle)
		snprintf(out, room, " kernel:free");
	else
		snprintf(out, room, " kernel:%s/%s/%lums", host_thread_known(handle), comm[0] ? comm : "?",
			 (unsigned long)(armTicksToNs(armGetSystemTick() - since) / 1000000));
}

static long holder_call(Handle handle)
{
	if (gx_main_thread && gx_main_thread->host_id == handle)
		return gx_main_thread->nr;
	for (int i = 0; i < GX_MAX_THREADS; i++)
		if (gx_tp_tab[i].guest_tp != ~0UL && gx_tp_tab[i].thread &&
		    gx_tp_tab[i].thread->host_id == handle)
			return gx_tp_tab[i].thread->nr;
	return -1;
}

/* comm: the kernel's name of the task, if the kernel said (the one it told
 * when it handed the processor over, otherwise). */
static void hold_ends(Handle handle, const char *comm)
{
	int i;
	u64 took = 0;
	char name[16] = "";

	u64 ran = 0;

	mutexLock(&boost_lock);
	i = boost_slot(handle);
	if (i >= 0) {
		if (comm)
			strncpy(boosted[i].comm, comm, sizeof(boosted[i].comm) - 1);
		strncpy(name, boosted[i].comm, sizeof(name) - 1);
		if (boosted[i].got_at) {
			took = armTicksToNs(armGetSystemTick() - boosted[i].got_at);
			/* Its processor time meanwhile, for the long ones only: a
			 * system call on the hottest path there is. */
			if (took >= 10000000ULL)
				ran = armTicksToNs(thread_ticks(handle) - boosted[i].cpu_at_got);
			boosted[i].got_at = 0;
		}
	}
	if (owner_now == handle)
		owner_now = 0;
	mutexUnlock(&boost_lock);
	if (took) {
		long nr = holder_call(handle);

		if (nr >= 0 && nr < HOLD_CALLS) {
			holds[nr].total += took;
			holds[nr].count++;
			if (took > holds[nr].longest)
				holds[nr].longest = took;
		} else {
			int free = -1, k;

			hold_kernel_total += took;
			if (took > hold_kernel_longest)
				hold_kernel_longest = took;
			for (k = 0; k < OWN_HOLDERS; k++) {
				if (own_holds[k].handle == handle)
					break;
				if (free < 0 && !own_holds[k].handle)
					free = k;
			}
			if (k == OWN_HOLDERS && free >= 0) {
				k = free;
				own_holds[k].handle = handle;
			}
			if (k < OWN_HOLDERS) {
				own_holds[k].total += took;
				own_holds[k].count++;
				own_holds[k].ran += ran;
				if (took > own_holds[k].longest) {
					own_holds[k].longest = took;
					own_holds[k].longest_ran = ran;
				}
				if (name[0])
					strncpy(own_holds[k].comm, name, sizeof(own_holds[k].comm) - 1);
			}
		}
	}
}

void nx_report_holds(void)
{
	char text[480] = "";
	size_t used = 0;
	u64 worst = hold_kernel_longest;   /* the lines are for holds worth a look: 20 ms and up */

	for (int n = 0; n < 5; n++) {
		int best = -1;

		for (int nr = 0; nr < HOLD_CALLS; nr++)
			if (holds[nr].total > 1000000ULL && (best < 0 || holds[nr].total > holds[best].total))
				best = nr;
		if (best < 0)
			break;
		used += snprintf(text + used, sizeof(text) - used, " sys%d %lu ms in all (%lu at most, %u times)", best,
				 (unsigned long)(holds[best].total / 1000000), (unsigned long)(holds[best].longest / 1000000),
				 holds[best].count);
		if (holds[best].longest > worst)
			worst = holds[best].longest;
		holds[best].total = 0;
		if (used >= sizeof(text) - 1)
			break;
	}
	memset(holds, 0, sizeof(holds));
	if ((text[0] || hold_kernel_total) && worst >= 20000000ULL)
		host_log("gx: kernel held:%s; by its own threads %lu ms in all, %lu at most\n", text,
			 (unsigned long)(hold_kernel_total / 1000000), (unsigned long)(hold_kernel_longest / 1000000));
	hold_kernel_total = hold_kernel_longest = 0;
	/* The own threads that held it most, by name and handle. */
	text[0] = 0;
	used = 0;
	worst = 0;
	for (int n = 0; n < 4; n++) {
		int best = -1;

		for (int k = 0; k < OWN_HOLDERS; k++)
			if (own_holds[k].total > 5000000ULL && (best < 0 || own_holds[k].total > own_holds[best].total))
				best = k;
		if (best < 0)
			break;
		{
			s32 prio = -1, ideal = -1;
			u64 mask = 0;

			svcGetThreadPriority(&prio, own_holds[best].handle);
			svcGetThreadCoreMask(&ideal, &mask, own_holds[best].handle);
			used += snprintf(text + used, sizeof(text) - used,
					 " %s %#x %s@%x/c%d:%lx %lu ms (%lu at most, ran %lu of it; ran %lu in all, %u times)",
					 host_thread_known(own_holds[best].handle), own_holds[best].handle,
					 own_holds[best].comm[0] ? own_holds[best].comm : "?", prio, ideal, (unsigned long)mask,
					 (unsigned long)(own_holds[best].total / 1000000),
					 (unsigned long)(own_holds[best].longest / 1000000),
					 (unsigned long)(own_holds[best].longest_ran / 1000000),
					 (unsigned long)(own_holds[best].ran / 1000000), own_holds[best].count);
		}
		if (own_holds[best].longest > worst)
			worst = own_holds[best].longest;
		own_holds[best].total = 0;
		if (used >= sizeof(text) - 1)
			break;
	}
	for (int k = 0; k < OWN_HOLDERS; k++) {
		own_holds[k].total = own_holds[k].longest = 0;
		own_holds[k].ran = own_holds[k].longest_ran = 0;
		own_holds[k].count = 0;
	}
	if (text[0] && worst >= 20000000ULL)
		host_log("gx: kernel held by its own threads, the most:%s\n", text);
}

static void lkl_cpu_hook_taken(void)
{
	boost(threadGetCurHandle());
}

static void lkl_cpu_hook_got(void)
{
	Handle handle = threadGetCurHandle();
	int i;

	mutexLock(&boost_lock);
	i = boost_slot(handle);
	if (i >= 0) {
		boosted[i].got_at = armGetSystemTick();
		boosted[i].cpu_at_got = thread_ticks(handle);
		owner_now = handle;
		owner_since = boosted[i].got_at;
		strncpy(owner_comm, boosted[i].comm, sizeof(owner_comm) - 1);
	}
	mutexUnlock(&boost_lock);
}

static void lkl_cpu_hook_released(const char *comm)
{
	hold_ends(threadGetCurHandle(), comm);
	unboost(threadGetCurHandle());
}

/* The thread switching out hands the kernel to the one switching in. It
 * keeps the holder's priority until it has woken that one (handed_over,
 * below): put back at the guest's priority first, on cores full of threads
 * of that priority it could be rotated out before the waking, and the
 * kernel stood still for the round (run 54: holds of 50-150 ms by threads
 * that never ran during them). */
static void lkl_cpu_hook_handed(lkl_thread_t to, const char *comm)
{
	hold_ends(threadGetCurHandle(), NULL);
	if (to) {
		int i;

		boost(((Thread *)to)->handle);
		mutexLock(&boost_lock);
		i = boost_slot(((Thread *)to)->handle);
		if (i >= 0) {
			boosted[i].got_at = armGetSystemTick();
			boosted[i].cpu_at_got = thread_ticks(((Thread *)to)->handle);
				if (comm)
				strncpy(boosted[i].comm, comm, sizeof(boosted[i].comm) - 1);
			owner_now = ((Thread *)to)->handle;
			owner_since = boosted[i].got_at;
			strncpy(owner_comm, boosted[i].comm, sizeof(owner_comm) - 1);
		}
		mutexUnlock(&boost_lock);
	}
}

static void lkl_cpu_hook_handed_over(void)
{
	unboost(threadGetCurHandle());
}

static lkl_thread_t nx_thread_create(void (*f)(void *), void *arg)
{
	Thread *t = malloc(sizeof(*t));
	Result rc;

	if (!t)
		return 0;
	rc = threadCreate(t, f, arg, NULL, NX_THREAD_STACK, NX_THREAD_PRIO,
			  NX_THREAD_CORE);
	/* gx: the process's threads may all be taken (a browser of many
	 * tabs): a kernel thread is waited for, up to 10 s, as the guest's
	 * are (host_nx.c, start_thread()). */
	for (int tries = 0; rc == 0x10801 /* LimitReached */ && tries < 100; tries++) {
		svcSleepThread(100000000ULL);
		rc = threadCreate(t, f, arg, NULL, NX_THREAD_STACK, NX_THREAD_PRIO,
				  NX_THREAD_CORE);
	}
	if (R_FAILED(rc)) {
		free(t);
		return 0;
	}
	nx_thread_register(t->handle, NX_THREAD_PRIO);
	rc = threadStart(t);
	if (R_FAILED(rc)) {
		nx_thread_forget(t->handle);
		threadClose(t);
		free(t);
		return 0;
	}
	return (lkl_thread_t)t;
}

static void nx_thread_detach(void)
{
	/* ponytail: sem detach no Horizon; Thread structs de threads
	 * não-joinadas vazam (poucos KB, threads do kernel vivem até o fim) */
}

static void nx_thread_exit(void)
{
	threadExit();
}

static int nx_thread_join(lkl_thread_t tid)
{
	Thread *t = (Thread *)tid;

	/* A thread that could not be made (Horizon's limit: 85 threads, run
	 * 155 at closing with the diagnostics) is still joined by the kernel
	 * when the task it was for is taken back: there is no one to wait for. */
	if (!t)
		return -1;
	if (R_FAILED(threadWaitForExit(t)))
		return -1;
	host_thread_forget(t->handle);   /* host_nx.c: its labels, and this table */
	threadClose(t);
	free(t);
	return 0;
}

static lkl_thread_t nx_thread_self(void)
{
	return (lkl_thread_t)threadGetSelf();
}

static int nx_thread_equal(lkl_thread_t a, lkl_thread_t b)
{
	return a == b;
}

static void *nx_thread_stack(unsigned long *size)
{
	Thread *t = threadGetSelf();

	if (!t)
		return NULL;
	if (size)
		*size = t->stack_sz;
	return t->stack_mirror;
}

/* ---------- TLS ---------- */

struct lkl_tls_key {
	s32 slot;
};

static struct lkl_tls_key *nx_tls_alloc(void (*destructor)(void *))
{
	struct lkl_tls_key *k = malloc(sizeof(*k));

	if (!k)
		return NULL;
	k->slot = threadTlsAlloc(destructor);
	if (k->slot < 0) {
		free(k);
		return NULL;
	}
	return k;
}

static void nx_tls_free(struct lkl_tls_key *k)
{
	threadTlsFree(k->slot);
	free(k);
}

static int nx_tls_set(struct lkl_tls_key *k, void *data)
{
	threadTlsSet(k->slot, data);
	return 0;
}

static void *nx_tls_get(struct lkl_tls_key *k)
{
	return threadTlsGet(k->slot);
}

/* ---------- memória ---------- */

static void *nx_mem_alloc(unsigned long size)
{
	void *p = malloc(size);

	return p;
}

static void nx_mem_free(void *p)
{
	free(p);
}

static void *nx_page_alloc(unsigned long size)
{
	void *p = memalign(0x1000, size);

	return p;
}

static void nx_page_free(void *addr, unsigned long size)
{
	free(addr);
}

/* ---------- tempo ---------- */

static unsigned long long nx_time(void)
{
	return armTicksToNs(armGetSystemTick());
}

/* ---------- timers (thread + condvar por timer) ---------- */

struct nx_timer {
	Mutex m;
	CondVar cv;
	Thread thread;
	int armed;
	int stop;
	u64 delta_ns;
	void (*fn)(void);
};

static void nx_timer_thread(void *arg)
{
	struct nx_timer *t = arg;

	mutexLock(&t->m);
	while (!t->stop) {
		if (!t->armed) {
			condvarWait(&t->cv, &t->m);
			continue;
		}
		t->armed = 0;
		/* timeout => disparo; sinal => reavalia armed/stop */
		if (R_FAILED(condvarWaitTimeout(&t->cv, &t->m, t->delta_ns)) &&
		    !t->stop && !t->armed) {
			mutexUnlock(&t->m);
			t->fn();
			mutexLock(&t->m);
		}
	}
	mutexUnlock(&t->m);
}

static void *nx_timer_alloc(void (*fn)(void))
{
	struct nx_timer *t = calloc(1, sizeof(*t));
	Result rc;

	if (!t)
		return NULL;
	mutexInit(&t->m);
	condvarInit(&t->cv);
	t->fn = fn;
	/*
	 * Timer com prioridade MAIS ALTA (0x20 < 0x2C) que as threads do kernel.
	 * O timer e o tick do escalonador do Linux: cada disparo destrava a proxima
	 * troca de contexto. Na mesma prio das threads do kernel, ele nunca era
	 * escalonado quando elas monopolizavam o core, e o tick nao chegava (boot
	 * travava).
	 */
	rc = threadCreate(&t->thread, nx_timer_thread, t, NULL, 0x8000,
			  0x20, NX_THREAD_CORE);
	if (R_FAILED(rc)) {
		free(t);
		return NULL;
	}
	nx_thread_register(t->thread.handle, 0x20);
	if (R_FAILED(threadStart(&t->thread))) {
		host_thread_forget(t->thread.handle);
		threadClose(&t->thread);
		free(t);
		return NULL;
	}
	return t;
}

static int nx_timer_set_oneshot(void *timer, unsigned long delta)
{
	struct nx_timer *t = timer;

	mutexLock(&t->m);
	t->delta_ns = delta;
	t->armed = 1;
	condvarWakeOne(&t->cv);
	mutexUnlock(&t->m);
	return 0;
}

static void nx_timer_free(void *timer)
{
	struct nx_timer *t = timer;

	mutexLock(&t->m);
	t->stop = 1;
	condvarWakeAll(&t->cv);
	mutexUnlock(&t->m);
	threadWaitForExit(&t->thread);
	host_thread_forget(t->thread.handle);
	threadClose(&t->thread);
	free(t);
}

/* ---------- jmp_buf ---------- */

static void nx_jmp_buf_set(struct lkl_jmp_buf *jmpb, void (*f)(void))
{
	jmp_buf_set(jmpb, f);
}

static void nx_jmp_buf_longjmp(struct lkl_jmp_buf *jmpb, int val)
{
	jmp_buf_longjmp(jmpb, val);
}

/* ---------- memcpy & cia ---------- */

static void *nx_memcpy(void *dest, const void *src, unsigned long count)
{
	return memcpy(dest, src, count);
}

static void *nx_memset(void *s, int c, unsigned long count)
{
	return memset(s, c, count);
}

static void *nx_memmove(void *dest, const void *src, unsigned long count)
{
	return memmove(dest, src, count);
}

/* ---------- tabela de operações ---------- */

struct lkl_host_operations lkl_host_ops = {
	.virtio_devices = NULL,
	/* gx: the kernel's one processor, who holds it (lkl-cpu-priority.patch).
	 * Pointers, not symbols: the kernel's objects are linked with their
	 * symbols made local, and a weak one of theirs would stay theirs. */
	.cpu_asked = lkl_cpu_hook_taken,
	.cpu_got = lkl_cpu_hook_got,
	.cpu_released = lkl_cpu_hook_released,
	.cpu_handed = lkl_cpu_hook_handed,
	.cpu_handed_over = lkl_cpu_hook_handed_over,

	.print = nx_print,
	.panic = nx_panic,

	.sem_alloc = nx_sem_alloc,
	.sem_free = nx_sem_free,
	.sem_up = nx_sem_up,
	.sem_down = nx_sem_down,

	.mutex_alloc = nx_mutex_alloc,
	.mutex_free = nx_mutex_free,
	.mutex_lock = nx_mutex_lock,
	.mutex_unlock = nx_mutex_unlock,

	.thread_create = nx_thread_create,
	.thread_detach = nx_thread_detach,
	.thread_exit = nx_thread_exit,
	.thread_join = nx_thread_join,
	.thread_self = nx_thread_self,
	.thread_equal = nx_thread_equal,
	.thread_stack = nx_thread_stack,

	.tls_alloc = nx_tls_alloc,
	.tls_free = nx_tls_free,
	.tls_set = nx_tls_set,
	.tls_get = nx_tls_get,

	.mem_alloc = nx_mem_alloc,
	.mem_free = nx_mem_free,
	.page_alloc = nx_page_alloc,
	.page_free = nx_page_free,

	.time = nx_time,

	.timer_alloc = nx_timer_alloc,
	.timer_set_oneshot = nx_timer_set_oneshot,
	.timer_free = nx_timer_free,

	.ioremap = lkl_ioremap,
	.iomem_access = lkl_iomem_access,

	.jmp_buf_set = nx_jmp_buf_set,
	.jmp_buf_longjmp = nx_jmp_buf_longjmp,

	.memcpy = nx_memcpy,
	.memset = nx_memset,
	.memmove = nx_memmove,

	/* mmap/munmap/shmem: LKL sem MMU não usa; adicionar se o link cobrar */
};
