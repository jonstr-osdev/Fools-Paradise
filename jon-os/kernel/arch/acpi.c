/*************************************************************************************//*
/
/ JON-STR 2026
/  - ACPI table parsing -- RSDP, RSDT/XSDT, MADT
/  - Scans EBDA + BIOS ROM area for RSDP signature
/  - Walks RSDT or XSDT to find MADT (APIC table)
/  - Extracts Local APIC entries for CPU enumeration
/  - Identity-mapped: physical addresses used as virtual pointers
/
*//*************************************************************************************/

#include "arch/acpi.h"
#include "arch/apic.h"
#include "arch/io.h"
#include "stdlib/string.h"
#include "dbg.h"

/* ---- ACPI table signatures (4 bytes) ---- */

#define SIG_RSDP    "RSD PTR "  /* 8 bytes for RSDP */
#define SIG_RSDT    "RSDT"
#define SIG_XSDT    "XSDT"
#define SIG_MADT    "APIC"

/* ---- RSDP structure (ACPI 1.0 = 20 bytes, ACPI 2.0+ = 36 bytes) ---- */

typedef struct {
    char        signature[8];       /* "RSD PTR " */
    uint8_t     checksum;
    char        oem_id[6];
    uint8_t     revision;           /* 0 = ACPI 1.0, 2 = ACPI 2.0+ */
    uint32_t    rsdt_address;       /* 32-bit physical address of RSDT */
    /* ACPI 2.0+ fields */
    uint32_t    length;
    uint64_t    xsdt_address;       /* 64-bit physical address of XSDT */
    uint8_t     ext_checksum;
    uint8_t     reserved[3];
} __attribute__((packed)) rsdp_t;

/* ---- SDT header (common to RSDT, XSDT, MADT, etc.) ---- */

typedef struct {
    char        signature[4];
    uint32_t    length;
    uint8_t     revision;
    uint8_t     checksum;
    char        oem_id[6];
    char        oem_table_id[8];
    uint32_t    oem_revision;
    uint32_t    creator_id;
    uint32_t    creator_revision;
} __attribute__((packed)) sdt_header_t;

/* ---- MADT specific structures ---- */

typedef struct {
    sdt_header_t header;
    uint32_t     lapic_addr;        /* 32-bit Local APIC address */
    uint32_t     flags;             /* 1 = dual 8259 installed */
} __attribute__((packed)) madt_header_t;

/* MADT entry types we care about */
#define MADT_TYPE_LAPIC                 0
#define MADT_TYPE_IOAPIC                1
#define MADT_TYPE_ISO                   2   /* interrupt source override */
#define MADT_TYPE_LAPIC_ADDR_OVERRIDE   5

/* MADT entry header */
typedef struct {
    uint8_t     type;
    uint8_t     length;
} __attribute__((packed)) madt_entry_t;

/* Type 0: Local APIC */
typedef struct {
    madt_entry_t header;
    uint8_t     acpi_processor_id;
    uint8_t     apic_id;
    uint32_t    flags;              /* bit 0 = enabled, bit 1 = online capable */
} __attribute__((packed)) madt_lapic_t;

#define MADT_LAPIC_ENABLED          (1 << 0)
#define MADT_LAPIC_ONLINE_CAPABLE   (1 << 1)

/* Type 5: Local APIC Address Override */
typedef struct {
    madt_entry_t header;
    uint16_t    reserved;
    uint64_t    lapic_addr_64;
} __attribute__((packed)) madt_lapic_addr_override_t;


/* ---- module state ---- */

static acpi_info_t _info;
static const rsdp_t *_rsdp = (0);
static int _initialized = 0;


/* ---- checksum validation ---- */

static int _validate_checksum(const void *ptr, uint32_t len)
{
    const uint8_t *p = (const uint8_t *)ptr;
    uint8_t sum = 0;

    for (uint32_t i = 0; i < len; i++)
    {
        sum += p[i];
    }

    return (sum == 0);
}


/* ---- RSDP scan ---- */

static const rsdp_t *_find_rsdp(void)
{
    /* Strategy 1: scan EBDA (Extended BIOS Data Area).
       The EBDA segment is stored at BDA address 0x040E. */
    uint16_t ebda_seg = *(volatile uint16_t *)0x040E;
    uint64_t ebda_addr = (uint64_t)ebda_seg << 4;

    if (ebda_addr >= 0x80000 && ebda_addr <= (0xA0000 - 1024))
    {
        const uint8_t *scan = (const uint8_t *)ebda_addr;

        for (uint32_t off = 0; off < 1024; off += 16)
        {
            if (memcmp(scan + off, SIG_RSDP, 8) == 0)
            {
                const rsdp_t *rsdp = (const rsdp_t *)(scan + off);

                if (_validate_checksum(rsdp, 20))
                {
                    return rsdp;
                }
            }
        }
    }

    /* Strategy 2: scan BIOS ROM area 0xE0000 - 0xFFFFF */
    {
        const uint8_t *scan = (const uint8_t *)0xE0000;

        for (uint32_t off = 0; off < 0x20000; off += 16)
        {
            if (memcmp(scan + off, SIG_RSDP, 8) == 0)
            {
                const rsdp_t *rsdp = (const rsdp_t *)(scan + off);

                if (_validate_checksum(rsdp, 20))
                {
                    return rsdp;
                }
            }
        }
    }

    return (0);
}


