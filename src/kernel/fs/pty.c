#include "fs/pty.h"
#include "fs/devfs.h"
#include "mem/kheap.h"
#include "mem/uaccess.h"
#include "sched/process.h"
#include "sched/sched.h"
#include "sched/spinlock.h"
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include "drivers/klog.h"
#include "cpu/signal.h"
#include "stdbool.h"

typedef struct {
    uint16_t ws_row, ws_col, ws_xpixel, ws_ypixel;
} linux_winsize_t;

static pty_t s_ptys[MAX_PTYS];

static size_t ring_write(pty_ring_t *r, const uint8_t *src, size_t len) {
    size_t written = 0;
    while (written < len && r->count < PTY_BUF_SIZE) {
        r->data[r->head] = src[written++];
        r->head = (r->head + 1) % PTY_BUF_SIZE;
        r->count++;
    }
    return written;
}

static size_t ring_read(pty_ring_t *r, uint8_t *dst, size_t len) {
    size_t read = 0;
    while (read < len && r->count > 0) {
        dst[read++] = r->data[r->tail];
        r->tail = (r->tail + 1) % PTY_BUF_SIZE;
        r->count--;
    }
    return read;
}

static int64_t pty_master_read(vfs_file_t *file, void *buf, size_t count) {
    pty_t *pty = (pty_t *)file->node->priv;
    uint8_t *dst = (uint8_t *)buf;
    while (1) {
        uint64_t flags = spinlock_irqsave(&pty->lock);
        if (pty->s2m.count > 0) {
            size_t n = ring_read(&pty->s2m, dst, count);
            spinlock_irqrestore(&pty->lock, flags);
            return (int64_t)n;
        }
        if (pty->slave_open == 0) {
            spinlock_irqrestore(&pty->lock, flags);
            return -EIO; /* Linux returns EIO on master read when slave is closed */
        }
        spinlock_irqrestore(&pty->lock, flags);
        if (file->flags & O_NONBLOCK) return -EAGAIN;
        sti();
        sched_yield();
    }
}

static void pty_send_signal(pty_t *pty, int sig) {
    if (pty->fg_pgid <= 0) return;

    proc_signal_pgrp(pty->fg_pgid, sig);
}

static int64_t pty_master_write(vfs_file_t *file, const void *buf, size_t count) {
    pty_t *pty = (pty_t *)file->node->priv;
    const uint8_t *src = (const uint8_t *)buf;
    size_t written = 0;

    uint64_t flags = spinlock_irqsave(&pty->lock);
    bool icrnl = (pty->termios.c_iflag & ICRNL) != 0;
    bool echo  = (pty->termios.c_lflag & ECHO)  != 0;
    bool isig  = (pty->termios.c_lflag & ISIG)  != 0;

    uint8_t vintr = pty->termios.c_cc[VINTR];
    uint8_t vquit = pty->termios.c_cc[VQUIT];
    uint8_t vsusp = pty->termios.c_cc[VSUSP];

    int pending_sig = 0;

    for (size_t i = 0; i < count; i++) {
        uint8_t c = src[i];

        if (isig) {
            if (vintr && c == vintr) {
                pending_sig = SIGINT;
                if (echo) {
                    const uint8_t rep[4] = { '^', 'C', '\r', '\n' };
                    ring_write(&pty->s2m, rep, 4);
                }
                written++;
                continue;
            }
            if (vquit && c == vquit) {
                pending_sig = SIGQUIT;
                if (echo) {
                    const uint8_t rep[4] = { '^', '\\', '\r', '\n' };
                    ring_write(&pty->s2m, rep, 4);
                }
                written++;
                continue;
            }
            if (vsusp && c == vsusp) {
                pending_sig = SIGTSTP;
                if (echo) {
                    const uint8_t rep[4] = { '^', 'Z', '\r', '\n' };
                    ring_write(&pty->s2m, rep, 4);
                }
                written++;
                continue;
            }
        }

        if (c == '\r' && icrnl) {
            c = '\n';
        }
        if (ring_write(&pty->m2s, &c, 1) == 0) {
            break;
        }
        written++;

        if (echo) {
            if (c == '\n') {
                uint8_t crlf[2] = { '\r', '\n' };
                ring_write(&pty->s2m, crlf, 2);
            } else {
                ring_write(&pty->s2m, &c, 1);
            }
        }
    }

    spinlock_irqrestore(&pty->lock, flags);

    if (pending_sig) {
        pty_send_signal(pty, pending_sig);
    }

    return (int64_t)written;
}

static int64_t pty_slave_read(vfs_file_t *file, void *buf, size_t count) {
    pty_t *pty = (pty_t *)file->node->priv;
    uint8_t *dst = (uint8_t *)buf;
    process_t *proc = g_current_thread ? g_current_thread->process : NULL;

    while (1) {
        uint64_t flags = spinlock_irqsave(&pty->lock);
        if (pty->m2s.count > 0) {
            size_t n = ring_read(&pty->m2s, dst, count);
            spinlock_irqrestore(&pty->lock, flags);
            return (int64_t)n;
        }
        if (pty->master_open == 0) {
            spinlock_irqrestore(&pty->lock, flags);
            return 0; /* EOF when master hangs up */
        }
        spinlock_irqrestore(&pty->lock, flags);

        if (proc && (proc->sig_pending & ~proc->sig_blocked)) {
            return -EINTR;
        }

        if (file->flags & O_NONBLOCK) return -EAGAIN;
        sti();
        sched_yield();
    }
}

static int64_t pty_slave_write(vfs_file_t *file, const void *buf, size_t count) {
    pty_t *pty = (pty_t *)file->node->priv;
    const uint8_t *src = (const uint8_t *)buf;
    size_t written = 0;

    while (written < count) {
        uint64_t flags = spinlock_irqsave(&pty->lock);
        bool onlcr = (pty->termios.c_oflag & ONLCR) != 0;

        while (written < count && pty->s2m.count < PTY_BUF_SIZE - 1) {
            uint8_t c = src[written++];
            if (c == '\n' && onlcr) {
                uint8_t cr = '\r';
                ring_write(&pty->s2m, &cr, 1);
            }
            ring_write(&pty->s2m, &c, 1);
        }

        spinlock_irqrestore(&pty->lock, flags);

        if (written < count) {
            if (file->flags & O_NONBLOCK) break;
            sti();
            sched_yield();
        }
    }
    return (int64_t)written;
}

