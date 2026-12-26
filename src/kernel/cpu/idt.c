#include "cpu/idt.h"
#include "cpu/apic.h"
#include "cpu/percpu.h"
#include "cpu/smp.h"
#include "drivers/ps2_kbd.h"
#include "cpu/smp.h"
#include "drivers/terminal.h"
#include "fs/vfs.h"
#include "kernel.h"
#include "mem/vmm.h"
#include "mem/pagecache.h"
#include "sched/process.h"
#include "sched/sched.h"
#include "mem/pmm.h"
#include "sched/spinlock.h"
#include "stdbool.h"
#include "string.h"
#include "io.h"
#include <stddef.h>
#include <stdint.h>
#include "drivers/klog.h"
#include <stdio.h>

static idt_entry_t idt_entries[IDT_MAX_ENTRIES];
static idtr_t idtr;

typedef void (*interrupt_handler_t)(interrupt_frame_t*);
interrupt_handler_t isr_handlers[IDT_MAX_ENTRIES - 0x20] = {0};
static irq_simple_handler_t irq_simple_handlers[16] = {0};

void register_handlers();

#define DECLARE_ISR(n) extern void isr_##n(void)

DECLARE_ISR(0);  DECLARE_ISR(1);  DECLARE_ISR(2);  DECLARE_ISR(3);
DECLARE_ISR(4);  DECLARE_ISR(5);  DECLARE_ISR(6);  DECLARE_ISR(7);
DECLARE_ISR(8);  DECLARE_ISR(9);  DECLARE_ISR(10); DECLARE_ISR(11);
DECLARE_ISR(12); DECLARE_ISR(13); DECLARE_ISR(14); DECLARE_ISR(15);
DECLARE_ISR(16); DECLARE_ISR(17); DECLARE_ISR(18); DECLARE_ISR(19);
DECLARE_ISR(20); DECLARE_ISR(21); DECLARE_ISR(22); DECLARE_ISR(23);
DECLARE_ISR(24); DECLARE_ISR(25); DECLARE_ISR(26); DECLARE_ISR(27);
DECLARE_ISR(28); DECLARE_ISR(29); DECLARE_ISR(30); DECLARE_ISR(31);

/* IRQs 0-15 mapped to vectors 32-47 */
DECLARE_ISR(32); DECLARE_ISR(33); DECLARE_ISR(34); DECLARE_ISR(35);
DECLARE_ISR(36); DECLARE_ISR(37); DECLARE_ISR(38); DECLARE_ISR(39);
DECLARE_ISR(40); DECLARE_ISR(41); DECLARE_ISR(42); DECLARE_ISR(43);
DECLARE_ISR(44); DECLARE_ISR(45); DECLARE_ISR(46); DECLARE_ISR(47);

DECLARE_ISR(255); DECLARE_ISR(129); DECLARE_ISR(253);


static void *isr_stub_table[48] = {
    isr_0,  isr_1,  isr_2,  isr_3,  isr_4,  isr_5,  isr_6,  isr_7,
    isr_8,  isr_9,  isr_10, isr_11, isr_12, isr_13, isr_14, isr_15,
    isr_16, isr_17, isr_18, isr_19, isr_20, isr_21, isr_22, isr_23,
    isr_24, isr_25, isr_26, isr_27, isr_28, isr_29, isr_30, isr_31,
    isr_32, isr_33, isr_34, isr_35, isr_36, isr_37, isr_38, isr_39,
    isr_40, isr_41, isr_42, isr_43, isr_44, isr_45, isr_46, isr_47
};

static const char *exception_messages[] = {
    "Division By Zero", "Debug", "Non-Maskable Interrupt", "Breakpoint",
    "Into Detected Overflow", "Out of Bounds", "Invalid Opcode", "No Coprocessor",
    "Double Fault", "Coprocessor Segment Overrun", "Bad TSS", "Segment Not Present",
    "Stack Fault", "General Protection Fault", "Page Fault", "Unknown Interrupt",
    "x87 FPU Floating-Point Error", "Alignment Check", "Machine Check", "SIMD Exception",
    "Virtualization Exception", "Control Protection Exception", "Reserved", "Reserved",
    "Reserved", "Reserved", "Reserved", "Reserved",
    "Hypervisor Injection", "VMM Communication", "Security Exception", "Reserved"
};

void set_idt_gate(int vector, void *handler, uint16_t selector, uint8_t flags, uint8_t ist) {
    uint64_t addr = (uint64_t)handler;

    idt_entries[vector].offset_lo   = (uint16_t)(addr & 0xFFFF);
    idt_entries[vector].selector    = selector;
    idt_entries[vector].ist         = (ist & 0x07);
    idt_entries[vector].reserved0   = 0;
    idt_entries[vector].type_attr   = flags;
    idt_entries[vector].offset_mid  = (uint16_t)((addr >> 16) & 0xFFFF);
    idt_entries[vector].offset_hi   = (uint32_t)((addr >> 32) & 0xFFFFFFFF);
    idt_entries[vector].reserved1   = 0;
}

