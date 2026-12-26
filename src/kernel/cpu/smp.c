#include "cpu/smp.h"
#include "cpu/gdt.h"
#include "cpu/idt.h"
#include "cpu/percpu.h"
#include "cpu/syscall.h"
#include "drivers/klog.h"
#include "mem/kstack.h"
#include "mem/vmm.h"
#include "cpu/apic.h"
#include "sched/sched.h"
#include "sched/spinlock.h"
#include <stdint.h>
#include <string.h>

spinlock_t s_tlb_lock = SPINLOCK_INIT;
volatile uint64_t s_tlb_target_cr3 = 0;
volatile uintptr_t s_tlb_target_vaddr = 0;
volatile uint32_t s_tlb_acks = 0;

void tlb_shootdown_ipi_handler(interrupt_frame_t *frame) {
    (void)frame;

    uint64_t target_cr3 = s_tlb_target_cr3;
    uintptr_t vaddr = s_tlb_target_vaddr;

    if (target_cr3 == 0 || vmm_read_cr3() == target_cr3) {
        if (vaddr == 0) {
            uint64_t cr3 = vmm_read_cr3();
            __asm__ volatile("mov %0, %%cr3" :: "r"(cr3) : "memory");
        } else {
            vmm_invlpg(vaddr);
        }
    }

    __atomic_fetch_add(&s_tlb_acks, 1, __ATOMIC_RELEASE);
}

extern void fpu_init_cpu();
void __attribute__((noreturn)) idle(void);

static inline void ap_dbg(char c) {
    __asm__ volatile("outb %0, %1" :: "a"(c), "Nd"((uint16_t)0x3F8));
}

void __attribute__((noreturn)) ap_entry(uint64_t cpu_id, uint8_t lapic_id) {
    gdt_load();
    idt_load();
    fpu_init_cpu();
    percpu_init_ap((uint32_t)cpu_id, lapic_id);
    gdt_init_tss_ap((uint32_t)cpu_id);
    syscall_init();
    cpu_local_t *cpu = percpu_get();
    cpu->idle_thread = thread_create(idle, &kernel_pagemap);
    cpu->current_thread = cpu->idle_thread;
    /* 5. Enable this core's Local APIC and timer (match BSP's target_hz, e.g. 1000) */
    apic_init_ap(1000);

    /* 6. Signal BSP that this AP is online */
    klog_printf("[SMP] CPU %llu (LAPIC %u) online\n", cpu_id, lapic_id);
    __sync_synchronize();
    cpu->started = true;

    /* 7. Enter idle loop (enables interrupts via sti; hlt) */
    idle();
}

void smp_init() {
    // identity map trampoline and mailbox pages
    vmm_map_page(&kernel_pagemap, AP_MAILBOX_PHYS, AP_MAILBOX_PHYS, PTE_PRESENT | PTE_WRITABLE);
    vmm_map_page(&kernel_pagemap, AP_TRAMPOLINE_PHYS, AP_TRAMPOLINE_PHYS, PTE_PRESENT | PTE_WRITABLE);
    vmm_invlpg(AP_MAILBOX_PHYS);
    vmm_invlpg(AP_TRAMPOLINE_PHYS);

    // copy trampoline binary to physical 0x8000
    size_t len = trampoline_bin_end - trampoline_bin_start;
    memcpy((void*)AP_TRAMPOLINE_PHYS, trampoline_bin_start, len);

    ap_mailbox_t *mb = (ap_mailbox_t *)AP_MAILBOX_PHYS;
    uint8_t bsp_id = apic_get_id();

    uint32_t next_cpu_id = 1;

    for (uint32_t i = 0; i < g_cpu_count; i++) {
        uint8_t lapic_id = g_cpu_apic_ids[i];
        if (lapic_id == bsp_id) continue;

        kstack_t stack;
        if (kstack_alloc(&stack) != 0) {
            klog_printf("[SMP] Failed to alloc kstack for AP %u\n", lapic_id);
            continue;
        }

        mb->cr3 = kernel_pagemap.pml4_phys;
        mb->stack_top = stack.top;
        mb->entry_fn = (uint64_t)ap_entry;
        mb->cpu_id = next_cpu_id;
        mb->lapic_id = lapic_id;

        __asm__ volatile("mfence" ::: "memory");

        klog_printf("[SMP] AP %u mb: cr3=%#llx stack=%#llx entry=%#llx\n",
            lapic_id, mb->cr3, mb->stack_top, mb->entry_fn);

        apic_send_init_sipi(lapic_id, (uint8_t)(AP_TRAMPOLINE_PHYS >> 12));

        while (!g_cpus[next_cpu_id].started) {
            __asm__ volatile ("pause");
        }

        next_cpu_id++;
    }
}