static int64_t pty_ioctl(vfs_file_t *file, uint64_t req, void *arg) {
    pty_t *pty = (pty_t *)file->node->priv;
    switch ((uint32_t)req) {
        case TIOCGPTN: {
            if (!arg || !validate_user_buffer(arg, sizeof(int))) return -EFAULT;
            *(int *)arg = (int)pty->id;
            return 0;
        }
        case TIOCSPTLCK: {
            if (!arg || !validate_user_buffer(arg, sizeof(int))) return -EFAULT;
            pty->locked = (*(int *)arg != 0);
            return 0;
        }
        case TIOCGWINSZ: {
            if (!arg || !validate_user_buffer(arg, sizeof(linux_winsize_t))) return -EFAULT;
            linux_winsize_t *ws = (linux_winsize_t *)arg;
            ws->ws_row = pty->ws_row;
            ws->ws_col = pty->ws_col;
            ws->ws_xpixel = pty->ws_xpixel;
            ws->ws_ypixel = pty->ws_ypixel;
            return 0;
        }
        case TIOCSWINSZ: {
            if (!arg || !validate_user_buffer(arg, sizeof(linux_winsize_t))) return -EFAULT;
            linux_winsize_t *ws = (linux_winsize_t *)arg;
            bool changed = (pty->ws_row != ws->ws_row || pty->ws_col != ws->ws_col);
            klog_printf("[PTY] TIOCSWINSZ %ux%u changed=%d fg=%d\n", ws->ws_row, ws->ws_col, changed, pty->fg_pgid);
            pty->ws_row = ws->ws_row;
            pty->ws_col = ws->ws_col;
            pty->ws_xpixel = ws->ws_xpixel;
            pty->ws_ypixel = ws->ws_ypixel;
            if (changed) {
                pty_send_signal(pty, SIGWINCH);
            }
            return 0;
        }
        case TIOCSCTTY:
            if (pty_is_slave(file) && g_current_thread && g_current_thread->process) {
                process_t *p = g_current_thread->process;
                p->ctty = file->node;
                pty->fg_pgid = (int32_t)(p->pgid ? p->pgid : p->pid);
            }
            return 0;
        case TCGETS:
            if (!arg || !validate_user_buffer(arg, sizeof(struct termios))) return -EFAULT;
            memcpy(arg, &pty->termios, sizeof(struct termios));
            return 0;

        case TCSETS:
        case TCSETSW:
        case TCSETSF:
            if (!arg || !validate_user_buffer(arg, sizeof(struct termios))) return -EFAULT;
            memcpy(&pty->termios, arg, sizeof(struct termios));
            return 0;
        case TIOCSPGRP:
            if (!arg || !validate_user_buffer(arg, sizeof(int32_t))) return -EFAULT;
            pty->fg_pgid = *(int32_t *)arg;
            return 0;
        case TIOCGPGRP:
            if (!arg || !validate_user_buffer(arg, sizeof(int32_t))) return -EFAULT;
            if (pty->fg_pgid) {
                *(int32_t *)arg = pty->fg_pgid;
            } else if (g_current_thread && g_current_thread->process) {
                process_t *p = g_current_thread->process;
                *(int32_t *)arg = (int32_t)(p->pgid ? p->pgid : p->pid);
            } else {
                *(int32_t *)arg = 0;
            }
            return 0;
        case TIOCNOTTY:
            if (g_current_thread && g_current_thread->process) {
                g_current_thread->process->ctty = NULL;
            }
            return 0;
        default:
            klog_printf("[PTY] unknown ioctl req=%#llx on %s\n", req, file->node->name);
            return -ENOTTY;
    }
}

static void pty_master_close(vfs_node_t *node) {
    pty_t *pty = (pty_t *)node->priv;
    bool hangup = false;

    uint64_t irq = spinlock_irqsave(&pty->lock);
    if (pty->master_open > 0) pty->master_open--;
    if (pty->master_open == 0) {
        hangup = true;
        if (pty->slave_open == 0) pty->in_use = false;
    }
    spinlock_irqrestore(&pty->lock, irq);

    if (hangup) {
        pty_send_signal(pty, SIGHUP);
    }
}

static void pty_slave_close(vfs_node_t *node) {
    pty_t *pty = (pty_t *)node->priv;
    uint64_t irq = spinlock_irqsave(&pty->lock);
    if (pty->slave_open > 0) pty->slave_open--;
    if (pty->master_open == 0 && pty->slave_open == 0) pty->in_use = false;
    spinlock_irqrestore(&pty->lock, irq);
}

static const vfs_ops_t s_pty_master_ops = {
    .read  = pty_master_read,
    .write = pty_master_write,
    .ioctl = pty_ioctl,
    .close = pty_master_close,
};

static int pty_slave_open(vfs_node_t *node, uint32_t flags) {
    (void)flags;
    pty_t *pty = (pty_t*)node->priv;
    uint64_t irq = spinlock_irqsave(&pty->lock);
    pty->slave_open++;
    spinlock_irqrestore(&pty->lock, irq);

    if (g_current_thread && g_current_thread->process) {
        process_t *p = g_current_thread->process;
        if (!p->ctty) p->ctty = node;
    }

    return 0;
}