void init_idt() {
    memset(idt_entries, 0, sizeof(idt_entries)); // Initialize IDT entries to zero

    for (int i = 0; i < 32; i++) {
        uint8_t ist_val = 0; // Default IST value
        if (i == 2) {
            ist_val = 2; // Set IST value for Divide by Zero exception
        } else if (i == 8) {
            ist_val = 1; // Set IST value for Double Fault exception
        }

        // Set IDT gate for exceptions 0-31
        set_idt_gate(i, isr_stub_table[i], 0x08, IDT_GATE_INTERRUPT, ist_val);
    }

    for (int i = 32; i < 48; i++) {
        // Set IDT gate for IRQs 0-15
        set_idt_gate(i, isr_stub_table[i], 0x08, IDT_GATE_INTERRUPT, 0);
    }

    // Set IDT gate for reserved vector 0xFF
    set_idt_gate(0xFF, isr_255, 0x08, IDT_GATE_INTERRUPT, 0);
    set_idt_gate(129, isr_129, 0x08, IDT_GATE_INTERRUPT, 0);
    set_idt_gate(0xFD, isr_253, 0x08, IDT_GATE_INTERRUPT, 0);

    idtr.limit = sizeof(idt_entries) - 1; // Set IDTR limit
    idtr.base = (uint64_t)&idt_entries[0]; // Set IDTR base address

    load_idtr(&idtr); // Load IDTR
    register_handlers(); // Register interrupt handlers
}

void sent_pic_eoi(uint8_t vector) {
    if (vector >= 40) {
        outb(0xA0, 0x20);
    }
    outb(0x20, 0x20);
}

