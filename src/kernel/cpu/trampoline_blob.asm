section .rodata

global trampoline_bin_start
global trampoline_bin_end

trampoline_bin_start:
    incbin "../../build/kernel/trampoline.bin"
trampoline_bin_end: