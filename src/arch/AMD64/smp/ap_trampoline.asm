; ap_trampoline.asm
;
; Relocatable application-processor startup blob.
;
; The BSP copies this code to a page-aligned page below 1 MiB and starts the
; AP with a SIPI whose vector selects that page. The blob therefore runs at an
; arbitrary physical base and must not reference any kernel symbol: every
; address is derived from CS at run time.
;
; Layout inside the destination page (enforced by smp.c):
;   0x0000  entry point (SIPI lands here)
;   ...     code and embedded GDT/far pointers (must stay below 0x0E00)
;   0x0E00  real-mode stack, grows down
;   0x0F00  parameter block written by the BSP (see smp.c)
;
; The AP is taken real -> protected (flat 32-bit) -> long mode. It then calls
; the higher-half C entry point with the kernel master CR3 already loaded.

bits 16

global ap_trampoline_start
global ap_trampoline_end

%define AP_PARAM_ENTRY 0x00
%define AP_PARAM_ARG   0x08
%define AP_PARAM_STACK 0x10
%define AP_PARAM_CR3   0x18
%define AP_PARAM_CR0   0x20
%define AP_PARAM_CR4   0x28
%define AP_PARAM_EFER  0x30
%define AP_PARAM_XCR0  0x38

%define AP_PARAM_BLOCK 0x0F00
%define AP_RM_STACK    0x0E00

%define SEL_PM32_CODE  0x08
%define SEL_PM_DATA    0x10
%define SEL_LM64_CODE  0x18

section .text

ap_trampoline_start:
    cli

    ; A SIPI sets CS from the vector but leaves the other segment registers
    ; undefined. Give DS/ES/SS the same base as CS so every offset below is
    ; relative to the blob, independent of where it was copied.
    mov ax, cs
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, AP_RM_STACK

    ; All label references below use label differences (blob-relative
    ; constants) through SI/DI. Absolute [label] operands would embed the
    ; kernel's link-time virtual address instead of the copied page offset.

    ; The AP inherits the BSP's A20 state in practice, but do not rely on it.
    in al, 0x92
    or al, 0x02
    and al, 0xFE
    out 0x92, al

    ; EBX = physical base of the page (CS << 4; page alignment makes this
    ; exact).
    xor ebx, ebx
    mov bx, cs
    shl ebx, 4

    ; GDTR base = EBX + offset of the embedded GDT.
    mov si, gdtr - ap_trampoline_start
    mov eax, ebx
    add eax, gdt64 - ap_trampoline_start
    mov [si + 2], eax
    lgdt [si]

    ; Build the two far pointers with absolute linear targets.
    mov di, pm_far - ap_trampoline_start
    mov eax, ebx
    add eax, pm32_entry - ap_trampoline_start
    mov [di], eax

    mov si, lm_far - ap_trampoline_start
    mov eax, ebx
    add eax, lm64_entry - ap_trampoline_start
    mov [si], eax

    mov eax, cr0
    or eax, 1
    mov cr0, eax
    jmp dword far [di]

bits 32

pm32_entry:
    mov ax, SEL_PM_DATA
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax

    ; SS now has a flat base, so rebuild the stack pointer from the blob base.
    mov esp, ebx
    add esp, AP_RM_STACK

    ; Mirror the BSP's control-register state. CR4 carries PAE (required
    ; before paging) and the OSFXSR/OSXMMEXCPT/OSXSAVE enables; CR0 carries
    ; the cache and write-protect policy. XCR0 must be restored before any
    ; SSE/AVX instruction executes on this CPU.
    mov eax, [ebx + AP_PARAM_BLOCK + AP_PARAM_CR4]
    mov cr4, eax

    mov eax, [ebx + AP_PARAM_BLOCK + AP_PARAM_XCR0]
    mov edx, [ebx + AP_PARAM_BLOCK + AP_PARAM_XCR0 + 4]
    test dword [ebx + AP_PARAM_BLOCK + AP_PARAM_CR4], (1 << 18)
    jz .no_xsave
    xor ecx, ecx
    xsetbv
.no_xsave:

    mov eax, [ebx + AP_PARAM_BLOCK + AP_PARAM_CR3]
    mov cr3, eax

    ; CR0 has PG set, so this instruction enables paging and long mode.
    mov ecx, 0xC0000080
    mov eax, [ebx + AP_PARAM_BLOCK + AP_PARAM_EFER]
    xor edx, edx
    wrmsr

    mov eax, [ebx + AP_PARAM_BLOCK + AP_PARAM_CR0]
    mov cr0, eax

    ; The 64-bit code descriptor has a zero base, so the target must be the
    ; absolute linear address of lm64_entry.
    jmp dword far [ebx + lm_far - ap_trampoline_start]

bits 64

lm64_entry:
    ; LEA is RIP-relative, so it recovers the low physical base at which the
    ; blob is currently executing (the master CR3 identity-maps low memory).
    lea rax, [rel ap_trampoline_start]

    mov rsp, [rax + AP_PARAM_BLOCK + AP_PARAM_STACK]
    mov rdi, [rax + AP_PARAM_BLOCK + AP_PARAM_ARG]
    mov rcx, [rax + AP_PARAM_BLOCK + AP_PARAM_ENTRY]

    xor ebp, ebp
    call rcx

.hang:
    cli
    hlt
    jmp .hang

; --- Embedded descriptors and run-time far pointers ------------------------
align 8
gdt64:
    dq 0
    dq 0x00CF9A000000FFFF       ; 0x08: flat 32-bit code, D=1, L=0
    dq 0x00CF92000000FFFF       ; 0x10: flat data
    dq 0x00AF9A000000FFFF       ; 0x18: 64-bit code, D=0, L=1
gdt64_end:

align 4
gdtr:
    dw gdt64_end - gdt64 - 1
    dd 0                        ; base patched at run time
align 4
pm_far:
    dd 0                        ; offset patched at run time
    dw SEL_PM32_CODE
align 4
lm_far:
    dd 0                        ; offset patched at run time
    dw SEL_LM64_CODE

ap_trampoline_end:
