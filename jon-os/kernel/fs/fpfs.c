/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - FPFS -- Fool's Paradise File System driver
/  - Reads/writes via storage abstraction layer (ATA PIO or AHCI)
/
*//*************************************************************************************/

#include "fpfs.h"
#include "../task/task.h"
#include "../mm/heap.h"
#include "../drivers/ata.h"
#include "../stdlib/string.h"
#include "../stdlib/stdlib.h"
#include "../dbg.h"

#define FPFS_MAX_RECURSE_DEPTH  16  /* bound recursive directory/tag scans */
#define FPFS_MOVE_JOURNAL_MAGIC 0x4D4F5645U

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t checksum;
    uint32_t src_dir_lba;
    uint32_t src_dir_secs;
    uint32_t src_slot;
    uint32_t dst_dir_lba;
    uint32_t dst_dir_secs;
    uint32_t dst_slot;
    uint32_t is_dir;
    uint32_t child_dir_lba;
    uint32_t child_dir_secs;
    uint32_t child_dotdot_slot;
    fpfs_dirent_t moved_entry;
} fpfs_move_journal_t;

_Static_assert(sizeof(fpfs_move_journal_t) <= 512 - 88,
               "move journal must fit in superblock reserved bytes");

/* storage indirection -- routes through storage_get_ops() */
static inline int stor_read(uint32_t lba, uint8_t count, void *buf)
{
    return storage_read_sectors(lba, count, buf);
}

static inline int stor_write(uint32_t lba, uint8_t count, const void *buf)
{
    return storage_write_sectors(lba, count, buf);   /* fenced to the mounted partition */
}

/* ────────── runtime state (singleton) ────────── */

static fpfs_state_t g_fs;
static uint32_t mount_generation;
static task_t *writer;

