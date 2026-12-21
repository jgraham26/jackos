#include "drivers/net/e1000.h"
#include <string.h>
#include "drivers/pci.h"
#include "net/net.h"
#include "mem/pmm.h"
#include "mem/vmm.h"
#include "cpu/idt.h"
#include "drivers/klog.h"


static volatile uint8_t *g_mmio = NULL;
static uint8_t g_mac[6];

static e1000_rx_desc_t *g_rx_ring = NULL;
static uint8_t         *g_rx_bufs = NULL;
static uint64_t         g_rx_bufs_phys = 0;
static uint16_t         g_rx_cur = 0;

static e1000_tx_desc_t *g_tx_ring = NULL;
static uint8_t         *g_tx_bufs = NULL;
static uint64_t         g_tx_bufs_phys = 0;
static uint16_t         g_tx_cur = 0;

static inline uint32_t e1000_read(uint32_t reg) {
    return *(volatile uint32_t *)(g_mmio + reg);
}

static inline void e1000_write(uint32_t reg, uint32_t val) {
    *(volatile uint32_t *)(g_mmio + reg) = val;
}

static uint16_t e1000_read_eeprom(uint8_t addr) {
    e1000_write(E1000_REG_EERD, ((uint32_t)addr << 8) | 1);
    uint32_t val;
    for (int i = 0; i < 10000; i++) {
        val = e1000_read(E1000_REG_EERD);
        if (val & (1 << 4)) {
            return (uint16_t)(val >> 16);
        }
    }
    return 0;
}

static void e1000_detect_mac(void) {
    /* Try EEPROM first (standard on QEMU 82540EM) */
    uint16_t w0 = e1000_read_eeprom(0);
    if (w0 != 0 && w0 != 0xFFFF) {
        uint16_t w1 = e1000_read_eeprom(1);
        uint16_t w2 = e1000_read_eeprom(2);
        g_mac[0] = w0 & 0xFF;
        g_mac[1] = w0 >> 8;
        g_mac[2] = w1 & 0xFF;
        g_mac[3] = w1 >> 8;
        g_mac[4] = w2 & 0xFF;
        g_mac[5] = w2 >> 8;
    } else {
        /* Fallback to RAL0 / RAH0 */
        uint32_t ral = e1000_read(E1000_REG_RAL0);
        uint32_t rah = e1000_read(E1000_REG_RAH0);
        g_mac[0] = (ral >> 0) & 0xFF;
        g_mac[1] = (ral >> 8) & 0xFF;
        g_mac[2] = (ral >> 16) & 0xFF;
        g_mac[3] = (ral >> 24) & 0xFF;
        g_mac[4] = (rah >> 0) & 0xFF;
        g_mac[5] = (rah >> 8) & 0xFF;
    }

    /* Program RAL0 / RAH0 with Address Valid (AV = bit 31) */
    uint32_t ral = (uint32_t)g_mac[0] | ((uint32_t)g_mac[1] << 8) |
                   ((uint32_t)g_mac[2] << 16) | ((uint32_t)g_mac[3] << 24);
    uint32_t rah = (uint32_t)g_mac[4] | ((uint32_t)g_mac[5] << 8) | (1U << 31);
    e1000_write(E1000_REG_RAL0, ral);
    e1000_write(E1000_REG_RAH0, rah);
}

static void e1000_init_rx(void) {
    uint64_t ring_phys = 0;
    g_rx_ring = (e1000_rx_desc_t *)pmm_alloc_dma_pages(1, &ring_phys);
    memset(g_rx_ring, 0, 4096);

    /* 32 buffers * 2048 bytes = 64 KB = 16 pages */
    g_rx_bufs = (uint8_t *)pmm_alloc_dma_pages(16, &g_rx_bufs_phys);

    for (int i = 0; i < E1000_NUM_RX_DESC; i++) {
        g_rx_ring[i].addr   = g_rx_bufs_phys + (uint64_t)i * E1000_RX_BUF_SIZE;
        g_rx_ring[i].status = 0;
    }

    e1000_write(E1000_REG_RDBAL, (uint32_t)(ring_phys & 0xFFFFFFFF));
    e1000_write(E1000_REG_RDBAH, (uint32_t)(ring_phys >> 32));
    e1000_write(E1000_REG_RDLEN, E1000_NUM_RX_DESC * sizeof(e1000_rx_desc_t));
    e1000_write(E1000_REG_RDH, 0);
    e1000_write(E1000_REG_RDT, E1000_NUM_RX_DESC - 1);
    g_rx_cur = 0;

    e1000_write(E1000_REG_RCTL,
                E1000_RCTL_EN |
                E1000_RCTL_BAM |
                E1000_RCTL_BSIZE_2K |
                E1000_RCTL_SECRC);
}

