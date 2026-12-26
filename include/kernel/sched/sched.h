#pragma once

#include <stdint.h>
#include "cpu/idt.h"
#include "mem/vmm.h"
#include "mem/kstack.h"
#include "sched/process.h"
#include "cpu/percpu.h"

#define KERNEL_STACK_SIZE (16 * 1024) /* 16 KiB */
#define USER_STACK_VIRT_TOP 0x00007FFFFFFFE000ULL
#define USER_CODE_VIRT_ADDR 0x0000000000400000ULL

#define g_current_thread (percpu_get()->current_thread)

typedef enum {
    THREAD_READY,
    THREAD_RUNNING,
    THREAD_BLOCKED,
    THREAD_DEAD
} thread_state_t;

typedef struct thread {
    uint64_t tid;
    thread_state_t state;
    interrupt_frame_t* rsp;
    kstack_t kstack;
    vmm_pagemap_t* pagemap;
    struct thread* next;
    struct thread* zombie_next;

    // sleep queue
    uint64_t            wake_tick;
    struct thread      *sleep_next;

    uint8_t             fpu_state[512] __attribute__((aligned(16)));

    uint64_t fs_base;

    int* clear_child_tid;

    struct process* process;

    struct thread *wait_next;
    int64_t wait_pid;      /* Target child PID, or -1 for any child */

    // futex wait queue
    void          *futex_addr;
    struct thread *futex_next;

    struct thread *all_next;

    uint32_t sig_pending;
    uint32_t sig_blocked;
} thread_t;

void sched_init(void);
thread_t *thread_create(void (*entry_point)(void), vmm_pagemap_t *pagemap);
thread_t* thread_create_user(void (*entry_point)(), vmm_pagemap_t* pagemap, struct process* proc, uintptr_t initial_user_rsp);
interrupt_frame_t *sched_schedule(interrupt_frame_t *current_frame);
void sched_yield(void);
void thread_exit(void);
void sched_wake_waiters_unlocked(struct process *parent, uint64_t child_pid);
void queue_push_unlocked(thread_t *t);
void sched_account_cpu_time(struct process *proc, bool was_usermode);
void sched_unblock_thread(thread_t *t);
int64_t futex_wake(uint32_t *uaddr, int max_wake);
int64_t sys_futex(uint32_t *uaddr, int futex_op, uint32_t val, const void *timeout, uint32_t *uaddr2, uint32_t val3);
void sched_kill_other_threads(struct process *proc, thread_t *caller);

extern thread_t *s_wait_queue_head;
extern thread_t *s_sleep_queue_head;
extern thread_t *g_thread_list_head;
extern thread_t *s_futex_queue_head;