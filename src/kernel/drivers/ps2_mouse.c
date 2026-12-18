#include "drivers/ps2_mouse.h"
#include "cpu/idt.h"
#include "drivers/klog.h"
#include "fs/devfs.h"
#include "fs/vfs.h"
#include "io.h"
#include "cpu/apic.h"
#include "sched/spinlock.h"
#include "sched/sched.h"
#include <errno.h>
#include <stdint.h>
#include <string.h>

#define PS2_DATA_PORT    0x60
#define PS2_STATUS_PORT  0x64
#define PS2_CMD_PORT     0x64

#define PS2_STATUS_OUT_FULL 0x01
#define PS2_STATUS_IN_FULL  0x02
#define PS2_STATUS_AUX_DATA 0x20

#define MOUSE_BUF_SIZE 1024

static uint8_t s_mouse_buf[MOUSE_BUF_SIZE];
static size_t s_mouse_head = 0;
static size_t s_mouse_tail = 0;
static spinlock_t s_mouse_lock = SPINLOCK_INIT;

static uint8_t s_packet_bytes[3];
static uint8_t s_packet_cycle = 0;

static const vfs_ops_t s_dev_mouse_ops;

static void mouse_wait_write() {
    uint32_t timeout = 100000;
    while ((inb(PS2_STATUS_PORT) & PS2_STATUS_IN_FULL) && --timeout) {
        io_wait();
    }
}

static void mouse_wait_read() {
    uint32_t timeout = 100000;
    while (!(inb(PS2_STATUS_PORT) & PS2_STATUS_OUT_FULL) && --timeout) {
        io_wait();
    }
}

static void mouse_write_cmd(uint8_t val) {
    mouse_wait_write();
    outb(PS2_CMD_PORT, 0xD4);
    mouse_wait_write();
    outb(PS2_DATA_PORT, val);
}

static uint8_t mouse_read_data() {
    mouse_wait_read();
    return inb(PS2_DATA_PORT);
}

static void mouse_push_packet(const uint8_t pkt[3]) {
    uint64_t flags = spinlock_irqsave(&s_mouse_lock);

    size_t used = (s_mouse_head >= s_mouse_tail) ? (s_mouse_head - s_mouse_tail) : (MOUSE_BUF_SIZE - s_mouse_tail + s_mouse_head);

    if (used + 3 < MOUSE_BUF_SIZE) {
        for (int i = 0; i < 3; i++) {
            s_mouse_buf[s_mouse_head] = pkt[i];
            s_mouse_head = (s_mouse_head + 1) % MOUSE_BUF_SIZE;
        }
    }

    spinlock_irqrestore(&s_mouse_lock, flags);
}

void ps2_mouse_irq_handler() {
    uint8_t status = inb(PS2_STATUS_PORT);
    if (!(status & PS2_STATUS_OUT_FULL)) {
        return;
    }
    
    uint8_t data = inb(PS2_DATA_PORT);

    if (!(status & PS2_STATUS_AUX_DATA)) {
        return;
    }

    if (s_packet_cycle == 0 && !(data & 0x08)) {
        return;
    }

    s_packet_bytes[s_packet_cycle++] = data;
    if (s_packet_cycle == 3) {
        s_packet_cycle = 0;
        if (!(s_packet_bytes[0] & 0xC0)) {
            mouse_push_packet(s_packet_bytes);
        }
    }
}

bool mouse_has_data() {
    uint64_t flags = spinlock_irqsave(&s_mouse_lock);
    bool has = (s_mouse_head != s_mouse_tail);
    spinlock_irqrestore(&s_mouse_lock, flags);
    return has;
}

bool mouse_is_mouse_file(const vfs_file_t *file) {
    return (file && file->node && file->node->ops == &s_dev_mouse_ops);
}

static int dev_mouse_open(vfs_node_t *node, uint32_t flags) {
    (void)node;
    (void)flags;
    return 0;
}

static void dev_mouse_close(vfs_node_t *node) {
    (void)node;
}

static int64_t dev_mouse_read(vfs_file_t *file, void *buf, size_t count) {
    if (!buf) return -EFAULT;
    if (count == 0) return 0;

    uint8_t *dest = (uint8_t *)buf;
    size_t read_bytes = 0;

    while (read_bytes < count) {
        uint64_t flags = spinlock_irqsave(&s_mouse_lock);
        if (s_mouse_head == s_mouse_tail) {
            spinlock_irqrestore(&s_mouse_lock, flags);

            if (read_bytes > 0) break;

            if (file && (file->flags & O_NONBLOCK)) {
                return -EAGAIN;
            }

            if (g_current_thread && g_current_thread->process && (g_current_thread->process->sig_pending & ~g_current_thread->process->sig_blocked)) {
                return -EINTR;
            }
            sched_yield();
            continue;
        }

        dest[read_bytes++] = s_mouse_buf[s_mouse_tail];
        s_mouse_tail = (s_mouse_tail + 1) % MOUSE_BUF_SIZE;
        spinlock_irqrestore(&s_mouse_lock, flags);

        if ((read_bytes % 3) == 0 && !mouse_has_data()) {
            break;
        }
    }

    return (int64_t)read_bytes;
}

static int64_t dev_mouse_write(vfs_file_t *file, const void *buf, size_t count) {
    (void)file; (void)buf;
    return (int64_t)count;
}

static const vfs_ops_t s_dev_mouse_ops = {
    .open    = dev_mouse_open,
    .close   = dev_mouse_close,
    .read    = dev_mouse_read,
    .write   = dev_mouse_write,
    .lookup  = NULL,
    .readdir = NULL,
    .create  = NULL,
    .mkdir   = NULL,
};

void ps2_mouse_init() {
    while (inb(PS2_STATUS_PORT) & PS2_STATUS_OUT_FULL) {
        inb(PS2_DATA_PORT);
    }

    // 1. enable aux mouse ps2 port
    mouse_wait_write();
    outb(PS2_CMD_PORT, 0xA8);

    // 2. Read Compaq status byte, enable IRQ12 (bit 1), clear mouse clock disable (bit 5)
    mouse_wait_write();
    outb(PS2_CMD_PORT, 0x20);
    uint8_t status = mouse_read_data();
    status |= 0x02;
    status &= ~0x20;

    mouse_wait_write();
    outb(PS2_CMD_PORT, 0x60);
    mouse_wait_write();
    outb(PS2_DATA_PORT, status);

    // 3. reset to defaults and enable packet streaming
    mouse_write_cmd(0xF6);
    (void)mouse_read_data(); // expeck 0xFA ACK

    mouse_write_cmd(0xF4);
    (void)mouse_read_data(); // ACK

    // 4. route irq 12 -> vector 44 on lapic 0
    ioapic_route_irq(12, 44, 0);

    // 5. register /dev/input/mice and /dev/mouse
    devfs_register_device("input/mice", &s_dev_mouse_ops, NULL);
    devfs_register_device("mouse", &s_dev_mouse_ops, NULL);
    devfs_register_device("psaux", &s_dev_mouse_ops, NULL);

    irq_register(12, ps2_mouse_irq_handler);

    klog_printf("[PS2] Mouse initialized -> /dev/input/mice (IRQ 12)\n");
}