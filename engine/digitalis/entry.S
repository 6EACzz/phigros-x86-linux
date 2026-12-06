// SysV x86_64 ABI boundary for Digitalis's private generated-code convention.
// Derived from the Windows adapter's entry.asm (axrb/direct/digitalis/entry.asm).
//
// RBP points at berberis::ThreadState and the generated regions address guest
// state only through it. [RSP+0..7] is the translator's scratch area (it writes
// MXCSR there with stmxcsr before mirroring the exception bits into
// ThreadState::cpu.emulated_fpsr); [RSP+16..23] holds the dispatch context.
// Regions contain no native calls: every guest branch ends by jumping to
// digitalis_dispatch, and the block budget running out jumps to digitalis_leave.
//
// Differences from the Windows version, all consequences of SysV:
//   - Arguments arrive in rdi/rsi/rdx instead of rcx/rdx/r8.
//   - Only rbx, rbp, r12-r15 are callee-saved, so rdi/rsi need no save
//     (generated code lists both in its allocatable register pool).
//   - All sixteen XMM registers are caller-saved, so none of them is saved
//     here. The Windows version saved xmm6-xmm15, which the Win64 ABI makes
//     nonvolatile; here the pool the translator allocates from is entirely ours
//     to clobber, and a caller cannot rely on any of it.
//   - No unwinding directives: nothing throws across this boundary, so the .seh
//     style prologue has no counterpart. DWARF CFI is emitted anyway so a
//     profiler or gdb can walk out of generated code.
	.text
	.globl	digitalis_enter
	.hidden	digitalis_enter
	.type	digitalis_enter, @function
	.globl	digitalis_leave
	.hidden	digitalis_leave
	.type	digitalis_leave, @function
	.globl	digitalis_dispatch
	.hidden	digitalis_dispatch
	.type	digitalis_dispatch, @function

// One CFI region spans all three entry points: digitalis_dispatch and
// digitalis_leave are entered by direct jumps from generated code with the
// same stack layout digitalis_enter establishes, so a profiler or gdb can walk
// out of a region to the phx::Engine caller.
	.cfi_startproc
	.p2align 4
digitalis_enter:
	pushq	%rbx
	.cfi_adjust_cfa_offset 8
	.cfi_offset %rbx, -16
	pushq	%rbp
	.cfi_adjust_cfa_offset 8
	.cfi_offset %rbp, -24
	pushq	%r12
	.cfi_adjust_cfa_offset 8
	.cfi_offset %r12, -32
	pushq	%r13
	.cfi_adjust_cfa_offset 8
	.cfi_offset %r13, -40
	pushq	%r14
	.cfi_adjust_cfa_offset 8
	.cfi_offset %r14, -48
	pushq	%r15
	.cfi_adjust_cfa_offset 8
	.cfi_offset %r15, -56
	// 24 bytes: eight for the translator's scratch, eight spare, eight for the
	// dispatch context. Six pushes leave the stack eight bytes off alignment;
	// subtracting 24 rather than 16 or 32 leaves it 16-aligned, which is what
	// the SysV call inside EmitSyscall's fast path requires (it subtracts 48,
	// a multiple of 16, so the alignment survives it).
	subq	$24, %rsp
	.cfi_adjust_cfa_offset 24
	movq	%rdx, 16(%rsp)		// dispatch context
	movq	%rdi, %rbp		// ThreadState
	jmp	*%rsi			// enter the region
	.size	digitalis_enter, .-digitalis_enter

// Chains cached regions without returning to the owner for every guest branch.
// All guest registers are already spilled by the region exit, so only the
// volatile scratch registers are used here.
	.p2align 4
digitalis_dispatch:
	movq	16(%rsp), %r10		// dispatch context
	incl	28(%r10)		// ++used: chained blocks count toward the budget
	decl	24(%r10)		// --remaining
	jz	digitalis_leave
	// An interrupt sets the loop budget to one so that optimized loops leave;
	// refill it and let the interrupt check below decide.
	movq	32(%r10), %rcx
	cmpl	$0, (%rcx)
	jne	1f
	movl	$4096, (%rcx)
1:	// The engine recorded a stop (syscall, fault, undefined...): leave.
	movq	16(%r10), %rcx		// result
	cmpl	$0, (%rcx)		// result->reason != Stop::Yield
	jne	digitalis_leave
	movq	8(%r10), %rcx		// interrupted
	cmpb	$0, (%rcx)
	jne	digitalis_leave
	movq	784(%rbp), %rax		// ThreadState::cpu.insn_addr
	// Final blocks first: sixteen-byte entries, four to a cache line.
	movl	%eax, %ecx
	andl	40(%r10), %ecx		// index_mask: the address's bits, times four
	movq	48(%r10), %rdx		// finals
	cmpq	%rax, (%rdx,%rcx)
	jne	2f
	jmp	*8(%rdx,%rcx)
	// Then blocks still counting toward optimization: thirty-two-byte entries.
2:	shlq	$3, %rcx
	addq	(%r10), %rcx		// entries
	cmpq	%rax, (%rcx)
	jne	digitalis_leave
	movq	8(%rcx), %rdx		// code
	testq	%rdx, %rdx
	jz	digitalis_leave
	movq	16(%rcx), %r8		// countdown
	cmpl	$-1, (%r8)
	je	3f
	cmpl	$0, (%r8)
	je	digitalis_leave
	decl	(%r8)
3:	jmp	*%rdx

	.p2align 4
digitalis_leave:
	addq	$24, %rsp
	.cfi_adjust_cfa_offset -24
	popq	%r15
	.cfi_adjust_cfa_offset -8
	popq	%r14
	.cfi_adjust_cfa_offset -8
	popq	%r13
	.cfi_adjust_cfa_offset -8
	popq	%r12
	.cfi_adjust_cfa_offset -8
	popq	%rbp
	.cfi_adjust_cfa_offset -8
	popq	%rbx
	.cfi_adjust_cfa_offset -8
	ret
	.cfi_endproc
	.size	digitalis_leave, .-digitalis_leave

	.section	.note.GNU-stack,"",@progbits
