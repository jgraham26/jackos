#include "drivers/ahci.h"
#include "fs/bdev.h"
#include "mem/pmm.h"
#include "mem/vmm.h"
#include "drivers/klog.h"
#include "io.h"
#include "sched/spinlock.h"
#include <stdint.h>
#include <string.h>
#include <stdbool.h>

#define PCI_CONFIG_ADDR 0xCF8
#define PCI_CONFIG_DATA 0xCFC

#define DMA_BOUNCE_PAGES 16 /* 16 * 4096 = 64 KB physically contiguous DMA buffer */

typedef struct {
    hba_port_t       *port;
    uintptr_t         clb_phys;
    uintptr_t         fb_phys;
    uintptr_t         ctba_phys;
    uintptr_t         dma_buf_phys;
    void             *dma_buf_virt;
    uint64_t          total_sectors;
    block_device_t    bdev;
    spinlock_t        lock;
} ahci_drive_t;

static ahci_drive_t s_ahci_drive;
static bool s_ahci_initialized = false;

/* --- PCI Configuration Space Helpers --- */

static uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    uint32_t addr = (1U << 31)
                  | ((uint32_t)bus  << 16)
                  | ((uint32_t)slot << 11)
                  | ((uint32_t)func << 8)
                  | (offset & 0xFC);
    outl(PCI_CONFIG_ADDR, addr);
    return inl(PCI_CONFIG_DATA);
}

static void pci_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint32_t val) {
    uint32_t addr = (1U << 31)
                  | ((uint32_t)bus  << 16)
                  | ((uint32_t)slot << 11)
                  | ((uint32_t)func << 8)
                  | (offset & 0xFC);
    outl(PCI_CONFIG_ADDR, addr);
    outl(PCI_CONFIG_DATA, val);
}

static bool pci_find_ahci(uint8_t *out_bus, uint8_t *out_slot, uint8_t *out_func, uintptr_t *out_abar) {
    for (uint16_t bus = 0; bus < 256; bus++) {
        for (uint8_t slot = 0; slot < 32; slot++) {
            for (uint8_t func = 0; func < 8; func++) {
                uint32_t id = pci_read32((uint8_t)bus, slot, func, 0x00);
                if ((id & 0xFFFF) == 0xFFFF) {
                    if (func == 0) break;
                    continue;
                }

                uint32_t class_reg = pci_read32((uint8_t)bus, slot, func, 0x08);
                uint8_t base_class = (class_reg >> 24) & 0xFF;
                uint8_t sub_class  = (class_reg >> 16) & 0xFF;
                uint8_t prog_if    = (class_reg >> 8)  & 0xFF;

                if (base_class == AHCI_PCI_CLASS &&
                    sub_class  == AHCI_PCI_SUBCLASS &&
                    prog_if    == AHCI_PCI_PROGIF) {
                    /* Enable Memory Space (bit 1) + Bus Master DMA (bit 2) */
                    uint32_t cmd = pci_read32((uint8_t)bus, slot, func, 0x04);
                    cmd |= (1U << 1) | (1U << 2);
                    pci_write32((uint8_t)bus, slot, func, 0x04, cmd);

                    uint32_t bar5 = pci_read32((uint8_t)bus, slot, func, 0x24);
                    *out_bus  = (uint8_t)bus;
                    *out_slot = slot;
                    *out_func = func;
                    *out_abar = (uintptr_t)(bar5 & ~0xFU);
                    return true;
                }

                if (func == 0) {
                    uint32_t hdr = pci_read32((uint8_t)bus, slot, 0, 0x0C);
                    if (!((hdr >> 16) & 0x80)) break;
                }
            }
        }
    }
    return false;
}

/* --- Port Control & Command Execution --- */

static void ahci_port_stop(hba_port_t *port) {
    port->cmd &= ~HBA_PxCMD_ST;
    port->cmd &= ~HBA_PxCMD_FRE;

    uint32_t timeout = 1000000;
    while (--timeout) {
        if (!(port->cmd & HBA_PxCMD_FR) && !(port->cmd & HBA_PxCMD_CR)) {
            break;
        }
    }
}

static void ahci_port_start(hba_port_t *port) {
    uint32_t timeout = 1000000;
    while ((port->cmd & HBA_PxCMD_CR) && --timeout) {
        __asm__ volatile("pause");
    }
    port->cmd |= HBA_PxCMD_FRE;
    port->cmd |= HBA_PxCMD_ST;
}

