#include "cpu/percpu.h"
#include "cpu/apic.h"
#include "io.h"
#include <stdint.h>

#define MSR_GS_BASE        0xC0000101
#define MSR_KERNEL_GS_BASE 0xC0000102
#define MSR_FMASK          0xC0000084

cpu_local_t g_cpus[MAX_CPUS] = {0};


void percpu_init() {
    g_cpus[0].cpu_id = 0;
    g_cpus[0].self = &g_cpus[0];

    wrmsr(MSR_GS_BASE, (uint64_t)&g_cpus[0]);
    wrmsr(MSR_KERNEL_GS_BASE, 0);
    wrmsr(MSR_FMASK, 0x200 | 0x400);
}

void percpu_init_ap(uint32_t cpu_id, uint8_t lapic_id) {
    cpu_local_t *cpu = &g_cpus[cpu_id];
    cpu->cpu_id = cpu_id;
    cpu->lapic_id = lapic_id;
    cpu->self = cpu;

    wrmsr(MSR_GS_BASE, (uint64_t)cpu);
    wrmsr(MSR_KERNEL_GS_BASE, 0);
    wrmsr(MSR_FMASK, 0x200 | 0x400);
}