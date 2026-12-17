# safecopy_read.asm for GNU as (MinGW-w64 GCC builds), instruction for instruction:
# copies `len` (r8) bytes from `src` (rdx) to `dst` (rcx) with one `rep movsb`; 0 if
# done, 1 if a page faulted (the vectored handler of safecopy_win.cpp moves a thread
# that faulted at larp_cpp_read_in_place_at to larp_cpp_read_in_place_fault).
        .intel_syntax noprefix
        .text

        .globl  larp_cpp_read_in_place
        .globl  larp_cpp_read_in_place_at
        .globl  larp_cpp_read_in_place_fault

        .p2align 4
        .def    larp_cpp_read_in_place; .scl 2; .type 32; .endef
        .seh_proc larp_cpp_read_in_place
larp_cpp_read_in_place:
        push    rdi
        .seh_pushreg rdi
        push    rsi
        .seh_pushreg rsi
        .seh_endprologue
        mov     rdi, rcx
        mov     rsi, rdx
        mov     rcx, r8
larp_cpp_read_in_place_at:
        rep movsb
        xor     eax, eax
        pop     rsi
        pop     rdi
        ret
larp_cpp_read_in_place_fault:
        mov     eax, 1
        pop     rsi
        pop     rdi
        ret
        .seh_endproc
