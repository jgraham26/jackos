#pragma once

#include "cpu/apic.h"
#include "cpu/gdt.h"

#include <stdint.h>
#include <stdbool.h>


struct thread;

typedef struct __attribute__((packed)) cpu_local {
    uint64_t kernel_rsp;   /* offset +0: current thread's kstack.top */
    uint64_t user_rsp;     /* offset +8: scratch slot for user RSP */
    uint64_t cpu_id;       /* offset +16 */
    struct cpu_local *self; // offset +24 pointer to this struct
    uint8_t lapic_id;
    volatile bool started;
    struct thread *current_thread;
    struct thread *idle_thread;
    struct thread *prev_dead;
    struct thread *prev_to_requeue;
    uint64_t last_fs_base;

    tss_t tss;
    uint8_t df_stack[4096]  __attribute__((aligned(16)));
    uint8_t nmi_stack[4096] __attribute__((aligned(16)));
} cpu_local_t;

extern cpu_local_t g_cpus[MAX_CPUS];
extern uint32_t g_cpu_count;

#define g_bsp_cpu (g_cpus[0])

void percpu_init();
void percpu_init_ap(uint32_t cpu_id, uint8_t lapic_id);

static inline cpu_local_t *percpu_get(void) {
    cpu_local_t *self;
    __asm__ volatile("mov %%gs:24, %0" : "=r"(self));
    return self;
}