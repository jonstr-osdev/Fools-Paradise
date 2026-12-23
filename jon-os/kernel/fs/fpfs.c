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
#define FPFS_IO_BATCH_SECS      64U /* 32 KiB per storage request (matches USB MSC DMA) */
#define FPFS_DIR_CACHE_SLOTS    128U /* 64 KiB static BSS read-only dir sector LRU cache */
#define FPFS_DIR_PREFETCH_SECS  32U  /* 16 KiB static BSS prefetch buffer for dir reads */

typedef struct {
    uint32_t valid;
    uint32_t gen;
    uint32_t lba;
    uint64_t stamp;
    uint8_t  data[FPFS_SECTOR_SIZE];
} fpfs_dir_cache_slot_t;

static fpfs_dir_cache_slot_t g_dir_cache[FPFS_DIR_CACHE_SLOTS];
static uint64_t              g_dir_cache_clock = 0;
static volatile uint32_t     g_dir_cache_wseq  = 0;
static yield_lock_t          g_dir_cache_lock;
static uint8_t               g_dir_batch_buf[FPFS_DIR_PREFETCH_SECS * FPFS_SECTOR_SIZE];
static yield_lock_t          g_dir_batch_lock;

static void fpfs_dir_cache_invalidate_all(void)
{
    yield_lock_acquire(&g_dir_cache_lock);
    g_dir_cache_wseq++;
    for (uint32_t i = 0; i < FPFS_DIR_CACHE_SLOTS; i++)
    {
        g_dir_cache[i].valid = 0;
    }
    yield_lock_release(&g_dir_cache_lock);
}

static void fpfs_dir_cache_invalidate_range(uint32_t abs_start, uint32_t count)
{
    uint64_t end = (uint64_t)abs_start + count;
    yield_lock_acquire(&g_dir_cache_lock);
    g_dir_cache_wseq++;
    for (uint32_t i = 0; i < FPFS_DIR_CACHE_SLOTS; i++)
    {
        if (g_dir_cache[i].valid &&
            g_dir_cache[i].lba >= abs_start &&
            (uint64_t)g_dir_cache[i].lba < end)
        {
            g_dir_cache[i].valid = 0;
        }
    }
    yield_lock_release(&g_dir_cache_lock);
}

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
    fpfs_dir_cache_invalidate_range(lba, count ? (uint32_t)count : 256U);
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
    if (owner && g_fs.tx_owner == owner)
    {
        g_fs.tx_depth = 0;
        g_fs.tx_bitmap_dirty = 0;
        g_fs.tx_used_scope = 0;
        g_fs.tx_owner = (0);
    }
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

static void fpfs_sync_read_only(int ro)
{
    g_fs.read_only = ro != 0;
    storage_set_read_only(g_fs.read_only);
}

/* The device slot can be reused for different media. Retain the bitmap
 * until normal remount cleanup, but revoke access and the write window now. */