// Handle page fault interrupt
static bool handle_page_fault(interrupt_frame_t *frame, uint64_t cr2) {
    // Check if fault address is in kernel space
    if (cr2 >= 0x0000800000000000ULL) {
        return false;
    }

    // Get current process and page map
    process_t *proc = g_current_thread ? g_current_thread->process : NULL;
    if (!proc || !proc->pagemap) {
        return false;
    }

    // Align fault address to page boundary
    uintptr_t page_vaddr = cr2 & ~(PAGE_SIZE - 1);
    bool present = (frame->err_code & (1ULL << 0)) != 0;
    bool write   = (frame->err_code & (1ULL << 1)) != 0;

    if (strcmp(proc->comm, "xterm") == 0 && cr2 == 0x1000002af060ULL) {
        vma_t *v_cr2 = vma_find(proc, cr2);
        vma_t *v_rip = vma_find(proc, frame->rip);
        klog_printf("[PF-DBG] cr2=%p (vma=%p %llx..%llx off=%llx file='%s')\n",
                    (void *)cr2, v_cr2,
                    v_cr2 ? v_cr2->start : 0, v_cr2 ? v_cr2->end : 0,
                    v_cr2 ? v_cr2->file_offset : 0,
                    (v_cr2 && v_cr2->file) ? v_cr2->file->name : "NULL");
        klog_printf("[PF-DBG] rip=%p (vma=%p %llx..%llx off=%llx file='%s') rdi=%p rax=%p\n",
                    (void *)frame->rip, v_rip,
                    v_rip ? v_rip->start : 0, v_rip ? v_rip->end : 0,
                    v_rip ? v_rip->file_offset : 0,
                    (v_rip && v_rip->file) ? v_rip->file->name : "NULL",
                    (void *)frame->rdi, (void *)frame->rax);
    }

    // Case 1: Protection violation on a present page -> check Copy-on-Write
    if (present) {
        pt_entry_t *pte = vmm_get_pte(proc->pagemap, page_vaddr);
        if (!write) {
            klog_printf("[PF-COW-FAIL] pid=%llu cr2=%#llx pte=%#llx present=%d write=%d\n",
            proc->pid, page_vaddr, pte ? *pte : 0, present, write);
            return false; /* Read/exec permission fault */
        }

        uint64_t vm_flags = spinlock_irqsave(&proc->pagemap->lock);

        if (!pte || !(*pte & PTE_PRESENT) || !(*pte & PTE_COW)) {
            bool already_resolved = pte && (*pte & PTE_PRESENT) && (*pte & PTE_WRITABLE);
            if (!already_resolved) {
                klog_printf("[PF-COW-FAIL] pid=%llu cr2=%#llx pte=%#llx (no COW)\n",
                            proc->pid, page_vaddr, pte ? *pte : 0);
            }
            spinlock_irqrestore(&proc->pagemap->lock, vm_flags);
            return already_resolved;
        }

        uintptr_t old_phys = *pte & PTE_FRAME_ADDR_MASK;
        uint64_t flags = (*pte & PTE_FLAGS_MASK & ~PTE_COW) | PTE_WRITABLE;

        /* Exclusive owner: upgrade in-place */
        if (pmm_get_refcount(old_phys) <= 1) {
            *pte = old_phys | flags;
            vmm_invlpg(page_vaddr);
            spinlock_irqrestore(&proc->pagemap->lock, vm_flags);
            return true;
        }

        /* Shared: allocate and copy while holding pagemap->lock */
        uintptr_t new_phys = pmm_alloc_frame();
        if (!new_phys) {
            spinlock_irqrestore(&proc->pagemap->lock, vm_flags);
            return false; /* OOM */
        }

        memcpy((void *)hhdm_physical_to_virtual(new_phys),
               (void *)hhdm_physical_to_virtual(old_phys),
               PAGE_SIZE);

        *pte = new_phys | flags;
        pmm_free_frame(old_phys); /* Decrements old_phys refcount */
        vmm_invlpg(page_vaddr);

        spinlock_irqrestore(&proc->pagemap->lock, vm_flags);
        vmm_tlb_shootdown(proc->pagemap->pml4_phys, page_vaddr);
        return true;
    }

    // Case 2: Non-present page -> check Demand Paging VMA
    uint64_t flags = spinlock_irqsave(&proc->pagemap->lock);

    vma_t *vma = vma_find(proc, page_vaddr);
    if (!vma || (write && !(vma->flags & VMA_WRITE))) {
        spinlock_irqrestore(&proc->pagemap->lock, flags);
        return false;
    }

    bool is_ro_file = (vma->file != NULL) && !(vma->flags & VMA_WRITE);
    uint64_t file_off = vma->file ? (vma->file_offset + (page_vaddr - vma->start)) : 0;

    uintptr_t phys = 0;
    if (is_ro_file) {
        phys = pagecache_lookup(vma->file, file_off);
    }

    if (!phys) {
        phys = pmm_alloc_frame();
        if (!phys) {
            spinlock_irqrestore(&proc->pagemap->lock, flags);
            return false; /* OOM */
        }

        void *page_kptr = (void *)hhdm_physical_to_virtual(phys);
        memset(page_kptr, 0, PAGE_SIZE);

        if (vma->file && vma->file->ops && vma->file->ops->read) {
            if (file_off < vma->file->size) {
                size_t to_read = PAGE_SIZE;
                if (file_off + to_read > vma->file->size) {
                    to_read = vma->file->size - (size_t)file_off;
                }
                vfs_file_t tmp_file = {
                    .node     = vma->file,
                    .offset   = file_off,
                    .flags    = O_RDONLY,
                    .refcount = 1
                };
                int64_t n = vma->file->ops->read(&tmp_file, page_kptr, to_read);
                if (n < 0) {
                    pmm_free_frame(phys);
                    spinlock_irqrestore(&proc->pagemap->lock, flags);
                    return false;
                }
            }

            if (is_ro_file) {
                pagecache_insert(vma->file, file_off, phys);
            }
        }
    }

    uint64_t pte_flags = PTE_PRESENT | PTE_USER;
    if (vma->flags & VMA_WRITE) {
        pte_flags |= PTE_WRITABLE;
    }

    if (vmm_map_page(proc->pagemap, page_vaddr, phys, pte_flags) != 0) {
        pmm_free_frame(phys);
        spinlock_irqrestore(&proc->pagemap->lock, flags);
        return false;
    }

    spinlock_irqrestore(&proc->pagemap->lock, flags);
    return true;
}


