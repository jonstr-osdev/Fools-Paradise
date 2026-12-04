/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - FPFS -- Fool's Paradise File System driver
/  - Reads/writes via storage abstraction layer (ATA PIO or AHCI)
/
*//*************************************************************************************/

#include "fpfs.h"
#include "../drivers/ata.h"
#include "../stdlib/string.h"
#include "../stdlib/stdlib.h"
#include "../dbg.h"

#define FPFS_MAX_RECURSE_DEPTH  16  /* limit scan_by_tag recursion depth */

/* storage indirection -- routes through storage_get_ops() */
static inline int stor_read(uint32_t lba, uint8_t count, void *buf)
{
    return storage_get_ops()->read_sectors(lba, count, buf);
}

static inline int stor_write(uint32_t lba, uint8_t count, const void *buf)
{
    return storage_get_ops()->write_sectors(lba, count, buf);
}

/* ────────── runtime state (singleton) ────────── */

static fpfs_state_t g_fs;

/* ────────── helpers ────────── */

/* convert partition-relative LBA to absolute disk LBA */
static inline uint32_t abs_lba(uint32_t rel)
{
    return g_fs.part_lba + rel;
}

/* round up: how many sectors for 'bytes' bytes */
static inline uint32_t sectors_for(uint32_t bytes)
{
    return (bytes + FPFS_SECTOR_SIZE - 1) / FPFS_SECTOR_SIZE;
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

/* find 'count' contiguous free sectors in the data area. returns first LBA or 0 */
static uint32_t bm_alloc_contig(uint32_t count)
{
    uint32_t data_start = g_fs.super.data_lba;
    uint32_t data_end   = g_fs.super.data_lba + g_fs.super.data_secs;
    uint32_t run = 0, start = data_start;

    for (uint32_t s = data_start; s < data_end; s++) 
    {
        if (!bm_test(s)) 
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
    g_fs.part_lba = FPFS_PARTITION_LBA;
    g_fs.mounted  = 0;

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

    /* validate tag table sector count fits in uint8_t (ATA PIO count register) */
    if (g_fs.super.tag_table_secs > 255)
    {
        dbg_serial("FPFS: tag table too large for ATA PIO\r\n");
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
    g_fs.bitmap = (uint8_t *)malloc(g_fs.bitmap_size);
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
                free(g_fs.bitmap);
                g_fs.bitmap = 0;
                return -1;
            }
            lba  += chunk;
            p    += chunk * FPFS_SECTOR_SIZE;
            secs -= chunk;
        }
    }

    g_fs.mounted = 1;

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

/* ────────── directory operations ────────── */

/* read all valid entries from a directory region. returns count found */
int fpfs_readdir(uint32_t dir_lba, uint32_t dir_secs, fpfs_dirent_t *out, int max_entries)
{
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

/* find a named entry in a directory. returns 0 if found, -1 otherwise */
int fpfs_find(uint32_t dir_lba, uint32_t dir_secs,
              const char *name, fpfs_dirent_t *out)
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
            if ((ents[i].flags & FPFS_FLAG_VALID) && !(ents[i].flags & FPFS_FLAG_DELETED) && strcmp(ents[i].name, name) == 0) 
            {
                *out = ents[i];
                return 0;
            }
        }
    }
    return -1;
}

/* ────────── file read ────────── */

int fpfs_read(const fpfs_dirent_t *ent, void *buf, uint32_t max_bytes)
{
    uint32_t to_read = ent->size;
    if (to_read > max_bytes) 
    {
        to_read = max_bytes;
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
                return stor_write(abs_lba(dir_lba + s), 1, sec_buf);
            }
        }
    }

    return -1;  /* directory full */
}

