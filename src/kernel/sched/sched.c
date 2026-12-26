#include <stdint.h>
#include <string.h>
#include "cpu/gdt.h"
#include "cpu/idt.h"
#include "cpu/tsc.h"
#include "errno.h"
#include "io.h"
#include "cpu/signal.h"
#include "mem/kstack.h"
#include <stdbool.h>
#include "mem/uaccess.h"
#include "sched/process.h"
#include "sched/spinlock.h"
#include "sched/sched.h"
#include "kernel.h"
#include "mem/kheap.h"
#include "mem/vmm.h"
#include "cpu/fpu.h"
#include "cpu/syscall.h"
#include "drivers/klog.h"
#include "cpu/percpu.h"
#include "stddef.h"

#define MSR_FS_BASE 0xC0000100

extern void sched_switch_to_frame(interrupt_frame_t *frame);

static thread_t *volatile ready_queue_head = NULL;
static thread_t *ready_queue_tail = NULL;
thread_t *s_wait_queue_head = NULL;
uint64_t next_tid = 1;
static thread_t *s_dead_threads_head = NULL;
thread_t *s_sleep_queue_head = NULL;

static uint64_t s_last_itimer_tick = 0;

spinlock_t s_sched_lock = SPINLOCK_INIT;
thread_t *g_thread_list_head = NULL;

extern volatile uint64_t g_ticks;

thread_t *s_futex_queue_head = NULL;

void __attribute__((noreturn)) idle(void) {
    while (1) {
        cli();
        cpu_local_t *cpu = percpu_get();
        if (ready_queue_head != NULL ||
            (cpu->prev_to_requeue != NULL && cpu->prev_to_requeue->state == THREAD_READY)) {
            sti();
            sched_yield();
            continue;
        }
        __asm__ volatile ("sti; hlt");
    }
}

/* Internal helpers - Caller MUST hold s_sched_lock */
void queue_push_unlocked(thread_t *t) {
    t->next = NULL;
    if (!ready_queue_head) {
        ready_queue_head = t;
        ready_queue_tail = t;
    } else {
        ready_queue_tail->next = t;
        ready_queue_tail = t;
    }
}

void sched_wake_waiters_unlocked(process_t *parent, uint64_t child_pid) {
    thread_t **curr_ptr = &s_wait_queue_head;

    while (*curr_ptr) {
        thread_t *t = *curr_ptr;
        if (t->process == parent && (t->wait_pid == -1 || t->wait_pid == (int64_t)child_pid)) {
            *curr_ptr = t->wait_next;
            t->wait_next = NULL;
            t->state = THREAD_READY;
            queue_push_unlocked(t);
        } else {
            curr_ptr = &(*curr_ptr)->wait_next;
        }
    }
}

static thread_t *queue_pop_unlocked(void) {
    if (!ready_queue_head) return NULL;
    thread_t *t = ready_queue_head;
    ready_queue_head = ready_queue_head->next;
    if (!ready_queue_head) {
        ready_queue_tail = NULL;
    }
    t->next = NULL;
    return t;
}

static void sched_wake_sleeping_threads_unlocked(void) {
    thread_t **curr_ptr = &s_sleep_queue_head;

    while (*curr_ptr) {
        thread_t *t = *curr_ptr;

        if (g_ticks >= t->wake_tick) {
            *curr_ptr = t->sleep_next;
            t->sleep_next = NULL;

            t->state = THREAD_READY;
            queue_push_unlocked(t);
        } else {
            curr_ptr = &(*curr_ptr)->sleep_next;
        }
    }
}

void sleep_ms(uint32_t ms) {
    if (ms == 0) {
        sched_yield();
        return;
    }

    cpu_local_t *cpu = percpu_get();

    uint64_t flags = spinlock_irqsave(&s_sched_lock);

    cpu->current_thread->wake_tick = g_ticks + ms;
    cpu->current_thread->state = THREAD_BLOCKED;

    cpu->current_thread->sleep_next = s_sleep_queue_head;
    s_sleep_queue_head = cpu->current_thread;

    spinlock_irqrestore(&s_sched_lock, flags);

    sched_yield();
}

