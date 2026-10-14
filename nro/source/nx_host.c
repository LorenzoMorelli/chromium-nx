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
#include <malloc.h>

#include <switch.h>

#include <lkl_host.h>
#include "gx.h"
#include "iomem.h"
#include "jmp_buf.h"

#define NX_THREAD_STACK  0x40000  /* 256 KB por thread do kernel */
#define NX_THREAD_PRIO   0x2C
#define NX_THREAD_CORE   (-2)

/*
 * Distribuicao de core (v13): todas as threads do kernel em core -2/mesma prio
 * nunca preemptavam umas as outras no escalonador do Horizon — quem roda so cede
 * o core ao BLOQUEAR. O fflush do oplog (I/O real no SD) forcava esse bloqueio;
 * sem ele, uma thread monopolizava o unico core (starvation → boot trava).
 * Espalhar por 3 cores permite paralelismo real. Round-robin atomico.
 */
static int nx_next_core;

static int nx_pick_core(void)
{
	return __atomic_fetch_add(&nx_next_core, 1, __ATOMIC_RELAXED) % 3;
}

/* ---------- oplog: ring buffer de operacoes despejado no SD a cada 1s ----------
 * ponytail: instrumentacao de debug do boot; remover quando o kernel subir */

#define OPLOG_MAX 4000

static unsigned long long oplog_ctr;
static Mutex oplog_mutex;
static FILE *oplog_file;

/* v13: oplog DESLIGADO. Testa a hipotese pura de starvation de core — se bootar
 * so com a distribuicao de cores (sem I/O de debug), e a correcao definitiva. */
static const int oplog_enabled;

static void oplog(const char *op, void *p)
{
	if (!oplog_enabled)
		return;
	mutexLock(&oplog_mutex);
	oplog_ctr++;
	mutexUnlock(&oplog_mutex);
	(void)op;
	(void)p;
}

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

	oplog("PANIC", NULL);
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
	oplog("sem_alloc", s);
	return s;
}

static void nx_sem_free(struct lkl_sem *s)
{
	oplog("sem_free", s);
	free(s);
}

static void nx_sem_up(struct lkl_sem *s)
{
	oplog("sem_up", s);
	mutexLock(&s->m);
	s->count++;
	condvarWakeOne(&s->cv);
	mutexUnlock(&s->m);
}

static void nx_sem_down(struct lkl_sem *s)
{
	oplog("sem_down>", s);
	mutexLock(&s->m);
	while (s->count == 0)
		condvarWait(&s->cv, &s->m);
	s->count--;
	mutexUnlock(&s->m);
	oplog("sem_down<", s);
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
	oplog("mutex_alloc", mx);
	return mx;
}

static void nx_mutex_free(struct lkl_mutex *mx)
{
	oplog("mutex_free", mx);
	free(mx);
}

static void nx_mutex_lock(struct lkl_mutex *mx)
{
	oplog("mutex_lock>", mx);
	if (mx->recursive)
		rmutexLock(&mx->rm);
	else
		mutexLock(&mx->m);
	oplog("mutex_lock<", mx);
}

static void nx_mutex_unlock(struct lkl_mutex *mx)
{
	oplog("mutex_unlock", mx);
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
	int boosted;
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
		boosted[free].boosted = 0;
	}
	return free;
}

static void boost(Handle handle)
{
	int i, set = 0;

	mutexLock(&boost_lock);
	i = boost_slot(handle);
	if (i >= 0 && !boosted[i].boosted && boosted[i].base > NX_THREAD_PRIO) {
		boosted[i].boosted = 1;
		set = 1;
	}
	mutexUnlock(&boost_lock);
	if (set)
		svcSetThreadPriority(handle, NX_THREAD_PRIO);
}

static void unboost(Handle handle)
{
	int i, base = -1;

	mutexLock(&boost_lock);
	i = boost_slot(handle);
	if (i >= 0 && boosted[i].boosted) {
		boosted[i].boosted = 0;
		base = boosted[i].base;
	}
	mutexUnlock(&boost_lock);
	if (base >= 0)
		svcSetThreadPriority(handle, base);
}

/* A thread whose own priority the host changes (host_nx.c, by name): the
 * table has to know, or it would put the old one back. */
