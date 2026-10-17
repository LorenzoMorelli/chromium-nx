/*
 * cdm.c - in libgxvideo.so with video.c: lets the browser start Widevine more
 * than once in its one process.
 *
 * Chromium keeps one service for Widevine per site, each in a process of its
 * own, and each loads the CDM through media::CdmModule, of which a process
 * has one. With --single-process the services are threads of the one
 * process: the second site that uses Widevine (or the first, again, after its
 * service went idle five seconds) finds the CdmModule already initialized,
 * and CdmModule::Initialize() stops the browser on its
 * CHECK(!initialized_) "CdmModule can only be initialized once!".
 *
 * The CHECK's branch is turned to the function's own "return true", so that a
 * second service uses the CDM the first one loaded (and calls its
 * InitializeCdmModule once more, which Widevine takes). The function is found
 * by its first instructions, as the compiler made them for Chromium 154 on
 * arm64:
 *
 *	ldrb	w8, [x0]		initialized_
 *	cmp	w8, #0x1
 *	b.eq	<brk #0>		the CHECK
 *	mov	w8, #0x1
 *	mov	x19, x0
 *	mov	x20, x1
 *	strb	w8, [x0], #8		initialized_ = true
 *
 * and its "return true" (mov w0, #1, then a jump to the epilogue that a
 * "return false" falls into) a little before the brk. Anything else, or more
 * than one such place, and nothing is touched.
 *
 * This runs before main(), when the process has one thread: no other can be
 * running the page while it is writable.
 */
#define _GNU_SOURCE
#include <elf.h>
#include <link.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define LDRB_W8_X0 0x39400008u
#define CMP_W8_1 0x7100051fu
#define MOV_W8_1 0x52800028u
#define MOV_X19_X0 0xaa0003f3u
#define MOV_X20_X1 0xaa0103f4u
#define STRB_W8_X0_8 0x38008408u
#define BRK_0 0xd4200000u
#define MOV_W0_1 0x52800020u
#define MOV_W0_WZR 0x2a1f03e0u

static void say(const char *text)
{
	(void)!write(2, text, strlen(text));
}

/* Where a b.eq (b.cond with cond 0) or a b jumps, or NULL if insn is not one. */
static const uint32_t *b_eq_target(const uint32_t *at)
{
	int32_t imm = (int32_t)(*at << 8) >> 13;   /* imm19, sign-extended */

	return (*at & 0xff00001fu) == 0x54000000u ? at + imm : NULL;
}

static const uint32_t *b_target(const uint32_t *at)
{
	int32_t imm = (int32_t)(*at << 6) >> 6;    /* imm26, sign-extended */

	return (*at & 0xfc000000u) == 0x14000000u ? at + imm : NULL;
}

/* The CHECK's b.eq of CdmModule::Initialize at p, and its "return true". */
static int is_check(const uint32_t *p, const uint32_t **return_true)
{
	const uint32_t *brk = b_eq_target(p + 2);

	*return_true = NULL;
	if (p[1] != CMP_W8_1 || p[3] != MOV_W8_1 || p[4] != MOV_X19_X0 || p[5] != MOV_X20_X1 ||
	    p[6] != STRB_W8_X0_8 || !brk || brk <= p || brk - p > 0x1000 || *brk != BRK_0)
		return 0;
	for (const uint32_t *q = brk - 2; q > brk - 64; q--) {
		const uint32_t *epilogue = b_target(q + 1);

		if (*q == MOV_W0_1 && epilogue && epilogue > p && epilogue < q &&
		    epilogue[-1] == MOV_W0_WZR) {
			*return_true = q;
			return 1;
		}
	}
	return 0;
}

static int look(struct dl_phdr_info *info, size_t size, void *unused)
{
	static const uint32_t start[2] = { LDRB_W8_X0, CMP_W8_1 };
	const uint32_t *found = NULL, *return_true = NULL;
	int count = 0;

	(void)size;
	(void)unused;
	for (int i = 0; i < info->dlpi_phnum; i++) {
		const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
		const char *from = (const char *)info->dlpi_addr + ph->p_vaddr, *to = from + ph->p_filesz;
		const char *at = from;

		if (ph->p_type != PT_LOAD || !(ph->p_flags & PF_X))
			continue;
		while ((at = memmem(at, to - at, start, sizeof(start))) && to - at >= 7 * 4) {
			const uint32_t *t;

			if (!((uintptr_t)at & 3) && is_check((const uint32_t *)at, &t)) {
				found = (const uint32_t *)at;
				return_true = t;
				count++;
			}
			at += 4;
		}
	}
	if (count != 1) {
		if (count)
			say("gx: cdm: CdmModule::Initialize found more than once: left alone\n");
		return 1;
	}
	{
		uint32_t *insn = (uint32_t *)(found + 2);
		long page = sysconf(_SC_PAGESIZE);
		void *first = (void *)((uintptr_t)insn & ~(page - 1));
		int32_t imm = (int32_t)(return_true - (const uint32_t *)insn);

		if (mprotect(first, page, PROT_READ | PROT_WRITE)) {
			say("gx: cdm: CdmModule::Initialize cannot be changed: left alone\n");
			return 1;
		}
		*insn = 0x54000000u | ((uint32_t)imm & 0x7ffff) << 5;   /* b.eq return_true */
		__builtin___clear_cache((char *)insn, (char *)(insn + 1));
		if (mprotect(first, page, PROT_READ | PROT_EXEC)) {
			say("gx: cdm: the page of CdmModule::Initialize is no longer code\n");
			return 1;
		}
	}
	say("gx: cdm: Widevine may be started again\n");
	return 1;   /* the program itself comes first, and is the one to look at */
}

__attribute__((constructor)) static void allow_second_cdm(void)
{
	dl_iterate_phdr(look, NULL);
}
