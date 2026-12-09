/* ntk_ms.S - Microsoft x64 variadic entry points of the shim.
 *
 * clang refuses va_start in ms_abi functions, and some kernels are built
 * with clang, so the two variadic ntoskrnl entry points cannot be C with a
 * varargs bridge. The Microsoft x64 ABI is explicit enough to read by hand:
 * argument 1 in rcx, then rdx, r8, r9, then arguments 5.. on the caller's
 * stack over a 32-byte shadow space. Both entry points copy the register
 * arguments and the first stack arguments into a descriptor and call an
 * ordinary ms_abi formatter with it (non-variadic C, so clang compiles it,
 * and it preserves the Microsoft nonvolatile registers for the caller). The
 * descriptor sits above the 32 bytes this frame reserves for the callee's
 * home area: an ms_abi callee owns those bytes and may write into them.
 * The formatter walks the descriptor by the format string, so the tail
 * beyond the recorded slots is never read.
 *
 * Callee side: rcx = the format, rdx = the descriptor pointer. */

#include <linux/linkage.h>
#include <asm/linkage.h>		/* RET: thunk-aware return */

	.text

	SYM_FUNC_START(DbgPrint)		/* rcx = fmt */
	endbr64				/* IBT: the export takes this address */
	push	%rbp
	mov	%rsp, %rbp
	sub	$288, %rsp		/* 32 bytes of callee home area + the slots */
	mov	%rcx, 32(%rsp)		/* slot 0: the format */
	mov	%rdx, 40(%rsp)		/* slot 1 */
	mov	%r8, 48(%rsp)		/* slot 2 */
	mov	%r9, 56(%rsp)		/* slot 3 */
	/* slots 4..11: the caller's stack arguments; entry rsp is %rbp+16,
	 * its first 32 bytes are the shadow space, argument 5 sits at +40.
	 * All eight are read unconditionally: they live inside the caller's
	 * own frame, which the caller had mapped to make this call, so the
	 * reads cannot fault. The formatter only consumes the slots the
	 * format string calls for. */
	mov	%rbp, %rax
	add	$48, %rax		/* = entry rsp + 40: argument 5 */
	mov	0(%rax), %rdx
	mov	%rdx, 64(%rsp)
	mov	8(%rax), %rdx
	mov	%rdx, 72(%rsp)
	mov	16(%rax), %rdx
	mov	%rdx, 80(%rsp)
	mov	24(%rax), %rdx
	mov	%rdx, 88(%rsp)
	mov	32(%rax), %rdx
	mov	%rdx, 96(%rsp)
	mov	40(%rax), %rdx
	mov	%rdx, 104(%rsp)
	mov	48(%rax), %rdx
	mov	%rdx, 112(%rsp)
	mov	56(%rax), %rdx
	mov	%rdx, 120(%rsp)
	mov	32(%rsp), %rcx		/* fmt: ms_abi argument 1 */
	lea	40(%rsp), %rdx		/* slots 1..11: ms_abi argument 2 */
	call	ntk_dbg_impl
	leave
	xor	%eax, %eax		/* STATUS_SUCCESS: DbgPrint returns a status */
	RET
	SYM_FUNC_END(DbgPrint)

	SYM_FUNC_START(DbgPrintEx)		/* rcx = compid, rdx = level, r8 = fmt */
	endbr64				/* IBT: the export takes this address */
	push	%rbp
	mov	%rsp, %rbp
	sub	$288, %rsp
	mov	%r8, 32(%rsp)		/* slot 0: the format */
	mov	%rcx, 40(%rsp)		/* slot 1: component id */
	mov	%rdx, 48(%rsp)		/* slot 2: level */
	mov	%r9, 56(%rsp)		/* slot 3: first variadic argument */
	mov	%rbp, %rax
	add	$48, %rax		/* = entry rsp + 40: stack arguments */
	mov	0(%rax), %rdx
	mov	%rdx, 64(%rsp)
	mov	8(%rax), %rdx
	mov	%rdx, 72(%rsp)
	mov	16(%rax), %rdx
	mov	%rdx, 80(%rsp)
	mov	24(%rax), %rdx
	mov	%rdx, 88(%rsp)
	mov	32(%rax), %rdx
	mov	%rdx, 96(%rsp)
	mov	40(%rax), %rdx
	mov	%rdx, 104(%rsp)
	mov	48(%rax), %rdx
	mov	%rdx, 112(%rsp)
	mov	56(%rax), %rdx
	mov	%rdx, 120(%rsp)
	mov	32(%rsp), %rcx		/* fmt: ms_abi argument 1 */
	lea	40(%rsp), %rdx		/* compid, level, variadic tail: argument 2 */
	call	ntk_dbg_impl_ex
	leave
	xor	%eax, %eax		/* STATUS_SUCCESS: DbgPrintEx returns a status */
	RET
	SYM_FUNC_END(DbgPrintEx)

	.section .note.GNU-stack,"",@progbits