static const vfs_ops_t s_pty_slave_ops = {
    .open  = pty_slave_open,
    .read  = pty_slave_read,
    .write = pty_slave_write,
    .ioctl = pty_ioctl,
    .close = pty_slave_close,
};

vfs_node_t *pty_open_ptmx(void) {
    for (uint32_t i = 0; i < MAX_PTYS; i++) {
        if (!s_ptys[i].in_use) {
            pty_t *pty = &s_ptys[i];
            memset(pty, 0, sizeof(*pty));
            pty->id = i;
            pty->in_use = true;
            pty->locked = true;
            pty->master_open = 1;
            pty->ws_row = 24;
            pty->ws_col = 80;

            pty->termios.c_iflag = ICRNL;
            pty->termios.c_oflag = OPOST | ONLCR;
            pty->termios.c_cflag = 0000060 | 0000200; /* CS8 | CREAD */
            pty->termios.c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK;
            pty->termios.c_line  = 0;
            pty->termios.c_cc[VINTR] = 0x03; /* Ctrl+C (index 0) */
            pty->termios.c_cc[VQUIT] = 0x1c; /* Ctrl+\ (index 1) */
            pty->termios.c_cc[VSUSP] = 0x1a; /* Ctrl+Z (index 10) */
            pty->termios.c_cc[6] = 1; /* VMIN = 1 */
            pty->termios.c_cc[5] = 0; /* VTIME = 0 */

            vfs_node_t *m = kmalloc(sizeof(vfs_node_t));
            memset(m, 0, sizeof(*m));
            snprintf(m->name, sizeof(m->name), "ptm%u", i);
            m->flags = VFS_CHARDEVICE;
            m->ops = (vfs_ops_t *)&s_pty_master_ops;
            m->priv = pty;
            pty->master_node = m;
            return m;
        }
    }
    return NULL;
}

vfs_node_t *pty_lookup_pts(const char *name) {
    if (!name || name[0] < '0' || name[0] > '9') return NULL;
    uint32_t id = (uint32_t)(name[0] - '0');
    if (name[1] >= '0' && name[1] <= '9') id = id * 10 + (uint32_t)(name[1] - '0');
    if (id >= MAX_PTYS || !s_ptys[id].in_use || s_ptys[id].locked) return NULL;

    pty_t *pty = &s_ptys[id];
    if (!pty->slave_node) {
        vfs_node_t *s = kmalloc(sizeof(vfs_node_t));
        memset(s, 0, sizeof(*s));
        snprintf(s->name, sizeof(s->name), "%u", id);
        s->flags = VFS_CHARDEVICE;
        s->ops = (vfs_ops_t *)&s_pty_slave_ops;
        s->priv = pty;
        pty->slave_node = s;
    }
    return pty->slave_node;
}

bool pty_is_master(vfs_file_t *f) { return f && f->node && f->node->ops == &s_pty_master_ops; }
bool pty_is_slave(vfs_file_t *f)  { return f && f->node && f->node->ops == &s_pty_slave_ops; }

bool pty_has_data(vfs_file_t *f) {
    if (!f || !f->node || !f->node->priv) return false;
    pty_t *pty = (pty_t *)f->node->priv;
    if (pty_is_master(f)) return pty->s2m.count > 0 || pty->slave_open == 0;
    if (pty_is_slave(f))  return pty->m2s.count > 0 || pty->master_open == 0;
    return false;
}

void pty_init() {
    memset(s_ptys, 0, sizeof(s_ptys));
}

int pty_get_active_id(uint64_t index, uint32_t *out_id) {
    uint64_t found = 0;
    for (uint32_t i = 0; i < MAX_PTYS; i++) {
        if (s_ptys[i].in_use && !s_ptys[i].locked) {
            if (found == index) {
                if (out_id) *out_id = s_ptys[i].id;
                return 0;
            }
            found++;
        }
    }
    return -1;
}