static void e1000_init_tx(void) {
    uint64_t ring_phys = 0;
    g_tx_ring = (e1000_tx_desc_t *)pmm_alloc_dma_pages(1, &ring_phys);
    memset(g_tx_ring, 0, 4096);

    /* 32 TX bounce buffers * 2048 bytes = 16 pages */
    g_tx_bufs = (uint8_t *)pmm_alloc_dma_pages(16, &g_tx_bufs_phys);

    for (int i = 0; i < E1000_NUM_TX_DESC; i++) {
        g_tx_ring[i].addr   = g_tx_bufs_phys + (uint64_t)i * E1000_RX_BUF_SIZE;
        g_tx_ring[i].status = E1000_TXD_STAT_DD; /* Mark free */
    }

    e1000_write(E1000_REG_TDBAL, (uint32_t)(ring_phys & 0xFFFFFFFF));
    e1000_write(E1000_REG_TDBAH, (uint32_t)(ring_phys >> 32));
    e1000_write(E1000_REG_TDLEN, E1000_NUM_TX_DESC * sizeof(e1000_tx_desc_t));
    e1000_write(E1000_REG_TDH, 0);
    e1000_write(E1000_REG_TDT, 0);
    g_tx_cur = 0;

    /* IEEE 802.3 standard Inter-Packet Gap values */
    e1000_write(E1000_REG_TIPG, (10) | (8 << 10) | (6 << 20));

    e1000_write(E1000_REG_TCTL,
                E1000_TCTL_EN |
                E1000_TCTL_PSP |
                (15 << E1000_TCTL_CT_SHIFT) |
                (64 << E1000_TCTL_COLD_SHIFT));
}

bool e1000_init(void) {
    uint8_t bus, slot, func;
    if (!pci_find_device(E1000_VENDOR_ID, E1000_DEVICE_ID, &bus, &slot, &func)) {
        return false;
    }

    pci_enable_bus_master_and_mem(bus, slot, func);

    uint32_t bar0 = pci_read_bar0(bus, slot, func) & ~0xFULL;
    g_mmio = (volatile uint8_t *)vmm_map_mmio(bar0, 0x20000); /* 128 KB MMIO space */

    /* Reset the NIC */
    e1000_write(E1000_REG_IMC, 0xFFFFFFFF);
    e1000_write(E1000_REG_CTRL, e1000_read(E1000_REG_CTRL) | E1000_CTRL_RST);
    for (volatile int i = 0; i < 100000; i++);
    e1000_write(E1000_REG_IMC, 0xFFFFFFFF);

    /* Set Link Up */
    uint32_t ctrl = e1000_read(E1000_REG_CTRL);
    ctrl |= E1000_CTRL_SLU;
    ctrl &= ~(1U << 3);  /* Clear LRST */
    ctrl &= ~(1U << 31); /* Clear PHY_RST */
    e1000_write(E1000_REG_CTRL, ctrl);

    /* Clear Multicast Table Array */
    for (int i = 0; i < 128; i++) {
        e1000_write(E1000_REG_MTA + i * 4, 0);
    }

    e1000_detect_mac();
    e1000_init_rx();
    e1000_init_tx();

    /* Enable RX interrupts (RXT0 = bit 7, LSC = bit 2, RXO = bit 6) */
    uint8_t irq = pci_read_irq(bus, slot, func);
    klog_printf("[E1000] Using PCI IRQ %u -> vector %u\n", irq, 0x20 + irq);
    irq_register(irq, e1000_irq_handler);    (void)e1000_read(E1000_REG_ICR); /* Clear pending interrupts */
    e1000_write(E1000_REG_IMS, (1 << 7) | (1 << 6) | (1 << 2));

    return true;
}

int e1000_send_packet(const void *data, size_t len) {
    if (!g_mmio || !data || len == 0 || len > E1000_RX_BUF_SIZE) {
        return -1;
    }

    uint16_t idx = g_tx_cur;
    e1000_tx_desc_t *desc = &g_tx_ring[idx];

    /* Wait for hardware to finish previous use of this descriptor */
    int timeout = 1000000;
    while (!(desc->status & E1000_TXD_STAT_DD)) {
        if (--timeout <= 0) return -1;
        __asm__ volatile("pause");
    }

    /* Copy into contiguous DMA bounce buffer so multi-page user/kernel buffers never split */
    memcpy(g_tx_bufs + (size_t)idx * E1000_RX_BUF_SIZE, data, len);

    desc->length = (uint16_t)len;
    desc->cmd    = E1000_TXD_CMD_EOP | E1000_TXD_CMD_IFCS | E1000_TXD_CMD_RS;
    desc->status = 0;

    g_tx_cur = (idx + 1) % E1000_NUM_TX_DESC;
    __asm__ volatile("mfence" ::: "memory");
    e1000_write(E1000_REG_TDT, g_tx_cur);

    return 0;
}

void e1000_poll(void) {
    if (!g_mmio) return;

    uint16_t last_processed = 0;
    bool processed_any = false;

    while (g_rx_ring[g_rx_cur].status & E1000_RXD_STAT_DD) {
        e1000_rx_desc_t *desc = &g_rx_ring[g_rx_cur];
        uint16_t len = desc->length;

        if ((desc->status & E1000_RXD_STAT_EOP) && desc->errors == 0 && len > 0) {
            uint8_t *pkt = g_rx_bufs + (size_t)g_rx_cur * E1000_RX_BUF_SIZE;
            net_rx_frame(pkt, len);
        }

        desc->status = 0;
        last_processed = g_rx_cur;
        g_rx_cur = (g_rx_cur + 1) % E1000_NUM_RX_DESC;
        processed_any = true;
    }

    if (processed_any) {
        e1000_write(E1000_REG_RDT, last_processed);
    }
}

static int irq_count = 0;
void e1000_irq_handler(void) {
    if (irq_count <= 5) {
        irq_count++;
        klog_printf("e1000 irq count: %d\n", irq_count);
    }
    if (!g_mmio) return;
    uint32_t icr = e1000_read(E1000_REG_ICR);
    if (icr) {
        e1000_poll();

        (void)e1000_read(E1000_REG_ICR);
    }
}

void e1000_get_mac(uint8_t out_mac[6]) {
    memcpy(out_mac, g_mac, 6);
}