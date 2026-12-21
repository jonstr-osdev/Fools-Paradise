/*************************************************************************************//*
/
/ JON-STR 2026
/  - ACPI table parsing -- RSDP, RSDT/XSDT, MADT
/  - Enumerate Local APICs (CPUs) and I/O APICs
/  - Identity-mapped, so physical addresses are usable directly
/
*//*************************************************************************************/

#ifndef ACPI_H
#define ACPI_H

#include <stdint.h>

#define ACPI_MAX_CPUS   64

/* per-CPU record extracted from MADT */
typedef struct {
    uint8_t  acpi_id;       /* ACPI processor ID */
    uint8_t  apic_id;       /* Local APIC ID */
    uint8_t  enabled;       /* 1 if usable (Enabled flag or Online Capable) */
    uint8_t  is_bsp;        /* 1 if this is the bootstrap processor */
} acpi_cpu_t;

/* MADT parse results */
typedef struct {
    uint64_t    lapic_addr;             /* Local APIC MMIO base from MADT */
    acpi_cpu_t  cpus[ACPI_MAX_CPUS];    /* discovered processors */
    uint8_t     cpu_count;              /* number of valid entries in cpus[] */
    uint8_t     bsp_apic_id;            /* APIC ID of the BSP */
} acpi_info_t;

/* parse ACPI tables starting from RSDP scan; returns 0 on success, -1 on fail */
int acpi_init(void);

/* get the parsed ACPI info (valid after acpi_init returns 0) */
const acpi_info_t *acpi_get_info(void);

/* find any ACPI SDT table by 4-char signature (e.g. "FACP", "APIC"); returns NULL if not found */
const void *acpi_find_table(const char *sig);

#endif /* ACPI_H */
