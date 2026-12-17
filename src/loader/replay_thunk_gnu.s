# replay_thunk.asm for GNU as (MinGW-w64 GCC builds), instruction for instruction:
# the thunks of replay.rs and after.rs.
#
#   larp_replay_thunk   replay_win.cpp   a title function run again for the
#                                        added slots
#   larp_after_thunk    after_win.cpp    something of ours run right after a
#                                        call of the title's returns
        .intel_syntax noprefix
        .text

        .globl  larp_replay_thunk
        .globl  larp_after_thunk

# One run of the function at [rbx] with the arguments the thunk saved.
        .macro RUN_ONCE
        lea     rsi, [rbp + 0x30]
        lea     rdi, [rsp + 0x20]
        mov     ecx, 8
        rep movsq
        mov     rcx, [rsp + 0x80]
        mov     rdx, [rsp + 0x88]
        mov     r8, [rsp + 0x90]
        mov     r9, [rsp + 0x98]
        mov     r10, [rsp + 0xA0]
        movaps  xmm0, XMMWORD PTR [rsp + 0xB0]
        movaps  xmm1, XMMWORD PTR [rsp + 0xC0]
        movaps  xmm2, XMMWORD PTR [rsp + 0xD0]
        movaps  xmm3, XMMWORD PTR [rsp + 0xE0]
        call    QWORD PTR [rbx]
        .endm

# In: r11 = the function's Entry (what runs it as it was, at +0); everything
# else as the function's caller left it. rax and r11 carry nothing between
# functions in the title's calling convention.
        .p2align 4
        .def    larp_replay_thunk; .scl 2; .type 32; .endef
        .seh_proc larp_replay_thunk
larp_replay_thunk:
        mov     rax, QWORD PTR gs:[0x58]
        test    rax, rax
        jz      .Lreplay_as_it_was
        add     rax, QWORD PTR [rip + larp_replay_tls_slot]
        mov     rax, [rax]
        test    rax, rax
        jz      .Lreplay_as_it_was
        add     rax, QWORD PTR [rip + larp_replay_flag_at]
        cmp     BYTE PTR [rax], 0
        jne     .Lreplay_as_it_was
        jmp     .Lreplay_off_thread
.Lreplay_as_it_was:
        jmp     QWORD PTR [r11]
.Lreplay_off_thread:
        push    rbp
        .seh_pushreg rbp
        mov     rbp, rsp
        .seh_setframe rbp, 0
        push    rbx
        .seh_pushreg rbx
        push    rsi
        .seh_pushreg rsi
        push    rdi
        .seh_pushreg rdi
        push    r12
        .seh_pushreg r12
        sub     rsp, 0x100
        .seh_stackalloc 0x100
        .seh_endprologue
        mov     [rsp + 0x80], rcx
        mov     [rsp + 0x88], rdx
        mov     [rsp + 0x90], r8
        mov     [rsp + 0x98], r9
        mov     [rsp + 0xA0], r10
        movaps  XMMWORD PTR [rsp + 0xB0], xmm0
        movaps  XMMWORD PTR [rsp + 0xC0], xmm1
        movaps  XMMWORD PTR [rsp + 0xD0], xmm2
        movaps  XMMWORD PTR [rsp + 0xE0], xmm3
        mov     rbx, r11
        mov     rcx, rbx
        call    larp_replay_begin
        mov     r12d, eax
.Lreplay_next:
        test    r12d, r12d
        jz      .Lreplay_last
        mov     rcx, rbx
        mov     edx, r12d
        call    larp_replay_pass
        RUN_ONCE
        dec     r12d
        jmp     .Lreplay_next
.Lreplay_last:
        mov     rcx, rbx
        call    larp_replay_restore
        RUN_ONCE
        mov     [rsp + 0xA8], rax
        movaps  XMMWORD PTR [rsp + 0xF0], xmm0
        mov     rcx, rbx
        call    larp_replay_end
        mov     rax, [rsp + 0xA8]
        movaps  xmm0, XMMWORD PTR [rsp + 0xF0]
        add     rsp, 0x100
        pop     r12
        pop     rdi
        pop     rsi
        pop     rbx
        pop     rbp
        ret
        .seh_endproc

# In: r11 = the site (from its stub); everything else as the title's call
# left it. Keeps the return address aside, puts its own second half in its
# place and jumps to the function the title called. (No unwind data, as the
# MASM PROC without FRAME.)
        .p2align 4
        .def    larp_after_thunk; .scl 2; .type 32; .endef
larp_after_thunk:
        push    rcx
        push    rdx
        push    r8
        push    r9
        sub     rsp, 0x68
        movups  XMMWORD PTR [rsp + 0x20], xmm0
        movups  XMMWORD PTR [rsp + 0x30], xmm1
        movups  XMMWORD PTR [rsp + 0x40], xmm2
        movups  XMMWORD PTR [rsp + 0x50], xmm3
        mov     [rsp + 0x60], r10
        mov     r8, rcx
        mov     rdx, [rsp + 0x88]
        mov     rcx, r11
        call    larp_after_enter
        movups  xmm0, XMMWORD PTR [rsp + 0x20]
        movups  xmm1, XMMWORD PTR [rsp + 0x30]
        movups  xmm2, XMMWORD PTR [rsp + 0x40]
        movups  xmm3, XMMWORD PTR [rsp + 0x50]
        mov     r10, [rsp + 0x60]
        add     rsp, 0x68
        pop     r9
        pop     r8
        pop     rdx
        pop     rcx
        lea     r11, [rip + .Lafter_returned]
        mov     [rsp], r11
        jmp     rax
.Lafter_returned:
        sub     rsp, 0x40
        mov     [rsp + 0x20], rax
        movups  XMMWORD PTR [rsp + 0x28], xmm0
        call    larp_after_leave
        mov     r11, rax
        mov     rax, [rsp + 0x20]
        movups  xmm0, XMMWORD PTR [rsp + 0x28]
        add     rsp, 0x40
        jmp     r11