/* ---- find a table by signature in RSDT/XSDT ---- */

#define ACPI_MAX_IDENTITY_ADDR  (32ULL * 1024 * 1024 * 1024)
#define ACPI_MAX_TABLE_LEN      0x100000U

static int _table_header_valid(uint64_t phys, uint32_t min_len)
{
    if (phys == 0 || min_len < sizeof(sdt_header_t)
        || phys > ACPI_MAX_IDENTITY_ADDR - sizeof(sdt_header_t))
    {
        return 0;
    }

    const sdt_header_t *hdr = (const sdt_header_t *)(uintptr_t)phys;
    if (hdr->length < min_len || hdr->length > ACPI_MAX_TABLE_LEN)
    {
        return 0;
    }

    if (phys > ACPI_MAX_IDENTITY_ADDR - hdr->length)
    {
        return 0;
    }

    return 1;
}

static const sdt_header_t *_find_table_rsdt(uint32_t rsdt_phys, const char *sig)
{
    if (!_table_header_valid((uint64_t)rsdt_phys, sizeof(sdt_header_t)))
    {
        return (0);
    }

    const sdt_header_t *rsdt = (const sdt_header_t *)(uintptr_t)rsdt_phys;

    if (!_validate_checksum(rsdt, rsdt->length))
    {
        return (0);
    }

    uint32_t entries = (rsdt->length - (uint32_t)sizeof(sdt_header_t)) / 4;
    const uint32_t *ptrs = (const uint32_t *)((uintptr_t)rsdt + sizeof(sdt_header_t));

    for (uint32_t i = 0; i < entries; i++)
    {
        if (!_table_header_valid((uint64_t)ptrs[i], sizeof(sdt_header_t)))
        {
            continue;
        }

        const sdt_header_t *hdr = (const sdt_header_t *)(uintptr_t)ptrs[i];

        if (memcmp(hdr->signature, sig, 4) == 0)
        {
            if (_validate_checksum(hdr, hdr->length))
            {
                return hdr;
            }
        }
    }

    return (0);
}

static const sdt_header_t *_find_table_xsdt(uint64_t xsdt_phys, const char *sig)
{
    if (!_table_header_valid(xsdt_phys, sizeof(sdt_header_t)))
    {
        return (0);
    }

    const sdt_header_t *xsdt = (const sdt_header_t *)(uintptr_t)xsdt_phys;

    if (!_validate_checksum(xsdt, xsdt->length))
    {
        return (0);
    }

    uint32_t entries = (xsdt->length - (uint32_t)sizeof(sdt_header_t)) / 8;
    const uint64_t *ptrs = (const uint64_t *)((uintptr_t)xsdt + sizeof(sdt_header_t));

    for (uint32_t i = 0; i < entries; i++)
    {
        if (!_table_header_valid(ptrs[i], sizeof(sdt_header_t)))
        {
            continue;
        }

        const sdt_header_t *hdr = (const sdt_header_t *)(uintptr_t)ptrs[i];

        if (memcmp(hdr->signature, sig, 4) == 0)
        {
            if (_validate_checksum(hdr, hdr->length))
            {
                return hdr;
            }
        }
    }

    return (0);
}


/* ---- parse MADT ---- */

static int _parse_madt(const sdt_header_t *madt_hdr)
{
    const madt_header_t *madt = (const madt_header_t *)madt_hdr;
    if (madt->header.length < sizeof(madt_header_t))
    {
        return -1;
    }

    _info.lapic_addr = (uint64_t)madt->lapic_addr;

    /* walk variable-length entries after the fixed header */
    const uint8_t *ptr = (const uint8_t *)madt + sizeof(madt_header_t);
    const uint8_t *end = (const uint8_t *)madt + madt->header.length;

    while (ptr + 2 <= end)
    {
        const madt_entry_t *entry = (const madt_entry_t *)ptr;

        if (entry->length < 2 || ptr + entry->length > end)
        {
            break;
        }

        if (entry->type == MADT_TYPE_LAPIC)
        {
            if (entry->length >= sizeof(madt_lapic_t))
            {
                const madt_lapic_t *lapic = (const madt_lapic_t *)ptr;
                uint32_t flags = lapic->flags;

                if ((flags & MADT_LAPIC_ENABLED) || (flags & MADT_LAPIC_ONLINE_CAPABLE))
                {
                    if (_info.cpu_count < ACPI_MAX_CPUS)
                    {
                        acpi_cpu_t *cpu = &_info.cpus[_info.cpu_count];
                        cpu->acpi_id = lapic->acpi_processor_id;
                        cpu->apic_id = lapic->apic_id;
                        cpu->enabled = 1;
                        cpu->is_bsp = 0;    /* determined later */
                        _info.cpu_count++;
                    }
                }
            }
        }
        else if (entry->type == MADT_TYPE_LAPIC_ADDR_OVERRIDE)
        {
            if (entry->length >= sizeof(madt_lapic_addr_override_t))
            {
                const madt_lapic_addr_override_t *ovr =
                    (const madt_lapic_addr_override_t *)ptr;
                _info.lapic_addr = ovr->lapic_addr_64;
            }
        }

        ptr += entry->length;
    }

    return (_info.cpu_count > 0) ? 0 : -1;
}


