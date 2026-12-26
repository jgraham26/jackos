[BITS 16]
[ORG 0x8000]

; Fixed mailbox layout at physical address 0x7000 (filled by BSP before SIPI)
%define MB_CR3       0x7000  ; uint64_t pml4_phys
%define MB_STACK_TOP 0x7008  ; uint64_t stack_top
%define MB_ENTRY_FN  0x7010  ; uint64_t ap_entry
%define MB_CPU_ID    0x7018  ; uint64_t cpu_id
%define MB_LAPIC_ID  0x7020  ; uint64_t lapic_id

ap_trampoline_start:
    cli
    cld

    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax

    lgdt [gdt32_desc]
    mov eax, cr0
    or  eax, 1
    mov cr0, eax
    jmp 0x08:pm32_entry

[BITS 32]
pm32_entry:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax

    ; Enable PAE (use OR, not MOV!)
    mov eax, cr4
    or  eax, (1 << 5)
    mov cr4, eax

    mov eax, [MB_CR3]
    mov cr3, eax

    mov ecx, 0xC0000080
    rdmsr
    or  eax, (1 << 8)
    wrmsr

    mov eax, cr0
    or  eax, (1 << 31)
    mov cr0, eax

    lgdt [gdt64_desc]
    jmp 0x08:lm64_entry

[BITS 64]
DEFAULT ABS
lm64_entry:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax

    mov rsp, [MB_STACK_TOP]
    mov rdi, [MB_CPU_ID]
    mov rsi, [MB_LAPIC_ID]
    mov rax, [MB_ENTRY_FN]

    and rsp, ~0xF
    call rax

; --- Temporary 32-bit GDT ---
align 8
gdt32:
    dq 0x0000000000000000    ; 0x00: Null
    dq 0x00CF9A000000FFFF    ; 0x08: 32-bit Code
    dq 0x00CF92000000FFFF    ; 0x10: 32-bit Data
gdt32_end:

gdt32_desc:
    dw gdt32_end - gdt32 - 1
    dd gdt32

; --- Temporary 64-bit GDT ---
align 8
gdt64:
    dq 0x0000000000000000    ; 0x00: Null
    dq 0x00AF9A000000FFFF    ; 0x08: 64-bit Code (L=1, D=0)
    dq 0x00CF92000000FFFF    ; 0x10: 64-bit Data
gdt64_end:

gdt64_desc:
    dw gdt64_end - gdt64 - 1
    dd gdt64