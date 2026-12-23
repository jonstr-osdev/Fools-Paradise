/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - FPFS -- Fool's Paradise File System
/  - RedSea-inspired: contiguous allocation, bitmap free-space, flat binaries
/  - Extensions: nested directories, per-file tags (up to 16)
/
/ ON-DISK LAYOUT (all LBAs relative to partition start = disk LBA 33):
/
/   LBA  0        Superblock (512 bytes)
/   LBA  1..16    Tag table  (256 tags × 32 bytes = 8192 bytes = 16 sectors)
/   LBA  17       Allocation bitmap (1 sector → up to 4096 sectors)
/   LBA  18..21   Root directory (4 sectors = 16 entries)
/   LBA  22+      Data area
/
*//*************************************************************************************/

#ifndef FPFS_H
#define FPFS_H

#include <stdint.h>

/* ────────────────────────────────────────────────────────────────────
 * Constants
 * ──────────────────────────────────────────────────────────────────── */

#define FPFS_MAGIC              0x53465046      /* "FPFS" little-endian */
#define FPFS_VERSION            1

#define FPFS_SECTOR_SIZE        512
#define FPFS_MAX_TAGS           256             /* global tag slots */
#define FPFS_MAX_FILE_TAGS      16              /* tags per file */
#define FPFS_TAG_NAME_LEN       31              /* max tag name (+ NUL) */
#define FPFS_NAME_LEN           59              /* max filename (+ NUL) */
#define FPFS_DIRENT_SIZE        128             /* bytes per dir entry */
#define FPFS_DIRENTS_PER_SEC    (FPFS_SECTOR_SIZE / FPFS_DIRENT_SIZE) /* 4 */

/* default layout (sector offsets relative to partition start) */
#define FPFS_SUPER_LBA          0
#define FPFS_TAG_TABLE_LBA      1
#define FPFS_TAG_TABLE_SECS     16              /* 256 × 32 = 8192 bytes */
#define FPFS_BITMAP_LBA         17
#define FPFS_ROOT_DIR_LBA       18
#define FPFS_ROOT_DIR_SECS      4               /* 16 initial entries */
#define FPFS_DATA_LBA           22

/* disk absolute: partition starts after MBR + stage2 */
#define FPFS_PARTITION_LBA      33


/* ────────────────────────────────────────────────────────────────────
 * Superblock -- first sector of the FPFS partition
 * ──────────────────────────────────────────────────────────────────── */

typedef struct __attribute__((packed)) {
    uint32_t  magic;             /*  0: 'FPFS' */
    uint32_t  version;           /*  4: format version */
    uint32_t  total_sectors;     /*  8: total sectors in partition */
    uint16_t  sector_size;       /* 12: 512 */
    uint16_t  max_tags;          /* 14: 256 */
    uint32_t  tag_table_lba;     /* 16: sector offset of tag table */
    uint32_t  tag_table_secs;    /* 20 */
    uint32_t  bitmap_lba;        /* 24: allocation bitmap */
    uint32_t  bitmap_secs;       /* 28 */
    uint32_t  root_dir_lba;      /* 32: root directory */
    uint32_t  root_dir_secs;     /* 36 */
    uint32_t  data_lba;          /* 40: first data sector */
    uint32_t  data_secs;         /* 44: total data sectors */
    uint32_t  kernel_lba;        /* 48: kernel file start (partition-relative) */
    uint32_t  kernel_size;       /* 52: kernel size in bytes */
    char      label[32];         /* 56: volume label */
    uint8_t   reserved[512-88];  /* 88: pad to 512 */
} fpfs_super_t;

_Static_assert(sizeof(fpfs_super_t) == 512, "superblock must be 512 bytes");


/* ────────────────────────────────────────────────────────────────────
 * Tag table entry -- 32 bytes each, 256 entries
 * ──────────────────────────────────────────────────────────────────── */

typedef struct __attribute__((packed)) {
    uint8_t   in_use;            /* 0 = free, 1 = in use */
    char      name[FPFS_TAG_NAME_LEN];  /* null-terminated */
} fpfs_tag_t;

_Static_assert(sizeof(fpfs_tag_t) == 32, "tag entry must be 32 bytes");


/* ────────────────────────────────────────────────────────────────────
 * Directory entry -- 128 bytes each, 4 per sector
 * ──────────────────────────────────────────────────────────────────── */

/* flags */
#define FPFS_FLAG_VALID         0x01
#define FPFS_FLAG_DIR           0x02
#define FPFS_FLAG_EXT_HDR       0x40
#define FPFS_FLAG_DELETED       0x80

/* Chained directory growth */
#define FPFS_DIR_EXT_SECS       4
#define FPFS_MAX_DIR_EXTENTS    64

typedef struct __attribute__((packed)) {
    uint8_t   flags;                        /*   0: FPFS_FLAG_* */
    uint8_t   tag_count;                    /*   1: 0..16 */
    uint8_t   tags[FPFS_MAX_FILE_TAGS];     /*  2: tag indices (0=none, 1-255=tag ID) */
    uint16_t  reserved1;                    /*  18: alignment padding */
    uint32_t  start_lba;                    /*  20: first data sector (partition-relative) */
    uint32_t  size;                         /*  24: bytes (file) or byte size (directory) */
    uint32_t  created;                      /*  28: seconds since boot or RTC stamp */
    uint32_t  modified;                     /*  32: seconds since boot or RTC stamp */
    char      name[60];                     /*  36: null-terminated filename */
    uint32_t  parent_lba;                   /*  96: parent directory start LBA */
    uint8_t   reserved2[28];                /* 100: future use */
} fpfs_dirent_t;

