/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/errno.h>
#include <linux/linkage.h>
#include "../abi.h"

/*
 * long rb_window(long (*handler)(unsigned int, bool), unsigned int cmd, bool bug)
 *
 * Runs handler(cmd, bug) as a transaction. The caller has IRQs masked. The
 * snapshot is taken at the first HVC; a rollback resumes in rb_recover with the
 * registers from that point, so both exits unwind the same frame.
 */
SYM_FUNC_START(rb_window)
	stp	x29, x30, [sp, #-16]!
	mov	x29, sp
	mov	x9, x0
	mov	w0, w1
	mov	w1, w2
	hvc	#HVC_ENTER
	blr	x9
	hvc	#HVC_COMMIT
	ldp	x29, x30, [sp], #16
	ret
SYM_FUNC_END(rb_window)

/*
 * The trampoline: x0 = -EIO. Memory went back in time; the TLB and I-cache did not.
 * The VMM resumes here with interrupts masked, so that none can run on a stale
 * translation, and passes the DAIF bits to put back in x1. For the same reason it
 * keeps the other CPUs stopped until HVC_FLUSHED.
 */
SYM_FUNC_START(rb_recover)
	dsb	ishst
	tlbi	vmalle1is
	dsb	ish
	ic	ialluis
	dsb	ish
	isb
	hvc	#HVC_FLUSHED
	msr	daif, x1
	ldp	x29, x30, [sp], #16
	ret
SYM_FUNC_END(rb_recover)

/*
 * rb_window() with sentinels in x19-x28, which a rollback must bring back. Returns
 * -EUCLEAN if any was lost: C code alone rarely keeps enough live to notice.
 */
SYM_FUNC_START(rb_window_checked)
	stp	x29, x30, [sp, #-96]!
	mov	x29, sp
	stp	x19, x20, [sp, #16]
	stp	x21, x22, [sp, #32]
	stp	x23, x24, [sp, #48]
	stp	x25, x26, [sp, #64]
	stp	x27, x28, [sp, #80]
	.irp	n, 19,20,21,22,23,24,25,26,27,28
	mov	x\n, #(0x5a00 + \n)
	.endr
	bl	rb_window
	mov	x1, #-EUCLEAN
	.irp	n, 19,20,21,22,23,24,25,26,27,28
	mov	x2, #(0x5a00 + \n)
	cmp	x\n, x2
	csel	x0, x0, x1, eq
	.endr
	ldp	x19, x20, [sp, #16]
	ldp	x21, x22, [sp, #32]
	ldp	x23, x24, [sp, #48]
	ldp	x25, x26, [sp, #64]
	ldp	x27, x28, [sp, #80]
	ldp	x29, x30, [sp], #96
	ret
SYM_FUNC_END(rb_window_checked)