int fpfs_create(uint32_t dir_lba, uint32_t dir_secs, const char *name, const void *data, uint32_t size)
{
    if (!g_fs.mounted) 
    {
        return -1;
    }

    /* check duplicate */
    fpfs_dirent_t tmp;
    if (fpfs_find(dir_lba, dir_secs, name, &tmp) == 0)
    {
        return -1;  /* already exists */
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

    /* write file data */
    const uint8_t *src = (const uint8_t *)data;
    uint32_t full = size / FPFS_SECTOR_SIZE;
    uint32_t rem  = size % FPFS_SECTOR_SIZE;

    for (uint32_t s = 0; s < full; s++) 
    {
        if (stor_write(abs_lba(start + s), 1, src + s * FPFS_SECTOR_SIZE))
        {
            bm_free(start, need);
            return -1;
        }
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

    if (dir_add_entry(dir_lba, dir_secs, &ent)) 
    {
        bm_free(start, need);
        return -1;
    }

    flush_bitmap();
    return 0;
}

/* ────────── mkdir ────────── */

int fpfs_mkdir(uint32_t dir_lba, uint32_t dir_secs, const char *name)
{
    if (!g_fs.mounted)
    {
        return -1;
    }

    fpfs_dirent_t tmp;
    if (fpfs_find(dir_lba, dir_secs, name, &tmp) == 0)
    {
        return -1;  /* already exists */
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

    if (dir_add_entry(dir_lba, dir_secs, &ent)) 
    {
        bm_free(start, new_dir_secs);
        return -1;
    }

    flush_bitmap();
    return 0;
}

/* ────────── tag operations ────────── */

int fpfs_tag_create(const char *tag_name)
{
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
            flush_tags();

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
            if ((ents[i].flags & FPFS_FLAG_DIR) && found < max) 
            {
                uint32_t sub_secs = ents[i].size / FPFS_SECTOR_SIZE;
                if (sub_secs == 0) sub_secs = FPFS_ROOT_DIR_SECS;
                found = scan_by_tag(ents[i].start_lba, sub_secs, tid, out, max, found, depth + 1);
            }
        }
    }
    return found;
}

int fpfs_find_by_tag(const char *tag_name, fpfs_dirent_t *out, int max_results)
{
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
    if (!g_fs.mounted || !path)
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
        char comp[60];
        int ci = 0;
        while (*path && *path != '/' && ci < 59)
        {
            comp[ci++] = *path++;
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
            if (fpfs_find(cur_lba, cur_secs, "..", &dotdot) < 0)
            {
                return -1;  /* no '..' entry -- can't navigate up */
            }

            cur_lba  = dotdot.start_lba;
            cur_secs = dotdot.size / FPFS_SECTOR_SIZE;
            if (cur_secs == 0)
            {
                cur_secs = FPFS_ROOT_DIR_SECS;
            }
            continue;
        }

        /* normal component: look up in current dir */
        fpfs_dirent_t ent;
        if (fpfs_find(cur_lba, cur_secs, comp, &ent) < 0)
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
            if (!(ent.flags & FPFS_FLAG_DIR))
            {
                return -1;
            }
            cur_lba  = ent.start_lba;
            cur_secs = ent.size / FPFS_SECTOR_SIZE;
            if (cur_secs == 0)
            {
                cur_secs = FPFS_ROOT_DIR_SECS;
            }
        }
        else
        {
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
    if (!path || !*path)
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
        return 0;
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
        return 0;
    }

    /* build parent path */
    char parent_path[256];
    int plen = (int)(last_slash - path);
    if (plen >= 256)
    {
        plen = 255;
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
    return 0;
}

/* ────────── delete ────────── */

int fpfs_delete(uint32_t dir_lba, uint32_t dir_secs, const char *name)
{
    if (!g_fs.mounted)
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
                /* free data sectors */
                uint32_t nsecs = sectors_for(ents[i].size);
                if (nsecs == 0)
                {
                    nsecs = 1;
                }
                bm_free(ents[i].start_lba, nsecs);

                /* mark deleted */
                ents[i].flags |= FPFS_FLAG_DELETED;
                ents[i].flags &= ~FPFS_FLAG_VALID;

                if (stor_write(abs_lba(dir_lba + s), 1, sec_buf))
                {
                    return -1;
                }

                flush_bitmap();
                return 0;
            }
        }
    }
    return -1;  /* not found */
}

/* ────────── rename ────────── */

int fpfs_rename(uint32_t dir_lba, uint32_t dir_secs, const char *old_name, const char *new_name)
{
    if (!g_fs.mounted)
    {
        return -1;
    }

    /* check new_name doesn't already exist */
    fpfs_dirent_t tmp;
    if (fpfs_find(dir_lba, dir_secs, new_name, &tmp) == 0)
    {
        return -1;  /* target name exists */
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
    if (!g_fs.mounted)
    {
        return -1;
    }

    /* find entry in source dir */
    fpfs_dirent_t ent;
    if (fpfs_find(src_dir_lba, src_dir_secs, name, &ent) < 0)
    {
        return -1;
    }

    /* check target dir doesn't already have this name */
    fpfs_dirent_t tmp;
    if (fpfs_find(dst_dir_lba, dst_dir_secs, name, &tmp) == 0)
    {
        return -1;
    }

    /* update parent_lba to new dir */
    ent.parent_lba = dst_dir_lba;

    /* add to destination */
    if (dir_add_entry(dst_dir_lba, dst_dir_secs, &ent))
    {
        return -1;
    }

    /* remove from source (mark deleted) */
    uint8_t sec_buf[FPFS_SECTOR_SIZE];
    for (uint32_t s = 0; s < src_dir_secs; s++)
    {
        if (stor_read(abs_lba(src_dir_lba + s), 1, sec_buf))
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
                ents[i].flags |= FPFS_FLAG_DELETED;
                ents[i].flags &= ~FPFS_FLAG_VALID;
                return stor_write(abs_lba(src_dir_lba + s), 1, sec_buf);
            }
        }
    }
    return -1;
}

/* ────────── write (create or overwrite) ────────── */

int fpfs_write(uint32_t dir_lba, uint32_t dir_secs, const char *name,
               const void *data, uint32_t size)
{
    if (!g_fs.mounted)
    {
        return -1;
    }

    /* if file exists, delete it first then recreate */
    fpfs_dirent_t existing;
    if (fpfs_find(dir_lba, dir_secs, name, &existing) == 0)
    {
        if (existing.flags & FPFS_FLAG_DIR)
        {
            return -1;  /* can't overwrite a directory */
        }
        fpfs_delete(dir_lba, dir_secs, name);
    }

    return fpfs_create(dir_lba, dir_secs, name, data, size);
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