/* ---- determine BSP APIC ID ---- */

static uint8_t _get_bsp_apic_id(void)
{
    /* APIC ID is in bits 31:24 of CPUID leaf 1, EBX */
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1));
    return (uint8_t)(ebx >> 24);
}


/* ---- public API ---- */

int acpi_init(void)
{
    memset(&_info, 0, sizeof(_info));

    /* find RSDP */
    const rsdp_t *rsdp = _find_rsdp();

    if (!rsdp)
    {
        dbg_serial("ACPI:RSDP NOT FOUND\r\n");
        return -1;
    }

    _rsdp = rsdp;

    dbg_serial("ACPI:RSDP rev=");
    dbg_hex32(rsdp->revision);
    dbg_serial(" rsdt=");
    dbg_hex32(rsdp->rsdt_address);
    dbg_serial("\r\n");

    /* find MADT via XSDT (preferred) or RSDT */
    const sdt_header_t *madt = (0);

    if (rsdp->revision >= 2 && rsdp->xsdt_address != 0
        && rsdp->length >= sizeof(rsdp_t) && rsdp->length <= 4096
        && _validate_checksum(rsdp, rsdp->length))
    {
        dbg_serial("ACPI:XSDT=");
        dbg_hex64(rsdp->xsdt_address);
        dbg_serial("\r\n");
        madt = _find_table_xsdt(rsdp->xsdt_address, SIG_MADT);
    }

    if (!madt && rsdp->rsdt_address != 0)
    {
        madt = _find_table_rsdt(rsdp->rsdt_address, SIG_MADT);
    }

    if (!madt)
    {
        dbg_serial("ACPI:MADT NOT FOUND\r\n");
        return -1;
    }

    dbg_serial("ACPI:MADT len=");
    dbg_hex32(madt->length);
    dbg_serial("\r\n");

    /* parse MADT for CPU entries */
    if (_parse_madt(madt) < 0)
    {
        dbg_serial("ACPI:NO CPUS IN MADT\r\n");
        return -1;
    }

    /* identify BSP */
    _info.bsp_apic_id = _get_bsp_apic_id();

    for (uint8_t i = 0; i < _info.cpu_count; i++)
    {
        if (_info.cpus[i].apic_id == _info.bsp_apic_id)
        {
            _info.cpus[i].is_bsp = 1;
        }
    }

    dbg_serial("ACPI:OK cpus=");
    dbg_hex32(_info.cpu_count);
    dbg_serial(" bsp_apic=");
    dbg_hex32(_info.bsp_apic_id);
    dbg_serial(" lapic_base=");
    dbg_hex64(_info.lapic_addr);
    dbg_serial("\r\n");

    for (uint8_t i = 0; i < _info.cpu_count; i++)
    {
        dbg_serial("  CPU[");
        dbg_hex32(i);
        dbg_serial("] apic_id=");
        dbg_hex32(_info.cpus[i].apic_id);
        if (_info.cpus[i].is_bsp)
        {
            dbg_serial(" BSP");
        }
        dbg_serial("\r\n");
    }

    _initialized = 1;
    return 0;
}

const acpi_info_t *acpi_get_info(void)
{
    if (!_initialized)
    {
        return (0);
    }

    return &_info;
}

const void *acpi_find_table(const char *sig)
{
    if (!sig)
    {
        return (0);
    }

    const rsdp_t *rsdp = _rsdp ? _rsdp : _find_rsdp();
    if (!rsdp)
    {
        return (0);
    }

    const sdt_header_t *tbl = (0);

    if (rsdp->revision >= 2 && rsdp->xsdt_address != 0
        && rsdp->length >= sizeof(rsdp_t) && rsdp->length <= 4096
        && _validate_checksum(rsdp, rsdp->length))
    {
        tbl = _find_table_xsdt(rsdp->xsdt_address, sig);
    }

    if (!tbl && rsdp->rsdt_address != 0)
    {
        tbl = _find_table_rsdt(rsdp->rsdt_address, sig);
    }

    return tbl;
}
