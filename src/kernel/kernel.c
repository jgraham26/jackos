#include "kernel.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "cpu/gdt.h"
#include "cpu/idt.h"
#include "cpu/syscall.h"
#include "cpu/apic.h"
#include "cpu/percpu.h"
#include "cpu/tsc.h"
#include "drivers/net/e1000.h"
#include "drivers/ps2_mouse.h"
#include "drivers/serial.h"
#include "drivers/terminal.h"
#include "drivers/ahci.h"
#include "drivers/ata.h"
#include "drivers/ps2_kbd.h"
#include "drivers/rtc.h"
#include "drivers/klog.h"
#include "mem/pmm.h"
#include "mem/vmm.h"
#include "mem/kheap.h"
#include "mem/kstack.h"
#include "boot/bootinfo.h"
#include "boot/elf.h"
#include "net/net.h"
#include "sched/sched.h"
#include "fs/vfs.h"
#include "fs/bdev.h"
#include "fs/devfs.h"
#include "fs/mbr.h"
#include "fs/ext2.h"
#include "fs/fat32.h"
#include "fs/proc.h"
#include "fs/fbdev.h"
#include "fs/urandom.h"
#include "fs/kbdev.h"

void __attribute__((noreturn)) hcf(void) {
    while (1) {
        __asm__ volatile ("cli; hlt");
    }
}

void __attribute__((noreturn)) idle(void) {
    while (1) {
        __asm__ volatile ("sti; hlt");
    }
}

static const char *probe_storage(void) {
    if (ahci_init() == 0) {
        block_device_t *sda = bdev_get("sda");
        if (sda) {
            devfs_register_bdev(sda);
            mbr_scan_and_register(sda);
            return "sda";
        }
    }

    if (ata_init() == 0) {
        ata_bdev_register();
        block_device_t *hda = bdev_get("hda");
        if (hda) {
            devfs_register_bdev(hda);
            mbr_scan_and_register(hda);
            return "hda";
        }
    }

    return NULL;
}

static void mount_filesystems(const char *disk_prefix) {
    if (!disk_prefix) {
        klog_puts("[KERNEL] Panic: No boot storage device found!\n");
        hcf();
    }

    char part1[16], part2[16], dev1[32], dev2[32];
    snprintf(part1, sizeof(part1), "%s1", disk_prefix);
    snprintf(part2, sizeof(part2), "%s2", disk_prefix);
    snprintf(dev1,  sizeof(dev1),  "/dev/%s", part1);
    snprintf(dev2,  sizeof(dev2),  "/dev/%s", part2);

    /* Mount root filesystem (ext2) */
    block_device_t *root_bdev = bdev_get(part2);
    vfs_node_t *ext2_root = root_bdev ? ext2_mount(root_bdev) : NULL;
    if (!ext2_root) {
        klog_puts("[KERNEL] Panic: Unable to mount root filesystem!\n");
        hcf();
    }
    vfs_mount_ex(dev2, "/", "ext2", ext2_root);

    /* Mount virtual filesystems & device nodes */
    vfs_mkdir("/proc", 0555);
    vfs_node_t *proc_root = procfs_create_root();
    if (proc_root) {
        vfs_mount("/proc", proc_root);
    }

    vfs_mount("/dev", devfs_get_root());
    fbdev_init();
    urandom_init();
    kbddev_init();
    klog_devfs_init();

    /* Mount /boot (FAT32) */
    block_device_t *boot_bdev = bdev_get(part1);
    vfs_node_t *boot_root = boot_bdev ? fat32_mount(boot_bdev) : NULL;
    if (boot_root) {
        vfs_mount_ex(dev1, "/boot/", "fat32", boot_root);
    }
}

static void spawn_init(void) {
    size_t init_size = 0;
    void *init_elf = vfs_read_entire_file("/bin/init", &init_size);
    if (!init_elf) {
        init_elf = vfs_read_entire_file("/init", &init_size);
    }

    if (!init_elf || !elf_load_process(init_elf, init_size)) {
        klog_puts("[KERNEL] Panic: Failed to load /bin/init!\n");
        hcf();
    }

    kfree(init_elf);
}

void __attribute__((noreturn)) kmain(uintptr_t mb2_phys_addr) {
    /* 1. Core Architecture & Memory */
    init_serial();
    klog_init();
    init_gdt();
    init_idt();
    boot_info_parse(mb2_phys_addr);
    pmm_init(mb2_phys_addr);
    vmm_init();
    kstack_init();

    /* 2. Interrupts, Timers & Scheduler */
    apic_init();
    syscall_init();
    percpu_init();
    sched_init();
    apic_timer_init(1000);
    rtc_init();
    tsc_init();

    /* 3. Console & Input */
    kbd_init();
    init_terminal(&g_boot_info);

    /* 4. Storage, Filesystems & Userspace */
    vfs_init();
    bdev_init();
    devfs_init();
    ps2_mouse_init();

    // networking
    e1000_init();
    net_init();

    const char *disk_prefix = probe_storage();
    mount_filesystems(disk_prefix);
    spawn_init();

    klog_printf("[KERNEL] Boot complete (root=/dev/%s2)\n", disk_prefix);

    sti();
    idle();
}