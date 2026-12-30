// Plan 9 arm64 syscall thunks for the cc9 runtime (the arm64 counterpart of
// agent9's cc9/test/n9syscall.s). clang emits AAPCS64: args in x0..x7. The
// 9front arm64 kernel takes the syscall number in R0 and reads the arguments
// from the user stack as 8-byte slots starting at SP+8 (see
// /sys/src/9/arm64/trap.c:/^syscall and /sys/src/libc/9syscall/mkfile). The
// result comes back in R0; every other register is restored from the Ureg, so
// unlike amd64 there is nothing callee-saved to protect.
	.text

	.macro SYS name, num
	.globl \name
	.type \name, %function
\name:
	sub	sp, sp, #64
	stp	x0, x1, [sp, #8]
	stp	x2, x3, [sp, #24]
	stp	x4, x5, [sp, #40]
	mov	x0, #\num
	svc	#0
	add	sp, sp, #64
	ret
	.endm

	SYS n9raw_chdir, 3
	SYS n9_close, 4
	SYS n9_dup, 5
	SYS n9_alarm, 6
	SYS n9raw_exec, 7
	SYS n9_exits, 8
	SYS n9raw_open, 14
	SYS n9_sleep, 17
	SYS n9_rfork, 19
	SYS n9_pipe, 21
	SYS n9raw_create, 22
	SYS n9_fd2path, 23
	SYS n9_brk, 24
	SYS n9raw_remove, 25
	SYS n9_notify, 28
	SYS n9_noted, 29
	SYS n9_segattach, 30
	SYS n9_segdetach, 31
	SYS n9_segfree, 32
	SYS n9raw_semacquire, 37
	SYS n9_semrelease, 38
	SYS n9_seek, 39
	SYS n9_errstr, 41
	SYS n9raw_stat, 42
	SYS n9_fstat, 43
	SYS n9raw_wstat, 44
	SYS n9_fwstat, 45
	SYS n9_await, 47
	SYS n9_pread, 50
	SYS n9_pwrite, 51
	SYS n9_tsemacquire, 52

// long n9_rfork_thread(void *stacktop, void (*fn)(void*), void *arg)
// rfork(RFPROC|RFMEM|RFNOWAIT). The child gets a copy of the parent's
// registers with R0 = 0 (forkchild), so fn/arg/stack ride in x19..x21; the
// globals are kept because the amd64 runtime exports them.
	.data
	.globl n9_th_stack
	.globl n9_th_fn
	.globl n9_th_arg
	.p2align 3
n9_th_stack: .quad 0
n9_th_fn:    .quad 0
n9_th_arg:   .quad 0
	.text
	.globl n9_rfork_thread
	.type n9_rfork_thread, %function
n9_rfork_thread:
	stp	x19, x20, [sp, #-48]!
	stp	x21, x30, [sp, #16]
	mov	x19, x0
	mov	x20, x1
	mov	x21, x2
	mov	x9, #112
	sub	sp, sp, #32
	str	x9, [sp, #8]
	mov	x0, #19
	svc	#0
	cbz	x0, 1f
	add	sp, sp, #32
	ldp	x21, x30, [sp, #16]
	ldp	x19, x20, [sp], #48
	ret
1:	// child: own copy of the stack page; switch before touching anything
	and	x19, x19, #-16
	mov	sp, x19
	mov	x29, #0
	mov	x0, x21
	blr	x20
	sub	sp, sp, #32
	str	xzr, [sp, #8]
	mov	x0, #8
	svc	#0
2:	b	2b

// cc9_notetramp: the note handler the kernel enters. On arm64 the kernel
// builds: sp+8 = Ureg*, sp+16 = msg*, msg text at sp+24 (trap.c:/^notify), and
// R0 = Ureg*. Hand the frame base to the C handler, then noted(disposition).
	.globl cc9_notetramp
	.type cc9_notetramp, %function
cc9_notetramp:
	mov	x0, sp
	mov	x9, sp
	sub	x9, x9, #64
	and	x9, x9, #-16
	mov	sp, x9
	bl	cc9_note_handler
	bl	n9_noted
3:	b	3b
