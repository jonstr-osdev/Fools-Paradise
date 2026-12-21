#ifndef PCI_H
#define PCI_H

#include "../lang/lang.h"
#include <stdbool.h>
#include <stdint.h>

/* PCI configuration space I/O ports */
#define PCI_CONFIG_ADDRESS      0xCF8
#define PCI_CONFIG_DATA         0xCFC

/* PCI config register offsets */
#define PCI_VENDOR_ID           0x00
#define PCI_DEVICE_ID           0x02
#define PCI_COMMAND             0x04
#define PCI_STATUS              0x06
#define PCI_CLASS_REVISION      0x08
#define PCI_HEADER_TYPE         0x0E
#define PCI_BAR0                0x10
#define PCI_BAR1                0x14
#define PCI_BAR2                0x18
#define PCI_BAR3                0x1C
#define PCI_BAR4                0x20
#define PCI_BAR5                0x24
#define PCI_INTERRUPT_LINE      0x3C

/* PCI Command register bits */
#define PCI_CMD_BUS_MASTER      (1 << 2)
#define PCI_CMD_MEM_SPACE       (1 << 1)
#define PCI_CMD_IO_SPACE        (1 << 0)

/* max devices we track */
#define MAX_PCI_DEVICES         128

typedef struct {
    u8  bus;
    u8  dev;
    u8  func;
    u16 vendor_id;
    u16 device_id;
    u8  class_code;
    u8  subclass;
    u8  prog_if;
    u8  header_type;
    u8  irq_line;
    u32 bar[6];
} pci_device_t;
_Static_assert(sizeof(pci_device_t) == 40, "pci_device_t ABI");

/* raw config space access */
u32  pci_read32(u8 bus, u8 dev, u8 func, u8 offset);
void pci_write32(u8 bus, u8 dev, u8 func, u8 offset, u32 val);
u16  pci_read16(u8 bus, u8 dev, u8 func, u8 offset);
u8   pci_read8(u8 bus, u8 dev, u8 func, u8 offset);
void pci_write16(u8 bus, u8 dev, u8 func, u8 offset, u16 val);

/* Raw hardware writes exported to MOSL (PCI config and port output) are refused
 * until the user opts in with unsafe_raw_io(1). Kernel drivers keep calling the
 * plain pci_write16/32 above. */
void raw_io_enable(int on);
void pci_write16_user(u8 bus, u8 dev, u8 func, u8 offset, u16 val);
void pci_write32_user(u8 bus, u8 dev, u8 func, u8 offset, u32 val);

/* high-level API */
void          pci_init(void);
pci_device_t *pci_find_device(u8 class_code, u8 subclass, u8 prog_if);
pci_device_t *pci_find_vid_did(u16 vendor_id, u16 device_id);
u32           pci_get_device_count(void);
pci_device_t *pci_get_device(u32 index);
u64           pci_read_bar(const pci_device_t *dev, int bar_index);
u64           pci_bar_size(const pci_device_t *dev, int bar_index);
void          pci_enable_bus_master(const pci_device_t *dev);
void         *pci_map_mmio_device(const pci_device_t *dev, uint8_t bar, uint64_t *out_size);

/* port I/O wrappers for MOSL drivers */
u8            io_in8(u16 port);
u16           io_in16(u16 port);
u32           io_in32(u16 port);
void          io_out8(u16 port, u8 val);
void          io_out16(u16 port, u16 val);
void          io_out32(u16 port, u32 val);

#endif /* PCI_H */
