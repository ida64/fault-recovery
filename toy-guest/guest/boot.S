#include "abi.h"

#define PTE_NORMAL 0x703                 /* valid page, attr 0, inner shareable, AF */
#define PTE_RO     (1 << 7)
#define PTE_XN     (3 << 53)             /* PXN | UXN */

/* 36-bit VA, 16K granule, WBWA inner-shareable walks, TTBR1 off, 36-bit PA.
 * HA/HD stay 0: the table walker must never write to RAM by itself. */
#define TCR_VALUE  (28 | (1 << 8) | (1 << 10) | (3 << 12) | (2 << 14) | \
                    (28 << 16) | (1 << 23) | (1 << 30) | (1 << 32))
#define SCTLR_VALUE 0x30d0180d           /* RES1 | I | SA | C | M */

/* ---- Boot stub. Entered at EL1h, MMU off, DAIF masked. ---- */
.section .text.boot, "ax"
.globl _start
_start:
    msr     daifset, #0xf
    adrp    x0, vectors
    add     x0, x0, :lo12:vectors
    msr     vbar_el1, x0
    adrp    x0, stack_top
    add     x0, x0, :lo12:stack_top
    mov     sp, x0
    mov     x0, #(3 << 20)               /* FP/SIMD on */
    msr     cpacr_el1, x0
    isb

    /* L3: identity-map RAM; text and rodata RO+X, the rest RW+XN. */
    adrp    x9, l3_table
    adrp    x10, __text_end
    ldr     x1, =RAM_BASE
    ldr     x2, =(RAM_BASE + RAM_SIZE)
    ldr     x3, =(PTE_NORMAL | PTE_RO)
    ldr     x4, =(PTE_NORMAL | PTE_XN)
    mov     x5, x9
1:  cmp     x1, x10
    csel    x6, x3, x4, lo
    orr     x6, x6, x1
    str     x6, [x5], #8
    add     x1, x1, #PAGE_SIZE
    cmp     x1, x2
    b.lo    1b

    ldr     x1, =(HOLE_IPA | PTE_NORMAL | PTE_XN)
    ldr     x2, =((HOLE_VA - RAM_BASE) >> PAGE_SHIFT)
    str     x1, [x9, x2, lsl #3]

    /* L2: one 32M entry pointing at the L3 table. */
    adrp    x8, l2_table
    orr     x1, x9, #3
    str     x1, [x8, #((RAM_BASE >> 25) * 8)]

    /* Those stores bypassed the cache; drop any stale lines over them. */
    dmb     sy
    mov     x1, x8
    add     x2, x8, #(2 * PAGE_SIZE)     /* l2_table and l3_table are adjacent */
2:  dc      ivac, x1
    add     x1, x1, #64
    cmp     x1, x2
    b.lo    2b
    dsb     sy

    mov     x1, #0xff                    /* attr 0: normal write-back */
    msr     mair_el1, x1
    ldr     x1, =TCR_VALUE
    msr     tcr_el1, x1
    msr     ttbr0_el1, x8
    isb
    tlbi    vmalle1is
    dsb     ish
    ic      iallu
    dsb     ish
    isb
    ldr     x1, =SCTLR_VALUE
    msr     sctlr_el1, x1
    isb

    adrp    x0, recovery_trampoline
    add     x0, x0, :lo12:recovery_trampoline
    hvc     #HVC_BOOTED
    bl      guest_main
    b       .                            /* HVC_DONE does not return */
.ltorg

.text

/* ---- Fatal handler. No stack, no memory, no register writes: any of those may
 * be what broke. The VMM works out the vector from PC - VBAR_EL1. ---- */
.balign 0x800
vectors:
.rept 16
    .balign 0x80
    hvc     #HVC_DIED
    b       .
.endr
.balign 0x80

/* ---- Trampoline. The VMM lands here after a rollback with the caller's
 * registers and x0 = -EIO. PTEs may have been rolled back under the TLB. ---- */
recovery_trampoline:
    dsb     ishst
    tlbi    vmalle1is
    dsb     ish
    isb
    ret

/* ---- Service entries. At the HVC every register still belongs to the caller,
 * and x30 is where a clean return lands. ---- */
.macro SERVICE name, id
.globl \name
\name:
    hvc     #(HVC_ENTER + \id)
    b       do_\name
.endm
    SERVICE svc_counter, SVC_COUNTER
    SERVICE svc_list, SVC_LIST
    SERVICE svc_lock, SVC_LOCK
    SERVICE svc_remap, SVC_REMAP

/* ---- void crash_now(kind): wreck SP and every register but x0, then die. ---- */
.globl crash_now
crash_now:
    mov     x1, #0xdead
.irp n, 2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30
    mov     x\n, x1
.endr
.irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    dup     v\n\().2d, x1
.endr
    mov     sp, x1
    mov     x1, #0
    cmp     x0, #CRASH_UNDEF
    b.eq    1f
    cmp     x0, #CRASH_JUMP
    b.eq    2f
    cmp     x0, #CRASH_BRK
    b.eq    3f
    cmp     x0, #CRASH_STAGE2
    b.eq    4f
    str     x1, [x1]
1:  udf     #0
2:  br      x1
3:  brk     #0
4:  ldr     x1, =HOLE_VA
    ldr     x1, [x1]
    b       .
.ltorg

/* ---- long call_probed(fn, &intact): call fn() with sentinels in every
 * callee-saved register and report whether they survived. ---- */
.globl call_probed
call_probed:
    stp     x29, x30, [sp, #-176]!
    stp     x19, x20, [sp, #16]
    stp     x21, x22, [sp, #32]
    stp     x23, x24, [sp, #48]
    stp     x25, x26, [sp, #64]
    stp     x27, x28, [sp, #80]
    stp     d8, d9, [sp, #96]
    stp     d10, d11, [sp, #112]
    stp     d12, d13, [sp, #128]
    stp     d14, d15, [sp, #144]
    str     x1, [sp, #160]
.irp n, 19,20,21,22,23,24,25,26,27,28,29
    mov     x\n, #(0x5a00 + \n)
.endr
.irp n, 8,9,10,11,12,13,14,15
    fmov    d\n, #\n
.endr
    blr     x0
    mov     x2, #1
.irp n, 19,20,21,22,23,24,25,26,27,28,29
    mov     x3, #(0x5a00 + \n)
    cmp     x\n, x3
    csel    x2, x2, xzr, eq
.endr
.irp n, 8,9,10,11,12,13,14,15
    fmov    d0, #\n
    fcmp    d\n, d0
    csel    x2, x2, xzr, eq
.endr
    ldr     x1, [sp, #160]
    str     x2, [x1]
    ldp     x19, x20, [sp, #16]
    ldp     x21, x22, [sp, #32]
    ldp     x23, x24, [sp, #48]
    ldp     x25, x26, [sp, #64]
    ldp     x27, x28, [sp, #80]
    ldp     d8, d9, [sp, #96]
    ldp     d10, d11, [sp, #112]
    ldp     d12, d13, [sp, #128]
    ldp     d14, d15, [sp, #144]
    ldp     x29, x30, [sp], #176
    ret

.bss
.balign PAGE_SIZE
l2_table:
    .skip   PAGE_SIZE
.globl l3_table
l3_table:
    .skip   PAGE_SIZE
    .skip   2 * PAGE_SIZE
stack_top:
