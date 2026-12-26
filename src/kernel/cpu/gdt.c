#include "cpu/gdt.h"
#include "cpu/percpu.h"
#include "stdint.h"
#include <string.h>

static gdt_t gdt_entries[GDT_NUM_ENTRIES];
static gdtr_t gdtr;

static void init_cpu_tss(uint32_t cpu_id) {
    cpu_local_t *cpu = &g_cpus[cpu_id];
    memset(&cpu->tss, 0, sizeof(tss_t));
    cpu->tss.ist[0] = (uint64_t)(cpu->df_stack + sizeof(cpu->df_stack));
    cpu->tss.ist[1] = (uint64_t)(cpu->nmi_stack + sizeof(cpu->nmi_stack));
    cpu->tss.iopb_offset = sizeof(tss_t);

    int tss_index = TSS_BASE_INDEX + (int)(cpu_id * 2);
    set_tss_descriptor(gdt_entries, tss_index, (uint64_t)&cpu->tss, sizeof(tss_t) - 1);
}

void init_gdt_descriptor(int index, uint32_t base, uint32_t limit, uint8_t access, uint8_t flags) {
    gdt_t* entry = &gdt_entries[index];
    
    entry->base_lo = (uint16_t)(base & 0xFFFF);
    entry->base_mid = (uint8_t)((base >> 16) & 0xFF);
    entry->base_hi = (uint8_t)((base >> 24) & 0xFF);

    entry->limit_lo = (uint16_t)(limit & 0xFFFF);
    entry->limit_hi = (uint8_t)((limit >> 16) & 0x0F);

    entry->access = access;
    entry->flags = (uint8_t)(flags & 0x0F);
}

void init_gdt() {
    init_gdt_descriptor(0, 0, 0, 0, 0);                 // 0x00: null
    init_gdt_descriptor(1, 0, 0xFFFFF, 0x9A, 0x0A);     // 0x08: kernel code
    init_gdt_descriptor(2, 0, 0xFFFFF, 0x92, 0x0C);     // 0x10: kernel data
    init_gdt_descriptor(3, 0, 0xFFFFF, 0xF2, 0x0C);     // 0x18: user data
    init_gdt_descriptor(4, 0, 0xFFFFF, 0xFA, 0x0A);     // 0x20: user code

    init_cpu_tss(0);

    gdtr.offset = (uint64_t)&(gdt_entries[0]);
    gdtr.size = (sizeof(gdt_t) * GDT_NUM_ENTRIES) - 1;
    load_gdt(&gdtr);
    load_tss(TSS_SELECTOR_FOR(0));
}

void set_tss_descriptor(gdt_t *gdt, int index, uint64_t base, uint32_t limit) {
    tss_desc64_t *desc = (tss_desc64_t *)&gdt[index];

    desc->limit_lo   = (uint16_t)(limit & 0xFFFF);
    desc->base_lo    = (uint16_t)(base & 0xFFFF);
    desc->base_mid   = (uint8_t)((base >> 16) & 0xFF);
    desc->access     = 0x89; /* Available 64-bit TSS */
    desc->limit_hi   = (uint8_t)((limit >> 16) & 0x0F);
    desc->flags      = 0x00;
    desc->base_hi    = (uint8_t)((base >> 24) & 0xFF);
    
    /* Populates Index 04 */
    desc->base_upper = (uint32_t)(base >> 32);
    desc->reserved   = 0;
}

void gdt_init_tss_ap(uint32_t cpu_id) {
    init_cpu_tss(cpu_id);
    load_tss(TSS_SELECTOR_FOR(cpu_id));
}

void gdt_set_kernel_stack(uint64_t stack_top) {
    percpu_get()->tss.rsp0 = stack_top;
}


void gdt_load(void) {
    load_gdt(&gdtr);
}