static int ahci_port_rw(ahci_drive_t *drv, uint64_t lba, uint16_t count, bool write) {
    hba_port_t *port = drv->port;
    port->is = (uint32_t)-1; /* Clear pending interrupt bits */

    /* Wait until port is not busy */
    uint32_t spin = 1000000;
    while ((port->tfd & (ATA_DEV_BUSY | ATA_DEV_DRQ)) && --spin) {
        __asm__ volatile("pause");
    }
    if (spin == 0) return -1;

    hba_cmd_header_t *cmd_hdr = (hba_cmd_header_t *)hhdm_physical_to_virtual(drv->clb_phys);
    memset(cmd_hdr, 0, sizeof(hba_cmd_header_t));
    cmd_hdr->cfl   = sizeof(fis_reg_h2d_t) / sizeof(uint32_t); /* 5 DWORDS */
    cmd_hdr->w     = write ? 1 : 0;
    cmd_hdr->prdtl = 1;
    cmd_hdr->ctba  = (uint32_t)(drv->ctba_phys & 0xFFFFFFFF);
    cmd_hdr->ctbau = (uint32_t)(drv->ctba_phys >> 32);

    hba_cmd_tbl_t *cmd_tbl = (hba_cmd_tbl_t *)hhdm_physical_to_virtual(drv->ctba_phys);
    memset(cmd_tbl, 0, sizeof(hba_cmd_tbl_t));

    uint32_t byte_count = (uint32_t)count * 512U;
    cmd_tbl->prdt_entry[0].dba  = (uint32_t)(drv->dma_buf_phys & 0xFFFFFFFF);
    cmd_tbl->prdt_entry[0].dbau = (uint32_t)(drv->dma_buf_phys >> 32);
    cmd_tbl->prdt_entry[0].dbc  = byte_count - 1; /* 0-based byte count */
    cmd_tbl->prdt_entry[0].i    = 0;

    fis_reg_h2d_t *fis = (fis_reg_h2d_t *)(&cmd_tbl->cfis[0]);
    fis->fis_type = FIS_TYPE_REG_H2D;
    fis->c        = 1; /* Command */
    fis->command  = write ? ATA_CMD_WRITE_DMA_EX : ATA_CMD_READ_DMA_EX;
    fis->device   = 1 << 6; /* LBA mode */

    fis->lba0   = (uint8_t)(lba & 0xFF);
    fis->lba1   = (uint8_t)((lba >> 8) & 0xFF);
    fis->lba2   = (uint8_t)((lba >> 16) & 0xFF);
    fis->lba3   = (uint8_t)((lba >> 24) & 0xFF);
    fis->lba4   = (uint8_t)((lba >> 32) & 0xFF);
    fis->lba5   = (uint8_t)((lba >> 40) & 0xFF);

    fis->countl = (uint8_t)(count & 0xFF);
    fis->counth = (uint8_t)((count >> 8) & 0xFF);

    /* Issue command in slot 0 */
    port->ci = 1U << 0;

    while (1) {
        if ((port->ci & (1U << 0)) == 0) {
            break;
        }
        if (port->is & PxIS_TFES) {
            klog_printf("[AHCI] Task file error on LBA %llu\n", lba);
            return -1;
        }
        __asm__ volatile("pause");
    }

    if (port->is & PxIS_TFES) {
        return -1;
    }

    return 0;
}