int fpfs_writer_enter(void)
{
    task_t *self = task_current();
    if (!self) { return writer ? 0 : 2; } /* single-threaded boot */
    task_t *expected = (0);
    if (__atomic_compare_exchange_n(&writer, &expected, self, 0,
                                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) { return 1; }
    return expected == self ? 2 : 0;
}

void fpfs_writer_leave(int *outer)
{
    if (*outer == 1) { __atomic_store_n(&writer, (0), __ATOMIC_RELEASE); }
}

void fpfs_writer_abandon(task_t *owner)
{
    if (owner && __atomic_compare_exchange_n(&writer, &owner, (0), 0,
                                             __ATOMIC_RELEASE, __ATOMIC_RELAXED))
    {
        /* A killed task may have left an incomplete metadata update. */
        fpfs_media_removed();
    }
}

uint32_t fpfs_mount_generation(void)
{
    return mount_generation;
}

/* The device slot can be reused for different media. Retain the bitmap
 * until normal remount cleanup, but revoke access and the write window now. */
void fpfs_media_removed(void)
{
    storage_set_ops((0));
    g_fs.mounted = 0;
    g_fs.read_only = 1;
    g_fs.journal_pending = 0;
    mount_generation++;
}
static heap_t *g_bitmap_heap;

static uint8_t *fpfs_bitmap_alloc(uint32_t size)
{
    task_t *current = task_current();
    if (current)
    {
        g_bitmap_heap = task_get_heap(task_get_root());
        return (uint8_t *)heap_alloc(g_bitmap_heap, size);
    }
    g_bitmap_heap = (0);
    return (uint8_t *)malloc(size);
}

static void fpfs_bitmap_free(uint8_t *bitmap)
{
    if (!bitmap)
    {
        return;
    }
    if (g_bitmap_heap)
    {
        heap_free(g_bitmap_heap, bitmap);
    }
    else if (task_current())
    {
        /* The pre-task heap is transferred to the root task by task_init(). */
        heap_free(task_get_heap(task_get_root()), bitmap);
    }
    else
    {
        free(bitmap);
    }
}

static void fpfs_reset_task_cwds(task_t *task)
{
    if (!task)
    {
        return;
    }
    task->cwd_lba = g_fs.super.root_dir_lba;
    task->cwd_secs = g_fs.super.root_dir_secs;
    strncpy(task->cwd_path, "/", sizeof(task->cwd_path) - 1);
    task->cwd_path[sizeof(task->cwd_path) - 1] = '\0';
    for (task_t *child = task->first_child; child; child = child->next_sibling)
    {
        fpfs_reset_task_cwds(child);
    }
}

static int bm_test(uint32_t sec);
static int allocated_data_region(uint32_t start, uint32_t sectors);
static int directory_tree_contains(uint32_t dir_lba, uint32_t dir_secs,
                                   uint32_t target_lba, uint32_t target_secs,
                                   int depth, uint32_t *ancestors);
static int fpfs_recover_move_journal(void);

/* MBR entry 0 is the partition descriptor written by scripts/build.ps1. */
static int fpfs_partition_size(uint32_t *sector_count)
{
    uint8_t mbr[FPFS_SECTOR_SIZE];
    uint64_t device_sectors = storage_get_sector_count();
    if (!sector_count || stor_read(0, 1, mbr))
    {
        return -1;
    }

    if (mbr[510] != 0x55 || mbr[511] != 0xAA)
    {
        return -1;
    }

    const uint8_t *entry = &mbr[446];
    uint32_t first = (uint32_t)entry[8] |
                     ((uint32_t)entry[9] << 8) |
                     ((uint32_t)entry[10] << 16) |
                     ((uint32_t)entry[11] << 24);
    uint32_t count = (uint32_t)entry[12] |
                     ((uint32_t)entry[13] << 8) |
                     ((uint32_t)entry[14] << 16) |
                     ((uint32_t)entry[15] << 24);
    uint64_t end = (uint64_t)first + count;

    /* ATA PIO remains the fallback backend, so the partition must fit LBA28. */
    if (first != FPFS_PARTITION_LBA || count == 0 || end > 0x10000000ULL ||
        device_sectors == 0 || end > device_sectors)
    {
        return -1;
    }

    *sector_count = count;
    return 0;
}

static int fpfs_super_layout_valid(const fpfs_super_t *s, uint32_t partition_sectors)
{
    uint64_t bitmap_secs = ((uint64_t)s->total_sectors +
                            FPFS_SECTOR_SIZE * 8 - 1) /
                           (FPFS_SECTOR_SIZE * 8);
    uint64_t root_end = (uint64_t)s->root_dir_lba + s->root_dir_secs;
    uint64_t data_end = (uint64_t)s->data_lba + s->data_secs;
    uint64_t kernel_secs = ((uint64_t)s->kernel_size + FPFS_SECTOR_SIZE - 1) /
                           FPFS_SECTOR_SIZE;

    return s->sector_size == FPFS_SECTOR_SIZE &&
           s->max_tags == FPFS_MAX_TAGS &&
           s->total_sectors == partition_sectors &&
           s->tag_table_lba == FPFS_TAG_TABLE_LBA &&
           s->tag_table_secs == FPFS_TAG_TABLE_SECS &&
           s->bitmap_lba == FPFS_BITMAP_LBA &&
           s->bitmap_secs == bitmap_secs &&
           s->root_dir_lba == (uint64_t)s->bitmap_lba + s->bitmap_secs &&
           s->root_dir_secs > 0 && root_end < s->total_sectors &&
           s->data_lba == root_end && s->data_secs > 0 &&
           data_end == s->total_sectors &&
           s->kernel_lba >= s->data_lba &&
           s->kernel_lba < s->total_sectors &&
           kernel_secs <= (uint64_t)s->total_sectors - s->kernel_lba;
}

/* ────────── helpers ────────── */

/* convert partition-relative LBA to absolute disk LBA */
static inline uint32_t abs_lba(uint32_t rel)
{
    return g_fs.part_lba + rel;
}

/* A writable directory must be an allocated directory reachable from root. */
static inline int dir_region_ok(uint32_t dir_lba, uint32_t dir_secs)
{
    if (!g_fs.mounted || dir_secs == 0)
    {
        return 0;
    }
    if (dir_lba == g_fs.super.root_dir_lba)
    {
        return dir_secs == g_fs.super.root_dir_secs;
    }

    if (!allocated_data_region(dir_lba, dir_secs))
    {
        return 0;
    }
    uint32_t ancestors[FPFS_MAX_RECURSE_DEPTH];
    return directory_tree_contains(g_fs.super.root_dir_lba,
                                   g_fs.super.root_dir_secs,
                                   dir_lba, dir_secs, 0, ancestors);
}

/* round up: how many sectors for 'bytes' bytes */
static inline uint32_t sectors_for(uint32_t bytes)
{
    return bytes / FPFS_SECTOR_SIZE + ((bytes % FPFS_SECTOR_SIZE) != 0);
}

static int fpfs_name_valid(const char *name)
{
    if (!name || !name[0] || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
    {
        return 0;
    }
    for (uint32_t i = 0; name[i]; i++)
    {
        if (i >= FPFS_NAME_LEN || name[i] == '/')
        {
            return 0;
        }
    }
    return 1;
}

static int allocated_data_region(uint32_t start, uint32_t sectors)
{
    uint64_t end = (uint64_t)start + sectors;
    uint64_t data_end = (uint64_t)g_fs.super.data_lba + g_fs.super.data_secs;
    if (sectors == 0 || start < g_fs.super.data_lba || end > data_end)
    {
        return 0;
    }
    for (uint32_t sec = start; sec < end; sec++)
    {
        if (!bm_test(sec))
        {
            return 0;
        }
    }
    return 1;
}

/* flush tag table to disk */
static int flush_tags(void)
{
    return stor_write(abs_lba(g_fs.super.tag_table_lba), (uint8_t)g_fs.super.tag_table_secs, g_fs.tags);
}

/* flush allocation bitmap to disk (chunked for large bitmaps) */
static int flush_bitmap(void)
{
    uint32_t secs = g_fs.super.bitmap_secs;
    uint32_t lba  = abs_lba(g_fs.super.bitmap_lba);
    uint8_t *p    = g_fs.bitmap;
    while (secs > 0)
    {
        uint8_t chunk = (secs > 255) ? 255 : (uint8_t)secs;
        if (stor_write(lba, chunk, p))
        {
            return -1;
        }
        lba  += chunk;
        p    += chunk * FPFS_SECTOR_SIZE;
        secs -= chunk;
    }
    return 0;
}

/* ────────── bitmap operations ────────── */

static int bm_test(uint32_t sec)
{
    return (g_fs.bitmap[sec / 8] >> (sec % 8)) & 1;
}

static void bm_set(uint32_t sec)
{
    g_fs.bitmap[sec / 8] |= (1 << (sec % 8));
}

static void bm_clear(uint32_t sec)
{
    g_fs.bitmap[sec / 8] &= ~(1 << (sec % 8));
}

/* A writable directory must be reachable through a live directory entry from
   the root. Checking only its LBA range would also accept file-data sectors. */
static int directory_tree_contains(uint32_t dir_lba, uint32_t dir_secs,
                                   uint32_t target_lba, uint32_t target_secs,
                                   int depth, uint32_t *ancestors)
{
    if (depth >= FPFS_MAX_RECURSE_DEPTH)
    {
        return 0;
    }
    ancestors[depth] = dir_lba;

    uint8_t sec_buf[FPFS_SECTOR_SIZE];

    for (uint32_t s = 0; s < dir_secs; s++)
    {
        if (stor_read(abs_lba(dir_lba + s), 1, sec_buf))
        {
            return 0;
        }

        fpfs_dirent_t *ents = (fpfs_dirent_t *)sec_buf;
        for (int i = 0; i < FPFS_DIRENTS_PER_SEC; i++)
        {
            fpfs_dirent_t *ent = &ents[i];
            if (!(ent->flags & FPFS_FLAG_VALID) ||
                (ent->flags & FPFS_FLAG_DELETED) ||
                !(ent->flags & FPFS_FLAG_DIR) ||
                (ent->name[0] == '.' && ent->name[1] == '.' && ent->name[2] == '\0') ||
                ent->size == 0 || ent->size % FPFS_SECTOR_SIZE != 0)
            {
                continue;
            }

            uint32_t child_secs = ent->size / FPFS_SECTOR_SIZE;
            if (!allocated_data_region(ent->start_lba, child_secs))
            {
                continue;
            }

            if (ent->start_lba == target_lba && child_secs == target_secs)
            {
                return 1;
            }
            int cycle = 0;
            for (int i = 0; i <= depth; i++)
            {
                if (ancestors[i] == ent->start_lba)
                {
                    cycle = 1;
                    break;
                }
            }
            if (cycle)
            {
                continue;
            }
            if (directory_tree_contains(ent->start_lba, child_secs,
                                        target_lba, target_secs, depth + 1,
                                        ancestors))
            {
                return 1;
            }
        }
    }
    return 0;
}

static uint32_t fpfs_move_journal_checksum(const fpfs_move_journal_t *journal)
{
    fpfs_move_journal_t copy = *journal;
    copy.checksum = 0;
    const uint8_t *bytes = (const uint8_t *)&copy;
    uint32_t hash = 2166136261U;
    for (uint32_t i = 0; i < sizeof(copy); i++)
    {
        hash = (hash ^ bytes[i]) * 16777619U;
    }
    return hash;
}

/* 0 = no journal, 1 = valid pending journal, -1 = malformed journal. */
static int fpfs_move_journal_load(fpfs_move_journal_t *journal)
{
    const uint8_t *raw = (const uint8_t *)g_fs.super.reserved;
    int all_zero = 1;
    for (uint32_t i = 0; i < sizeof(g_fs.super.reserved); i++)
    {
        if (raw[i] != 0)
        {
            all_zero = 0;
            break;
        }
    }
    if (all_zero)
    {
        return 0;
    }

    memcpy(journal, raw, sizeof(*journal));
    if (journal->magic != FPFS_MOVE_JOURNAL_MAGIC ||
        journal->checksum != fpfs_move_journal_checksum(journal))
    {
        return -1;
    }
    for (uint32_t i = sizeof(*journal); i < sizeof(g_fs.super.reserved); i++)
    {
        if (raw[i] != 0)
        {
            return -1;
        }
    }
    return 1;
}

static int fpfs_move_journal_store(fpfs_move_journal_t *journal)
{
    journal->magic = FPFS_MOVE_JOURNAL_MAGIC;
    journal->checksum = fpfs_move_journal_checksum(journal);
    memset(g_fs.super.reserved, 0, sizeof(g_fs.super.reserved));
    memcpy(g_fs.super.reserved, journal, sizeof(*journal));
    g_fs.journal_pending = 1;
    return stor_write(abs_lba(FPFS_SUPER_LBA), 1, &g_fs.super);
}

static int fpfs_move_journal_clear(void)
{
    fpfs_super_t saved = g_fs.super;
    memset(g_fs.super.reserved, 0, sizeof(g_fs.super.reserved));
    if (stor_write(abs_lba(FPFS_SUPER_LBA), 1, &g_fs.super))
    {
        g_fs.super = saved;
        g_fs.journal_pending = 1;
        return -1;
    }
    g_fs.journal_pending = 0;
    return 0;
}

static int fpfs_read_dirent_slot(uint32_t dir_lba, uint32_t dir_secs,
                                 uint32_t slot, fpfs_dirent_t *ent)
{
    if (!ent || slot >= (uint64_t)dir_secs * FPFS_DIRENTS_PER_SEC)
    {
        return -1;
    }
    uint8_t sector[FPFS_SECTOR_SIZE];
    uint32_t sector_index = slot / FPFS_DIRENTS_PER_SEC;
    if (stor_read(abs_lba(dir_lba + sector_index), 1, sector))
    {
        return -1;
    }
    *ent = ((fpfs_dirent_t *)sector)[slot % FPFS_DIRENTS_PER_SEC];
    return 0;
}

static int fpfs_write_dirent_slot(uint32_t dir_lba, uint32_t dir_secs,
                                  uint32_t slot, const fpfs_dirent_t *ent)
{
    if (!ent || slot >= (uint64_t)dir_secs * FPFS_DIRENTS_PER_SEC)
    {
        return -1;
    }
    uint8_t sector[FPFS_SECTOR_SIZE];
    uint32_t sector_index = slot / FPFS_DIRENTS_PER_SEC;
    if (stor_read(abs_lba(dir_lba + sector_index), 1, sector))
    {
        return -1;
    }
    ((fpfs_dirent_t *)sector)[slot % FPFS_DIRENTS_PER_SEC] = *ent;
    return stor_write(abs_lba(dir_lba + sector_index), 1, sector) ? -2 : 0;
}

static int fpfs_find_dirent_slot(uint32_t dir_lba, uint32_t dir_secs,
                                 const char *name, fpfs_dirent_t *ent,
                                 uint32_t *slot_out)
{
    if (!name || !ent || !slot_out)
    {
        return -1;
    }
    uint8_t sector[FPFS_SECTOR_SIZE];
    for (uint32_t s = 0; s < dir_secs; s++)
    {
        if (stor_read(abs_lba(dir_lba + s), 1, sector))
        {
            return -1;
        }
        fpfs_dirent_t *entries = (fpfs_dirent_t *)sector;
        for (uint32_t i = 0; i < FPFS_DIRENTS_PER_SEC; i++)
        {
            if ((entries[i].flags & FPFS_FLAG_VALID) &&
                !(entries[i].flags & FPFS_FLAG_DELETED) &&
                strcmp(entries[i].name, name) == 0)
            {
                *ent = entries[i];
                *slot_out = s * FPFS_DIRENTS_PER_SEC + i;
                return 0;
            }
        }
    }
    return 1;
}

static int fpfs_find_free_slot(uint32_t dir_lba, uint32_t dir_secs,
                               uint32_t *slot_out)
{
    if (!slot_out)
    {
        return -1;
    }
    uint8_t sector[FPFS_SECTOR_SIZE];
    for (uint32_t s = 0; s < dir_secs; s++)
    {
        if (stor_read(abs_lba(dir_lba + s), 1, sector))
        {
            return -1;
        }
        fpfs_dirent_t *entries = (fpfs_dirent_t *)sector;
        for (uint32_t i = 0; i < FPFS_DIRENTS_PER_SEC; i++)
        {
            if (!(entries[i].flags & FPFS_FLAG_VALID) ||
                (entries[i].flags & FPFS_FLAG_DELETED))
            {
                *slot_out = s * FPFS_DIRENTS_PER_SEC + i;
                return 0;
            }
        }
    }
    return 1;
}

static int fpfs_recover_move_journal(void)
{
    fpfs_move_journal_t journal;
    int state = fpfs_move_journal_load(&journal);
    if (state == 0)
    {
        g_fs.journal_pending = 0;
        return 0;
    }
    if (state < 0)
    {
        g_fs.journal_pending = 1;
        return -1;
    }

    if (journal.is_dir > 1 ||
        !dir_region_ok(journal.src_dir_lba, journal.src_dir_secs) ||
        !dir_region_ok(journal.dst_dir_lba, journal.dst_dir_secs) ||
        journal.src_slot >= (uint64_t)journal.src_dir_secs * FPFS_DIRENTS_PER_SEC ||
        journal.dst_slot >= (uint64_t)journal.dst_dir_secs * FPFS_DIRENTS_PER_SEC)
    {
        g_fs.journal_pending = 1;
        return -1;
    }

    fpfs_dirent_t current;
    if (fpfs_read_dirent_slot(journal.dst_dir_lba, journal.dst_dir_secs,
                              journal.dst_slot, &current))
    {
        return -1;
    }
    if (memcmp(&current, &journal.moved_entry, sizeof(current)) != 0)
    {
        if ((current.flags & FPFS_FLAG_VALID) && !(current.flags & FPFS_FLAG_DELETED))
        {
            return -1;
        }
        if (fpfs_write_dirent_slot(journal.dst_dir_lba, journal.dst_dir_secs,
                                   journal.dst_slot, &journal.moved_entry))
        {
            return -1;
        }
    }

    if (journal.is_dir)
    {
        if (journal.child_dir_secs == 0 ||
            journal.child_dir_secs > 0xFFFFFFFFU / FPFS_SECTOR_SIZE ||
            !dir_region_ok(journal.child_dir_lba, journal.child_dir_secs) ||
            journal.child_dotdot_slot >=
                (uint64_t)journal.child_dir_secs * FPFS_DIRENTS_PER_SEC ||
            fpfs_read_dirent_slot(journal.child_dir_lba, journal.child_dir_secs,
                                  journal.child_dotdot_slot, &current) ||
            !(current.flags & FPFS_FLAG_DIR) || current.name[0] != '.' ||
            current.name[1] != '.' || current.name[2] != '\0')
        {
            return -1;
        }
        if (current.start_lba != journal.src_dir_lba &&
            current.start_lba != journal.dst_dir_lba)
        {
            return -1;
        }
        if (current.start_lba != journal.dst_dir_lba ||
            current.size != journal.dst_dir_secs * FPFS_SECTOR_SIZE)
        {
            current.start_lba = journal.dst_dir_lba;
            current.size = journal.dst_dir_secs * FPFS_SECTOR_SIZE;
            current.parent_lba = journal.child_dir_lba;
            if (fpfs_write_dirent_slot(journal.child_dir_lba,
                                       journal.child_dir_secs,
                                       journal.child_dotdot_slot, &current))
            {
                return -1;
            }
        }
    }

    if (fpfs_read_dirent_slot(journal.src_dir_lba, journal.src_dir_secs,
                              journal.src_slot, &current))
    {
        return -1;
    }
    if ((current.flags & FPFS_FLAG_VALID) && !(current.flags & FPFS_FLAG_DELETED))
    {
        if (current.start_lba != journal.moved_entry.start_lba ||
            strcmp(current.name, journal.moved_entry.name) != 0)
        {
            return -1;
        }
        current.flags |= FPFS_FLAG_DELETED;
        current.flags &= ~FPFS_FLAG_VALID;
        if (fpfs_write_dirent_slot(journal.src_dir_lba, journal.src_dir_secs,
                                   journal.src_slot, &current))
        {
            return -1;
        }
    }
    return fpfs_move_journal_clear();
}

/* The bootloader uses the superblock extent directly, independent of
 * directory names. Never recycle or overwrite those sectors. */
static int kernel_extent(uint32_t start, uint32_t count)
{
    uint64_t base = g_fs.super.kernel_lba;
    uint64_t end = base + ((uint64_t)g_fs.super.kernel_size + 511) / 512;
    return start < end && (uint64_t)start + count > base;
}

static int reserved_file(uint32_t dir, const char *name)
{
    return dir == g_fs.super.root_dir_lba && name && !strcmp(name, "kernel.bin");
}

/* find 'count' contiguous free sectors in the data area. returns first LBA or 0 */
static uint32_t bm_alloc_contig(uint32_t count)
{
    uint32_t data_start = g_fs.super.data_lba;
    uint32_t data_end   = g_fs.super.data_lba + g_fs.super.data_secs;
    uint32_t run = 0, start = data_start;

    for (uint32_t s = data_start; s < data_end; s++) 
    {
        if (!bm_test(s) && !kernel_extent(s, 1))
        {
            if (run == 0) 
            {
                start = s;
            }

            run++;
            if (run >= count) 
            {
                for (uint32_t i = start; i < start + count; i++)
                {
                    bm_set(i);
                }

                return start;
            }
        } 
        else 
        {
            run = 0;
        }
    }
    return 0;   /* no space */
}

static void bm_free(uint32_t start, uint32_t count)
{
    for (uint32_t i = start; i < start + count; i++)
    {
        bm_clear(i);
    }
}

/* ────────── init / mount ────────── */

int fpfs_init(void)
{
    FPFS_WRITE_SCOPE();
    uint32_t partition_sectors = 0;
    g_fs.part_lba = FPFS_PARTITION_LBA;
    g_fs.mounted  = 0;
    g_fs.read_only = 1;
    g_fs.journal_pending = 0;
    storage_set_write_window(0, 0);     /* disarm until the superblock validates */
    storage_set_read_only(1);

    if (fpfs_partition_size(&partition_sectors) != 0)
    {
        dbg_serial("FPFS: invalid MBR partition entry\r\n");
        return -1;
    }

    dbg_serial("FPFS: reading superblock at LBA ");
    dbg_hex32(abs_lba(FPFS_SUPER_LBA));
    dbg_serial("\r\n");

    /* read superblock */
    if (stor_read(abs_lba(FPFS_SUPER_LBA), 1, &g_fs.super)) 
    {
        dbg_serial("FPFS: ERR reading superblock\r\n");
        return -1;
    }

    if (g_fs.super.magic != FPFS_MAGIC) 
    {
        dbg_serial("FPFS: bad magic\r\n");
        return -1;
    }
    if (g_fs.super.version != FPFS_VERSION) 
    {
        dbg_serial("FPFS: bad version\r\n");
        return -1;
    }

    if (!fpfs_super_layout_valid(&g_fs.super, partition_sectors))
    {
        dbg_serial("FPFS: invalid superblock layout\r\n");
        return -1;
    }

    /* read tag table */
    if (stor_read(abs_lba(g_fs.super.tag_table_lba), (uint8_t)g_fs.super.tag_table_secs, g_fs.tags)) 
    {
        dbg_serial("FPFS: ERR reading tags\r\n");
        return -1;
    }

    /* allocate and read bitmap (chunked for >255 sectors) */
    g_fs.bitmap_size = g_fs.super.bitmap_secs * FPFS_SECTOR_SIZE;
    g_fs.bitmap = fpfs_bitmap_alloc(g_fs.bitmap_size);
    if (!g_fs.bitmap)
    {
        dbg_serial("FPFS: ERR allocating bitmap\r\n");
        return -1;
    }
    {
        uint32_t secs = g_fs.super.bitmap_secs;
        uint32_t lba  = abs_lba(g_fs.super.bitmap_lba);
        uint8_t *p    = g_fs.bitmap;
        while (secs > 0)
        {
            uint8_t chunk = (secs > 255) ? 255 : (uint8_t)secs;
            if (stor_read(lba, chunk, p))
            {
                dbg_serial("FPFS: ERR reading bitmap\r\n");
                fpfs_bitmap_free(g_fs.bitmap);
                g_fs.bitmap = 0;
                return -1;
            }
            lba  += chunk;
            p    += chunk * FPFS_SECTOR_SIZE;
            secs -= chunk;
        }
    }

    mount_generation++;
    g_fs.mounted = 1;
    storage_set_write_window(g_fs.part_lba, partition_sectors);
    storage_set_read_only(1);
    {
        fpfs_move_journal_t journal;
        int journal_state = fpfs_move_journal_load(&journal);
        g_fs.journal_pending = journal_state != 0;
        if (journal_state < 0)
        {
            dbg_serial("FPFS: invalid move journal; mounted read-only\r\n");
        }
    }

    dbg_serial("FPFS: mounted \"");
    dbg_serial(g_fs.super.label);
    dbg_serial("\" -- ");
    dbg_hex32(g_fs.super.total_sectors);
    dbg_serial(" sectors, kernel @ LBA ");
    dbg_hex32(g_fs.super.kernel_lba);
    dbg_serial(" size ");
    dbg_hex32(g_fs.super.kernel_size);
    dbg_serial("\r\n");

    return 0;
}

int fpfs_select_storage(int index)
{
    FPFS_WRITE_SCOPE();
    task_t *root = task_get_root();
    heap_t *heap = task_get_heap(root);
    fpfs_state_t *saved = (fpfs_state_t *)heap_alloc(heap, sizeof(*saved));
    if (!saved)
    {
        return -1;
    }
    uint32_t saved_generation = mount_generation;
    *saved = g_fs;
    int previous = storage_get_active_device();
    uint8_t *old_bitmap = g_fs.bitmap;
    heap_t *old_bitmap_heap = g_bitmap_heap;

    if (storage_select_device(index) != 0 || fpfs_init() != 0)
    {
        if (previous != STORAGE_DEVICE_NONE)
        {
            (void)storage_select_device(previous);
        }
        else
        {
            storage_set_ops((0));
        }
        g_fs = *saved;
        g_bitmap_heap = old_bitmap_heap;
        if (previous == index && mount_generation != saved_generation)
        {
            fpfs_media_removed();
        }
        if (g_fs.mounted)
        {
            storage_set_write_window(g_fs.part_lba, g_fs.super.total_sectors);
            storage_set_read_only(g_fs.read_only);
        }
        else
        {
            storage_set_write_window(0, 0);
            storage_set_read_only(1);
        }
        heap_free(heap, saved);
        return -1;
    }

    if (old_bitmap && old_bitmap != g_fs.bitmap)
    {
        fpfs_bitmap_free(old_bitmap);
    }
    fpfs_reset_task_cwds(root);
    heap_free(heap, saved);
    return 0;
}

int fpfs_set_read_only(int read_only)
{
    FPFS_WRITE_SCOPE();
    if (!g_fs.mounted)
    {
        return -1;
    }
    if (!read_only)
    {
        storage_set_read_only(0);
        if (g_fs.journal_pending && fpfs_recover_move_journal() != 0)
        {
            g_fs.read_only = 1;
            storage_set_read_only(1);
            dbg_serial("FPFS: move recovery failed; staying read-only\r\n");
            return -1;
        }
    }
    g_fs.read_only = read_only != 0;
    storage_set_read_only(g_fs.read_only);
    return 0;
}

int fpfs_is_read_only(void)
{
    return !g_fs.mounted || g_fs.read_only;
}

/* ────────── directory operations ────────── */

/* read all valid entries from a directory region. returns count found */
int fpfs_readdir(uint32_t dir_lba, uint32_t dir_secs, fpfs_dirent_t *out, int max_entries)
{
    if (!dir_region_ok(dir_lba, dir_secs) || !out || max_entries < 0)
    {
        return -1;
    }

    uint8_t sec_buf[FPFS_SECTOR_SIZE];
    int found = 0;

    for (uint32_t s = 0; s < dir_secs && found < max_entries; s++) 
    {
        if (stor_read(abs_lba(dir_lba + s), 1, sec_buf))
        {
            return -1;
        }

        fpfs_dirent_t *ents = (fpfs_dirent_t *)sec_buf;
        for (int i = 0; i < FPFS_DIRENTS_PER_SEC && found < max_entries; i++) 
        {
            if ((ents[i].flags & FPFS_FLAG_VALID) && !(ents[i].flags & FPFS_FLAG_DELETED)) 
            {
                out[found++] = ents[i];
            }
        }
    }
    return found;
}

/* find a named entry: 0 found, 1 absent, -1 invalid input or I/O error */
int fpfs_find(uint32_t dir_lba, uint32_t dir_secs,
              const char *name, fpfs_dirent_t *out)
{
    if (!dir_region_ok(dir_lba, dir_secs) || !name || !out)
    {
        return -1;
    }

    uint8_t sec_buf[FPFS_SECTOR_SIZE];

    for (uint32_t s = 0; s < dir_secs; s++) 
    {
        if (stor_read(abs_lba(dir_lba + s), 1, sec_buf))
        {
            return -1;
        }

        fpfs_dirent_t *ents = (fpfs_dirent_t *)sec_buf;
        for (int i = 0; i < FPFS_DIRENTS_PER_SEC; i++) 
        {
            if ((ents[i].flags & FPFS_FLAG_VALID) && !(ents[i].flags & FPFS_FLAG_DELETED) && strcmp(ents[i].name, name) == 0) 
            {
                *out = ents[i];
                return 0;
            }
        }
    }
    return 1;
}

/* ────────── file read ────────── */

int fpfs_read(const fpfs_dirent_t *ent, void *buf, uint32_t max_bytes)
{
    if (!g_fs.mounted || !ent || (max_bytes > 0 && !buf) ||
        (ent->flags & FPFS_FLAG_DIR))
    {
        return -1;
    }

    uint32_t to_read = ent->size;
    if (to_read > max_bytes) 
    {
        to_read = max_bytes;
    }
    if (to_read > 0x7FFFFFFFU)
    {
        return -1;
    }

    uint32_t allocation_secs = sectors_for(ent->size);
    if (allocation_secs == 0)
    {
        allocation_secs = 1;
    }
    if (!allocated_data_region(ent->start_lba, allocation_secs))
    {
        return -1;
    }

    uint32_t full_secs  = to_read / FPFS_SECTOR_SIZE;
    uint32_t remainder  = to_read % FPFS_SECTOR_SIZE;
    uint8_t *dst = (uint8_t *)buf;

    /* read full sectors */
    for (uint32_t s = 0; s < full_secs; s++) 
    {
        if (stor_read(abs_lba(ent->start_lba + s), 1, dst))
        {
            return -1;
        }

        dst += FPFS_SECTOR_SIZE;
    }

    /* read partial last sector */
    if (remainder) 
    {
        uint8_t tmp[FPFS_SECTOR_SIZE];
        if (stor_read(abs_lba(ent->start_lba + full_secs), 1, tmp))
        {
            return -1;
        }

        memcpy(dst, tmp, remainder);
    }

    return (int)to_read;
}

/* ────────── file create ────────── */

/* add a dirent to the first free slot in a directory */
static int dir_add_entry(uint32_t dir_lba, uint32_t dir_secs, const fpfs_dirent_t *ent)
{
    uint8_t sec_buf[FPFS_SECTOR_SIZE];

    for (uint32_t s = 0; s < dir_secs; s++) 
    {
        if (stor_read(abs_lba(dir_lba + s), 1, sec_buf))
        {
            return -1;
        }

        fpfs_dirent_t *ents = (fpfs_dirent_t *)sec_buf;
        for (int i = 0; i < FPFS_DIRENTS_PER_SEC; i++) 
        {
            if (!(ents[i].flags & FPFS_FLAG_VALID) || (ents[i].flags & FPFS_FLAG_DELETED)) 
            {
                ents[i] = *ent;
                return stor_write(abs_lba(dir_lba + s), 1, sec_buf) ? -2 : 0;
            }
        }
    }

    return -1;  /* directory full */
}

int fpfs_create(uint32_t dir_lba, uint32_t dir_secs, const char *name, const void *data, uint32_t size)
{
    FPFS_WRITE_SCOPE();
    if (reserved_file(dir_lba, name) || !dir_region_ok(dir_lba, dir_secs) || !fpfs_name_valid(name) || (size > 0 && !data))
    {
        return -1;
    }

    /* check duplicate */
    fpfs_dirent_t tmp;
    int find_rc = fpfs_find(dir_lba, dir_secs, name, &tmp);
    if (find_rc != 1)
    {
        return -1;  /* duplicate or directory read failure */
    }

    /* allocate contiguous sectors */
    uint32_t need = sectors_for(size);
    if (need == 0)
    {
        need = 1;   /* at least 1 sector for empty files */

    }

    uint32_t start = bm_alloc_contig(need);
    if (!start) 
    {
        return -1;     /* no space */
    }

    /* write file data (batched multi-sector writes for speed on USB/AHCI) */
    const uint8_t *src = (const uint8_t *)data;
    uint32_t full = size / FPFS_SECTOR_SIZE;
    uint32_t rem  = size % FPFS_SECTOR_SIZE;

    uint32_t s = 0;
    while (s < full)
    {
        uint32_t chunk = full - s;
        if (chunk > 64)
        {
            chunk = 64;
        }
        if (stor_write(abs_lba(start + s), (uint8_t)chunk, src + s * FPFS_SECTOR_SIZE))
        {
            bm_free(start, need);
            return -1;
        }
        s += chunk;
    }
    if (rem) 
    {
        uint8_t pad[FPFS_SECTOR_SIZE];

        memset(pad, 0, FPFS_SECTOR_SIZE);
        memcpy(pad, src + full * FPFS_SECTOR_SIZE, rem);

        if (stor_write(abs_lba(start + full), 1, pad)) 
        {
            bm_free(start, need);
            return -1;
        }
    }

    /* create directory entry */
    fpfs_dirent_t ent;
    memset(&ent, 0, sizeof(ent));
    ent.flags      = FPFS_FLAG_VALID;
    ent.start_lba  = start;
    ent.size       = size;
    ent.parent_lba = dir_lba;
    strncpy(ent.name, name, FPFS_NAME_LEN);

    /* Persist allocation before publishing the directory entry. A failed
       directory write can leak sectors, but cannot expose unallocated data. */
    if (flush_bitmap())
    {
        bm_free(start, need);
        flush_bitmap();
        return -1;
    }

    int add_rc = dir_add_entry(dir_lba, dir_secs, &ent);
    if (add_rc)
    {
        if (add_rc != -2)
        {
            bm_free(start, need);
            flush_bitmap();
        }
        /* -2 means the parent sector write may have committed despite error. */
        return -1;
    }

    return 0;
}

/* ────────── in-place write (existing pre-allocated file only) ────────── */

int fpfs_write_at(const fpfs_dirent_t *ent, uint32_t offset,
                  const void *data, uint32_t size)
{
    FPFS_WRITE_SCOPE();
    if (!g_fs.mounted || g_fs.read_only || !ent || (!data && size > 0))
    {
        return -1;
    }
    if (!(ent->flags & FPFS_FLAG_VALID) || (ent->flags & FPFS_FLAG_DIR))
    {
        return -1;
    }
    if (offset > ent->size || size > ent->size - offset)
    {
        return -1;
    }
    if (size == 0)
    {
        return 0;
    }

    uint32_t file_secs = sectors_for(ent->size);
    if (file_secs == 0)
    {
        file_secs = 1;
    }
    if (kernel_extent(ent->start_lba, file_secs) || !allocated_data_region(ent->start_lba, file_secs))
    {
        return -1;
    }

    const uint8_t *src = (const uint8_t *)data;
    uint32_t pos = offset;
    uint32_t rem = size;

    while (rem > 0)
    {
        uint32_t sec_idx = pos / FPFS_SECTOR_SIZE;
        uint32_t sec_off = pos % FPFS_SECTOR_SIZE;

        if (sec_off == 0 && rem >= FPFS_SECTOR_SIZE)
        {
            uint32_t full_secs = rem / FPFS_SECTOR_SIZE;
            /* A 64 KiB log snapshot is one fenced backend request.
             * USB splits DMA transfers internally and syncs once at the end. */
            if (full_secs > 128)
            {
                full_secs = 128;
            }
            if (stor_write(abs_lba(ent->start_lba + sec_idx), (uint8_t)full_secs, src))
            {
                return -1;
            }
            uint32_t chunk = full_secs * FPFS_SECTOR_SIZE;
            src += chunk;
            pos += chunk;
            rem -= chunk;
            continue;
        }

        uint32_t chunk = FPFS_SECTOR_SIZE - sec_off;
        if (chunk > rem)
        {
            chunk = rem;
        }

        uint8_t sec_buf[FPFS_SECTOR_SIZE];
        if (stor_read(abs_lba(ent->start_lba + sec_idx), 1, sec_buf))
        {
            return -1;
        }
        memcpy(sec_buf + sec_off, src, chunk);
        if (stor_write(abs_lba(ent->start_lba + sec_idx), 1, sec_buf))
        {
            return -1;
        }

        src += chunk;
        pos += chunk;
        rem -= chunk;
    }

    return 0;
}

/* ────────── mkdir ────────── */

int fpfs_mkdir(uint32_t dir_lba, uint32_t dir_secs, const char *name)
{
    FPFS_WRITE_SCOPE();
    if (reserved_file(dir_lba, name) || !dir_region_ok(dir_lba, dir_secs) || !fpfs_name_valid(name))
    {
        return -1;
    }

    fpfs_dirent_t tmp;
    int find_rc = fpfs_find(dir_lba, dir_secs, name, &tmp);
    if (find_rc != 1)
    {
        return -1;  /* duplicate or directory read failure */
    }

    /* allocate sectors for the new directory (4 sectors = 16 entries) */
    uint32_t new_dir_secs = FPFS_ROOT_DIR_SECS;
    uint32_t start = bm_alloc_contig(new_dir_secs);
    if (!start)
    {
        return -1;
    }

    /* zero out directory sectors */
    uint8_t zero[FPFS_SECTOR_SIZE];
    memset(zero, 0, FPFS_SECTOR_SIZE);
    for (uint32_t s = 0; s < new_dir_secs; s++) 
    {
        if (stor_write(abs_lba(start + s), 1, zero)) 
        {
            bm_free(start, new_dir_secs);
            return -1;
        }
    }

    /* write '..' entry as first entry in the new directory */
    {
        uint8_t sec_buf[FPFS_SECTOR_SIZE];
        memset(sec_buf, 0, FPFS_SECTOR_SIZE);
        fpfs_dirent_t *ents = (fpfs_dirent_t *)sec_buf;
        ents[0].flags      = FPFS_FLAG_VALID | FPFS_FLAG_DIR;
        ents[0].start_lba  = dir_lba;
        ents[0].size       = dir_secs * FPFS_SECTOR_SIZE;
        ents[0].parent_lba = start;
        strncpy(ents[0].name, "..", FPFS_NAME_LEN);
        if (stor_write(abs_lba(start), 1, sec_buf))
        {
            bm_free(start, new_dir_secs);
            return -1;
        }
    }

    /* create directory entry in parent */
    fpfs_dirent_t ent;
    memset(&ent, 0, sizeof(ent));
    ent.flags      = FPFS_FLAG_VALID | FPFS_FLAG_DIR;
    ent.start_lba  = start;
    ent.size       = new_dir_secs * FPFS_SECTOR_SIZE;
    ent.parent_lba = dir_lba;
    strncpy(ent.name, name, FPFS_NAME_LEN);

    /* Keep the parent entry as the commit point for a new directory. */
    if (flush_bitmap())
    {
        bm_free(start, new_dir_secs);
        flush_bitmap();
        return -1;
    }

    int add_rc = dir_add_entry(dir_lba, dir_secs, &ent);
    if (add_rc)
    {
        if (add_rc != -2)
        {
            bm_free(start, new_dir_secs);
            flush_bitmap();
        }
        /* -2 means the parent sector may have committed despite error. */
        return -1;
    }

    return 0;
}

/* ────────── tag operations ────────── */

int fpfs_tag_create(const char *tag_name)
{
    FPFS_WRITE_SCOPE();
    if (!g_fs.mounted) 
    {
        return -1;
    }

    /* check for existing */
    for (int i = 1; i < FPFS_MAX_TAGS; i++) 
    {
        if (g_fs.tags[i].in_use && strcmp(g_fs.tags[i].name, tag_name) == 0)
        {
            return i;   /* already exists */
        }
    }

    /* find free slot (slot 0 reserved as "none") */
    for (int i = 1; i < FPFS_MAX_TAGS; i++) 
    {
        if (!g_fs.tags[i].in_use) 
        {
            g_fs.tags[i].in_use = 1;
            strncpy(g_fs.tags[i].name, tag_name, FPFS_TAG_NAME_LEN);
            g_fs.tags[i].name[FPFS_TAG_NAME_LEN - 1] = '\0';
            if (flush_tags())
            {
                memset(&g_fs.tags[i], 0, sizeof(g_fs.tags[i]));
                return -1;
            }

            return i;
        }
    }
    return -1;  /* tag table full */
}

int fpfs_tag_find(const char *tag_name)
{
    for (int i = 1; i < FPFS_MAX_TAGS; i++) 
    {
        if (g_fs.tags[i].in_use && strcmp(g_fs.tags[i].name, tag_name) == 0)
        {
            return i;
        }
    }
    return -1;
}

/* write a modified dirent back to its directory */
static int dir_update_entry(uint32_t dir_lba, uint32_t dir_secs, const fpfs_dirent_t *ent)
{
    uint8_t sec_buf[FPFS_SECTOR_SIZE];

    for (uint32_t s = 0; s < dir_secs; s++) 
    {
        if (stor_read(abs_lba(dir_lba + s), 1, sec_buf))
        {
            return -1;
        }

        fpfs_dirent_t *ents = (fpfs_dirent_t *)sec_buf;
        for (int i = 0; i < FPFS_DIRENTS_PER_SEC; i++) 
        {
            if ((ents[i].flags & FPFS_FLAG_VALID) && !(ents[i].flags & FPFS_FLAG_DELETED) && strcmp(ents[i].name, ent->name) == 0) 
            {
                ents[i] = *ent;
                return stor_write(abs_lba(dir_lba + s), 1, sec_buf);
            }
        }
    }
    return -1;
}

int fpfs_tag_set(fpfs_dirent_t *ent, uint32_t dir_lba, uint32_t dir_secs, const char *tag_name)
{
    FPFS_WRITE_SCOPE();
    if (!dir_region_ok(dir_lba, dir_secs))
    {
        return -1;
    }

    int tid = fpfs_tag_create(tag_name);
    if (tid < 0) 
    {
        return -1;
    }

    /* already tagged? */
    for (int i = 0; i < ent->tag_count; i++)
    {
        if (ent->tags[i] == (uint8_t)tid) 
        {
            return 0;
        }
    }

    if (ent->tag_count >= FPFS_MAX_FILE_TAGS) 
    {
        return -1;
    }

    ent->tags[ent->tag_count++] = (uint8_t)tid;
    return dir_update_entry(dir_lba, dir_secs, ent);
}

int fpfs_tag_unset(fpfs_dirent_t *ent, uint32_t dir_lba, uint32_t dir_secs,
                   const char *tag_name)
{
    FPFS_WRITE_SCOPE();
    if (!dir_region_ok(dir_lba, dir_secs))
    {
        return -1;
    }

    int tid = fpfs_tag_find(tag_name);
    if (tid < 0) 
    {
        return -1;
    }

    for (int i = 0; i < ent->tag_count; i++) 
    {
        if (ent->tags[i] == (uint8_t)tid) 
        {
            /* shift remaining tags down */
            for (int j = i; j < ent->tag_count - 1; j++)
            {
                ent->tags[j] = ent->tags[j + 1];
            }

            ent->tags[--ent->tag_count] = 0;
            return dir_update_entry(dir_lba, dir_secs, ent);
        }
    }

    return -1;  /* tag not on this file */
}

/* scan root directory recursively for files with a given tag */
static int scan_by_tag(uint32_t dir_lba, uint32_t dir_secs, uint8_t tid, fpfs_dirent_t *out, int max, int found, int depth)
{
    if (depth >= FPFS_MAX_RECURSE_DEPTH)
    {
        return found;
    }

    uint8_t sec_buf[FPFS_SECTOR_SIZE];

    for (uint32_t s = 0; s < dir_secs && found < max; s++) 
    {
        if (stor_read(abs_lba(dir_lba + s), 1, sec_buf))
        {
            return found;
        }

        fpfs_dirent_t *ents = (fpfs_dirent_t *)sec_buf;
        for (int i = 0; i < FPFS_DIRENTS_PER_SEC && found < max; i++) 
        {
            if (!(ents[i].flags & FPFS_FLAG_VALID) || (ents[i].flags & FPFS_FLAG_DELETED))
            {
                continue;
            }

            /* check tags */
            for (int t = 0; t < ents[i].tag_count; t++) 
            {
                if (ents[i].tags[t] == tid) 
                {
                    out[found++] = ents[i];
                    break;
                }
            }

            /* recurse into subdirectories */
            if ((ents[i].flags & FPFS_FLAG_DIR) && found < max &&
                ents[i].size > 0 && ents[i].size % FPFS_SECTOR_SIZE == 0)
            {
                uint32_t sub_secs = ents[i].size / FPFS_SECTOR_SIZE;
                if (allocated_data_region(ents[i].start_lba, sub_secs))
                {
                    found = scan_by_tag(ents[i].start_lba, sub_secs, tid, out, max, found, depth + 1);
                }
            }
        }
    }
    return found;
}

int fpfs_find_by_tag(const char *tag_name, fpfs_dirent_t *out, int max_results)
{
    if (!g_fs.mounted || !tag_name || !out || max_results <= 0)
    {
        return -1;
    }
    int tid = fpfs_tag_find(tag_name);
    if (tid < 0) 
    {
        return 0;
    }

    return scan_by_tag(g_fs.super.root_dir_lba, g_fs.super.root_dir_secs, (uint8_t)tid, out, max_results, 0, 0);
}

/* ────────── path resolution ────────── */

/*
 * Resolve a path string to a dirent.
 * - Absolute paths (starting with '/') begin at root.
 * - Relative paths begin at cwd_lba/cwd_secs.
 * - Handles '.' (self) and '..' (parent via parent_lba).
 * Returns 0 on success, -1 on failure.
 */
int fpfs_resolve_path(const char *path, uint32_t cwd_lba, uint32_t cwd_secs, fpfs_dirent_t *out)
{
    if (!g_fs.mounted || !path || !out ||
        (*path != '/' && !dir_region_ok(cwd_lba, cwd_secs)))
    {
        return -1;
    }

    uint32_t cur_lba  = cwd_lba;
    uint32_t cur_secs = cwd_secs;

    /* absolute path: start from root */
    if (*path == '/')
    {
        cur_lba  = g_fs.super.root_dir_lba;
        cur_secs = g_fs.super.root_dir_secs;
        path++;
    }

    /* walk each component separated by '/' */
    while (*path)
    {
        /* skip consecutive slashes */
        while (*path == '/')
        {
            path++;
        }

        if (!*path)
        {
            break;
        }

        /* extract component */
        char comp[FPFS_NAME_LEN + 1];
        int ci = 0;
        while (*path && *path != '/' && ci < FPFS_NAME_LEN)
        {
            comp[ci++] = *path++;
        }
        if (*path && *path != '/')
        {
            return -1;  /* do not resolve a truncated name prefix */
        }
        comp[ci] = '\0';

        if (comp[0] == '.' && comp[1] == '\0')
        {
            continue;
        }

        if (comp[0] == '.' && comp[1] == '.' && comp[2] == '\0')
        {
            /* '..' -- go to parent */
            if (cur_lba == g_fs.super.root_dir_lba)
            {
                continue;  /* already at root, stay here */
            }

            fpfs_dirent_t dotdot;
            if (fpfs_find(cur_lba, cur_secs, "..", &dotdot) != 0)
            {
                return -1;  /* no '..' entry -- can't navigate up */
            }
            if (!(dotdot.flags & FPFS_FLAG_DIR) || dotdot.size == 0 ||
                dotdot.size % FPFS_SECTOR_SIZE != 0)
            {
                return -1;
            }

            cur_lba  = dotdot.start_lba;
            cur_secs = dotdot.size / FPFS_SECTOR_SIZE;
            if (!dir_region_ok(cur_lba, cur_secs)) return -1;
            continue;
        }

        /* normal component: look up in current dir */
        fpfs_dirent_t ent;
        if (fpfs_find(cur_lba, cur_secs, comp, &ent) != 0)
        {
            return -1;
        }

        /* if more path remains, this must be a directory */
        const char *rest = path;
        while (*rest == '/')
        {
            rest++;
        }

        if (*rest)
        {
            if (!(ent.flags & FPFS_FLAG_DIR) || ent.size == 0 ||
                ent.size % FPFS_SECTOR_SIZE != 0)
            {
                return -1;
            }
            cur_lba  = ent.start_lba;
            cur_secs = ent.size / FPFS_SECTOR_SIZE;
            if (!dir_region_ok(cur_lba, cur_secs))
            {
                return -1;
            }
        }
        else
        {
            if (ent.flags & FPFS_FLAG_DIR)
            {
                if (ent.size == 0 || ent.size % FPFS_SECTOR_SIZE != 0 ||
                    !dir_region_ok(ent.start_lba, ent.size / FPFS_SECTOR_SIZE))
                {
                    return -1;
                }
            }
            else
            {
                uint32_t file_secs = sectors_for(ent.size);
                if (file_secs == 0) file_secs = 1;
                if (!allocated_data_region(ent.start_lba, file_secs)) return -1;
            }
            *out = ent;
            return 0;
        }
    }

    /* path resolved to a directory itself (e.g. "/" or "foo/bar/") */
    memset(out, 0, sizeof(*out));
    out->flags     = FPFS_FLAG_VALID | FPFS_FLAG_DIR;
    out->start_lba = cur_lba;
    out->size      = cur_secs * FPFS_SECTOR_SIZE;

    if (cur_lba == g_fs.super.root_dir_lba)
    {
        strncpy(out->name, "/", FPFS_NAME_LEN);
    }
    else
    {
        strncpy(out->name, ".", FPFS_NAME_LEN);
    }

    return 0;
}

/*
 * Resolve the parent directory of a path, and return the basename.
 * E.g. "foo/bar/baz.txt" → parent = dir of "foo/bar", basename = "baz.txt"
 * For paths with no '/', parent = CWD, basename = entire path.
 */
int fpfs_resolve_parent(const char *path, uint32_t cwd_lba, uint32_t cwd_secs,
                        fpfs_dirent_t *parent_out, const char **basename_out)
{
    if (!path || !*path || !parent_out || !basename_out)
    {
        return -1;
    }

    /* find the last '/' */
    const char *last_slash = NULL;
    for (const char *p = path; *p; p++)
    {
        if (*p == '/')
        {
            last_slash = p;
        }
    }

    if (!last_slash)
    {
        /* no slash: parent = CWD */
        memset(parent_out, 0, sizeof(*parent_out));
        parent_out->flags     = FPFS_FLAG_VALID | FPFS_FLAG_DIR;
        parent_out->start_lba = cwd_lba;
        parent_out->size      = cwd_secs * FPFS_SECTOR_SIZE;
        *basename_out = path;
        return fpfs_name_valid(*basename_out) ? 0 : -1;
    }

    /* resolve the parent portion */
    if (last_slash == path)
    {
        /* path like "/foo" -- parent is root */
        memset(parent_out, 0, sizeof(*parent_out));
        parent_out->flags     = FPFS_FLAG_VALID | FPFS_FLAG_DIR;
        parent_out->start_lba = g_fs.super.root_dir_lba;
        parent_out->size      = g_fs.super.root_dir_secs * FPFS_SECTOR_SIZE;
        *basename_out = last_slash + 1;
        return fpfs_name_valid(*basename_out) ? 0 : -1;
    }

    /* build parent path */
    char parent_path[256];
    int plen = (int)(last_slash - path);
    if (plen >= 256)
    {
        return -1;
    }
    memcpy(parent_path, path, plen);
    parent_path[plen] = '\0';

    if (fpfs_resolve_path(parent_path, cwd_lba, cwd_secs, parent_out) < 0)
    {
        return -1;
    }

    if (!(parent_out->flags & FPFS_FLAG_DIR))
    {
        return -1;
    }

    *basename_out = last_slash + 1;
    return fpfs_name_valid(*basename_out) ? 0 : -1;
}

/* ────────── delete ────────── */

int fpfs_delete(uint32_t dir_lba, uint32_t dir_secs, const char *name)
{
    FPFS_WRITE_SCOPE();
    if (reserved_file(dir_lba, name) || !dir_region_ok(dir_lba, dir_secs) || !fpfs_name_valid(name))
    {
        return -1;
    }

    uint8_t sec_buf[FPFS_SECTOR_SIZE];

    for (uint32_t s = 0; s < dir_secs; s++)
    {
        if (stor_read(abs_lba(dir_lba + s), 1, sec_buf))
        {
            return -1;
        }

        fpfs_dirent_t *ents = (fpfs_dirent_t *)sec_buf;
        for (int i = 0; i < FPFS_DIRENTS_PER_SEC; i++)
        {
            if ((ents[i].flags & FPFS_FLAG_VALID) &&
                !(ents[i].flags & FPFS_FLAG_DELETED) &&
                strcmp(ents[i].name, name) == 0)
            {
                /* Validate the on-disk extent before using it as a bitmap index. */
                uint32_t nsecs = sectors_for(ents[i].size);
                if (nsecs == 0)
                {
                    nsecs = 1;
                }
                if (kernel_extent(ents[i].start_lba, nsecs) || !allocated_data_region(ents[i].start_lba, nsecs))
                {
                    return -1;
                }

                /* Refuse deleting non-empty directories to prevent orphaned files. */
                if (ents[i].flags & FPFS_FLAG_DIR)
                {
                    uint8_t child_sec[FPFS_SECTOR_SIZE];
                    for (uint32_t cs = 0; cs < nsecs; cs++)
                    {
                        if (stor_read(abs_lba(ents[i].start_lba + cs), 1, child_sec))
                        {
                            return -1;
                        }
                        fpfs_dirent_t *cents = (fpfs_dirent_t *)child_sec;
                        for (int ci = 0; ci < FPFS_DIRENTS_PER_SEC; ci++)
                        {
                            if ((cents[ci].flags & FPFS_FLAG_VALID) &&
                                !(cents[ci].flags & FPFS_FLAG_DELETED) &&
                                strcmp(cents[ci].name, ".") != 0 &&
                                strcmp(cents[ci].name, "..") != 0)
                            {
                                return -1;
                            }
                        }
                    }
                }

                /* mark deleted */
                ents[i].flags |= FPFS_FLAG_DELETED;
                ents[i].flags &= ~FPFS_FLAG_VALID;

                if (stor_write(abs_lba(dir_lba + s), 1, sec_buf))
                {
                    return -1;
                }

                bm_free(ents[i].start_lba, nsecs);
                return flush_bitmap();
            }
        }
    }
    return -1;  /* not found */
}

/* ────────── rename ────────── */

int fpfs_rename(uint32_t dir_lba, uint32_t dir_secs, const char *old_name, const char *new_name)
{
    FPFS_WRITE_SCOPE();
    if (reserved_file(dir_lba, old_name) || reserved_file(dir_lba, new_name) ||
        !dir_region_ok(dir_lba, dir_secs) || !fpfs_name_valid(old_name) ||
        !fpfs_name_valid(new_name))
    {
        return -1;
    }

    /* check new_name doesn't already exist */
    fpfs_dirent_t tmp;
    int find_rc = fpfs_find(dir_lba, dir_secs, new_name, &tmp);
    if (find_rc != 1)
    {
        return -1;  /* target exists or directory read failure */
    }

    uint8_t sec_buf[FPFS_SECTOR_SIZE];

    for (uint32_t s = 0; s < dir_secs; s++)
    {
        if (stor_read(abs_lba(dir_lba + s), 1, sec_buf))
        {
            return -1;
        }

        fpfs_dirent_t *ents = (fpfs_dirent_t *)sec_buf;
        for (int i = 0; i < FPFS_DIRENTS_PER_SEC; i++)
        {
            if ((ents[i].flags & FPFS_FLAG_VALID) &&
                !(ents[i].flags & FPFS_FLAG_DELETED) &&
                strcmp(ents[i].name, old_name) == 0)
            {
                memset(ents[i].name, 0, sizeof(ents[i].name));
                strncpy(ents[i].name, new_name, FPFS_NAME_LEN);
                return stor_write(abs_lba(dir_lba + s), 1, sec_buf);
            }
        }
    }
    return -1;
}

/* ────────── move (between directories) ────────── */

int fpfs_move(uint32_t src_dir_lba, uint32_t src_dir_secs,
              uint32_t dst_dir_lba, uint32_t dst_dir_secs, const char *name)
{
    FPFS_WRITE_SCOPE();
    if (reserved_file(src_dir_lba, name) || reserved_file(dst_dir_lba, name) ||
        !fpfs_name_valid(name) || !dir_region_ok(src_dir_lba, src_dir_secs)
        || !dir_region_ok(dst_dir_lba, dst_dir_secs))
    {
        return -1;
    }
    if (src_dir_lba == dst_dir_lba && src_dir_secs == dst_dir_secs)
    {
        fpfs_dirent_t same_dir_entry;
        return fpfs_find(src_dir_lba, src_dir_secs, name, &same_dir_entry) == 0 ? 0 : -1;
    }

    fpfs_move_journal_t journal;
    memset(&journal, 0, sizeof(journal));
    uint32_t src_slot = 0;
    uint32_t dst_slot = 0;
    int src_rc = fpfs_find_dirent_slot(src_dir_lba, src_dir_secs, name,
                                       &journal.moved_entry, &src_slot);
    if (src_rc != 0)
    {
        return -1;
    }

    /* check target dir doesn't already have this name */
    fpfs_dirent_t tmp;
    int find_rc = fpfs_find(dst_dir_lba, dst_dir_secs, name, &tmp);
    if (find_rc != 1 ||
        fpfs_find_free_slot(dst_dir_lba, dst_dir_secs, &dst_slot) != 0)
    {
        return -1;
    }

    journal.src_dir_lba = src_dir_lba;
    journal.src_dir_secs = src_dir_secs;
    journal.src_slot = src_slot;
    journal.dst_dir_lba = dst_dir_lba;
    journal.dst_dir_secs = dst_dir_secs;
    journal.dst_slot = dst_slot;
    journal.moved_entry.parent_lba = dst_dir_lba;

    if (journal.moved_entry.flags & FPFS_FLAG_DIR)
    {
        if (journal.moved_entry.size == 0 ||
            journal.moved_entry.size % FPFS_SECTOR_SIZE != 0)
        {
            return -1;
        }
        journal.is_dir = 1;
        journal.child_dir_lba = journal.moved_entry.start_lba;
        journal.child_dir_secs = journal.moved_entry.size / FPFS_SECTOR_SIZE;

        if (!dir_region_ok(journal.child_dir_lba, journal.child_dir_secs))
        {
            return -1;
        }
        uint32_t ancestors[FPFS_MAX_RECURSE_DEPTH];
        if (directory_tree_contains(journal.child_dir_lba,
                                    journal.child_dir_secs,
                                    dst_dir_lba, dst_dir_secs, 0, ancestors))
        {
            return -1;  /* refuse moving a directory into its own subtree */
        }

        fpfs_dirent_t dotdot;
        uint32_t child_dotdot_slot = 0;
        if (fpfs_find_dirent_slot(journal.child_dir_lba,
                                  journal.child_dir_secs, "..", &dotdot,
                                  &child_dotdot_slot) != 0 ||
            !(dotdot.flags & FPFS_FLAG_DIR) ||
            dotdot.start_lba != src_dir_lba)
        {
            return -1;
        }
        journal.child_dotdot_slot = child_dotdot_slot;
    }

    if (fpfs_move_journal_store(&journal) != 0)
    {
        g_fs.read_only = 1;
        storage_set_read_only(1);
        return -1;
    }
    if (fpfs_recover_move_journal() != 0)
    {
        g_fs.read_only = 1;
        storage_set_read_only(1);
        dbg_serial("FPFS: move incomplete; recovery required before writes\r\n");
        return -1;
    }
    return 0;
}

/* ────────── write (create or overwrite) ────────── */

/* A save must not unlock background logging or another task's raw writes.
 * Keep both global read-only flags intact, including on failure or task death. */
int fpfs_save_active(void)
{
    task_t *t = task_current();
    return t && t->save_mount && t->save_mount == mount_generation &&
           g_fs.mounted && !g_fs.journal_pending;
}

int fpfs_save(uint32_t dir_lba, uint32_t dir_secs, const char *name,
              const void *data, uint32_t size, uint32_t generation)
{
    FPFS_WRITE_SCOPE();
    task_t *t = task_current();
    if (!t || t->save_mount || !g_fs.mounted || g_fs.journal_pending ||
        generation != mount_generation || !generation)
    {
        return -1;
    }
    t->save_mount = generation;
    int rc = fpfs_write(dir_lba, dir_secs, name, data, size);
    t->save_mount = 0;
    return generation == mount_generation ? rc : -1;
}

/* Bind an overwrite confirmation to the observed file. A zero LBA means
 * create only. Never infer absence from an I/O error. */
int fpfs_save_path_if(const char *path, const void *data, uint32_t size,
                      uint32_t generation, uint32_t expected_lba)
{
    FPFS_WRITE_SCOPE();
    fpfs_dirent_t parent, current;
    const char *name;
    if (!path || *path != '/' || !g_fs.mounted || generation != mount_generation ||
        fpfs_resolve_parent(path, 0, 0, &parent, &name) != 0) { return -1; }
    uint32_t secs = parent.size / FPFS_SECTOR_SIZE;
    int found = fpfs_find(parent.start_lba, secs, name, &current);
    if (expected_lba ? (found != 0 || current.start_lba != expected_lba) : found != 1)
    {
        return -1;
    }
    return fpfs_save(parent.start_lba, secs, name, data, size, generation);
}

int fpfs_write(uint32_t dir_lba, uint32_t dir_secs, const char *name,
               const void *data, uint32_t size)
{
    FPFS_WRITE_SCOPE();
    if (reserved_file(dir_lba, name) || !dir_region_ok(dir_lba, dir_secs) || !fpfs_name_valid(name) ||
        (size > 0 && !data))
    {
        return -1;
    }

    fpfs_dirent_t existing;
    uint32_t slot = 0;
    int find_rc = fpfs_find_dirent_slot(dir_lba, dir_secs, name, &existing, &slot);
    if (find_rc < 0)
    {
        return -1;
    }
    if (find_rc == 1)
    {
        return fpfs_create(dir_lba, dir_secs, name, data, size);
    }

    if (existing.flags & FPFS_FLAG_DIR)
    {
        return -1;  /* can't overwrite a directory */
    }

    uint32_t old_secs = sectors_for(existing.size);
    if (old_secs == 0)
    {
        old_secs = 1;
    }
    if (kernel_extent(existing.start_lba, old_secs) || !allocated_data_region(existing.start_lba, old_secs))
    {
        return -1;
    }

    /* Safe copy-on-write overwrite: allocate & write the new extent FIRST so
       disk-full or I/O error never destroys the old file or its tags. */
    uint32_t need = sectors_for(size);
    if (need == 0)
    {
        need = 1;
    }

    uint32_t new_start = bm_alloc_contig(need);
    if (!new_start)
    {
        return -1;
    }

    const uint8_t *src = (const uint8_t *)data;
    uint32_t full = size / FPFS_SECTOR_SIZE;
    uint32_t rem  = size % FPFS_SECTOR_SIZE;

    uint32_t s = 0;
    while (s < full)
    {
        uint32_t chunk = full - s;
        if (chunk > 64)
        {
            chunk = 64;
        }
        if (stor_write(abs_lba(new_start + s), (uint8_t)chunk, src + s * FPFS_SECTOR_SIZE))
        {
            bm_free(new_start, need);
            return -1;
        }
        s += chunk;
    }
    if (rem)
    {
        uint8_t pad[FPFS_SECTOR_SIZE];
        memset(pad, 0, FPFS_SECTOR_SIZE);
        memcpy(pad, src + full * FPFS_SECTOR_SIZE, rem);
        if (stor_write(abs_lba(new_start + full), 1, pad))
        {
            bm_free(new_start, need);
            return -1;
        }
    }

    if (flush_bitmap())
    {
        bm_free(new_start, need);
        flush_bitmap();
        return -1;
    }

    uint32_t old_start = existing.start_lba;
    existing.start_lba = new_start;
    existing.size      = size;
    int wr_rc = fpfs_write_dirent_slot(dir_lba, dir_secs, slot, &existing);
    if (wr_rc != 0)
    {
        if (wr_rc != -2)
        {
            bm_free(new_start, need);
            flush_bitmap();
        }
        return -1;
    }

    bm_free(old_start, old_secs);
    return flush_bitmap();
}

/* ────────── utility ────────── */

const fpfs_super_t *fpfs_get_super(void)
{
    return g_fs.mounted ? &g_fs.super : NULL;
}

const fpfs_tag_t *fpfs_get_tags(void)
{
    return g_fs.mounted ? g_fs.tags : NULL;
}
