#pragma once
#include <stdint.h>
#include <stdbool.h>

#define PCI_CONFIG_ADDR 0xCF8
#define PCI_CONFIG_DATA 0xCFC

/* Standard PCI Configuration Space Offsets */
#define PCI_REG_VENDOR_ID   0x00
#define PCI_REG_DEVICE_ID   0x02
#define PCI_REG_COMMAND     0x04
#define PCI_REG_STATUS      0x06
#define PCI_REG_HEADER_TYPE 0x0E
#define PCI_REG_BAR0        0x10
#define PCI_REG_IRQ_LINE    0x3C

/* PCI Command Register Bits */
#define PCI_CMD_IO_SPACE    (1 << 0)
#define PCI_CMD_MEM_SPACE   (1 << 1)
#define PCI_CMD_BUS_MASTER  (1 << 2)

uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset);
void     pci_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint32_t val);
uint16_t pci_read16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset);
void     pci_write16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint16_t val);
uint8_t  pci_read8(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset);

bool     pci_find_device(uint16_t vendor, uint16_t device, uint8_t *out_bus, uint8_t *out_slot, uint8_t *out_func);
uint32_t pci_read_bar0(uint8_t bus, uint8_t slot, uint8_t func);
uint8_t  pci_read_irq(uint8_t bus, uint8_t slot, uint8_t func);
void     pci_enable_bus_master_and_mem(uint8_t bus, uint8_t slot, uint8_t func);