interrupt_frame_t* interrupt_dispatcher(interrupt_frame_t* frame) {
    // If the interrupt vector is the reserved vector 0xFF, return the frame as is
    if (frame->vector == 0xFF) {
        return frame;
    }

    // Get the current process
    process_t* proc = g_current_thread ? g_current_thread->process : NULL;
    // Determine if the interrupt came from user mode
    bool from_user = (frame->cs & 0x3) == 0x3;

    // Account CPU time for the current process
    sched_account_cpu_time(proc, from_user);

    if (frame->vector == 129) {
        return sched_schedule(frame);
    }

    if (frame->vector == TLB_SHOOTDOWN_VECTOR) {
        tlb_shootdown_ipi_handler(frame);
        apic_eoi();
        return frame;
    }


    // Handle exceptions 0-31
    if (frame->vector < 32) {
        // Get the current CR2 value
        uint64_t cr2 = 0;
        if (frame->vector == 14) {
            __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
            if (handle_page_fault(frame, cr2)) {
                return frame;
            }

            uint64_t pid = proc ? proc->pid : 0;
            const char *comm = proc ? proc->comm : "<kernel>";
            klog_printf("[PF] pid=%llu comm='%s' cr2=%p rip=%p rsp=%p rbp=%p err=0x%llx\n",
                pid, comm, (void *)cr2, (void *)frame->rip,
                (void *)frame->rsp, (void *)frame->rbp, frame->err_code);
            uint8_t *ins = (uint8_t *)frame->rip;
            klog_printf("[PF-INS] %02x %02x %02x %02x %02x %02x %02x %02x\n",
                ins[0], ins[1], ins[2], ins[3], ins[4], ins[5], ins[6], ins[7]);

            if (frame->rsp >= 0x1000 && frame->rsp < 0x0000800000000000ULL) {
                klog_printf("[PF] Caller RIP: %#llx\n", *(uint64_t *)frame->rsp);
            } else if (frame->rsp >= 0xffff800000000000ULL) {
                klog_printf("[PF] Caller RIP: %#llx\n", *(uint64_t *)frame->rsp);
            }

            if ((frame->cs & 0x03) == 0x03 && g_current_thread && g_current_thread->process) {
                kernel_send_signal(g_current_thread->process, SIGSEGV);
                sys_exit(128 + SIGSEGV);
            }
            hcf();
        } else if (frame->vector == 13) {
            // Disable interrupts
            cli();
            // Log the faulting RIP, CS, RFLAGS, RSP, and SS
            klog_printf("Faulting RIP:    %#llx\n", frame->rip);
            klog_printf("Faulting CS:     %#llx\n", frame->cs);
            klog_printf("Faulting RFLAGS: %#llx\n", frame->rflags);
            klog_printf("Faulting RSP:    %#llx\n", frame->rsp);
            klog_printf("Faulting SS:     %#llx\n", frame->ss);
            // Halt the CPU indefinitely
            for (;;) __asm__ volatile("hlt");
        } else {
            // Log the CPU exception
            uint64_t cr2 = 0, cr3 = 0;
            __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
            __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
            const char* msg = exception_messages[frame->vector];
            klog_printf("CPU EXCEPTION %llu (%s) on TID %llu\n",
                          frame->vector, msg, g_current_thread ? g_current_thread->tid : 0);
            klog_printf("  RIP=%#llx CS=%#llx RSP=%#llx CR2=%#llx CR3=%#llx err=%#llx\n",
                          frame->rip, frame->cs, frame->rsp, cr2, cr3, frame->err_code);
            hcf();
        }

        // Log the CPU exception
        const char* msg = (frame->vector < 32) ? exception_messages[frame->vector] : "Reserved";
        klog_printf("CPU EXCEPTION: %s on TID %llu\n", msg, g_current_thread ? g_current_thread->tid : 0);

        // Breakpoint for debugging
        bochs_breakpoint();

        // Halt the CPU
        hcf();
    } else if (frame->vector >= 32 && frame->vector < 48) {
        // Call the appropriate ISR handler if it exists
        if (isr_handlers[frame->vector - 0x20]) {
            isr_handlers[frame->vector - 0x20](frame);
        }
        // Send End of Interrupt signal to APIC
        apic_eoi();
    }

    // Handle the timer interrupt
    if (frame->vector == 0x20) { // timer
        return sched_schedule(frame);
    }

    // Get the current process
    proc = g_current_thread ? g_current_thread->process : NULL;
    // Account CPU time for the current process
    sched_account_cpu_time(proc, false);

    // Return the original frame
    return frame;
}



// handlers

volatile uint64_t g_ticks = 0;

void apic_timer_handler(interrupt_frame_t* frame) {
    (void)frame;
    if (percpu_get()->cpu_id == 0) {
        g_ticks++;
        static volatile uint32_t s_fb_flush_ticks = 0;
        if (++s_fb_flush_ticks >= 16) {
            s_fb_flush_ticks = 0;
        }
        terminal_tick();   
    }
}

void kbd_irq_handler_int(interrupt_frame_t* frame) {
    (void)frame;
    kbd_irq_handler();
}

void register_handlers() {
    isr_handlers[0] = apic_timer_handler;
    isr_handlers[1] = kbd_irq_handler_int;
}

static void irq_simple_trampoline(interrupt_frame_t* frame) {
    uint8_t irq = (uint8_t)(frame->vector - 0x20);
    if (irq < 16 && irq_simple_handlers[irq]) {
        irq_simple_handlers[irq]();
    }
}

void irq_register(uint8_t irq, irq_simple_handler_t handler) {
    if (irq >= 16) return;

    irq_simple_handlers[irq] = handler;
    isr_handlers[irq] = irq_simple_trampoline;

    /* 32 (0x20) + 11 = 43 (0x2B) */
    ioapic_route_irq(irq, (uint8_t)(32 + irq), 0);
}

void idt_load(void) {
    load_idtr(&idtr);
}