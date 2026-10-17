.macro CODE_BEGIN name
    .section .text.\name, "ax", %progbits
    .global \name
    .type \name, %function
    .align 2
    .cfi_startproc
\name:
.endm

.macro CODE_END
    .cfi_endproc
.endm

// gx: this is libnx's nx/source/runtime/exception.s (ISC license, copyright
// the libnx authors), with one addition at the top of the entry: reads of the
// virtual counter are emulated. Horizon lets programs read the physical
// counter (cntpct_el0) but traps cntvct_el0, which Linux programs read freely;
// Chromium does for its clocks. The two count the same thing here.

// Called by crt0 when the args at the time of entry indicate an exception occured.

.weak __libnx_exception_handler

.weak __libnx_exception_entry
CODE_BEGIN __libnx_exception_entry
    cmp x1, #0
    beq __libnx_exception_entry_abort

    // x1 is the context the kernel resumes from: x0-x8, lr (72), sp (80),
    // pc (88), pstate, afsr0, afsr1, esr (108), far. Everything else is as
    // the thread left it, so only x0-x8 and x30 may be used here.
    ldr w2, [x1, #108]
    lsr w2, w2, #26
    cmp w2, #0x18               // a trapped system register access?
    bne .Lgx_not_counter
    ldr x2, [x1, #88]
    ldr w3, [x2]
    and w4, w3, #0xffffffe0
    mov w5, #0xe040             // mrs xN, cntvct_el0
    movk w5, #0xd53b, lsl #16
    cmp w4, w5
    bne .Lgx_not_counter
    mrs x4, cntpct_el0
    and x3, x3, #31
    cmp x3, #8
    bhi 1f
    str x4, [x1, x3, lsl #3]    // x0-x8 come back from the context
    b .Lgx_counter_done
1:  cmp x3, #30
    bne 2f
    str x4, [x1, #72]
    b .Lgx_counter_done
2:  cmp x3, #31
    beq .Lgx_counter_done
    adr x5, .Lgx_counter_table
    sub x3, x3, #9
    add x5, x5, x3, lsl #3
    br x5
.Lgx_counter_table:
    .irp n, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29
    mov x\n, x4
    b .Lgx_counter_done
    .endr
.Lgx_counter_done:
    add x2, x2, #4              // on to the next instruction
    str x2, [x1, #88]
    mov w0, wzr
    bl svcReturnFromException
    b .
.Lgx_not_counter:
    // gx, a second addition: a jump or an access that memory refused may be
    // to memory that is writable or executable by turns (gmem.c), which the
    // fault is there to turn around. To find out takes C, and everything C
    // may change is the thread's still, so it is kept: x9-x18 and the vector
    // registers.
    // And a third: an svc #0, a system call Horizon does not have, from
    // code whose svcs gx left as they are (gmem.c). It goes to its veneer.
    ldr w2, [x1, #108]
    lsr w2, w2, #26
    cmp w0, #0x301              // ThreadExceptionDesc_BadSVC
    bne 0f
    mov w2, #0x15
0:  cmp w2, #0x15               // svc
    beq 1f
    // By what the kernel says of it first (w0): a jump refused came once
    // (run 51) with an ESR whose class was neither abort, went unhandled,
    // and the thread died holding the browser's locks.
    cmp w0, #0x100              // ThreadExceptionDesc_InstructionAbort
    beq 1f
    cmp w2, #0x20               // instruction abort
    beq 1f
    cmp w2, #0x24               // data abort
    beq 1f
    cmp w0, #0x101              // ThreadExceptionDesc_Other: a data abort, mostly
    bne .Lgx_not_ours
1:  mov x3, sp
    // The stack to use is the one the thread was on (sp of the context),
    // not the one given here: that one is a corner of the thread's local
    // storage, with room for little. Below the context too, should the
    // kernel have put it on that stack.
    ldr x4, [x1, #80]
    // But not for a fault within 128 KB of that sp: the thread's stack may
    // be growing into pages gmem commits when first touched (gmem.c,
    // is_lazy()), and the handler would fault there again. Those take a
    // stack of gx's own, one thread at a time (x8: its lock, held by this
    // frame; nothing else uses x8 here, and the kernel gives x0-x8 back).
    mov x8, xzr
    cmp w2, #0x15               // not for an svc: its far is an old one
    b.eq 7f
    ldr x5, [x1, #112]
    sub x5, x5, x4
    add x5, x5, #0x20, lsl #12
    cmp x5, #0x40, lsl #12
    b.hs 7f
    adrp x8, gx_emergency_lock
    add x8, x8, :lo12:gx_emergency_lock
8:  ldaxr w6, [x8]
    cbnz w6, 10f
    mov w6, #1
    stxr w7, w6, [x8]
    cbnz w7, 8b
    b 11f
    // Taken: asleep a while rather than spinning, so that a holder of a
    // lower priority runs (Horizon gives no turns across priorities).
10: clrex
    stp x0, x1, [sp, #-48]!     // an svc may change x0-x8: kept on the
    stp x2, x3, [sp, #16]       // handler's own small stack (libnx uses it too)
    str x8, [sp, #32]
    mov x0, #50000              // 50 us
    svc #0x0b                   // svcSleepThread
    ldr x8, [sp, #32]
    ldp x2, x3, [sp, #16]
    ldp x0, x1, [sp], #48
    b 8b
11:
    adrp x4, gx_emergency_top
    add x4, x4, :lo12:gx_emergency_top
    b 9f
7:  sub x5, x4, x1
    cmp x5, #4096
    csel x4, x1, x4, lo
9:  sub x4, x4, #1024
    and x4, x4, #~15
    str x8, [x4, #640]
    stp x0, x1, [x4, #0]
    stp x9, x10, [x4, #16]
    stp x11, x12, [x4, #32]
    stp x13, x14, [x4, #48]
    stp x15, x16, [x4, #64]
    stp x17, x18, [x4, #80]
    stp x3, x29, [x4, #96]
    mrs x5, fpcr
    mrs x6, fpsr
    stp x5, x6, [x4, #112]
    add x5, x4, #128
    .irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
    str q\n, [x5, #(\n * 16)]
    .endr
    mov sp, x4
    cmp w2, #0x15
    bne 3f
    add x0, x1, #88             // where the thread goes on from
    bl gx_nx_svc
    b 4f
3:  cmp w2, #0x20
    cset w4, eq                 // as a jump? by the class,
    cmp w0, #0x100
    cset w5, eq                 // or by what the kernel says
    orr w4, w4, w5
    ldr x0, [x1, #112]          // the address that was refused (x1: the context, read before w1 is set)
    ldr w2, [x1, #108]          // and the esr: its fault status says whether it was the permission
    ldr x3, [x1, #88]           // the pc and the lr: who it was, for gmem's record of turns
    ldr x6, [x1, #72]
    mov w1, w4
    mov x4, x6
    bl gx_nx_fault
4:  mov w7, w0
    mov x4, sp
    add x5, x4, #128
    .irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
    ldr q\n, [x5, #(\n * 16)]
    .endr
    ldp x5, x6, [x4, #112]
    msr fpcr, x5
    msr fpsr, x6
    ldp x9, x10, [x4, #16]
    ldp x11, x12, [x4, #32]
    ldp x13, x14, [x4, #48]
    ldp x15, x16, [x4, #64]
    ldp x17, x18, [x4, #80]
    ldp x3, x29, [x4, #96]
    ldp x0, x1, [x4, #0]
    mov sp, x3
    ldr x5, [x4, #640]          // the emergency stack, given back last
    cbz x5, 6f
    stlr wzr, [x5]
6:  cbz w7, .Lgx_not_ours
    mov w0, wzr                 // turned around: the thread tries again
    bl svcReturnFromException
    b .
.Lgx_not_ours:

    // Abort exception handling when __libnx_exception_handler is not defined.
    adrp x5, :got:__libnx_exception_handler
    ldr x5, [x5, #:got_lo12:__libnx_exception_handler]
    cmp x5, #0
    beq __libnx_exception_entry_abort

    // Load IsCurrentProcessBeingDebugged.

    stp x9, x10, [sp, #-16]!
    stp x11, x12, [sp, #-16]!
    stp x13, x14, [sp, #-16]!
    stp x15, x16, [sp, #-16]!
    stp x17, x18, [sp, #-16]!
    stp x19, x20, [sp, #-16]!
    str x21, [sp, #-16]!

    stp x0, x1, [sp, #-16]!
    sub sp, sp, #16

    mov x0, sp
    mov x1, #8
    mov w2, wzr
    mov x3, #0
    bl svcGetInfo
    mov w6, w0
    ldr x7, [sp], #16

    ldp x0, x1, [sp], #16

    ldr x21, [sp], #16
    ldp x19, x20, [sp], #16
    ldp x17, x18, [sp], #16
    ldp x15, x16, [sp], #16
    ldp x13, x14, [sp], #16
    ldp x11, x12, [sp], #16
    ldp x9, x10, [sp], #16

    // Abort when svcGetInfo failed.
    cbnz w6, __libnx_exception_entry_abort

    // Abort when IsCurrentProcessBeingDebugged is set where __nx_exception_ignoredebug==0.
    adrp x6, __nx_exception_ignoredebug
    ldr  w5, [x6, #:lo12:__nx_exception_ignoredebug]

    cbnz w5, __libnx_exception_entry_start
    cbnz x7, __libnx_exception_entry_abort

__libnx_exception_entry_start:
    adrp x2, __nx_exceptiondump
    add  x2, x2, #:lo12:__nx_exceptiondump
    mov x5, x2

    // error_desc
    str w0, [x2], #4
    // pad
    str wzr, [x2], #4
    str wzr, [x2], #4
    str wzr, [x2], #4

    // GPRs 0..8
    ldp x3, x4, [x1]
    str x5, [x1], #16 // x0 = __nx_exceptiondump
    stp x3, x4, [x2], #16
    ldp x3, x4, [x1], #16
    stp x3, x4, [x2], #16
    ldp x3, x4, [x1], #16
    stp x3, x4, [x2], #16
    ldp x3, x4, [x1], #16
    stp x3, x4, [x2], #16
    ldr x3, [x1], #8
    str x3, [x2], #8

    // GPRs 9..28
    str x9, [x2], #8
    stp x10, x11, [x2], #16
    stp x12, x13, [x2], #16
    stp x14, x15, [x2], #16
    stp x16, x17, [x2], #16
    stp x18, x19, [x2], #16
    stp x20, x21, [x2], #16
    stp x22, x23, [x2], #16
    stp x24, x25, [x2], #16
    stp x26, x27, [x2], #16
    str x28, [x2], #8

    // fp
    str x29, [x2], #8

    // lr
    ldr x3, [x1], #8
    str x3, [x2], #8

    // sp
    adrp x4, __nx_exception_stack
    add  x4, x4, #:lo12:__nx_exception_stack

    adrp x5, __nx_exception_stack_size
    ldr  x5, [x5, #:lo12:__nx_exception_stack_size]
    add x4, x4, x5

    ldr x3, [x1]
    str x4, [x1], #8 // sp = __nx_exception_stack + __nx_exception_stack_size
    str x3, [x2], #8

    // elr_el1 (pc)
    adrp x4, __libnx_exception_returnentry
    add  x4, x4, #:lo12:__libnx_exception_returnentry

    ldr x3, [x1]
    str x4, [x1], #8 // elr_el1 = __libnx_exception_returnentry
    str x3, [x2], #8

    // padding
    str xzr, [x2], #8

    // fpu_gprs
    stp q0, q1, [x2], #32
    stp q2, q3, [x2], #32
    stp q4, q5, [x2], #32
    stp q6, q7, [x2], #32
    stp q8, q9, [x2], #32
    stp q10, q11, [x2], #32
    stp q12, q13, [x2], #32
    stp q14, q15, [x2], #32
    stp q16, q17, [x2], #32
    stp q18, q19, [x2], #32
    stp q20, q21, [x2], #32
    stp q22, q23, [x2], #32
    stp q24, q25, [x2], #32
    stp q26, q27, [x2], #32
    stp q28, q29, [x2], #32
    stp q30, q31, [x2], #32

    // 4 u32s: pstate, afsr0, afsr1, and esr.
    ldr w3, [x1], #4
    str w3, [x2], #4
    ldr w3, [x1], #4
    str w3, [x2], #4
    ldr w3, [x1], #4
    str w3, [x2], #4
    ldr w3, [x1], #4
    str w3, [x2], #4

    //far
    ldr x3, [x1], #8
    str x3, [x2], #8

    mov w0, wzr
    b __libnx_exception_entry_end

__libnx_exception_entry_abort:
    mov w0, #0xf801
__libnx_exception_entry_end:
    bl svcReturnFromException
    b .
CODE_END

// Jumped to by kernel in svcReturnFromException via the overridden elr_el1, with x0 set to __nx_exceptiondump.
CODE_BEGIN __libnx_exception_returnentry
    bl __libnx_exception_handler

    mov w0, wzr
    mov x1, #0
    mov x2, #0
    bl svcBreak
    b .
CODE_END


// gx: the stack of the handler for faults near the thread's stack pointer
// (see above), and its lock.
    .section .bss.gx_emergency, "aw", %nobits
    .align 4
gx_emergency_lock:
    .space 16
gx_emergency_stack:
    .space 0x10000
gx_emergency_top:
