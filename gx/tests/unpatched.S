/*
 * libgx-unpatched.so: a raw `svc #0` in code gx leaves as it is (gsys.c
 * leaves the svcs of a file of this name unpatched, as it does Widevine's).
 * Under qemu-user the svc is carried out by qemu; on the console it is the
 * exception Horizon raises for it, and gx's way back from that exception
 * (nx/exception.S, the veneer, tramp.S) is what the test is about.
 *
 *   long gx_unpatched_svc(long nr, int mode, struct regs *after);
 *
 * Sets every register the kernel is to leave alone to a known value, fills
 * the 2048 bytes below sp, does the svc, and stores what came out of it in
 * *after (tests/rawsvc.c compares). mode 0 puts the number in x8 with a mov
 * right before the svc, as most code does; mode 1 loads it from memory, so
 * that nothing in the code says what it is.
 *
 * struct regs: x0-x30 at 0, sp 248, nzcv 256, fpcr 264, fpsr 272, q0-q31 at
 * 280, the 2048 bytes below sp at 792.
 */
	.text
	.global gx_unpatched_svc
	.type gx_unpatched_svc, %function
	.balign 4
gx_unpatched_svc:
	stp	x29, x30, [sp, #-176]!
	mov	x29, sp
	stp	x19, x20, [sp, #16]
	stp	x21, x22, [sp, #32]
	stp	x23, x24, [sp, #48]
	stp	x25, x26, [sp, #64]
	stp	x27, x28, [sp, #80]
	stp	d8, d9,   [sp, #96]
	stp	d10, d11, [sp, #112]
	stp	d12, d13, [sp, #128]
	stp	d14, d15, [sp, #144]
	mrs	x9, fpcr
	mrs	x10, fpsr
	stp	x9, x10,  [sp, #160]
	sub	sp, sp, #32
	stp	x0, x1, [sp]		/* nr, mode */
	str	x2, [sp, #16]		/* after */

	/* 0x5a below sp, 2048 bytes. */
	mov	x9, #0x5a5a
	movk	x9, #0x5a5a, lsl #16
	movk	x9, #0x5a5a, lsl #32
	movk	x9, #0x5a5a, lsl #48
	sub	x10, sp, #2048
	mov	x11, #256
1:	str	x9, [x10], #8
	subs	x11, x11, #1
	b.ne	1b

	/* Flags: N and V. Nothing below may change them. */
	mov	x9, #0x90000000
	msr	nzcv, x9
	/* FP control: round towards plus infinity; status: QC, UFC, IOC. */
	mov	x9, #0x400000
	msr	fpcr, x9
	mov	x9, #0x0009
	movk	x9, #0x0800, lsl #16
	msr	fpsr, x9
	/* q0-q31: every byte 0x80 + the number. */
	.irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
	movi	v\n\().16b, #(0x80 + \n)
	.endr
	/* x1-x7, x9-x30: every byte the number plus one. x17 holds the unit
	 * until the end; x8 is set last, by mode. */
	ldr	x12, [sp, #8]		/* mode, before x12 is taken */
	mov	x17, #0x0101
	movk	x17, #0x0101, lsl #16
	movk	x17, #0x0101, lsl #32
	movk	x17, #0x0101, lsl #48
	cbnz	x12, 3f
	mov	x0, x17
	add	x1, x0, x17
	add	x2, x1, x17
	add	x3, x2, x17
	add	x4, x3, x17
	add	x5, x4, x17
	add	x6, x5, x17
	add	x7, x6, x17
	add	x9, x7, x17, lsl #1
	add	x10, x9, x17
	add	x11, x10, x17
	add	x12, x11, x17
	add	x13, x12, x17
	add	x14, x13, x17
	add	x15, x14, x17
	add	x16, x15, x17
	add	x18, x16, x17, lsl #1
	add	x19, x18, x17
	add	x20, x19, x17
	add	x21, x20, x17
	add	x22, x21, x17
	add	x23, x22, x17
	add	x24, x23, x17
	add	x25, x24, x17
	add	x26, x25, x17
	add	x27, x26, x17
	add	x28, x27, x17
	add	x29, x28, x17
	add	x30, x29, x17
	add	x17, x16, x17
	mov	x8, #172		/* getpid: the number is in the code */
	svc	#0
	b	4f
3:	mov	x0, x17
	add	x1, x0, x17
	add	x2, x1, x17
	add	x3, x2, x17
	add	x4, x3, x17
	add	x5, x4, x17
	add	x6, x5, x17
	add	x7, x6, x17
	add	x9, x7, x17, lsl #1
	add	x10, x9, x17
	add	x11, x10, x17
	add	x12, x11, x17
	add	x13, x12, x17
	add	x14, x13, x17
	add	x15, x14, x17
	add	x16, x15, x17
	add	x18, x16, x17, lsl #1
	add	x19, x18, x17
	add	x20, x19, x17
	add	x21, x20, x17
	add	x22, x21, x17
	add	x23, x22, x17
	add	x24, x23, x17
	add	x25, x24, x17
	add	x26, x25, x17
	add	x27, x26, x17
	add	x28, x27, x17
	add	x29, x28, x17
	add	x30, x29, x17
	add	x17, x16, x17
	ldr	x8, [sp]		/* the number comes from memory */
	svc	#0

	/* What came out: x16 is put aside, then used to reach *after. */
4:	str	x16, [sp, #24]
	ldr	x16, [sp, #16]
	stp	x0, x1,   [x16, #0]
	stp	x2, x3,   [x16, #16]
	stp	x4, x5,   [x16, #32]
	stp	x6, x7,   [x16, #48]
	stp	x8, x9,   [x16, #64]
	stp	x10, x11, [x16, #80]
	stp	x12, x13, [x16, #96]
	stp	x14, x15, [x16, #112]
	str	x17,      [x16, #136]
	stp	x18, x19, [x16, #144]
	stp	x20, x21, [x16, #160]
	stp	x22, x23, [x16, #176]
	stp	x24, x25, [x16, #192]
	stp	x26, x27, [x16, #208]
	stp	x28, x29, [x16, #224]
	str	x30,      [x16, #240]
	ldr	x17, [sp, #24]
	str	x17, [x16, #128]
	mov	x17, sp
	str	x17, [x16, #248]
	mrs	x17, nzcv
	str	x17, [x16, #256]
	mrs	x17, fpcr
	str	x17, [x16, #264]
	mrs	x17, fpsr
	str	x17, [x16, #272]
	add	x17, x16, #280
	.irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
	str	q\n, [x17, #(\n * 16)]
	.endr
	add	x17, x16, #792
	sub	x18, sp, #2048
	mov	x19, #256
5:	ldr	x20, [x18], #8
	str	x20, [x17], #8
	subs	x19, x19, #1
	b.ne	5b
	ldr	x0, [x16, #0]		/* the svc's result */

	add	sp, sp, #32
	ldp	x9, x10,  [sp, #160]
	msr	fpcr, x9
	msr	fpsr, x10
	ldp	d8, d9,   [sp, #96]
	ldp	d10, d11, [sp, #112]
	ldp	d12, d13, [sp, #128]
	ldp	d14, d15, [sp, #144]
	ldp	x19, x20, [sp, #16]
	ldp	x21, x22, [sp, #32]
	ldp	x23, x24, [sp, #48]
	ldp	x25, x26, [sp, #64]
	ldp	x27, x28, [sp, #80]
	ldp	x29, x30, [sp], #176
	ret
	.size gx_unpatched_svc, . - gx_unpatched_svc
	.section .note.GNU-stack, "", %progbits