/* Frees dead threads. ONLY call when running on an active, non-dying thread stack */
static void sched_reap_dead_threads(void) {
    uint64_t flags = spinlock_irqsave(&s_sched_lock);
    thread_t *curr = s_dead_threads_head;
    s_dead_threads_head = NULL;
    spinlock_irqrestore(&s_sched_lock, flags);

    while (curr) {
        thread_t *next = curr->zombie_next;
        /* Never free the stack if it happens to be the currently executing one */
        if (curr != percpu_get()->current_thread) {
            if (curr->kstack.base) {
                kstack_free(&curr->kstack);
            }
            kfree(curr);
        }
        curr = next;
    }
}

void queue_push_front_unlocked(thread_t *t) {
    if (!ready_queue_head) {
        t->next = NULL;
        ready_queue_head = t;
        ready_queue_tail = t;
    } else {
        t->next = ready_queue_head;
        ready_queue_head = t;
    }
}

void sched_unblock_thread(thread_t *t) {
    if (!t) return;

    uint64_t flags = spinlock_irqsave(&s_sched_lock);
    if (t->state == THREAD_BLOCKED) {
        t->state = THREAD_READY;
        queue_push_front_unlocked(t);
    }
    spinlock_irqrestore(&s_sched_lock, flags);
}

void thread_exit(void) {
    cli();

    cpu_local_t *cpu = percpu_get();

    if (cpu->current_thread->clear_child_tid && cpu->current_thread->pagemap) {
        if (vmm_read_cr3() == cpu->current_thread->pagemap->pml4_phys) {
            int *ctid = cpu->current_thread->clear_child_tid;
            *ctid = 0;
            futex_wake((uint32_t *)ctid, 1);
        }
        cpu->current_thread->clear_child_tid = NULL;
    }

    uint64_t flags = spinlock_irqsave(&s_sched_lock);

    thread_t *dead_thread = cpu->current_thread;
    if (dead_thread->process) {
        sched_account_cpu_time(dead_thread->process, false);
    }
    dead_thread->state = THREAD_DEAD;

    thread_t **pp = &g_thread_list_head;
    while (*pp) {
        if (*pp == dead_thread) {
            *pp = dead_thread->all_next;
            dead_thread->all_next = NULL;
            break;
        }
        pp = &(*pp)->all_next;
    }

    /* Enqueue to dead list for deferred reaping */
    if (cpu->prev_dead) {
        cpu->prev_dead->zombie_next = s_dead_threads_head;
        s_dead_threads_head = cpu->prev_dead;
    }
    cpu->prev_dead = dead_thread;
    cpu->current_thread = NULL;

    /* Dequeue next ready thread, or fall back to idle */
    thread_t *next = queue_pop_unlocked();
    if (!next) {
        next = cpu->idle_thread;
    }

    next->state = THREAD_RUNNING;
    cpu->current_thread = next;

    /* Release lock BEFORE switching stacks */
    spinlock_irqrestore(&s_sched_lock, flags);

    if (next->process && next->kstack.top < 0xFFFF800000000000ULL) {
        klog_printf("[BAD KSTACK] tid=%llu top=0x%llx\n", next->tid, next->kstack.top);
        hcf();
    }

    /* Update kernel stack for user interrupts & syscalls */
    if (next->kstack.top) {
        gdt_set_kernel_stack(next->kstack.top);
        percpu_get()->kernel_rsp = next->kstack.top;
    }

    /* Switch address space if necessary */
    if (vmm_read_cr3() != next->pagemap->pml4_phys) {
        vmm_switch_pagemap(next->pagemap);
    }

    /* Restore target thread's FPU/SSE state */
    fpu_restore(cpu->current_thread->fpu_state);
    wrmsr(MSR_FS_BASE, next->fs_base);
    percpu_get()->last_fs_base = next->fs_base;

    sched_switch_to_frame(next->rsp);
}

