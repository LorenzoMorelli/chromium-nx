/*
 * fpfault: whether a thread's vector registers come back whole from a fault
 * that gx turns around (gmem_fault()), as V8's code copy needs them to.
 *
 * Runs 86 and 95 died on compiled code whose first bytes were wrong: V8
 * copies code with "ldr q0; str q0", the store faulted on a page that was
 * executable at the time, gx made it writable, the store was done again, and
 * what it wrote was not what q0 had held (run 86: 19200000.0 as a double,
 * a value of some other thread's). Here:
 *   - writers store a value of their own with "str q0" into a unit of
 *     compiled code (writable and executable by turns), and read it back;
 *   - a jumper keeps calling into the same unit, so that nearly every store
 *     faults and is turned around;
 *   - noisy threads keep values of their own in all their vector registers.
 * A value read back that is not the one stored is said, with whose it is.
 */
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define UNIT (256 << 10)
#define WRITERS 2
#define NOISY 3

static uint8_t *code;
static volatile int stop;
static volatile unsigned long stores[WRITERS], wrong[WRITERS], jumps;

static void *jumper(void *arg)
{
	void (*f)(void) = (void (*)(void))(code + 0x1000);

	(void)arg;
	while (!stop) {
		f();
		jumps++;
	}
	return NULL;
}

/* Every vector register of this thread holds 0xN0N0... (N = 1 + its number),
 * over and over, and the thread reads the virtual counter as Chromium's
 * clocks do: on Horizon that read is refused and gx emulates it in its
 * exception handler (nx/exception.S), so these threads are in and out of
 * exceptions all the time, their registers full of their own values. */
static unsigned long counter_reads;

static void *noisy(void *arg)
{
	uint64_t mine = 0x0101010101010101ULL * (0x10 * (1 + (long)arg)), ticks;

	while (!stop) {
		__asm__ volatile(
			"dup v0.2d, %1\n dup v1.2d, %1\n dup v2.2d, %1\n dup v3.2d, %1\n"
			"dup v4.2d, %1\n dup v5.2d, %1\n dup v6.2d, %1\n dup v7.2d, %1\n"
			"dup v16.2d, %1\n dup v17.2d, %1\n dup v18.2d, %1\n dup v19.2d, %1\n"
			"dup v20.2d, %1\n dup v21.2d, %1\n dup v22.2d, %1\n dup v23.2d, %1\n"
			"mrs %0, cntvct_el0\n"
			: "=r"(ticks) : "r"(mine) : "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
			"v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23");
		counter_reads++;
		(void)ticks;
		if (!(counter_reads & 1023))
			sched_yield();
	}
	return NULL;
}

static void *writer(void *arg)
{
	long me = (long)arg;
	uint8_t *at = code + 0x8000 + me * 0x8000;   /* pages of its own in the unit */

	for (uint64_t n = 1; !stop; n++) {
		uint64_t lo = 0xAA00000000000000ULL | (uint64_t)me << 48 | n, hi = ~lo, got[2];
		uint8_t *p = at + (n % 256) * 16;

		__asm__ volatile("fmov d0, %1\n mov v0.d[1], %2\n str q0, [%0]"
				 : : "r"(p), "r"(lo), "r"(hi) : "v0", "memory");
		memcpy(got, p, 16);
		stores[me]++;
		if (got[0] != lo || got[1] != hi) {
			if (wrong[me]++ < 10)
				printf("fpfault: writer %ld store %lu: %016lx %016lx stored, %016lx %016lx read back%s\n",
				       me, (unsigned long)n, (unsigned long)lo, (unsigned long)hi, (unsigned long)got[0],
				       (unsigned long)got[1],
				       (got[0] & 0x0f0f0f0f0f0f0f0fULL) == 0 && got[0] ? " (a noisy thread's)" : "");
			fflush(stdout);
		}
	}
	return NULL;
}

int main(int argc, char **argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 20;
	pthread_t t[1 + NOISY + WRITERS];
	unsigned long all = 0, bad = 0;
	int n = 0;

	code = mmap(NULL, UNIT, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (code == MAP_FAILED) {
		printf("fpfault: no memory that is writable and executable\n");
		return 1;
	}
	*(uint32_t *)(code + 0x1000) = 0xd65f03c0;   /* ret */
	__builtin___clear_cache((char *)code + 0x1000, (char *)code + 0x1004);
	pthread_create(&t[n++], NULL, jumper, NULL);
	for (long i = 0; i < NOISY; i++)
		pthread_create(&t[n++], NULL, noisy, (void *)i);
	for (long i = 0; i < WRITERS; i++)
		pthread_create(&t[n++], NULL, writer, (void *)i);
	for (int s = 0; s < seconds; s += 10) {
		sleep(10);
		printf("fpfault: %d s: %lu and %lu stores, %lu and %lu wrong, %lu jumps, %lu counter reads\n", s + 10,
		       stores[0], stores[1], wrong[0], wrong[1], jumps, counter_reads);
		fflush(stdout);
	}
	stop = 1;
	for (int i = 0; i < n; i++)
		pthread_join(t[i], NULL);
	for (int i = 0; i < WRITERS; i++) {
		all += stores[i];
		bad += wrong[i];
	}
	printf("fpfault: %lu stores, %lu wrong\n%s\n", all, bad, bad ? "FAIL" : "PASS");
	return bad ? 1 : 0;
}
