#include "cpu/signal.h"
#include "sched/process.h"
#include "sched/sched.h"
#include "sched/spinlock.h"
#include "drivers/klog.h"
#include "mem/uaccess.h"
#include <string.h>
#include <errno.h>

extern spinlock_t s_sched_lock;

/* Caller MUST hold s_sched_lock */
static void wake_thread_from_queues_unlocked(thread_t *t) {
    if (t->state != THREAD_BLOCKED) return;

    extern thread_t *s_sleep_queue_head;
    extern thread_t *s_futex_queue_head;
    extern thread_t *s_wait_queue_head;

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

    t->futex_addr = NULL;
    t->state = THREAD_READY;
    queue_push_unlocked(t);
}

int kernel_send_signal_to_thread(thread_t *t, int signum) {
    if (!t || !t->process || signum <= 0 || signum >= NSIG) {
        return -EINVAL;
    }

    process_t *proc = t->process;
    if (proc->sig_actions[signum].sa_handler == SIG_IGN) {
        return 0;
    }

    uint64_t flags = spinlock_irqsave(&s_sched_lock);
    t->sig_pending |= (1U << signum);
    wake_thread_from_queues_unlocked(t);

    spinlock_irqrestore(&s_sched_lock, flags);
    return 0;
}

int kernel_send_signal(process_t *proc, int signum) {
    if (!proc || signum <= 0 || signum >= NSIG) {
        return -1;
    }

    if (proc->sig_actions[signum].sa_handler == SIG_IGN) {
        return 0;
    }

    uint64_t flags = spinlock_irqsave(&s_sched_lock);
    thread_t *target = NULL;
    thread_t *fallback = NULL;

    for (thread_t *t = g_thread_list_head; t; t = t->all_next) {
        if (t->process == proc && t->state != THREAD_DEAD) {
            if (!fallback) fallback = t;
            if (!(t->sig_blocked & (1U << signum))) {
                target = t;
                break;
            }
        }
    }
    if (!target) target = fallback;
    if (target) {
        target->sig_pending |= (1U << signum);
        wake_thread_from_queues_unlocked(target);
    }

    spinlock_irqrestore(&s_sched_lock, flags);
    return 0;
}

void handle_pending_signals(struct syscall_saved_regs *regs, int64_t *sys_ret_rax) {
    if (!g_current_thread || !g_current_thread->process || !regs || !sys_ret_rax) {
        return;
    }

    process_t *proc = g_current_thread->process;

    /* Compute unmasked signals */
    uint32_t active = g_current_thread->sig_pending & ~g_current_thread->sig_blocked;
    if (!active) {
        return;
    }

    for (int sig = 1; sig < NSIG; sig++) {
        if (!(active & (1U << sig))) {
            continue;
        }

        /* Consume pending signal */
        g_current_thread->sig_pending &= ~(1U << sig);

        struct sigaction *act = &proc->sig_actions[sig];

        /* 1. Default action (SIG_DFL) */
        if (act->sa_handler == SIG_DFL) {
            if (sig == SIGINT || sig == SIGKILL || sig == SIGTERM || sig == SIGSEGV || sig == SIGALRM || sig == SIGVTALRM || sig == SIGHUP) {
                klog_printf("[SIGNAL] Process PID %llu killed by signal %d\n", proc->pid, sig);
                sys_exit(128 + sig);
            }
            /* Other default signals like SIGCHLD are ignored */
            continue;
        }

        /* 2. Explicit ignore (SIG_IGN) */
        if (act->sa_handler == SIG_IGN) {
            continue;
        }

        /* 3. Custom user signal handler */

        /* Account for the 128-byte System V ABI Red Zone */
        uintptr_t user_rsp = regs->rsp - 128;

        /* Allocate space for saved context aligned to 16 bytes */
        user_rsp -= sizeof(ucontext_frame_t);
        user_rsp &= ~0xFULL;

        /* Verify user stack memory is accessible and writable */
        if (!validate_user_buffer((void *)(user_rsp - sizeof(uint64_t)),
                                  sizeof(ucontext_frame_t) + sizeof(uint64_t))) {
            klog_printf("[SIGNAL] Stack overflow/invalid stack for PID %llu\n", proc->pid);
            sys_exit(128 + SIGSEGV);
            return;
        }

        /* Save current user context, return value, and signal mask */
        ucontext_frame_t *ctx = (ucontext_frame_t *)user_rsp;
        memcpy(&ctx->regs, regs, sizeof(syscall_saved_regs_t));
        ctx->orig_rax = (uint64_t)*sys_ret_rax;
        ctx->saved_sigmask = g_current_thread->sig_blocked;

        /*
         * Push restorer address onto stack as the fake return address.
         * Subtracting 8 bytes leaves user_rsp % 16 == 8, matching standard
         * AMD64 function entry conventions after a CALL.
         */
        user_rsp -= sizeof(uint64_t);
        *(uint64_t *)user_rsp = (uint64_t)act->sa_restorer;

        /* Setup CPU state to enter the handler */
        regs->rsp = user_rsp;
        regs->rip = (uint64_t)act->sa_handler;
        regs->rflags = 0x202; /* IF enabled */
        regs->rdi = (uint64_t)sig; /* 1st argument (sig) */

        /* Mask configured signals and the active signal during execution */
        g_current_thread->sig_blocked |= (act->sa_mask | (1U << sig));
        return;
    }
}