void fpfs_media_removed(void)
{
    storage_set_ops((0));
    g_fs.mounted = 0;
    fpfs_sync_read_only(1);
    g_fs.journal_pending = 0;
    g_fs.tx_depth = 0;
    g_fs.tx_bitmap_dirty = 0;
    g_fs.tx_used_scope = 0;
    g_fs.tx_owner = (0);
    mount_generation++;
    fpfs_dir_cache_invalidate_all();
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

static int fpfs_dir_cache_lookup(uint32_t gen, uint32_t abs_target, void *out)
{
    yield_lock_acquire(&g_dir_cache_lock);
    for (uint32_t i = 0; i < FPFS_DIR_CACHE_SLOTS; i++)
    {
        if (g_dir_cache[i].valid &&
            g_dir_cache[i].gen == gen &&
            g_dir_cache[i].lba == abs_target)
        {
            g_dir_cache[i].stamp = ++g_dir_cache_clock;
            memcpy(out, g_dir_cache[i].data, FPFS_SECTOR_SIZE);
            yield_lock_release(&g_dir_cache_lock);
            return 1;
        }
    }
    yield_lock_release(&g_dir_cache_lock);
    return 0;
}

static void fpfs_dir_cache_insert(uint32_t gen, uint32_t wseq_before,
                                  uint32_t abs_start, uint32_t count,
                                  const uint8_t *buf)
{
    yield_lock_acquire(&g_dir_cache_lock);
    if (!g_fs.mounted || mount_generation != gen || g_dir_cache_wseq != wseq_before)
    {
        yield_lock_release(&g_dir_cache_lock);
        return;
    }

    for (uint32_t k = 0; k < count; k++)
    {
        uint32_t target_lba = abs_start + k;
        uint32_t victim     = 0;
        int      found      = -1;
        uint64_t best_stamp = 0xFFFFFFFFFFFFFFFFULL;

        for (uint32_t i = 0; i < FPFS_DIR_CACHE_SLOTS; i++)
        {
            if (g_dir_cache[i].valid &&
                g_dir_cache[i].gen == gen &&
                g_dir_cache[i].lba == target_lba)
            {
                found = (int)i;
                break;
            }
            if (!g_dir_cache[i].valid)
            {
                victim = i;
                best_stamp = 0;
            }
            else if (best_stamp > 0 && g_dir_cache[i].stamp < best_stamp)
            {
                best_stamp = g_dir_cache[i].stamp;
                victim = i;
            }
        }

        uint32_t idx = (found >= 0) ? (uint32_t)found : victim;
        g_dir_cache[idx].valid = 1;
        g_dir_cache[idx].gen   = gen;
        g_dir_cache[idx].lba   = target_lba;
        g_dir_cache[idx].stamp = ++g_dir_cache_clock;
        memcpy(g_dir_cache[idx].data, buf + k * FPFS_SECTOR_SIZE, FPFS_SECTOR_SIZE);
    }

    yield_lock_release(&g_dir_cache_lock);
}

/* Read one sector of a directory region through the read-only LRU cache,
 * batch-prefetching contiguous directory sectors on a miss. */
static int fpfs_dir_read_sector(uint32_t dir_lba, uint32_t dir_secs,
                                uint32_t sec_idx, void *out)
{
    if (!out || sec_idx >= dir_secs)
    {
        return -1;
    }

    uint32_t gen        = mount_generation;
    uint32_t abs_target = abs_lba(dir_lba + sec_idx);
    if (fpfs_dir_cache_lookup(gen, abs_target, out))
    {
        return 0;
    }

    uint32_t wseq  = g_dir_cache_wseq;
    uint32_t chunk = dir_secs - sec_idx;
    if (chunk > FPFS_DIR_PREFETCH_SECS)
    {
        chunk = FPFS_DIR_PREFETCH_SECS;
    }

    if (chunk <= 1U)
    {
        if (stor_read(abs_target, 1, out))
        {
            return -1;
        }
        fpfs_dir_cache_insert(gen, wseq, abs_target, 1U, (const uint8_t *)out);
        return 0;
    }

    yield_lock_acquire(&g_dir_batch_lock);
    int rc = stor_read(abs_target, (uint8_t)chunk, g_dir_batch_buf);
    if (rc == 0)
    {
        memcpy(out, g_dir_batch_buf, FPFS_SECTOR_SIZE);
        fpfs_dir_cache_insert(gen, wseq, abs_target, chunk, g_dir_batch_buf);
    }
    yield_lock_release(&g_dir_batch_lock);
    return rc ? -1 : 0;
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

static inline uint32_t file_alloc_secs(uint32_t size)
{
    uint32_t secs = sectors_for(size);
    return secs ? secs : 1;
}

static inline int dirent_is_live(const fpfs_dirent_t *ent)
{
    return (ent->flags & FPFS_FLAG_VALID) && !(ent->flags & FPFS_FLAG_DELETED);
}

static inline int dir_size_valid(uint32_t size)
{
    return size != 0 && (size % FPFS_SECTOR_SIZE) == 0;
}

static void fpfs_make_dir_entry(fpfs_dirent_t *out, uint32_t start_lba,
                                uint32_t secs, uint32_t parent_lba,
                                const char *name)
{
    memset(out, 0, sizeof(*out));
    out->flags      = FPFS_FLAG_VALID | FPFS_FLAG_DIR;
    out->start_lba  = start_lba;
    out->size       = secs * FPFS_SECTOR_SIZE;
    out->parent_lba = parent_lba;
    if (name)
    {
        strncpy(out->name, name, FPFS_NAME_LEN);
    }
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

/* read or flush allocation bitmap (chunked for large bitmaps) */
static int fpfs_rw_bitmap(int write)
{
    uint32_t secs = g_fs.super.bitmap_secs;
    uint32_t lba  = abs_lba(g_fs.super.bitmap_lba);
    uint8_t *p    = g_fs.bitmap;
    while (secs > 0)
    {
        uint8_t chunk = (secs > 255) ? 255 : (uint8_t)secs;
        int rc = write ? stor_write(lba, chunk, p) : stor_read(lba, chunk, p);
        if (rc)
        {
            return -1;
        }
        lba  += chunk;
        p    += (uint32_t)chunk * FPFS_SECTOR_SIZE;
        secs -= chunk;
    }
    return 0;
}

static int flush_bitmap(void)
{
    if (g_fs.tx_depth > 0 && g_fs.tx_owner == task_current())
    {
        g_fs.tx_bitmap_dirty = 1;
        return 0;
    }
    return fpfs_rw_bitmap(1);
}

/* ────────── chained directory extent helpers ────────── */

static inline uint32_t fpfs_rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline void fpfs_wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

/* Read next chained extent link from slot 0 reserved2[0..7] of an extent.
 * Returns: 1 = valid next extent, 0 = end of chain, -1 = I/O or corrupt link. */
static int fpfs_dir_next_extent(uint32_t cur_lba, uint32_t cur_secs,
                                uint32_t *next_lba_out, uint32_t *next_secs_out)
{
    uint8_t sec0[FPFS_SECTOR_SIZE];
    if (fpfs_dir_read_sector(cur_lba, cur_secs, 0, sec0))
    {
        return -1;
    }
    const fpfs_dirent_t *slot0 = (const fpfs_dirent_t *)sec0;
    uint32_t nl = fpfs_rd_le32(&slot0->reserved2[0]);
    uint32_t ns = fpfs_rd_le32(&slot0->reserved2[4]);
    if (nl == 0U && ns == 0U)
    {
        *next_lba_out = 0U;
        *next_secs_out = 0U;
        return 0;
    }
    if (nl == 0U || ns == 0U || ns > 64U || !allocated_data_region(nl, ns))
    {
        return -1;
    }
    *next_lba_out = nl;
    *next_secs_out = ns;
    return 1;
}

static uint64_t fpfs_dir_total_slots(uint32_t dir_lba, uint32_t dir_secs)
{
    uint64_t total = 0;
    uint32_t cur_lba = dir_lba;
    uint32_t cur_secs = dir_secs;
    for (uint32_t ext_n = 0; ext_n < FPFS_MAX_DIR_EXTENTS; ext_n++)
    {
        total += (uint64_t)cur_secs * FPFS_DIRENTS_PER_SEC;
        uint32_t nl = 0, ns = 0;
        int rc = fpfs_dir_next_extent(cur_lba, cur_secs, &nl, &ns);
        if (rc <= 0)
        {
            break;
        }
        cur_lba = nl;
        cur_secs = ns;
    }
    return total;
}

/* ────────── project-directory write scope helpers ────────── */

typedef struct {
    task_t   *task;
    uint32_t  prev_save_mount;
    int       active;
} fpfs_scope_guard_t;

static void fpfs_scope_guard_leave(fpfs_scope_guard_t *g)
{
    if (g && g->active && g->task)
    {
        g->task->save_mount = g->prev_save_mount;
        g->active = 0;
    }
}

static int fpfs_dir_in_project_scope(uint32_t dir_lba, uint32_t dir_secs)
{
    task_t *t = task_current();
    if (!t || !g_fs.mounted || g_fs.journal_pending)
    {
        return 0;
    }
    if (!t->project_scope_mount || t->project_scope_mount != mount_generation)
    {
        return 0;
    }
    if (t->project_scope_dir_lba == g_fs.super.root_dir_lba ||
        t->project_scope_dir_secs == 0U)
    {
        return 0;
    }
    if (dir_lba == t->project_scope_dir_lba &&
        dir_secs == t->project_scope_dir_secs)
    {
        return 1;
    }
    uint32_t ancestors[FPFS_MAX_RECURSE_DEPTH];
    return directory_tree_contains(t->project_scope_dir_lba,
                                   t->project_scope_dir_secs,
                                   dir_lba, dir_secs, 0, ancestors);
}

static fpfs_scope_guard_t fpfs_scope_guard_enter(uint32_t dir_lba, uint32_t dir_secs)
{
    fpfs_scope_guard_t g;
    g.task = task_current();
    g.prev_save_mount = 0;
    g.active = 0;

    if (g_fs.read_only && g.task && !g.task->save_mount &&
        fpfs_dir_in_project_scope(dir_lba, dir_secs))
    {
        g.prev_save_mount = g.task->save_mount;
        g.task->save_mount = mount_generation;
        g.active = 1;
        if (g_fs.tx_depth > 0 && g_fs.tx_owner == g.task)
        {
            g_fs.tx_used_scope = 1;
        }
    }
    return g;
}

static fpfs_scope_guard_t fpfs_scope_guard_enter2(uint32_t dir_a_lba, uint32_t dir_a_secs,
                                                  uint32_t dir_b_lba, uint32_t dir_b_secs)
{
    fpfs_scope_guard_t g;
    g.task = task_current();
    g.prev_save_mount = 0;
    g.active = 0;

    if (g_fs.read_only && g.task && !g.task->save_mount &&
        fpfs_dir_in_project_scope(dir_a_lba, dir_a_secs) &&
        fpfs_dir_in_project_scope(dir_b_lba, dir_b_secs))
    {
        g.prev_save_mount = g.task->save_mount;
        g.task->save_mount = mount_generation;
        g.active = 1;
        if (g_fs.tx_depth > 0 && g_fs.tx_owner == g.task)
        {
            g_fs.tx_used_scope = 1;
        }
    }
    return g;
}

#define FPFS_PROJECT_SCOPE(dlba, dsecs) \
    fpfs_scope_guard_t fpfs_pscope __attribute__((cleanup(fpfs_scope_guard_leave))) = \
        fpfs_scope_guard_enter((dlba), (dsecs))

#define FPFS_PROJECT_SCOPE2(a_lba, a_secs, b_lba, b_secs) \
    fpfs_scope_guard_t fpfs_pscope __attribute__((cleanup(fpfs_scope_guard_leave))) = \
        fpfs_scope_guard_enter2((a_lba), (a_secs), (b_lba), (b_secs))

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
    uint32_t cur_lba = dir_lba;
    uint32_t cur_secs = dir_secs;

    for (uint32_t ext_n = 0; ext_n < FPFS_MAX_DIR_EXTENTS; ext_n++)
    {
        for (uint32_t s = 0; s < cur_secs; s++)
        {
            if (fpfs_dir_read_sector(cur_lba, cur_secs, s, sec_buf))
            {
                return 0;
            }

            fpfs_dirent_t *ents = (fpfs_dirent_t *)sec_buf;
            for (int i = 0; i < FPFS_DIRENTS_PER_SEC; i++)
            {
                fpfs_dirent_t *ent = &ents[i];
                if (!dirent_is_live(ent) ||
                    !(ent->flags & FPFS_FLAG_DIR) ||
                    (ent->name[0] == '.' && ent->name[1] == '.' && ent->name[2] == '\0') ||
                    !dir_size_valid(ent->size))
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
                for (int a = 0; a <= depth; a++)
                {
                    if (ancestors[a] == ent->start_lba)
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

        uint32_t nl = 0, ns = 0;
        int nrc = fpfs_dir_next_extent(cur_lba, cur_secs, &nl, &ns);
        if (nrc <= 0)
        {
            break;
        }
        cur_lba = nl;
        cur_secs = ns;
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

typedef enum {
    FPFS_SCAN_BY_NAME = 0,  /* live entry matching name */
    FPFS_SCAN_FREE,         /* first unused or deleted slot */
    FPFS_SCAN_NON_DOT       /* any live entry other than "." and ".." */
} fpfs_scan_mode_t;

/* Slot read/write across chained directory extents:
 * 0 = ok, -1 = invalid slot or read error, -2 = write error. */
static int fpfs_dirent_slot_io(uint32_t dir_lba, uint32_t dir_secs,
                               uint32_t slot, fpfs_dirent_t *ent, int write)
{
    if (!ent)
    {
        return -1;
    }

    uint32_t cur_lba = dir_lba;
    uint32_t cur_secs = dir_secs;
    uint32_t rem_slot = slot;

    for (uint32_t ext_n = 0; ext_n < FPFS_MAX_DIR_EXTENTS; ext_n++)
    {
        uint64_t ext_slots = (uint64_t)cur_secs * FPFS_DIRENTS_PER_SEC;
        if ((uint64_t)rem_slot < ext_slots)
        {
            uint8_t sector[FPFS_SECTOR_SIZE];
            uint32_t sector_index = rem_slot / FPFS_DIRENTS_PER_SEC;
            uint32_t entry_index  = rem_slot % FPFS_DIRENTS_PER_SEC;
            if (fpfs_dir_read_sector(cur_lba, cur_secs, sector_index, sector))
            {
                return -1;
            }
            fpfs_dirent_t *entries = (fpfs_dirent_t *)sector;
            if (write)
            {
                entries[entry_index] = *ent;
                return stor_write(abs_lba(cur_lba + sector_index), 1, sector) ? -2 : 0;
            }
            *ent = entries[entry_index];
            return 0;
        }
        rem_slot -= (uint32_t)ext_slots;
        uint32_t nl = 0, ns = 0;
        int nrc = fpfs_dir_next_extent(cur_lba, cur_secs, &nl, &ns);
        if (nrc <= 0)
        {
            return -1;
        }
        cur_lba = nl;
        cur_secs = ns;
    }
    return -1;
}

static int fpfs_read_dirent_slot(uint32_t dir_lba, uint32_t dir_secs,
                                 uint32_t slot, fpfs_dirent_t *ent)
{
    return fpfs_dirent_slot_io(dir_lba, dir_secs, slot, ent, 0);
}

static int fpfs_write_dirent_slot(uint32_t dir_lba, uint32_t dir_secs,
                                  uint32_t slot, const fpfs_dirent_t *ent)
{
    return fpfs_dirent_slot_io(dir_lba, dir_secs, slot, (fpfs_dirent_t *)ent, 1);
}

/* Scan a directory (walking all chained extents) for the first slot matching 'mode'.
 * Returns: 0 = found, 1 = not found, -1 = bad args or I/O error. */
static int fpfs_scan_dir_slot(uint32_t dir_lba, uint32_t dir_secs,
                              fpfs_scan_mode_t mode, const char *name,
                              fpfs_dirent_t *ent_out, uint32_t *slot_out)
{
    if (mode == FPFS_SCAN_BY_NAME && !name)
    {
        return -1;
    }
    uint8_t sector[FPFS_SECTOR_SIZE];
    uint32_t cur_lba = dir_lba;
    uint32_t cur_secs = dir_secs;
    uint32_t base_slot = 0;

    for (uint32_t ext_n = 0; ext_n < FPFS_MAX_DIR_EXTENTS; ext_n++)
    {
        for (uint32_t s = 0; s < cur_secs; s++)
        {
            if (fpfs_dir_read_sector(cur_lba, cur_secs, s, sector))
            {
                return -1;
            }
            fpfs_dirent_t *entries = (fpfs_dirent_t *)sector;
            for (uint32_t i = 0; i < FPFS_DIRENTS_PER_SEC; i++)
            {
                int live = dirent_is_live(&entries[i]);
                int match = 0;
                if (mode == FPFS_SCAN_FREE)
                {
                    match = !live && !(entries[i].flags & FPFS_FLAG_EXT_HDR);
                }
                else if (mode == FPFS_SCAN_BY_NAME)
                {
                    match = live && strcmp(entries[i].name, name) == 0;
                }
                else
                {
                    match = live && strcmp(entries[i].name, ".") != 0 &&
                            strcmp(entries[i].name, "..") != 0;
                }

                if (match)
                {
                    if (ent_out)
                    {
                        *ent_out = entries[i];
                    }
                    if (slot_out)
                    {
                        *slot_out = base_slot + s * FPFS_DIRENTS_PER_SEC + i;
                    }
                    return 0;
                }
            }
        }
        base_slot += cur_secs * FPFS_DIRENTS_PER_SEC;
        uint32_t nl = 0, ns = 0;
        int nrc = fpfs_dir_next_extent(cur_lba, cur_secs, &nl, &ns);
        if (nrc < 0)
        {
            return -1;
        }
        if (nrc == 0)
        {
            break;
        }
        cur_lba = nl;
        cur_secs = ns;
    }
    return 1;
}

static int fpfs_find_dirent_slot(uint32_t dir_lba, uint32_t dir_secs,
                                 const char *name, fpfs_dirent_t *ent,
                                 uint32_t *slot_out)
{
    if (!name || !ent || !slot_out)
    {
        return -1;
    }
    return fpfs_scan_dir_slot(dir_lba, dir_secs, FPFS_SCAN_BY_NAME, name, ent, slot_out);
}

static int fpfs_find_free_slot(uint32_t dir_lba, uint32_t dir_secs,
                               uint32_t *slot_out)
{
    if (!slot_out)
    {
        return -1;
    }
    return fpfs_scan_dir_slot(dir_lba, dir_secs, FPFS_SCAN_FREE, NULL, NULL, slot_out);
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
        journal.src_slot >= fpfs_dir_total_slots(journal.src_dir_lba, journal.src_dir_secs) ||
        journal.dst_slot >= fpfs_dir_total_slots(journal.dst_dir_lba, journal.dst_dir_secs))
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
        if (dirent_is_live(&current))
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
    if (dirent_is_live(&current))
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
    g_fs.journal_pending = 0;
    fpfs_dir_cache_invalidate_all();
    storage_set_write_window(0, 0);     /* disarm until the superblock validates */
    fpfs_sync_read_only(1);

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
    if (fpfs_rw_bitmap(0))
    {
        dbg_serial("FPFS: ERR reading bitmap\r\n");
        fpfs_bitmap_free(g_fs.bitmap);
        g_fs.bitmap = 0;
        return -1;
    }

    mount_generation++;
    fpfs_dir_cache_invalidate_all();
    g_fs.mounted = 1;
    storage_set_write_window(g_fs.part_lba, partition_sectors);
    fpfs_sync_read_only(1);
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
        fpfs_dir_cache_invalidate_all();
        if (previous == index && mount_generation != saved_generation)
        {
            fpfs_media_removed();
        }
        if (g_fs.mounted)
        {
            storage_set_write_window(g_fs.part_lba, g_fs.super.total_sectors);
            fpfs_sync_read_only(g_fs.read_only);
        }
        else
        {
            storage_set_write_window(0, 0);
            fpfs_sync_read_only(1);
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
    if (!read_only && g_fs.journal_pending)
    {
        storage_set_read_only(0);
        if (fpfs_recover_move_journal() != 0)
        {
            fpfs_sync_read_only(1);
            dbg_serial("FPFS: move recovery failed; staying read-only\r\n");
            return -1;
        }
    }
    fpfs_sync_read_only(read_only);
    return 0;
}

int fpfs_is_read_only(void)
{
    return !g_fs.mounted || g_fs.read_only;
}

int fpfs_tx_begin(void)
{
    if (!g_fs.mounted)
    {
        return -1;
    }
    task_t *me = task_current();
    if (g_fs.tx_depth > 0 && g_fs.tx_owner != me)
    {
        return -1;
    }
    if (g_fs.tx_depth == 0)
    {
        g_fs.tx_owner = me;
        g_fs.tx_bitmap_dirty = 0;
        g_fs.tx_used_scope = 0;
    }
    g_fs.tx_depth++;
    return 0;
}

int fpfs_tx_commit(void)
{
    if (!g_fs.mounted || g_fs.tx_depth <= 0 || g_fs.tx_owner != task_current())
    {
        return -1;
    }
    g_fs.tx_depth--;
    if (g_fs.tx_depth > 0)
    {
        return 0;
    }

    int dirty = g_fs.tx_bitmap_dirty;
    int used_scope = g_fs.tx_used_scope;
    g_fs.tx_bitmap_dirty = 0;
    g_fs.tx_used_scope = 0;
    g_fs.tx_owner = (0);

    if (!dirty)
    {
        return 0;
    }

    FPFS_WRITE_SCOPE();
    task_t *me = task_current();
    uint32_t prev_save = me ? me->save_mount : 0U;
    int temp_scope = 0;
    if (g_fs.read_only && used_scope && me && !me->save_mount &&
        me->project_scope_mount == mount_generation && !g_fs.journal_pending)
    {
        me->save_mount = mount_generation;
        temp_scope = 1;
    }

    int rc = fpfs_rw_bitmap(1);
    if (temp_scope && me)
    {
        me->save_mount = prev_save;
    }
    return rc;
}

int fpfs_project_scope_enter(const char *dir_path)
{
    task_t *me = task_current();
    if (!me || !g_fs.mounted || !dir_path || dir_path[0] != '/')
    {
        return -1;
    }
    fpfs_dirent_t ent;
    if (fpfs_resolve_path(dir_path, 0, 0, &ent) != 0)
    {
        return -1;
    }
    if (!(ent.flags & FPFS_FLAG_DIR) || !dir_size_valid(ent.size))
    {
        return -1;
    }
    /* Never grant project write scope to root "/" or kernel.bin's directory. */
    if (ent.start_lba == g_fs.super.root_dir_lba)
    {
        return -1;
    }
    me->project_scope_mount = mount_generation;
    me->project_scope_dir_lba = ent.start_lba;
    me->project_scope_dir_secs = ent.size / FPFS_SECTOR_SIZE;
    return 0;
}

void fpfs_project_scope_leave(void)
{
    task_t *me = task_current();
    if (!me)
    {
        return;
    }
    me->project_scope_mount = 0U;
    me->project_scope_dir_lba = 0U;
    me->project_scope_dir_secs = 0U;
}

/* ────────── directory operations ────────── */

/* read all valid entries from a directory region (walking all chained extents). */
int fpfs_readdir(uint32_t dir_lba, uint32_t dir_secs, fpfs_dirent_t *out, int max_entries)
{
    if (!dir_region_ok(dir_lba, dir_secs) || !out || max_entries < 0)
    {
        return -1;
    }

    uint8_t sec_buf[FPFS_SECTOR_SIZE];
    int found = 0;
    uint32_t cur_lba = dir_lba;
    uint32_t cur_secs = dir_secs;

    for (uint32_t ext_n = 0; ext_n < FPFS_MAX_DIR_EXTENTS && found < max_entries; ext_n++)
    {
        for (uint32_t s = 0; s < cur_secs && found < max_entries; s++)
        {
            if (fpfs_dir_read_sector(cur_lba, cur_secs, s, sec_buf))
            {
                return -1;
            }

            fpfs_dirent_t *ents = (fpfs_dirent_t *)sec_buf;
            for (int i = 0; i < FPFS_DIRENTS_PER_SEC && found < max_entries; i++)
            {
                if (dirent_is_live(&ents[i]))
                {
                    out[found++] = ents[i];
                }
            }
        }

        uint32_t nl = 0, ns = 0;
        int nrc = fpfs_dir_next_extent(cur_lba, cur_secs, &nl, &ns);
        if (nrc < 0)
        {
            return -1;
        }
        if (nrc == 0)
        {
            break;
        }
        cur_lba = nl;
        cur_secs = ns;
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
    return fpfs_scan_dir_slot(dir_lba, dir_secs, FPFS_SCAN_BY_NAME, name, out, NULL);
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

    uint32_t allocation_secs = file_alloc_secs(ent->size);
    if (!allocated_data_region(ent->start_lba, allocation_secs))
    {
        return -1;
    }

    uint32_t full_secs  = to_read / FPFS_SECTOR_SIZE;
    uint32_t remainder  = to_read % FPFS_SECTOR_SIZE;
    uint8_t *dst = (uint8_t *)buf;

    /* read full sectors in contiguous 64-sector (32 KiB) batches */
    uint32_t s = 0;
    while (s < full_secs)
    {
        uint32_t chunk = full_secs - s;
        if (chunk > FPFS_IO_BATCH_SECS)
        {
            chunk = FPFS_IO_BATCH_SECS;
        }
        if (stor_read(abs_lba(ent->start_lba + s), (uint8_t)chunk, dst))
        {
            return -1;
        }

        dst += chunk * FPFS_SECTOR_SIZE;
        s   += chunk;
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

/* Append a new chained directory extent without moving dir_lba.
 * Returns 0 and sets *out_slot to the first free slot in the new extent. */
static int fpfs_dir_grow(uint32_t dir_lba, uint32_t dir_secs, uint32_t *out_slot)
{
    if (!out_slot)
    {
        return -1;
    }

    uint32_t tail_lba = dir_lba;
    uint32_t tail_secs = dir_secs;
    uint32_t total_slots = 0;
    uint32_t ext_n = 0;

    for (;;)
    {
        total_slots += tail_secs * FPFS_DIRENTS_PER_SEC;
        uint32_t nl = 0, ns = 0;
        int nrc = fpfs_dir_next_extent(tail_lba, tail_secs, &nl, &ns);
        if (nrc < 0)
        {
            return -1;
        }
        if (nrc == 0)
        {
            break;
        }
        ext_n++;
        if (ext_n + 1U >= FPFS_MAX_DIR_EXTENTS)
        {
            return -1;
        }
        tail_lba = nl;
        tail_secs = ns;
    }

    uint32_t new_secs = FPFS_DIR_EXT_SECS;
    uint32_t new_lba = bm_alloc_contig(new_secs);
    if (!new_lba)
    {
        return -1;
    }

    uint8_t sec_buf[FPFS_SECTOR_SIZE];
    memset(sec_buf, 0, sizeof(sec_buf));
    for (uint32_t s = 0; s < new_secs; s++)
    {
        if (s == 0)
        {
            fpfs_dirent_t *hdr = (fpfs_dirent_t *)sec_buf;
            hdr->flags = FPFS_FLAG_EXT_HDR;
            hdr->parent_lba = dir_lba;
        }
        else if (s == 1)
        {
            memset(sec_buf, 0, sizeof(fpfs_dirent_t));
        }
        if (stor_write(abs_lba(new_lba + s), 1, sec_buf))
        {
            bm_free(new_lba, new_secs);
            return -1;
        }
    }

    if (flush_bitmap())
    {
        bm_free(new_lba, new_secs);
        flush_bitmap();
        return -1;
    }

    uint8_t tail_sec0[FPFS_SECTOR_SIZE];
    if (fpfs_dir_read_sector(tail_lba, tail_secs, 0, tail_sec0))
    {
        bm_free(new_lba, new_secs);
        flush_bitmap();
        return -1;
    }

    fpfs_dirent_t *tail_slot0 = (fpfs_dirent_t *)tail_sec0;
    fpfs_wr_le32(&tail_slot0->reserved2[0], new_lba);
    fpfs_wr_le32(&tail_slot0->reserved2[4], new_secs);

    if (stor_write(abs_lba(tail_lba), 1, tail_sec0))
    {
        return -1;
    }

    /* Slot 0 of the newly linked extent holds FPFS_FLAG_EXT_HDR; slot 1 is free. */
    *out_slot = total_slots + 1U;
    return 0;
}

/* add a dirent to the first free slot in a directory (growing chain if full) */
static int dir_add_entry(uint32_t dir_lba, uint32_t dir_secs, const fpfs_dirent_t *ent)
{
    uint32_t slot = 0;
    int rc = fpfs_find_free_slot(dir_lba, dir_secs, &slot);
    if (rc < 0)
    {
        return -1;
    }
    if (rc == 1)
    {
        if (fpfs_dir_grow(dir_lba, dir_secs, &slot) != 0)
        {
            return -1;
        }
    }
    return fpfs_write_dirent_slot(dir_lba, dir_secs, slot, ent);
}

/* Allocate contiguous sectors and write file payload (64-sector batches).
 * Frees the bitmap allocation on any write failure. */
static int fpfs_alloc_and_write_data(const void *data, uint32_t size,
                                     uint32_t *out_start, uint32_t *out_need)
{
    uint32_t need = file_alloc_secs(size);
    uint32_t start = bm_alloc_contig(need);
    if (!start)
    {
        return -1;     /* no space */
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

    *out_start = start;
    *out_need = need;
    return 0;
}

/* Persist bitmap before publishing a dirent (either free slot or known slot).
 * A -2 write failure means the dirent sector may have committed on disk, so
 * leave the new extent allocated rather than risking reuse. */
static int fpfs_commit_dirent(uint32_t dir_lba, uint32_t dir_secs,
                              int slot_known, uint32_t slot,
                              const fpfs_dirent_t *ent,
                              uint32_t alloc_start, uint32_t alloc_secs)
{
    if (flush_bitmap())
    {
        bm_free(alloc_start, alloc_secs);
        flush_bitmap();
        return -1;
    }

    int rc = slot_known
        ? fpfs_write_dirent_slot(dir_lba, dir_secs, slot, ent)
        : dir_add_entry(dir_lba, dir_secs, ent);
    if (rc != 0)
    {
        if (rc != -2)
        {
            bm_free(alloc_start, alloc_secs);
            flush_bitmap();
        }
        return -1;
    }
    return 0;
}

int fpfs_create(uint32_t dir_lba, uint32_t dir_secs, const char *name, const void *data, uint32_t size)
{
    FPFS_WRITE_SCOPE();
    if (reserved_file(dir_lba, name) || !dir_region_ok(dir_lba, dir_secs) || !fpfs_name_valid(name) || (size > 0 && !data))
    {
        return -1;
    }
    FPFS_PROJECT_SCOPE(dir_lba, dir_secs);

    /* check duplicate */
    if (fpfs_scan_dir_slot(dir_lba, dir_secs, FPFS_SCAN_BY_NAME, name, NULL, NULL) != 1)
    {
        return -1;  /* duplicate or directory read failure */
    }

    uint32_t start = 0, need = 0;
    if (fpfs_alloc_and_write_data(data, size, &start, &need) != 0)
    {
        return -1;
    }

    /* create directory entry */
    fpfs_dirent_t ent;
    memset(&ent, 0, sizeof(ent));
    ent.flags      = FPFS_FLAG_VALID;
    ent.start_lba  = start;
    ent.size       = size;
    ent.parent_lba = dir_lba;
    strncpy(ent.name, name, FPFS_NAME_LEN);

    /* Persist allocation before publishing the directory entry. */
    return fpfs_commit_dirent(dir_lba, dir_secs, 0, 0, &ent, start, need);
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

    uint32_t file_secs = file_alloc_secs(ent->size);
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
    FPFS_PROJECT_SCOPE(dir_lba, dir_secs);

    if (fpfs_scan_dir_slot(dir_lba, dir_secs, FPFS_SCAN_BY_NAME, name, NULL, NULL) != 1)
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

    /* initialize directory sectors ('..' in slot 0 of first sector, rest zeroed) */
    uint8_t sec_buf[FPFS_SECTOR_SIZE];
    memset(sec_buf, 0, sizeof(sec_buf));
    for (uint32_t s = 0; s < new_dir_secs; s++)
    {
        if (s == 0)
        {
            fpfs_make_dir_entry((fpfs_dirent_t *)sec_buf, dir_lba, dir_secs, start, "..");
        }
        else if (s == 1)
        {
            memset(sec_buf, 0, sizeof(fpfs_dirent_t));
        }
        if (stor_write(abs_lba(start + s), 1, sec_buf))
        {
            bm_free(start, new_dir_secs);
            return -1;
        }
    }

    /* create directory entry in parent */
    fpfs_dirent_t ent;
    fpfs_make_dir_entry(&ent, start, new_dir_secs, dir_lba, name);

    /* Keep the parent entry as the commit point for a new directory. */
    return fpfs_commit_dirent(dir_lba, dir_secs, 0, 0, &ent, start, new_dir_secs);
}

/* ────────── tag operations ────────── */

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

int fpfs_tag_create(const char *tag_name)
{
    FPFS_WRITE_SCOPE();
    if (!g_fs.mounted)
    {
        return -1;
    }

    int existing = fpfs_tag_find(tag_name);
    if (existing >= 0)
    {
        return existing;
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

/* write a modified dirent back to its directory */
static int dir_update_entry(uint32_t dir_lba, uint32_t dir_secs, const fpfs_dirent_t *ent)
{
    uint32_t slot = 0;
    if (fpfs_scan_dir_slot(dir_lba, dir_secs, FPFS_SCAN_BY_NAME, ent->name, NULL, &slot) != 0)
    {
        return -1;
    }
    return fpfs_write_dirent_slot(dir_lba, dir_secs, slot, ent) ? -1 : 0;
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
    uint32_t cur_lba = dir_lba;
    uint32_t cur_secs = dir_secs;

    for (uint32_t ext_n = 0; ext_n < FPFS_MAX_DIR_EXTENTS && found < max; ext_n++)
    {
        for (uint32_t s = 0; s < cur_secs && found < max; s++)
        {
            if (fpfs_dir_read_sector(cur_lba, cur_secs, s, sec_buf))
            {
                return found;
            }

            fpfs_dirent_t *ents = (fpfs_dirent_t *)sec_buf;
            for (int i = 0; i < FPFS_DIRENTS_PER_SEC && found < max; i++)
            {
                if (!dirent_is_live(&ents[i]) ||
                    strcmp(ents[i].name, ".") == 0 ||
                    strcmp(ents[i].name, "..") == 0)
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
                    dir_size_valid(ents[i].size))
                {
                    uint32_t sub_secs = ents[i].size / FPFS_SECTOR_SIZE;
                    if (allocated_data_region(ents[i].start_lba, sub_secs))
                    {
                        found = scan_by_tag(ents[i].start_lba, sub_secs, tid, out, max, found, depth + 1);
                    }
                }
            }
        }

        uint32_t nl = 0, ns = 0;
        int nrc = fpfs_dir_next_extent(cur_lba, cur_secs, &nl, &ns);
        if (nrc <= 0)
        {
            break;
        }
        cur_lba = nl;
        cur_secs = ns;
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
            if (!(dotdot.flags & FPFS_FLAG_DIR) || !dir_size_valid(dotdot.size))
            {
                return -1;
            }

            cur_lba  = dotdot.start_lba;
            cur_secs = dotdot.size / FPFS_SECTOR_SIZE;
            if (!dir_region_ok(cur_lba, cur_secs))
            {
                return -1;
            }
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
            if (!(ent.flags & FPFS_FLAG_DIR) || !dir_size_valid(ent.size))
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
                if (!dir_size_valid(ent.size) ||
                    !dir_region_ok(ent.start_lba, ent.size / FPFS_SECTOR_SIZE))
                {
                    return -1;
                }
            }
            else
            {
                if (!allocated_data_region(ent.start_lba, file_alloc_secs(ent.size)))
                {
                    return -1;
                }
            }
            *out = ent;
            return 0;
        }
    }

    /* path resolved to a directory itself (e.g. "/" or "foo/bar/") */
    fpfs_make_dir_entry(out, cur_lba, cur_secs, 0,
                        cur_lba == g_fs.super.root_dir_lba ? "/" : ".");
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
        fpfs_make_dir_entry(parent_out, cwd_lba, cwd_secs, 0, NULL);
        *basename_out = path;
        return fpfs_name_valid(*basename_out) ? 0 : -1;
    }

    /* resolve the parent portion */
    if (last_slash == path)
    {
        /* path like "/foo" -- parent is root */
        fpfs_make_dir_entry(parent_out, g_fs.super.root_dir_lba,
                            g_fs.super.root_dir_secs, 0, NULL);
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
    FPFS_PROJECT_SCOPE(dir_lba, dir_secs);

    fpfs_dirent_t ent;
    uint32_t slot = 0;
    if (fpfs_scan_dir_slot(dir_lba, dir_secs, FPFS_SCAN_BY_NAME, name, &ent, &slot) != 0)
    {
        return -1;  /* not found or I/O error */
    }

    /* Validate the on-disk extent before using it as a bitmap index. */
    uint32_t nsecs = file_alloc_secs(ent.size);
    if (kernel_extent(ent.start_lba, nsecs) || !allocated_data_region(ent.start_lba, nsecs))
    {
        return -1;
    }

    uint32_t ext_lbas[FPFS_MAX_DIR_EXTENTS];
    uint32_t ext_secs_arr[FPFS_MAX_DIR_EXTENTS];
    uint32_t ext_cnt = 1U;
    ext_lbas[0] = ent.start_lba;
    ext_secs_arr[0] = nsecs;

    /* Refuse deleting non-empty directories to prevent orphaned files. */
    if (ent.flags & FPFS_FLAG_DIR)
    {
        if (fpfs_scan_dir_slot(ent.start_lba, nsecs, FPFS_SCAN_NON_DOT, NULL, NULL, NULL) != 1)
        {
            return -1;
        }
        uint32_t cl = ent.start_lba;
        uint32_t cs = nsecs;
        while (ext_cnt < FPFS_MAX_DIR_EXTENTS)
        {
            uint32_t nl = 0, ns = 0;
            int nrc = fpfs_dir_next_extent(cl, cs, &nl, &ns);
            if (nrc < 0)
            {
                return -1;
            }
            if (nrc == 0)
            {
                break;
            }
            if (kernel_extent(nl, ns))
            {
                return -1;
            }
            ext_lbas[ext_cnt] = nl;
            ext_secs_arr[ext_cnt] = ns;
            ext_cnt++;
            cl = nl;
            cs = ns;
        }
    }

    /* mark deleted */
    ent.flags |= FPFS_FLAG_DELETED;
    ent.flags &= ~FPFS_FLAG_VALID;
    if (fpfs_write_dirent_slot(dir_lba, dir_secs, slot, &ent))
    {
        return -1;
    }

    for (uint32_t e = 0; e < ext_cnt; e++)
    {
        bm_free(ext_lbas[e], ext_secs_arr[e]);
    }
    return flush_bitmap();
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
    FPFS_PROJECT_SCOPE(dir_lba, dir_secs);

    /* check new_name doesn't already exist */
    if (fpfs_scan_dir_slot(dir_lba, dir_secs, FPFS_SCAN_BY_NAME, new_name, NULL, NULL) != 1)
    {
        return -1;  /* target exists or directory read failure */
    }

    fpfs_dirent_t ent;
    uint32_t slot = 0;
    if (fpfs_scan_dir_slot(dir_lba, dir_secs, FPFS_SCAN_BY_NAME, old_name, &ent, &slot) != 0)
    {
        return -1;
    }

    memset(ent.name, 0, sizeof(ent.name));
    strncpy(ent.name, new_name, FPFS_NAME_LEN);
    return fpfs_write_dirent_slot(dir_lba, dir_secs, slot, &ent) ? -1 : 0;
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
    FPFS_PROJECT_SCOPE2(src_dir_lba, src_dir_secs, dst_dir_lba, dst_dir_secs);
    if (src_dir_lba == dst_dir_lba && src_dir_secs == dst_dir_secs)
    {
        return fpfs_scan_dir_slot(src_dir_lba, src_dir_secs, FPFS_SCAN_BY_NAME,
                                  name, NULL, NULL) == 0 ? 0 : -1;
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
    if (fpfs_scan_dir_slot(dst_dir_lba, dst_dir_secs, FPFS_SCAN_BY_NAME,
                           name, NULL, NULL) != 1)
    {
        return -1;
    }
    int free_rc = fpfs_find_free_slot(dst_dir_lba, dst_dir_secs, &dst_slot);
    if (free_rc < 0)
    {
        return -1;
    }
    if (free_rc == 1 && fpfs_dir_grow(dst_dir_lba, dst_dir_secs, &dst_slot) != 0)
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
        if (!dir_size_valid(journal.moved_entry.size))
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
        fpfs_sync_read_only(1);
        return -1;
    }
    if (fpfs_recover_move_journal() != 0)
    {
        fpfs_sync_read_only(1);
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
    FPFS_PROJECT_SCOPE(dir_lba, dir_secs);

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

    uint32_t old_secs = file_alloc_secs(existing.size);
    if (kernel_extent(existing.start_lba, old_secs) || !allocated_data_region(existing.start_lba, old_secs))
    {
        return -1;
    }

    /* Safe copy-on-write overwrite: allocate & write the new extent FIRST so
       disk-full or I/O error never destroys the old file or its tags. */
    uint32_t new_start = 0, need = 0;
    if (fpfs_alloc_and_write_data(data, size, &new_start, &need) != 0)
    {
        return -1;
    }

    uint32_t old_start = existing.start_lba;
    existing.start_lba = new_start;
    existing.size      = size;
    if (fpfs_commit_dirent(dir_lba, dir_secs, 1, slot, &existing, new_start, need) != 0)
    {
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
