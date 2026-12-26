#pragma once

#include <stdint.h>
#include "cpu/idt.h"

typedef struct ap_mailbox {
    uint64_t cr3;
    uint64_t stack_top;
    uint64_t entry_fn;
    uint64_t cpu_id;
    uint64_t lapic_id;
} __attribute__((packed)) ap_mailbox_t;

#define AP_TRAMPOLINE_PHYS 0x8000ULL
#define AP_MAILBOX_PHYS    0x7000ULL

#define TLB_SHOOTDOWN_VECTOR 0xFD

void smp_init();
void tlb_shootdown_ipi_handler(interrupt_frame_t *frame);

extern const uint8_t trampoline_bin_start[];
extern const uint8_t trampoline_bin_end[];