void nx_thread_base_priority(Handle handle, s32 prio)
{
	int i;

	mutexLock(&boost_lock);
	i = boost_slot(handle);
	if (i >= 0)
		boosted[i].base = prio;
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

static long holder_call(Handle handle)
{
	for (int i = 0; i < GX_MAX_THREADS; i++)
		if (gx_tp_tab[i].guest_tp != ~0UL && gx_tp_tab[i].thread &&
		    gx_tp_tab[i].thread->host_id == handle)
			return gx_tp_tab[i].thread->nr;
	return -1;
}

static void hold_ends(Handle handle)
{
	int i;
	u64 took = 0;

	mutexLock(&boost_lock);
	i = boost_slot(handle);
	if (i >= 0 && boosted[i].got_at) {
		took = armTicksToNs(armGetSystemTick() - boosted[i].got_at);
		boosted[i].got_at = 0;
	}
	mutexUnlock(&boost_lock);
	if (took) {
		long nr = holder_call(handle);

		if (nr >= 0 && nr < HOLD_CALLS) {
			holds[nr].total += took;
			holds[nr].count++;
			if (took > holds[nr].longest)
				holds[nr].longest = took;
		} else {
			hold_kernel_total += took;
			if (took > hold_kernel_longest)
				hold_kernel_longest = took;
		}
	}
}

void nx_report_holds(void)
{
	char text[240] = "";
	size_t used = 0;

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
		holds[best].total = 0;
		if (used >= sizeof(text) - 1)
			break;
	}
	memset(holds, 0, sizeof(holds));
	if (text[0] || hold_kernel_total)
		host_log("gx: kernel held:%s; by its own threads %lu ms in all, %lu at most\n", text,
			 (unsigned long)(hold_kernel_total / 1000000), (unsigned long)(hold_kernel_longest / 1000000));
	hold_kernel_total = hold_kernel_longest = 0;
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
	if (i >= 0)
		boosted[i].got_at = armGetSystemTick();
	mutexUnlock(&boost_lock);
}

static void lkl_cpu_hook_released(void)
{
	hold_ends(threadGetCurHandle());
	unboost(threadGetCurHandle());
}

static void lkl_cpu_hook_handed(lkl_thread_t to)
{
	hold_ends(threadGetCurHandle());
	unboost(threadGetCurHandle());
	if (to) {
		int i;

		boost(((Thread *)to)->handle);
		mutexLock(&boost_lock);
		i = boost_slot(((Thread *)to)->handle);
		if (i >= 0)
			boosted[i].got_at = armGetSystemTick();
		mutexUnlock(&boost_lock);
	}
}

static lkl_thread_t nx_thread_create(void (*f)(void *), void *arg)
{
	Thread *t = malloc(sizeof(*t));
	Result rc;

	if (!t)
		return 0;
	rc = threadCreate(t, f, arg, NULL, NX_THREAD_STACK, NX_THREAD_PRIO,
			  NX_THREAD_CORE);
	if (R_FAILED(rc)) {
		oplog("thread_create FAIL rc", (void *)(uintptr_t)rc);
		free(t);
		return 0;
	}
	rc = threadStart(t);
	if (R_FAILED(rc)) {
		oplog("thread_start FAIL rc", (void *)(uintptr_t)rc);
		threadClose(t);
		free(t);
		return 0;
	}
	oplog("thread_create", t);
	return (lkl_thread_t)t;
}

static void nx_thread_detach(void)
{
	/* ponytail: sem detach no Horizon; Thread structs de threads
	 * não-joinadas vazam (poucos KB, threads do kernel vivem até o fim) */
	oplog("thread_detach", NULL);
}

static void nx_thread_exit(void)
{
	oplog("thread_exit", NULL);
	threadExit();
}

static int nx_thread_join(lkl_thread_t tid)
{
	Thread *t = (Thread *)tid;

	oplog("thread_join>", t);
	if (R_FAILED(threadWaitForExit(t)))
		return -1;
	threadClose(t);
	free(t);
	oplog("thread_join<", t);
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
	oplog("tls_alloc", (void *)(intptr_t)k->slot);
	if (k->slot < 0) {
		free(k);
		return NULL;
	}
	return k;
}

static void nx_tls_free(struct lkl_tls_key *k)
{
	oplog("tls_free", (void *)(intptr_t)k->slot);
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

	oplog("mem_alloc", (void *)size);
	return p;
}

static void nx_mem_free(void *p)
{
	free(p);
}

static void *nx_page_alloc(unsigned long size)
{
	void *p = memalign(0x1000, size);

	oplog("page_alloc", (void *)size);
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
			oplog("timer_fire", t);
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
	 * travava). O fflush do oplog mascarava isso ao forcar as threads a bloquear.
	 */
	rc = threadCreate(&t->thread, nx_timer_thread, t, NULL, 0x8000,
			  0x20, NX_THREAD_CORE);
	if (R_FAILED(rc)) {
		free(t);
		return NULL;
	}
	if (R_FAILED(threadStart(&t->thread))) {
		threadClose(&t->thread);
		free(t);
		return NULL;
	}
	oplog("timer_alloc", t);
	return t;
}

static int nx_timer_set_oneshot(void *timer, unsigned long delta)
{
	struct nx_timer *t = timer;

	oplog("timer_set", (void *)delta);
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

	oplog("timer_free", t);
	mutexLock(&t->m);
	t->stop = 1;
	condvarWakeAll(&t->cv);
	mutexUnlock(&t->m);
	threadWaitForExit(&t->thread);
	threadClose(&t->thread);
	free(t);
}

/* ---------- jmp_buf (com oplog) ---------- */

static void nx_jmp_buf_set(struct lkl_jmp_buf *jmpb, void (*f)(void))
{
	oplog("jmp_set", jmpb);
	jmp_buf_set(jmpb, f);
}

static void nx_jmp_buf_longjmp(struct lkl_jmp_buf *jmpb, int val)
{
	oplog("jmp_longjmp", jmpb);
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