_Static_assert(sizeof(fpfs_dirent_t) == 128, "dirent must be 128 bytes");


/* ────────────────────────────────────────────────────────────────────
 * Runtime state (in-memory)
 * ──────────────────────────────────────────────────────────────────── */

typedef struct {
    fpfs_super_t  super;                        /* cached superblock */
    fpfs_tag_t    tags[FPFS_MAX_TAGS];          /* cached tag table */
    uint8_t      *bitmap;                       /* dynamically allocated alloc bitmap */
    uint32_t      bitmap_size;                  /* bitmap size in bytes */
    uint32_t      part_lba;                     /* absolute disk LBA of partition */
    int           mounted;                      /* 1 if mounted */
    int           read_only;                    /* writes require an explicit rw */
    int           journal_pending;              /* unresolved metadata transaction */
    int           tx_depth;                     /* nested fpfs_tx_begin depth */
    int           tx_bitmap_dirty;              /* deferred bitmap flush pending */
    int           tx_used_scope;                /* tx touched project-scoped dir */
    struct task  *tx_owner;                     /* task owning active tx */
} fpfs_state_t;


/* ────────────────────────────────────────────────────────────────────
 * API
 * ──────────────────────────────────────────────────────────────────── */

/* init & mount */
/* FPFS mutators may yield inside a storage driver. Nested operations by
 * the same task share ownership. Other writers fail before touching disk. */
struct task;
int fpfs_writer_enter(void);
void fpfs_writer_leave(int *outer);
void fpfs_writer_abandon(struct task *owner);
#define FPFS_WRITE_SCOPE() \
    int fpfs_guard __attribute__((cleanup(fpfs_writer_leave))) = fpfs_writer_enter(); \
    if (!fpfs_guard) { return -1; }

void fpfs_media_removed(void);
uint32_t fpfs_mount_generation(void);
int  fpfs_init(void);                           /* mount partition at LBA 33 */
int  fpfs_select_storage(int index);            /* select and mount, rolling back on failure */
int  fpfs_set_read_only(int read_only);
int  fpfs_is_read_only(void);
int  fpfs_tx_begin(void);
int  fpfs_tx_commit(void);
int  fpfs_project_scope_enter(const char *dir_path);
void fpfs_project_scope_leave(void);

/* file operations */
int  fpfs_readdir(uint32_t dir_lba, uint32_t dir_secs, fpfs_dirent_t *out, int max_entries);
int  fpfs_find(uint32_t dir_lba, uint32_t dir_secs, const char *name, fpfs_dirent_t *out);
/* fpfs_find: 0 found, 1 not found, -1 invalid input or I/O error */
int  fpfs_read(const fpfs_dirent_t *ent, void *buf, uint32_t max_bytes);
int  fpfs_create(uint32_t dir_lba, uint32_t dir_secs, const char *name, const void *data, uint32_t size);
int fpfs_save_active(void);
int fpfs_save_path_if(const char *path, const void *data, uint32_t size,
                      uint32_t generation, uint32_t expected_lba);
int fpfs_save(uint32_t dir_lba, uint32_t dir_secs, const char *name,
              const void *data, uint32_t size, uint32_t generation);
int  fpfs_write(uint32_t dir_lba, uint32_t dir_secs, const char *name, const void *data, uint32_t size);
int  fpfs_write_at(const fpfs_dirent_t *ent, uint32_t offset, const void *data, uint32_t size);
int  fpfs_mkdir(uint32_t dir_lba, uint32_t dir_secs, const char *name);
int  fpfs_delete(uint32_t dir_lba, uint32_t dir_secs, const char *name);
int  fpfs_rename(uint32_t dir_lba, uint32_t dir_secs, const char *old_name, const char *new_name);
int  fpfs_move(uint32_t src_dir_lba, uint32_t src_dir_secs, uint32_t dst_dir_lba, uint32_t dst_dir_secs, const char *name);

/* path resolution */
int  fpfs_resolve_path(const char *path, uint32_t cwd_lba, uint32_t cwd_secs, fpfs_dirent_t *out);
int  fpfs_resolve_parent(const char *path, uint32_t cwd_lba, uint32_t cwd_secs, fpfs_dirent_t *parent_out, const char **basename_out);

/* tag operations */
int  fpfs_tag_create(const char *tag_name);     /* returns tag ID (1-255), or -1 */
int  fpfs_tag_find(const char *tag_name);       /* returns tag ID, or -1 */
int  fpfs_tag_set(fpfs_dirent_t *ent, uint32_t dir_lba, uint32_t dir_secs, const char *tag_name);
int  fpfs_tag_unset(fpfs_dirent_t *ent, uint32_t dir_lba, uint32_t dir_secs, const char *tag_name);
int  fpfs_find_by_tag(const char *tag_name, fpfs_dirent_t *out, int max_results);

/* utility */
const fpfs_super_t *fpfs_get_super(void);
const fpfs_tag_t   *fpfs_get_tags(void);

#endif /* FPFS_H */
