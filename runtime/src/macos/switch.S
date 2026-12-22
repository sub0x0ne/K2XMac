// Darwin arm64 call boundary: x19-x30, low halves of v8-v15, FPCR/FPSR.
// x18 belongs to the platform. New stacks start with LR = fiber_main.
.text
.p2align 2
.private_extern _kz_swap_stack
.globl _kz_swap_stack
_kz_swap_stack:
    sub sp, sp, #176
    stp x19, x20, [sp, #0]
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    stp x27, x28, [sp, #64]
    stp x29, x30, [sp, #80]
    stp d8, d9, [sp, #96]
    stp d10, d11, [sp, #112]
    stp d12, d13, [sp, #128]
    stp d14, d15, [sp, #144]
    mrs x9, fpcr
    mrs x10, fpsr
    stp x9, x10, [sp, #160]
    mov x9, sp
    str x9, [x0]
    mov sp, x1
    ldp x19, x20, [sp, #0]
    ldp x21, x22, [sp, #16]
    ldp x23, x24, [sp, #32]
    ldp x25, x26, [sp, #48]
    ldp x27, x28, [sp, #64]
    ldp x29, x30, [sp, #80]
    ldp d8, d9, [sp, #96]
    ldp d10, d11, [sp, #112]
    ldp d12, d13, [sp, #128]
    ldp d14, d15, [sp, #144]
    ldp x9, x10, [sp, #160]
    msr fpcr, x9
    msr fpsr, x10
    add sp, sp, #176
    mov x0, #0
    ret

// New SPURS task: x19 is Task*, x20 is the stack entry function.
.p2align 2
.private_extern _kz_task_entry
.globl _kz_task_entry
_kz_task_entry:
    mov x0, x19
    blr x20
    brk #0  // an exiting task must switch back to its worker

