/*************************************************************************************//*
/
/ JON-STR 06-2025
/  - AHCI (Advanced Host Controller Interface) driver
/  - SATA disk access via DMA, conforms to storage_ops_t
/
*//*************************************************************************************/

#ifndef AHCI_H
#define AHCI_H

#include <stdint.h>
#include <stdbool.h>

/* ---- HBA generic host control registers (offsets from ABAR) ---- */
#define AHCI_CAP            0x00    /* Host Capabilities                    */
#define AHCI_GHC            0x04    /* Global Host Control                  */
#define AHCI_IS             0x08    /* Interrupt Status                     */
#define AHCI_PI             0x0C    /* Ports Implemented                    */
#define AHCI_VS             0x10    /* Version                              */

/* GHC bits */
#define AHCI_GHC_AE         (1u << 31)  /* AHCI Enable                     */
#define AHCI_GHC_HR         (1u << 0)   /* HBA Reset                       */

/* ---- Per-port register offsets (from port base = ABAR + 0x100 + port*0x80) ---- */
#define AHCI_PxCLB          0x00    /* Command List Base Address (lo)       */
#define AHCI_PxCLBU         0x04    /* Command List Base Address (hi)       */
#define AHCI_PxFB           0x08    /* FIS Base Address (lo)                */
#define AHCI_PxFBU          0x0C    /* FIS Base Address (hi)                */
#define AHCI_PxIS           0x10    /* Interrupt Status                     */
#define AHCI_PxIE           0x14    /* Interrupt Enable                     */
#define AHCI_PxCMD          0x18    /* Command and Status                   */
#define AHCI_PxTFD          0x20    /* Task File Data                       */
#define AHCI_PxSIG          0x24    /* Signature                            */
#define AHCI_PxSSTS         0x28    /* SATA Status (SCR0)                   */
#define AHCI_PxSERR         0x30    /* SATA Error (SCR1)                    */
#define AHCI_PxCI           0x38    /* Command Issue                        */

/* PxCMD bits */
#define AHCI_PxCMD_ST       (1u << 0)   /* Start                           */
#define AHCI_PxCMD_FRE      (1u << 4)   /* FIS Receive Enable              */
#define AHCI_PxCMD_FR       (1u << 14)  /* FIS Receive Running             */
#define AHCI_PxCMD_CR       (1u << 15)  /* Command List Running            */

/* PxSSTS DET field (bits 3:0) */
#define AHCI_SSTS_DET_MASK  0x0F
#define AHCI_SSTS_DET_OK    0x03    /* device present + phy communication  */

/* PxSIG values */
#define AHCI_SIG_SATA       0x00000101  /* SATA disk                       */

/* PxTFD bits */
#define AHCI_TFD_ERR        (1u << 0)   /* Error                           */
#define AHCI_TFD_BSY        (1u << 7)   /* Busy                            */
#define AHCI_TFD_DRQ        (1u << 3)   /* Data Request                    */

/* ---- FIS types ---- */
#define FIS_TYPE_REG_H2D    0x27    /* Register FIS -- Host to Device      */

/* ---- ATA DMA commands ---- */
#define ATA_CMD_READ_DMA_EXT    0x25
#define ATA_CMD_WRITE_DMA_EXT   0x35
#define ATA_CMD_FLUSH_CACHE_EXT 0xEA
#define ATA_CMD_IDENTIFY        0xEC

/* ---- Command List Header (32 bytes each, 32 entries per port) ---- */
typedef struct __attribute__((packed)) {
    uint16_t flags;         /* CFL (4:0), A, W, P, R, B, C, PMP (15:12)   */
    uint16_t prdtl;         /* Physical Region Descriptor Table Length     */
    uint32_t prdbc;         /* PRD Byte Count (transferred)               */
    uint64_t ctba;          /* Command Table Descriptor Base Address       */
    uint32_t reserved[4];
} ahci_cmd_header_t;

/* ---- Physical Region Descriptor Table Entry (16 bytes) ---- */
typedef struct __attribute__((packed)) {
    uint64_t dba;           /* Data Base Address (must be word-aligned)    */
    uint32_t reserved;
    uint32_t dbc;           /* Byte Count (bits 21:0), bit 31 = interrupt  */
} ahci_prdt_entry_t;

/* ---- Host-to-Device Register FIS (20 bytes) ---- */
typedef struct __attribute__((packed)) {
    uint8_t  fis_type;      /* FIS_TYPE_REG_H2D (0x27)                    */
    uint8_t  pmport_c;      /* PM port (7:4), reserved (3:1), C bit (0)   */
    uint8_t  command;       /* ATA command                                */
    uint8_t  featurel;      /* Feature register (7:0)                     */

    uint8_t  lba0;          /* LBA (7:0)                                  */
    uint8_t  lba1;          /* LBA (15:8)                                 */
    uint8_t  lba2;          /* LBA (23:16)                                */
    uint8_t  device;        /* Device register                            */

    uint8_t  lba3;          /* LBA (31:24)                                */
    uint8_t  lba4;          /* LBA (39:32)                                */
    uint8_t  lba5;          /* LBA (47:40)                                */
    uint8_t  featureh;      /* Feature register (15:8)                    */

    uint16_t count;         /* Sector count                               */
    uint8_t  icc;           /* Isochronous Command Completion             */
    uint8_t  control;       /* Control                                    */

    uint32_t reserved;
} ahci_fis_h2d_t;

/* ---- Command Table (variable size, we use 1 PRDT entry) ---- */
typedef struct __attribute__((packed)) {
    uint8_t           cfis[64];     /* Command FIS area                   */
    uint8_t           acmd[16];     /* ATAPI command (not used)           */
    uint8_t           reserved[48]; /* Reserved                           */
    ahci_prdt_entry_t prdt[1];     /* PRDT entries (we use 1)            */
} ahci_cmd_table_t;

/* ---- Public API ---- */
int  ahci_init(void);

#endif /* AHCI_H */