static int ahci_identify(ahci_drive_t *drv) {
    hba_port_t *port = drv->port;
    port->is = (uint32_t)-1;

    hba_cmd_header_t *cmd_hdr = (hba_cmd_header_t *)hhdm_physical_to_virtual(drv->clb_phys);
    memset(cmd_hdr, 0, sizeof(hba_cmd_header_t));
    cmd_hdr->cfl   = sizeof(fis_reg_h2d_t) / sizeof(uint32_t);
    cmd_hdr->w     = 0;
    cmd_hdr->prdtl = 1;
    cmd_hdr->ctba  = (uint32_t)(drv->ctba_phys & 0xFFFFFFFF);
    cmd_hdr->ctbau = (uint32_t)(drv->ctba_phys >> 32);

    hba_cmd_tbl_t *cmd_tbl = (hba_cmd_tbl_t *)hhdm_physical_to_virtual(drv->ctba_phys);
    memset(cmd_tbl, 0, sizeof(hba_cmd_tbl_t));
    cmd_tbl->prdt_entry[0].dba  = (uint32_t)(drv->dma_buf_phys & 0xFFFFFFFF);
    cmd_tbl->prdt_entry[0].dbau = (uint32_t)(drv->dma_buf_phys >> 32);
    cmd_tbl->prdt_entry[0].dbc  = 511;

    fis_reg_h2d_t *fis = (fis_reg_h2d_t *)(&cmd_tbl->cfis[0]);
    fis->fis_type = FIS_TYPE_REG_H2D;
    fis->c        = 1;
    fis->command  = ATA_CMD_IDENTIFY;

    port->ci = 1U << 0;
    while (port->ci & (1U << 0)) {
        if (port->is & PxIS_TFES) return -1;
        __asm__ volatile("pause");
    }

    uint16_t *id = (uint16_t *)drv->dma_buf_virt;
    uint64_t lba48 = ((uint64_t)id[103] << 48) | ((uint64_t)id[102] << 32)
                   | ((uint64_t)id[101] << 16) |  (uint64_t)id[100];
    uint32_t lba28 = ((uint32_t)id[61] << 16) | (uint32_t)id[60];
    drv->total_sectors = lba48 ? lba48 : lba28;
    return 0;
}

/* --- Block Device Interface --- */

static int ahci_bdev_read(block_device_t *dev, uint64_t lba, uint32_t count, void *buf) {
    uint64_t flags = spinlock_irqsave(&s_ahci_drive.lock);
    ahci_drive_t *drv = (ahci_drive_t *)dev->priv;
    uint8_t *dst = (uint8_t *)buf;
    const uint32_t max_chunk_sectors = (DMA_BOUNCE_PAGES * PAGE_SIZE) / 512; /* 128 sectors = 64 KB */

    while (count > 0) {
        uint32_t chunk = (count > max_chunk_sectors) ? max_chunk_sectors : count;
        if (ahci_port_rw(drv, lba, (uint16_t)chunk, false) != 0) {
            spinlock_irqrestore(&s_ahci_drive.lock, flags);
            return -1;
        }
        memcpy(dst, drv->dma_buf_virt, chunk * 512U);
        lba   += chunk;
        count -= chunk;
        dst   += chunk * 512U;
    }
    spinlock_irqrestore(&s_ahci_drive.lock, flags);
    return 0;
}

static int ahci_bdev_write(block_device_t *dev, uint64_t lba, uint32_t count, const void *buf) {
    uint64_t flags = spinlock_irqsave(&s_ahci_drive.lock);
    ahci_drive_t *drv = (ahci_drive_t *)dev->priv;
    const uint8_t *src = (const uint8_t *)buf;
    const uint32_t max_chunk_sectors = (DMA_BOUNCE_PAGES * PAGE_SIZE) / 512; /* 128 sectors = 64 KB */

    while (count > 0) {
        uint32_t chunk = (count > max_chunk_sectors) ? max_chunk_sectors : count;
        memcpy(drv->dma_buf_virt, src, chunk * 512U);
        if (ahci_port_rw(drv, lba, (uint16_t)chunk, true) != 0) {
            spinlock_irqrestore(&s_ahci_drive.lock, flags);
            return -1;
        }
        lba   += chunk;
        count -= chunk;
        src   += chunk * 512U;
    }
    spinlock_irqrestore(&s_ahci_drive.lock, flags);
    return 0;
}

static const block_device_ops_t s_ahci_ops = {
    .read_blocks  = ahci_bdev_read,
    .write_blocks = ahci_bdev_write,
    .flush        = NULL,
};

