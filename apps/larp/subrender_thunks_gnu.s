# subrender_thunks.asm for GNU as (MinGW-w64 GCC builds), instruction for instruction:
# the recording threads' routines; see subrender_thunks.asm for what each does.
        .intel_syntax noprefix
        .text

        .globl  larp_shadow_view_r12
        .globl  larp_shadow_view_r15
        .globl  larp_track_load_first
        .globl  larp_track_store_first
        .globl  larp_track_clear_second
        .globl  larp_track_load_second
        .globl  larp_track_store_second
        .globl  larp_track_clear_first

        .macro CALL_KEEPING callee
        pushfq
        push    rbp
        mov     rbp, rsp
        push    rcx
        push    rdx
        push    r8
        push    r9
        push    r10
        push    r11
        lea     rsp, [rsp - 0x80]
        and     rsp, -16
        movups  XMMWORD PTR [rsp + 0x20], xmm0
        movups  XMMWORD PTR [rsp + 0x30], xmm1
        movups  XMMWORD PTR [rsp + 0x40], xmm2
        movups  XMMWORD PTR [rsp + 0x50], xmm3
        movups  XMMWORD PTR [rsp + 0x60], xmm4
        movups  XMMWORD PTR [rsp + 0x70], xmm5
        mov     rcx, [rbp + 40]
        mov     rdx, [rbp + 32]
        mov     r8, [rbp + 24]
        call    \callee
        movups  xmm0, XMMWORD PTR [rsp + 0x20]
        movups  xmm1, XMMWORD PTR [rsp + 0x30]
        movups  xmm2, XMMWORD PTR [rsp + 0x40]
        movups  xmm3, XMMWORD PTR [rsp + 0x50]
        movups  xmm4, XMMWORD PTR [rsp + 0x60]
        movups  xmm5, XMMWORD PTR [rsp + 0x70]
        lea     rsp, [rbp - 48]
        pop     r11
        pop     r10
        pop     r9
        pop     r8
        pop     rdx
        pop     rcx
        pop     rbp
        popfq
        ret
        .endm

        .p2align 4
        .def    larp_track_cell; .scl 2; .type 32; .endef
larp_track_cell:
        CALL_KEEPING larp_subrender_track_cell_c

        .p2align 4
        .def    larp_shadow_view; .scl 2; .type 32; .endef
larp_shadow_view:
        CALL_KEEPING larp_subrender_shadow_view_c

        .p2align 4
        .def    larp_shadow_view_r12; .scl 2; .type 32; .endef
larp_shadow_view_r12:
        pushfq
        cmp     eax, 80
        jae     .Ladded_larp_shadow_view_r12
        mov     rax, [rax + rdx]
        mov     r12, [rax + rcx*8]
        popfq
        ret
.Ladded_larp_shadow_view_r12:  push    rdx
        push    rax
        push    rcx
        call    larp_shadow_view
        lea     rsp, [rsp + 24]
        mov     r12, rax
        popfq
        ret

        .p2align 4
        .def    larp_shadow_view_r15; .scl 2; .type 32; .endef
larp_shadow_view_r15:
        pushfq
        cmp     eax, 80
        jae     .Ladded_larp_shadow_view_r15
        mov     rax, [rax + rdx]
        mov     r15, [rax + rcx*8]
        popfq
        ret
.Ladded_larp_shadow_view_r15:  push    rdx
        push    rax
        push    rcx
        call    larp_shadow_view
        lea     rsp, [rsp + 24]
        mov     r15, rax
        popfq
        ret

        .p2align 4
        .def    larp_track_load_first; .scl 2; .type 32; .endef
larp_track_load_first:
        cmp     edi, 5
        jae     .Ladded_larp_track_load_first
        mov     r12, [r13 + rdi*8]
        ret
.Ladded_larp_track_load_first:  push    rax
        push    r13
        push    rdi
        push    0
        call    larp_track_cell
        lea     rsp, [rsp + 24]
        mov     r12, [rax]
        pop     rax
        ret

        .p2align 4
        .def    larp_track_store_first; .scl 2; .type 32; .endef
larp_track_store_first:
        cmp     edi, 5
        jae     .Ladded_larp_track_store_first
        mov     [r13 + rdi*8], r12
        ret
.Ladded_larp_track_store_first:  push    rax
        push    r13
        push    rdi
        push    0
        call    larp_track_cell
        lea     rsp, [rsp + 24]
        mov     [rax], r12
        pop     rax
        ret

        .p2align 4
        .def    larp_track_clear_second; .scl 2; .type 32; .endef
larp_track_clear_second:
        pushfq
        cmp     edi, 5
        jae     .Ladded_larp_track_clear_second
        mov     QWORD PTR [r13 + rdi*8 + 0x28], 0
        popfq
        ret
.Ladded_larp_track_clear_second:  push    rax
        push    r13
        push    rdi
        push    1
        call    larp_track_cell
        lea     rsp, [rsp + 24]
        mov     QWORD PTR [rax], 0
        pop     rax
        popfq
        ret

        .p2align 4
        .def    larp_track_load_second; .scl 2; .type 32; .endef
larp_track_load_second:
        cmp     r12d, 5
        jae     .Ladded_larp_track_load_second
        mov     rbx, [r14 + r12*8 + 0x28]
        ret
.Ladded_larp_track_load_second:  push    rax
        push    r14
        push    r12
        push    1
        call    larp_track_cell
        lea     rsp, [rsp + 24]
        mov     rbx, [rax]
        pop     rax
        ret

        .p2align 4
        .def    larp_track_store_second; .scl 2; .type 32; .endef
larp_track_store_second:
        cmp     r12d, 5
        jae     .Ladded_larp_track_store_second
        mov     [r14 + r12*8 + 0x28], rbx
        ret
.Ladded_larp_track_store_second:  push    rax
        push    r14
        push    r12
        push    1
        call    larp_track_cell
        lea     rsp, [rsp + 24]
        mov     [rax], rbx
        pop     rax
        ret

        .p2align 4
        .def    larp_track_clear_first; .scl 2; .type 32; .endef
larp_track_clear_first:
        pushfq
        cmp     r12d, 5
        jae     .Ladded_larp_track_clear_first
        mov     QWORD PTR [r14 + r12*8], 0
        popfq
        ret
.Ladded_larp_track_clear_first:  push    rax
        push    r14
        push    r12
        push    0
        call    larp_track_cell
        lea     rsp, [rsp + 24]
        mov     QWORD PTR [rax], 0
        pop     rax
        popfq
        ret
