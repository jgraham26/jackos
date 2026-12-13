#pragma once

#include <stdint.h>
#include <stddef.h>

#define AHCI_PCI_CLASS      0x01
#define AHCI_PCI_SUBCLASS   0x06
#define AHCI_PCI_PROGIF     0x01

#define FIS_TYPE_REG_H2D    0x27  /* Register FIS - host to device */
#define FIS_TYPE_REG_D2H    0x34  /* Register FIS - device to host */
#define FIS_TYPE_DMA_ACT    0x39  /* DMA activate FIS */
#define FIS_TYPE_DMA_SETUP  0x41  /* DMA setup FIS */
#define FIS_TYPE_DATA       0x46  /* Data FIS */
#define FIS_TYPE_PIO_SETUP  0x5F  /* PIO setup FIS */

#define ATA_CMD_READ_DMA_EX     0x25
#define ATA_CMD_WRITE_DMA_EX    0x35
#define ATA_CMD_IDENTIFY        0xEC
#define ATA_CMD_CACHE_FLUSH_EX  0xEA

#define ATA_DEV_BUSY        0x80
#define ATA_DEV_DRQ         0x08
#define PxIS_TFES           (1U << 30) /* Task File Error Status */

#define HBA_PxCMD_ST        0x0001
#define HBA_PxCMD_FRE       0x0010
#define HBA_PxCMD_FR        0x4000
#define HBA_PxCMD_CR        0x8000

#define SATA_SIG_ATA        0x00000101
#define SATA_SIG_ATAPI      0xEB140101

typedef volatile struct {
    uint32_t clb;       /* 0x00: Command list base address (1K-byte aligned) */
    uint32_t clbu;      /* 0x04: Command list base address upper 32 bits */
    uint32_t fb;        /* 0x08: FIS base address (256-byte aligned) */
    uint32_t fbu;       /* 0x0C: FIS base address upper 32 bits */
    uint32_t is;        /* 0x10: Interrupt status */
    uint32_t ie;        /* 0x14: Interrupt enable */
    uint32_t cmd;       /* 0x18: Command and status */
    uint32_t rsv0;      /* 0x1C: Reserved */
    uint32_t tfd;       /* 0x20: Task file data */
    uint32_t sig;       /* 0x24: Signature */
    uint32_t ssts;      /* 0x28: SATA status (SCR0: SStatus) */
    uint32_t sctl;      /* 0x2C: SATA control (SCR2: SControl) */
    uint32_t serr;      /* 0x30: SATA error (SCR1: SError) */
    uint32_t sact;      /* 0x34: SATA active (SCR3: SActive) */
    uint32_t ci;        /* 0x38: Command issue */
    uint32_t sntf;      /* 0x3C: SATA notification (SCR4: SNotification) */
    uint32_t fbs;       /* 0x40: FIS-based switch control */
    uint32_t rsv1[11];  /* 0x44 ~ 0x6F: Reserved */
    uint32_t vendor[4]; /* 0x70 ~ 0x7F: Vendor specific */
} __attribute__((packed)) hba_port_t;

typedef volatile struct {
    uint32_t cap;       /* 0x00: Host capability */
    uint32_t ghc;       /* 0x04: Global host control */
    uint32_t is;        /* 0x08: Interrupt status */
    uint32_t pi;        /* 0x0C: Port implemented */
    uint32_t vs;        /* 0x10: Version */
    uint32_t ccc_ctl;   /* 0x14: Command completion coalescing control */
    uint32_t ccc_pts;   /* 0x18: Command completion coalescing ports */
    uint32_t em_loc;    /* 0x1C: Enclosure management location */
    uint32_t em_ctl;    /* 0x20: Enclosure management control */
    uint32_t cap2;      /* 0x24: Host capabilities extended */
    uint32_t bohc;      /* 0x28: BIOS/OS handoff control and status */
    uint8_t  rsv[0xA0 - 0x2C];
    uint8_t  vendor[0x100 - 0xA0];
    hba_port_t ports[32];
} __attribute__((packed)) hba_mem_t;

typedef struct {
    uint8_t  cfl:5;     /* Command FIS length in DWORDS (2 ~ 16) */
    uint8_t  a:1;       /* ATAPI */
    uint8_t  w:1;       /* Write (1: H2D, 0: D2H) */
    uint8_t  p:1;       /* Prefetchable */
    uint8_t  r:1;       /* Reset */
    uint8_t  b:1;       /* BIST */
    uint8_t  c:1;       /* Clear busy upon R_OK */
    uint8_t  rsv0:1;
    uint8_t  pmp:4;     /* Port multiplier port */
    uint16_t prdtl;     /* Physical region descriptor table length in entries */
    volatile uint32_t prdbc; /* Physical region descriptor byte count transferred */
    uint32_t ctba;      /* Command table descriptor base address (128-byte aligned) */
    uint32_t ctbau;     /* Command table descriptor base address upper 32 bits */
    uint32_t rsv1[4];
} __attribute__((packed)) hba_cmd_header_t;

typedef struct {
    uint32_t dba;       /* Data base address (must be 2-byte aligned) */
    uint32_t dbau;      /* Data base address upper 32 bits */
    uint32_t rsv0;
    uint32_t dbc:22;    /* Byte count (0-based, max 4MB; bit 0 must be 1 for even byte count) */
    uint32_t rsv1:9;
    uint32_t i:1;       /* Interrupt on completion */
} __attribute__((packed)) hba_prdt_entry_t;

typedef struct {
    uint8_t cfis[64];   /* Command FIS */
    uint8_t acmd[16];   /* ATAPI command */
    uint8_t rsv[48];
    hba_prdt_entry_t prdt_entry[8]; /* Up to 8 PRDT entries per command table */
} __attribute__((packed)) hba_cmd_tbl_t;

typedef struct {
    uint8_t  fis_type;  /* FIS_TYPE_REG_H2D */
    uint8_t  pmport:4;
    uint8_t  rsv0:3;
    uint8_t  c:1;       /* 1: Command, 0: Control */
    uint8_t  command;   /* ATA command register */
    uint8_t  featurel;
    uint8_t  lba0;
    uint8_t  lba1;
    uint8_t  lba2;
    uint8_t  device;
    uint8_t  lba3;
    uint8_t  lba4;
    uint8_t  lba5;
    uint8_t  featureh;
    uint8_t  countl;
    uint8_t  counth;
    uint8_t  icc;
    uint8_t  control;
    uint8_t  rsv1[4];
} __attribute__((packed)) fis_reg_h2d_t;

int ahci_init();