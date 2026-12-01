// x86-64 assembly code that is the core of the context switching mechanism.
// Unlike Pintos OS, where thread switching relied on hardware time interrupts
// and kernel level context structures, this execs in the user space thus bypassing
// OS overhead for max performance.

// NF_SAVE_FPCSR: 1 = mxcsr + x87 control word (the ABI correct one, default),
// 2 = mxcsr only, 0 = neither. The last two only exist so the benchmark can
// show what preserving this stuff actually costs, don't ship with them.
#ifndef NF_SAVE_FPCSR
#define NF_SAVE_FPCSR 1
#endif

.global switch_context
.type switch_context, @function

// void switch_context(void** old_sp, void* new_sp);
// %rdi = old_sp, %rsi = new_sp

switch_context:
    // Save callee-saved registers to the current stack
    pushq %rbx
    pushq %rbp
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15

#if NF_SAVE_FPCSR
    // mxcsr and the x87 control word count as callee-saved too, easy to miss.
    // Without these a fiber that changes the rounding mode leaks it into
    // every other fiber and quietly breaks their arithmetic.
    subq    $8, %rsp
    stmxcsr (%rsp)
#if NF_SAVE_FPCSR == 1
    fnstcw  4(%rsp)
#endif
#endif

    // Save the current stack pointer to the address provided in old_sp
    movq %rsp, (%rdi)

    // Load the new stack pointer
    movq %rsi, %rsp

#if NF_SAVE_FPCSR
#if NF_SAVE_FPCSR == 1
    fldcw   4(%rsp)
#endif
    ldmxcsr (%rsp)
    addq    $8, %rsp
#endif

    // Restore callee-saved registers from the new stack
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbp
    popq %rbx

    // Return to the address at the top of the new stack
    ret
.size switch_context, .-switch_context

// Leave this out and the linker marks the whole binary as wanting an exec stack
.section .note.GNU-stack,"",@progbits