int ahci_init(void) {
    uint8_t bus, slot, func;
    uintptr_t abar_phys = 0;

    uint32_t host_id = pci_read32(0, 0, 0, 0x00);
    if (!pci_find_ahci(&bus, &slot, &func, &abar_phys) || abar_phys == 0) {
        klog_printf("[AHCI] PCI scan failed (host00:00.0=%#x, abar=%#llx)\n",
                    host_id, (uint64_t)abar_phys);
        return -1;
    }

    /* Map 2 pages (8 KB) of AHCI MMIO registers into kernel virtual space */
    uintptr_t abar_virt = hhdm_physical_to_virtual(abar_phys);
    vmm_map_page(&kernel_pagemap, abar_virt,             abar_phys,             PTE_PRESENT | PTE_WRITABLE | PTE_NOCACHE | PTE_WRITETHROUGH);
    vmm_map_page(&kernel_pagemap, abar_virt + PAGE_SIZE, abar_phys + PAGE_SIZE, PTE_PRESENT | PTE_WRITABLE | PTE_NOCACHE | PTE_WRITETHROUGH);

    hba_mem_t *abar = (hba_mem_t *)abar_virt;

    /* Enable AHCI mode (GHC.AE = bit 31) */
    abar->ghc |= (1U << 31);

    uint32_t pi = abar->pi;
    klog_printf("[AHCI] Controller at %02x:%02x.%u ABAR=%#llx PI=%#x\n",
                bus, slot, func, (uint64_t)abar_phys, pi);

    for (int i = 0; i < 32; i++) {
        if (!(pi & (1U << i))) continue;

        hba_port_t *port = &abar->ports[i];
        uint8_t det = port->ssts & 0x0F;
        uint8_t ipm = (port->ssts >> 8) & 0x0F;
        klog_printf("[AHCI] Port %d: ssts=%#x sig=%#x\n", i, port->ssts, port->sig);

        if (det != 3 || ipm != 1) continue;
        if (port->sig != SATA_SIG_ATA) continue;

        ahci_port_stop(port);

        /* Allocate 4KB pages using single-frame pmm_alloc_frame() */
        uintptr_t clb_phys  = pmm_alloc_frame();
        uintptr_t fb_phys   = pmm_alloc_frame();
        uintptr_t ctba_phys = pmm_alloc_frame();
        uintptr_t dma_phys  = pmm_alloc_frames(DMA_BOUNCE_PAGES);
        if (!clb_phys || !fb_phys || !ctba_phys || !dma_phys) {
            klog_printf("[AHCI] Failed to allocate DMA frames\n");
            return -1;
        }

        memset((void *)hhdm_physical_to_virtual(clb_phys),  0, PAGE_SIZE);
        memset((void *)hhdm_physical_to_virtual(fb_phys),   0, PAGE_SIZE);
        memset((void *)hhdm_physical_to_virtual(ctba_phys), 0, PAGE_SIZE);
        memset((void *)hhdm_physical_to_virtual(dma_phys),  0, DMA_BOUNCE_PAGES * PAGE_SIZE);

        port->clb  = (uint32_t)(clb_phys & 0xFFFFFFFF);
        port->clbu = (uint32_t)(clb_phys >> 32);
        port->fb   = (uint32_t)(fb_phys & 0xFFFFFFFF);
        port->fbu  = (uint32_t)(fb_phys >> 32);
        port->serr = (uint32_t)-1;
        port->is   = (uint32_t)-1;

        ahci_port_start(port);

        memset(&s_ahci_drive, 0, sizeof(s_ahci_drive));
        s_ahci_drive.port         = port;
        s_ahci_drive.clb_phys     = clb_phys;
        s_ahci_drive.fb_phys      = fb_phys;
        s_ahci_drive.ctba_phys    = ctba_phys;
        s_ahci_drive.dma_buf_phys = dma_phys;
        s_ahci_drive.dma_buf_virt = (void *)hhdm_physical_to_virtual(dma_phys);

        if (ahci_identify(&s_ahci_drive) != 0) {
            klog_printf("[AHCI] IDENTIFY failed on port %d\n", i);
            continue;
        }

        strncpy(s_ahci_drive.bdev.name, "sda", BDEV_NAME_MAX - 1);
        s_ahci_drive.bdev.block_size   = 512;
        s_ahci_drive.bdev.total_blocks = s_ahci_drive.total_sectors;
        s_ahci_drive.bdev.ops          = &s_ahci_ops;
        s_ahci_drive.bdev.priv         = &s_ahci_drive;
        s_ahci_drive.lock              = SPINLOCK_INIT;

        bdev_register(&s_ahci_drive.bdev);
        s_ahci_initialized = true;

        klog_printf("[AHCI] Registered 'sda' (%llu MB)\n",
                    (s_ahci_drive.total_sectors * 512ULL) / (1024ULL * 1024ULL));
        return 0;
    }

    return -1;
}