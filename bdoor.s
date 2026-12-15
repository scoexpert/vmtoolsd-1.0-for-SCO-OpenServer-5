#
# VMware backdoor helper — cdecl ABI, i386.
#
# struct bdoor_regs { uint32 eax, ebx, ecx, edx, esi, edi; };
# void bdoor_call(struct bdoor_regs *r);
#
# Loads all six registers from *r, issues `inl %dx, %eax`, writes back.
# Sidesteps GCC 3.4's 10-operand inline-asm cap by doing the I/O in a
# proper assembly function.
#
    .text
    .globl bdoor_call
    .type  bdoor_call, @function
bdoor_call:
    pushl %ebp
    movl  %esp, %ebp
    pushl %ebx
    pushl %esi
    pushl %edi
    subl  $24, %esp                # 6-slot result temp

    movl  8(%ebp), %eax            # eax = &regs
    movl  4(%eax), %ebx
    movl  8(%eax), %ecx
    movl  12(%eax), %edx
    movl  16(%eax), %esi
    movl  20(%eax), %edi
    movl  0(%eax), %eax            # eax MUST be loaded last

    inl   %dx, %eax

    # Stash result regs to local slots before we clobber anything.
    movl  %eax, -16(%ebp)
    movl  %ebx, -20(%ebp)
    movl  %ecx, -24(%ebp)
    movl  %edx, -28(%ebp)
    movl  %esi, -32(%ebp)
    movl  %edi, -36(%ebp)

    # Reload struct ptr and write everything back.
    movl  8(%ebp), %eax
    movl  -16(%ebp), %ebx
    movl  %ebx, 0(%eax)
    movl  -20(%ebp), %ebx
    movl  %ebx, 4(%eax)
    movl  -24(%ebp), %ebx
    movl  %ebx, 8(%eax)
    movl  -28(%ebp), %ebx
    movl  %ebx, 12(%eax)
    movl  -32(%ebp), %ebx
    movl  %ebx, 16(%eax)
    movl  -36(%ebp), %ebx
    movl  %ebx, 20(%eax)

    addl  $24, %esp
    popl  %edi
    popl  %esi
    popl  %ebx
    leave
    ret
