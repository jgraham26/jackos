#include "drivers/pci.h"

static inline void outl(uint16_t port, uint32_t val) {
    __asm__ volatile("outl %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint32_t inl(uint16_t port) {
    uint32_t ret;
    __asm__ volatile("inl %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

static inline uint32_t pci_make_addr(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    return (1U << 31) |
           ((uint32_t)bus  << 16) |
           ((uint32_t)(slot & 0x1F) << 11) |
           ((uint32_t)(func & 0x07) << 8) |
           ((uint32_t)(offset & 0xFC));
}

uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    outl(PCI_CONFIG_ADDR, pci_make_addr(bus, slot, func, offset));
    return inl(PCI_CONFIG_DATA);
}

void pci_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint32_t val) {
    outl(PCI_CONFIG_ADDR, pci_make_addr(bus, slot, func, offset));
    outl(PCI_CONFIG_DATA, val);
}

uint16_t pci_read16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    uint32_t dword = pci_read32(bus, slot, func, offset);
    return (uint16_t)((dword >> ((offset & 2) * 8)) & 0xFFFF);
}

void pci_write16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint16_t val) {
    uint8_t aligned = offset & 0xFC;
    uint32_t shift  = (offset & 2) * 8;
    uint32_t dword  = pci_read32(bus, slot, func, aligned);
    dword &= ~(0xFFFFU << shift);
    dword |= ((uint32_t)val << shift);
    pci_write32(bus, slot, func, aligned, dword);
}

uint8_t pci_read8(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    uint32_t dword = pci_read32(bus, slot, func, offset);
    return (uint8_t)((dword >> ((offset & 3) * 8)) & 0xFF);
}

bool pci_find_device(uint16_t vendor, uint16_t device, uint8_t *out_bus, uint8_t *out_slot, uint8_t *out_func) {
    for (uint16_t bus = 0; bus < 256; bus++) {
        for (uint8_t slot = 0; slot < 32; slot++) {
            uint16_t vid = pci_read16((uint8_t)bus, slot, 0, PCI_REG_VENDOR_ID);
            if (vid == 0xFFFF) continue;

            uint8_t header_type = pci_read8((uint8_t)bus, slot, 0, PCI_REG_HEADER_TYPE);
            uint8_t max_func = (header_type & 0x80) ? 8 : 1;

            for (uint8_t func = 0; func < max_func; func++) {
                uint16_t f_vid = pci_read16((uint8_t)bus, slot, func, PCI_REG_VENDOR_ID);
                if (f_vid == 0xFFFF) continue;

                uint16_t f_did = pci_read16((uint8_t)bus, slot, func, PCI_REG_DEVICE_ID);
                if (f_vid == vendor && f_did == device) {
                    if (out_bus)  *out_bus  = (uint8_t)bus;
                    if (out_slot) *out_slot = slot;
                    if (out_func) *out_func = func;
                    return true;
                }
            }
        }
    }
    return false;
}

uint32_t pci_read_bar0(uint8_t bus, uint8_t slot, uint8_t func) {
    return pci_read32(bus, slot, func, PCI_REG_BAR0);
}

uint8_t pci_read_irq(uint8_t bus, uint8_t slot, uint8_t func) {
    return pci_read8(bus, slot, func, PCI_REG_IRQ_LINE);
}

void pci_enable_bus_master_and_mem(uint8_t bus, uint8_t slot, uint8_t func) {
    uint16_t cmd = pci_read16(bus, slot, func, PCI_REG_COMMAND);
    cmd |= (PCI_CMD_MEM_SPACE | PCI_CMD_BUS_MASTER);
    cmd &= ~PCI_CMD_IO_SPACE; /* MMIO only */
    pci_write16(bus, slot, func, PCI_REG_COMMAND, cmd);
}