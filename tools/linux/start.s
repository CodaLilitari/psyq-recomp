# Where a Linux player begins. A compiler takes this from the C library's development files, which a player's computer
# does not have. Written from the System V ABI for x86-64 ("Process Initialization") and glibc's documented interface:
#   __libc_start_main(main, argc, argv, init, fini, rtld_fini, stack_end)
# From glibc 2.34 on, init and fini are null and the C library finds a program's constructors itself.
        .text
        .globl  _start
        .type   _start, @function
_start:
        xorl    %ebp, %ebp              # the outermost frame
        movq    %rdx, %r9               # what the loader wants to run at the end
        popq    %rsi                    # argc
        movq    %rsp, %rdx              # argv
        andq    $-16, %rsp
        pushq   %rax                    # keeps the stack aligned
        pushq   %rsp                    # stack_end
        xorl    %r8d, %r8d
        xorl    %ecx, %ecx
        movl    $main, %edi
        call    *__libc_start_main@GOTPCREL(%rip)
        hlt
        .size   _start, . - _start
        .section .note.GNU-stack, "", @progbits
