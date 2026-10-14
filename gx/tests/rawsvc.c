/*
 * rawsvc - a system call made with an svc that gx did not patch (the code of
 * libgx-unpatched.so, tests/unpatched.S, is left as it is, like Widevine's),
 * and what the registers look like afterwards: Linux leaves all of them but
 * x0 as they were, and so must gx's way round such an svc on the console.
 */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

struct regs {
	uint64_t x[31], sp, nzcv, fpcr, fpsr;
	uint8_t q[32][16];
	uint8_t below[2048];
};

typedef long (*raw_svc)(long nr, int mode, struct regs *after);

static int failures;

static void fail(const char *what)
{
	printf("FAIL: %s\n", what);
	failures++;
}

static void check(const char *name, int mode, raw_svc svc)
{
	struct regs r;
	long pid = getpid(), ret;
	int changed = 0, first = -1, last = -1;
	char what[64];

	memset(&r, 0, sizeof(r));
	ret = svc(SYS_getpid, mode, &r);
	/* Under qemu-user the raw svc reaches the PC's kernel, which has
	 * another number for the process: only the console can match them. */
	printf("%s: getpid through the raw svc = %ld, getpid() = %ld%s\n", name, ret, pid,
	       ret == pid ? "" : " (differ: as under qemu, where the raw svc is the PC's)");
	if (ret < 0)
		fail("the result");
	for (int i = 1; i < 31; i++) {
		uint64_t expected = i == 8 ? SYS_getpid : (uint64_t)(i + 1) * 0x0101010101010101ULL;

		if (r.x[i] != expected) {
			printf("  x%d: expected %#lx, got %#lx\n", i, (unsigned long)expected, (unsigned long)r.x[i]);
			snprintf(what, sizeof(what), "x%d", i);
			fail(what);
		}
	}
	if (r.nzcv != 0x90000000) {
		printf("  nzcv: expected 0x90000000, got %#lx\n", (unsigned long)r.nzcv);
		fail("the flags");
	}
	if (r.fpcr != 0x400000 || r.fpsr != 0x08000009) {
		printf("  fpcr/fpsr: expected 0x400000/0x8000009, got %#lx/%#lx\n",
		       (unsigned long)r.fpcr, (unsigned long)r.fpsr);
		fail("the FP control and status");
	}
	for (int i = 0; i < 32; i++) {
		int ok = 1;

		for (int k = 0; k < 16; k++)
			ok &= r.q[i][k] == 0x80 + i;
		if (!ok) {
			printf("  q%d: expected all %#x, got %02x %02x %02x %02x ...\n", i, 0x80 + i,
			       r.q[i][0], r.q[i][1], r.q[i][2], r.q[i][3]);
			snprintf(what, sizeof(what), "q%d", i);
			fail(what);
		}
	}
	/* Informative: Linux touches nothing below sp, gx's trampoline does
	 * (it is where the guest's state is saved for every patched svc as
	 * well). What matters is how far down it reaches. */
	for (int i = 0; i < 2048; i++)
		if (r.below[i] != 0x5a) {
			changed++;
			if (first < 0)
				first = i;
			last = i;
		}
	if (changed)
		printf("  %d bytes below sp changed, between sp-%d and sp-%d\n",
		       changed, 2048 - first, 2048 - last - 1);
	else
		printf("  nothing below sp changed\n");
}

int main(void)
{
	void *lib = dlopen("/lib/libgx-unpatched.so", RTLD_NOW);
	raw_svc svc;

	if (!lib) {
		printf("dlopen: %s\n", dlerror());
		fail("dlopen /lib/libgx-unpatched.so");
		return 1;
	}
	svc = (raw_svc)dlsym(lib, "gx_unpatched_svc");
	if (!svc) {
		printf("dlsym: %s\n", dlerror());
		fail("dlsym gx_unpatched_svc");
		return 1;
	}
	check("number in the code", 0, svc);
	check("number only in x8", 1, svc);
	puts(failures ? "FAILED" : "PASS");
	return failures != 0;
}