thread_t *thread_create(void (*entry_point)(void), vmm_pagemap_t *pagemap) {
    thread_t *t = (thread_t *)kmalloc(sizeof(thread_t));
    if (!t) return NULL;
    memset(t, 0, sizeof(thread_t));

    if (kstack_alloc(&t->kstack) != 0) {
        kfree(t);
        return NULL;
    }
    memset((void *)t->kstack.base, 0, KERNEL_STACK_SIZE);

    *(uint16_t *)(&t->fpu_state[0]) = 0x037F;
    *(uint32_t *)(&t->fpu_state[24]) = 0x1F80;

    uint64_t flags = spinlock_irqsave(&s_sched_lock);
    t->tid = next_tid++;
    t->state = THREAD_READY;
    t->pagemap = pagemap ? pagemap : &kernel_pagemap;

    /* 1. Start from top of guarded stack and align down to 16 bytes */
    uintptr_t stack_top = t->kstack.top & ~0xFULL;

    /* 2. Push thread_exit return address (8 bytes), keeping 16-byte alignment before call */
    stack_top -= sizeof(uint64_t);
    *(uint64_t *)stack_top = (uint64_t)thread_exit;

    /* Save this as the target RSP when iretq returns to entry_point */
    uint64_t target_rsp = stack_top;

    /* 3. Reserve space for the interrupt frame below target_rsp */
    stack_top -= sizeof(interrupt_frame_t);
    interrupt_frame_t *frame = (interrupt_frame_t *)stack_top;
    memset(frame, 0, sizeof(interrupt_frame_t));

    frame->rip = (uint64_t)entry_point;
    frame->cs = 0x08;                         /* Kernel Code Segment */
    frame->rflags = 0x202;                    /* IF enabled + bit 1 reserved */
    frame->rsp = target_rsp;                  /* Real stack pointer upon iretq */
    frame->ss = 0x10;                         /* Kernel Data Segment */

    t->rsp = frame;

    t->all_next = g_thread_list_head;
    g_thread_list_head = t;

    if (entry_point != idle) {
        queue_push_unlocked(t);
    }
    spinlock_irqrestore(&s_sched_lock, flags);

    return t;
}

void sched_init(void) {
    thread_t *boot_thread = (thread_t *)kmalloc(sizeof(thread_t));
    memset(boot_thread, 0, sizeof(thread_t));
    boot_thread->tid = 0;
    boot_thread->state = THREAD_RUNNING;
    boot_thread->pagemap = &kernel_pagemap;

    cpu_local_t *cpu = percpu_get();
    cpu->current_thread = boot_thread;
    cpu->idle_thread = thread_create(idle, &kernel_pagemap);
}

interrupt_frame_t *sched_schedule(interrupt_frame_t *current_frame) {
    cpu_local_t *cpu = percpu_get();

    if (!cpu->current_thread) {
        return current_frame;
    }

    thread_t *prev_thread = cpu->current_thread;

    if (prev_thread->process) {
        bool from_user = (current_frame->cs & 0x03) == 0x03;
        sched_account_cpu_time(prev_thread->process, from_user);
    }

    prev_thread->rsp = current_frame;

    uint64_t flags = spinlock_irqsave(&s_sched_lock);

    /* 0. Safe now: we are no longer on prev_to_requeue's stack */
    if (cpu->prev_to_requeue) {
        if (cpu->prev_to_requeue->state == THREAD_READY) {
            queue_push_unlocked(cpu->prev_to_requeue);
        }
        cpu->prev_to_requeue = NULL;
    }

    /* 1. Wake any expired sleeping threads */
    if (s_sleep_queue_head) {
        sched_wake_sleeping_threads_unlocked();
    }

    if (prev_thread->state != THREAD_DEAD) {
        fpu_save(prev_thread->fpu_state);
        prev_thread->fs_base = rdmsr(MSR_FS_BASE);
    }

    /* 2. Pick next ready thread or fallback to idle */
    thread_t *next_thread = queue_pop_unlocked();
    if (!next_thread) {
        next_thread = cpu->idle_thread;
    }

    /* Fast path: staying on the exact same thread */
    if (next_thread == prev_thread) {
        spinlock_irqrestore(&s_sched_lock, flags);
        return current_frame;
    }

    /* 3. Handle outgoing thread state */
    if (prev_thread->state == THREAD_RUNNING && prev_thread != cpu->idle_thread) {
        prev_thread->state = THREAD_READY;
        /* Do NOT push to ready_queue yet — another core would stomp prev_thread's kstack */
        cpu->prev_to_requeue = prev_thread;
    } else if (prev_thread->state == THREAD_DEAD) {
        if (cpu->prev_dead) {
            cpu->prev_dead->zombie_next = s_dead_threads_head;
            s_dead_threads_head = cpu->prev_dead;
        }
        cpu->prev_dead = prev_thread;
        cpu->current_thread = NULL;
    }

    next_thread->state = THREAD_RUNNING;
    cpu->current_thread = next_thread;

    if (next_thread->process) {
        next_thread->process->last_account_ns = tsc_get_monotonic_ns();
    }

    spinlock_irqrestore(&s_sched_lock, flags);

    /* 4. Check ITIMER_REAL only when the timer tick has actually advanced */
    if (cpu->cpu_id == 0 && g_ticks != s_last_itimer_tick) {
        s_last_itimer_tick = g_ticks;
        uint64_t now_ns = tsc_get_monotonic_ns();
        extern process_t *g_process_list_head;
        for (process_t *p = g_process_list_head; p != NULL; p = p->global_next) {
            if (p->state == PROC_ZOMBIE || p->itimer_real_expires_ns == 0) continue;

            if (now_ns >= p->itimer_real_expires_ns) {
                if (p->itimer_real_interval_ns > 0) {
                    p->itimer_real_expires_ns = now_ns + p->itimer_real_interval_ns;
                } else {
                    p->itimer_real_expires_ns = 0;
                }
                kernel_send_signal(p, SIGALRM);
            }
        }
    }

    if (cpu->prev_dead && cpu->prev_dead != cpu->current_thread) {
        thread_t *reap = cpu->prev_dead;
        cpu->prev_dead = NULL;

        if (reap->kstack.base) {
            kstack_free(&reap->kstack);
        }
        kfree(reap);
    }

    /* 5. Fast path: if we picked the exact same thread, skip FPU/CR3/MSR/TSS */
    if (next_thread == prev_thread) {
        return current_frame;
    }



    if (!next_thread->pagemap || next_thread->pagemap->pml4_phys == 0) {
        klog_printf("[SCHED] BUG: tid=%llu proc=%p pagemap=%p pml4=0x%llx\n",
                    next_thread->tid,
                    next_thread->process,
                    next_thread->pagemap,
                    next_thread->pagemap ? next_thread->pagemap->pml4_phys : 0);
        hcf();
    }

    if (next_thread->process && next_thread->kstack.top < 0xFFFF800000000000ULL) {
        klog_printf("[BAD KSTACK] tid=%llu top=0x%llx\n", next_thread->tid, next_thread->kstack.top);
        hcf();
    }

    if (next_thread->kstack.top) {
        gdt_set_kernel_stack(next_thread->kstack.top);
        percpu_get()->kernel_rsp = next_thread->kstack.top;
    }

    if (vmm_read_cr3() != next_thread->pagemap->pml4_phys) {
        vmm_switch_pagemap(next_thread->pagemap);
    }

    fpu_restore(next_thread->fpu_state);

    wrmsr(MSR_FS_BASE, next_thread->fs_base);
    cpu->last_fs_base = next_thread->fs_base;

    if (s_dead_threads_head) {
        sched_reap_dead_threads();
    }

    if (next_thread->process && (next_thread->rsp->cs & 0x03) == 0x03) {
        process_t *proc = next_thread->process;
        uint32_t active = cpu->current_thread->sig_pending & ~cpu->current_thread->sig_blocked;

        if (active) {
            for (int sig = 1; sig < NSIG; sig++) {
                if (!(active & (1U << sig))) continue;

                /* Default action for termination signals */
                if (proc->sig_actions[sig].sa_handler == SIG_DFL) {
                    if (sig == SIGINT || sig == SIGKILL || sig == SIGTERM || sig == SIGSEGV) {
                        cpu->current_thread->sig_pending &= ~(1U << sig);
                        sys_exit(128 + sig);
                    }
                }
            }
        }
    }

    return next_thread->rsp;
}

void sched_yield(void) {
    __asm__ volatile("int $129");
}

thread_t *thread_create_user(void (*entry_point)(), vmm_pagemap_t *pagemap, struct process *proc, uintptr_t initial_user_rsp) {
    if (!pagemap) return NULL;

    thread_t *t = (thread_t *)kmalloc(sizeof(thread_t));
    if (!t) return NULL;
    memset(t, 0, sizeof(thread_t));

    if (kstack_alloc(&t->kstack) != 0) {
        kfree(t);
        return NULL;
    }
    memset((void *)t->kstack.base, 0, KERNEL_STACK_SIZE);

    *(uint16_t *)(&t->fpu_state[0]) = 0x037F;
    *(uint32_t *)(&t->fpu_state[24]) = 0x1F80;

    uint64_t flags = spinlock_irqsave(&s_sched_lock);
    t->tid = next_tid++;
    t->state = THREAD_READY;
    t->pagemap = pagemap;
    t->process = proc;

    uintptr_t kstack_top = t->kstack.top & ~0xFULL;

    kstack_top -= sizeof(interrupt_frame_t);
    interrupt_frame_t *frame = (interrupt_frame_t *)kstack_top;
    memset(frame, 0, sizeof(interrupt_frame_t));

    frame->rip = (uint64_t)entry_point;
    frame->cs = USER_CS_SELECTOR;
    frame->rflags = 0x202;
    frame->rsp = initial_user_rsp;
    frame->ss = USER_DS_SELECTOR;

    t->rsp = frame;
    t->fs_base = 0;

    t->all_next = g_thread_list_head;
    g_thread_list_head = t;

    queue_push_unlocked(t);
    spinlock_irqrestore(&s_sched_lock, flags);

    return t;
}

void sched_account_cpu_time(struct process *proc, bool was_usermode) {
    if (!proc) return;

    uint64_t now = tsc_get_monotonic_ns();
    if (proc->last_account_ns != 0 && now > proc->last_account_ns) {
        uint64_t delta = now - proc->last_account_ns;
        if (was_usermode) {
            proc->utime_ns += delta;
            if (proc->itimer_virt_rem_ns > 0) {
                if (delta >= proc->itimer_virt_rem_ns) {
                    proc->itimer_virt_rem_ns = proc->itimer_virt_interval_ns;
                    kernel_send_signal(proc, SIGVTALRM);
                } else {
                    proc->itimer_virt_rem_ns -= delta;
                }
            }
        } else {
            proc->stime_ns += delta;
        }
    }
    proc->last_account_ns = now;
}

int64_t futex_wake(uint32_t *uaddr, int max_wake) {
    int woken = 0;
    uint64_t flags = spinlock_irqsave(&s_sched_lock);
    thread_t **curr = &s_futex_queue_head;

    while (*curr && woken < max_wake) {
        thread_t *t = *curr;
        if (t->futex_addr == uaddr && t->pagemap == percpu_get()->current_thread->pagemap) {
            klog_printf("[FUTEX] WAKE tid=%llu addr=%p\n", t->tid, uaddr);
            *curr = t->futex_next;
            t->futex_next = NULL;
            t->futex_addr = NULL;
            t->state = THREAD_READY;
            queue_push_unlocked(t);
            woken++;
        } else {
            curr = &(*curr)->futex_next;
        }
    }

    spinlock_irqrestore(&s_sched_lock, flags);
    return woken;
}

int64_t sys_futex(uint32_t *uaddr, int futex_op, uint32_t val,
                  const void *timeout, uint32_t *uaddr2, uint32_t val3) {
    (void)timeout; (void)uaddr2; (void)val3;
    if (!uaddr || !validate_user_buffer(uaddr, sizeof(uint32_t))) {
        return -EFAULT;
    }

    int op = futex_op & ~FUTEX_PRIVATE_FLAG;

    cpu_local_t *cpu = percpu_get();

    if (op == FUTEX_WAIT) {
        uint64_t flags = spinlock_irqsave(&s_sched_lock);
        if (*uaddr != val) {
            spinlock_irqrestore(&s_sched_lock, flags);
            return -EAGAIN;
        }
        cpu->current_thread->futex_addr = uaddr;
        cpu->current_thread->state = THREAD_BLOCKED;
        cpu->current_thread->futex_next = s_futex_queue_head;
        s_futex_queue_head = cpu->current_thread;
        spinlock_irqrestore(&s_sched_lock, flags);   // <--- (1) lock released!

        sched_yield();                               // <--- (2) thread is STILL on this CPU's kstack!
        return 0;
    }

    if (op == FUTEX_WAKE) {
        return futex_wake(uaddr, (int)val);
    }

    return -ENOSYS;
}

/* Terminates every thread in proc EXCEPT caller. Caller is still alive. */
void sched_kill_other_threads(process_t *proc, thread_t *caller) {
    uint64_t flags = spinlock_irqsave(&s_sched_lock);

    thread_t *t = g_thread_list_head;
    while (t != NULL) {
        thread_t *next = t->all_next;
        if (t->process == proc && t != caller && t->state != THREAD_DEAD) {
            /* Remove from ready queue if present */
            if (ready_queue_head == t) {
                ready_queue_head = t->next;
                if (ready_queue_tail == t) {
                    ready_queue_tail = NULL;
                }
                t->next = NULL;
            } else if (ready_queue_head != NULL) {
                thread_t *prev = ready_queue_head;
                thread_t *curr = ready_queue_head->next;
                while (curr) {
                    if (curr == t) {
                        prev->next = t->next;
                        if (ready_queue_tail == t) {
                            ready_queue_tail = prev;
                        }
                        t->next = NULL;
                        break;
                    }
                    prev = curr;
                    curr = curr->next;
                }
            }

            /* Remove from sleep, futex, and wait queues */
            thread_t **sp = &s_sleep_queue_head;
            while (*sp) {
                if (*sp == t) { *sp = t->sleep_next; t->sleep_next = NULL; break; }
                sp = &(*sp)->sleep_next;
            }
            thread_t **fp = &s_futex_queue_head;
            while (*fp) {
                if (*fp == t) { *fp = t->futex_next; t->futex_next = NULL; break; }
                fp = &(*fp)->futex_next;
            }
            thread_t **wp = &s_wait_queue_head;
            while (*wp) {
                if (*wp == t) { *wp = t->wait_next; t->wait_next = NULL; break; }
                wp = &(*wp)->wait_next;
            }

            /* Unlink from g_thread_list_head */
            thread_t **ap = &g_thread_list_head;
            while (*ap) {
                if (*ap == t) { *ap = t->all_next; t->all_next = NULL; break; }
                ap = &(*ap)->all_next;
            }

            t->futex_addr = NULL;
            t->clear_child_tid = NULL; /* Don't write into the new address space */
            t->state = THREAD_DEAD;
            t->zombie_next = s_dead_threads_head;
            s_dead_threads_head = t;

            if (proc->thread_count > 1) {
                proc->thread_count--;
            }
        }
        t = next;
    }

    spinlock_irqrestore(&s_sched_lock, flags);
}