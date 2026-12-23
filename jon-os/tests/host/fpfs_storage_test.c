#include <stdint.h>
#include <stddef.h>
#include "../../kernel/fs/fpfs.h"
#include "../../kernel/drivers/ata.h"
#include "../../kernel/drivers/usb_msc_bot.h"
#include "../../kernel/video/color.h"

#define TEST_DISK_SECTORS 8192U
#define TEST_PARTITION_LBA FPFS_PARTITION_LBA
#define TEST_PARTITION_SECTORS 4096U

static uint8_t disk[TEST_DISK_SECTORS * FPFS_SECTOR_SIZE];
static uint64_t fake_capacity = TEST_DISK_SECTORS;
static uint32_t read_calls;
static uint32_t write_calls;
static uint8_t observed_counts[8];
static uint32_t observed_count_len;
static uint32_t fail_read_lba = 0xFFFFFFFFU;
static uint32_t fail_read_count;
static uint32_t fail_commit_lba = 0xFFFFFFFFU;
static uint32_t fail_commit_count;
static uint32_t out_of_bounds_reads;

static int check_result(int condition, int line)
{
    return condition ? 0 : line;
}

#define CHECK(c) do { int _r = check_result((c), __LINE__); if (_r) return _r; } while (0)

static int fake_read(uint32_t lba, uint8_t count, void *buf)
{
    read_calls++;
    if (observed_count_len < sizeof(observed_counts))
    {
        observed_counts[observed_count_len++] = count;
    }
    if (count == 0 || (uint64_t)lba + count > TEST_DISK_SECTORS)
    {
        out_of_bounds_reads++;
        return -1;
    }
    if (lba == fail_read_lba && fail_read_count)
    {
        fail_read_count--;
        return -1;
    }
    __builtin_memcpy(buf, &disk[(uint64_t)lba * FPFS_SECTOR_SIZE],
                     (uint32_t)count * FPFS_SECTOR_SIZE);
    return 0;
}

static int fake_write(uint32_t lba, uint8_t count, const void *buf)
{
    write_calls++;
    if (observed_count_len < sizeof(observed_counts))
    {
        observed_counts[observed_count_len++] = count;
    }
    if (count == 0 || (uint64_t)lba + count > TEST_DISK_SECTORS)
    {
        return -1;
    }
    __builtin_memcpy(&disk[(uint64_t)lba * FPFS_SECTOR_SIZE], buf,
                     (uint32_t)count * FPFS_SECTOR_SIZE);
    if (lba == fail_commit_lba && fail_commit_count)
    {
        fail_commit_count--;
        return -1; /* emulate a device error reported after the sector committed */
    }
    return 0;
}

static uint64_t fake_sector_count(void)
{
    return fake_capacity;
}

static const storage_ops_t fake_ops = {
    .read_sectors = fake_read,
    .write_sectors = fake_write,
    .sector_count = fake_sector_count,
};

/* Quiet kernel diagnostics for this host-side backend test. */
#define DBG_H
#define dbg_serial(s) ((void)(s))
#define dbg_hex32(v) ((void)(v))
#define dbg_printf(...) ((void)0)
#define IO_H
static inline uint8_t inb(uint16_t port)
{
    (void)port;
    return 0;
}
static inline void outb(uint16_t port, uint8_t value)
{
    (void)port;
    (void)value;
}
#include "../../kernel/fs/fpfs.c"
#include "../../kernel/drivers/ata.c"

void cprintf(color_t fg, const char *fmt, ...)
{
    (void)fg;
    (void)fmt;
}

unsigned long pit_get_uptime_ms(void)
{
    return 0;
}

void serial_putchar(char c)
{
    (void)c;
}

static task_t editor;
static task_t *running;
task_t *task_current(void)
{
    return running;
}

task_t *task_get_root(void)
{
    return (0);
}

heap_t *task_get_heap(task_t *t)
{
    return t ? &t->heap : (0);
}

void *heap_alloc(heap_t *h, size_t nbytes)
{
    if (!h || nbytes == 0)
    {
        return (0);
    }
    return malloc(nbytes);
}

void heap_free(heap_t *h, void *ptr)
{
    if (!h || !ptr)
    {
        return;
    }
    free(ptr);
}

void yield_lock_acquire(yield_lock_t *l)
{
    if (l)
    {
        l->busy = 1;
    }
}

void yield_lock_release(yield_lock_t *l)
{
    if (l)
    {
        l->busy = 0;
    }
}

static void set_u32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static int setup_disk(void)
{
    __builtin_memset(disk, 0, sizeof(disk));

    disk[510] = 0x55;
    disk[511] = 0xAA;
    set_u32(&disk[446 + 8], TEST_PARTITION_LBA);
    set_u32(&disk[446 + 12], TEST_PARTITION_SECTORS);

    fpfs_super_t *super = (fpfs_super_t *)&disk[TEST_PARTITION_LBA * FPFS_SECTOR_SIZE];
    super->magic = FPFS_MAGIC;
    super->version = FPFS_VERSION;
    super->total_sectors = TEST_PARTITION_SECTORS;
    super->sector_size = FPFS_SECTOR_SIZE;
    super->max_tags = FPFS_MAX_TAGS;
    super->tag_table_lba = FPFS_TAG_TABLE_LBA;
    super->tag_table_secs = FPFS_TAG_TABLE_SECS;
    super->bitmap_lba = FPFS_BITMAP_LBA;
    super->bitmap_secs = 1;
    super->root_dir_lba = FPFS_ROOT_DIR_LBA;
    super->root_dir_secs = FPFS_ROOT_DIR_SECS;
    super->data_lba = FPFS_DATA_LBA;
    super->data_secs = TEST_PARTITION_SECTORS - FPFS_DATA_LBA;
    super->kernel_lba = FPFS_DATA_LBA;
    super->kernel_size = FPFS_SECTOR_SIZE;

    uint8_t *bitmap = &disk[(TEST_PARTITION_LBA + FPFS_BITMAP_LBA) * FPFS_SECTOR_SIZE];
    for (uint32_t sec = 0; sec <= FPFS_DATA_LBA; sec++)
    {
        bitmap[sec / 8] |= (uint8_t)(1U << (sec % 8));
    }

    fpfs_dirent_t *root = (fpfs_dirent_t *)&disk[
        (TEST_PARTITION_LBA + FPFS_ROOT_DIR_LBA) * FPFS_SECTOR_SIZE];
    root[0].flags = FPFS_FLAG_VALID;
    root[0].start_lba = FPFS_DATA_LBA;
    root[0].size = FPFS_SECTOR_SIZE;
    __builtin_memcpy(root[0].name, "kernel.bin", 11);
    return 0;
}

static int test_zero_count_wrapper(void)
{
    static uint8_t buffer[256 * FPFS_SECTOR_SIZE];
    write_calls = 0;
    observed_count_len = 0;
    storage_set_ops(&fake_ops);
    storage_set_write_window(100, 512);
    storage_set_read_only(0);

    CHECK(storage_write_sectors(100, 0, buffer) == 0);
    CHECK(write_calls == 2);
    CHECK(observed_count_len == 2);
    CHECK(observed_counts[0] == 255 && observed_counts[1] == 1);

    read_calls = 0;
    observed_count_len = 0;
    CHECK(storage_read_sectors(100, 0, buffer) == 0);
    CHECK(read_calls == 2);
    CHECK(observed_counts[0] == 255 && observed_counts[1] == 1);

    write_calls = 0;
    CHECK(storage_write_sectors(99, 1, buffer) != 0);
    CHECK(write_calls == 0);
    storage_set_read_only(1);
    CHECK(storage_write_sectors(100, 1, buffer) != 0);
    CHECK(write_calls == 0);
    storage_set_write_window(0, 0);
    return 0;
}

int main(void)
{
    msc_csw_t csw = { .signature = MSC_CSW_SIGNATURE, .tag = 7 };
    CHECK(msc_valid_csw(&csw, 7, true, 0));
    CHECK(!msc_valid_csw(&csw, 7, true, 1));
    CHECK(!msc_valid_csw(&csw, 7, false, 0));
    CHECK(!msc_valid_csw(&csw, 8, true, 0));
    CHECK(!msc_data_complete(0x28, true, 512, 1, 0, 0));
    CHECK(!msc_data_complete(0x2A, false, 512, 0, 1, 0));
    uint8_t sense[18] = {0x72};
    CHECK(msc_data_complete(3, true, 18, 10, 10, sense));
    CHECK(!msc_data_complete(3, true, 18, 11, 11, sense));
    uint16_t identify[256] = {0};
    identify[49] = 1U << 9;
    identify[60] = 0x5678;
    identify[61] = 0x1234;
    CHECK(ata_identify_sector_count(identify) == 0x12345678ULL);
    identify[83] = 1U << 10;
    identify[100] = 0xCDEF;
    identify[101] = 0x89AB;
    identify[102] = 0x4567;
    identify[103] = 0x0123;
    CHECK(ata_identify_sector_count(identify) == 0x0123456789ABCDEFULL);
    CHECK(test_zero_count_wrapper() == 0);

    CHECK(setup_disk() == 0);
    fake_capacity = TEST_DISK_SECTORS;
    storage_set_ops(&fake_ops);
    CHECK(fpfs_init() == 0);
    CHECK(fpfs_is_read_only());
    CHECK(fpfs_set_read_only(0) == 0);

    uint32_t root_lba = FPFS_ROOT_DIR_LBA;
    uint32_t root_secs = FPFS_ROOT_DIR_SECS;
    uint32_t abs_root_lba = TEST_PARTITION_LBA + root_lba;
    CHECK(fpfs_create(root_lba, root_secs, "kernel.bin", 0, 0) != 0);

    fpfs_dirent_t boot;
    CHECK(fpfs_find(root_lba, root_secs, "kernel.bin", &boot) == 0);
    CHECK(fpfs_write(root_lba, root_secs, "kernel.bin", "bad", 3) != 0);
    CHECK(fpfs_write_at(&boot, 0, "bad", 3) != 0);
    CHECK(fpfs_rename(root_lba, root_secs, "kernel.bin", "new") != 0);
    CHECK(fpfs_delete(root_lba, root_secs, "kernel.bin") != 0);
    CHECK(fpfs_move(root_lba, root_secs, root_lba, root_secs, "kernel.bin") != 0);
    running = &editor;
    uint32_t gen = fpfs_mount_generation();
    CHECK(fpfs_set_read_only(1) == 0);
    CHECK(fpfs_save(root_lba, root_secs, "kernel.bin", "bad", 3, gen) != 0);
    int outer = fpfs_writer_enter();
    CHECK(outer == 1);
    static task_t rival;
    running = &rival;
    CHECK(fpfs_save(root_lba, root_secs, "edited", "rival", 5, gen) != 0);
    CHECK(fpfs_set_read_only(0) != 0 && !rival.save_mount);
    running = &editor;
    CHECK(fpfs_save(root_lba, root_secs, "edited", "abc", 3, gen) == 0);
    running = &rival;
    CHECK(!fpfs_writer_enter());
    running = &editor;
    fpfs_writer_leave(&outer);
    CHECK(fpfs_is_read_only() && storage_is_read_only() && !fpfs_save_active());
    fpfs_dirent_t original;
    CHECK(fpfs_find(root_lba, root_secs, "edited", &original) == 0);
    CHECK(fpfs_save_path_if("/edited", "x", 1, gen, 0) != 0);
    CHECK(fpfs_save_path_if("/edited", "x", 1, gen, original.start_lba) == 0);
    CHECK(fpfs_save_path_if("/edited", "y", 1, gen, original.start_lba) != 0);
    CHECK(fpfs_save(root_lba, root_secs, "edited", "bad", 3, gen - 1) != 0);
    fpfs_dir_cache_invalidate_all();
    fail_read_lba = abs_root_lba;
    fail_read_count = 1;
    CHECK(fpfs_save(root_lba, root_secs, "edited", "bad", 3, gen) != 0);
    CHECK(fpfs_is_read_only() && storage_is_read_only() && !editor.save_mount);
    CHECK(fpfs_set_read_only(0) == 0);
    CHECK(fpfs_save(root_lba, root_secs, "edited", "new", 3, gen) == 0);
    CHECK(!fpfs_is_read_only() && !storage_is_read_only());
    CHECK(fpfs_delete(root_lba, root_secs, "edited") == 0);
    running = (0);

    static uint8_t snapshot[65536];
    fpfs_dirent_t log_entry;
    CHECK(fpfs_create(root_lba, root_secs, "snapshot", snapshot, sizeof(snapshot)) == 0);
    CHECK(fpfs_find(root_lba, root_secs, "snapshot", &log_entry) == 0);
    observed_count_len = 0;
    CHECK(fpfs_write_at(&log_entry, 0, snapshot, sizeof(snapshot)) == 0);
    CHECK(observed_count_len == 1 && observed_counts[0] == 128);
    CHECK(fpfs_delete(root_lba, root_secs, "snapshot") == 0);
    uint32_t writes_before = write_calls;
    fpfs_dir_cache_invalidate_all();
    fail_read_lba = abs_root_lba;
    fail_read_count = 1;
    CHECK(fpfs_create(root_lba, root_secs, "probe", 0, 0) != 0);
    CHECK(write_calls == writes_before);
    CHECK(fpfs_find(root_lba, root_secs, "missing", &(fpfs_dirent_t){0}) == 1);

    uint8_t payload[8] = "x";
    fail_commit_lba = abs_root_lba;
    fail_commit_count = 1;
    CHECK(fpfs_create(root_lba, root_secs, "uncertain", payload, 1) != 0);
    fpfs_dirent_t ent;
    CHECK(fpfs_find(root_lba, root_secs, "uncertain", &ent) == 0);
    uint8_t *bitmap = &disk[(TEST_PARTITION_LBA + FPFS_BITMAP_LBA) * FPFS_SECTOR_SIZE];
    CHECK(bitmap[ent.start_lba / 8] & (1U << (ent.start_lba % 8)));
    CHECK(fpfs_create(root_lba, root_secs, "after_uncertain", payload, 1) == 0);
    fpfs_dirent_t after;
    CHECK(fpfs_find(root_lba, root_secs, "after_uncertain", &after) == 0);
    CHECK(after.start_lba != ent.start_lba);

    fail_commit_lba = abs_root_lba;
    fail_commit_count = 1;
    CHECK(fpfs_mkdir(root_lba, root_secs, "uncertain_dir") != 0);
    fpfs_dirent_t uncertain_dir;
    CHECK(fpfs_find(root_lba, root_secs, "uncertain_dir", &uncertain_dir) == 0);
    CHECK(bitmap[uncertain_dir.start_lba / 8] & (1U << (uncertain_dir.start_lba % 8)));

    CHECK(fpfs_create(root_lba, root_secs, "outside", payload, 1) == 0);
    fpfs_dirent_t outside;
    CHECK(fpfs_find(root_lba, root_secs, "outside", &outside) == 0);
    CHECK(fpfs_find(outside.start_lba, 1, "outside", &ent) == -1);
    fpfs_dirent_t corrupt = outside;
    corrupt.start_lba = TEST_PARTITION_SECTORS + 1;
    uint32_t reads_before = read_calls;
    CHECK(fpfs_read(&corrupt, payload, sizeof(payload)) < 0);
    CHECK(read_calls == reads_before);
    CHECK(fpfs_create(root_lba, root_secs,
                      "name-that-is-longer-than-fpfs-allows-and-must-not-be-silently-truncated",
                      payload, 1) != 0);
    CHECK(fpfs_delete(root_lba, root_secs, "..") != 0);

    fpfs_dirent_t *root = (fpfs_dirent_t *)&disk[abs_root_lba * FPFS_SECTOR_SIZE];
    for (uint32_t i = 0; i < root_secs * FPFS_DIRENTS_PER_SEC; i++)
    {
        if ((root[i].flags & FPFS_FLAG_VALID) && strcmp(root[i].name, "outside") == 0)
        {
            root[i].start_lba = TEST_PARTITION_SECTORS + 1;
            break;
        }
    }
    fpfs_dir_cache_invalidate_all();
    CHECK(fpfs_resolve_path("outside", root_lba, root_secs, &corrupt) != 0);
    CHECK(fpfs_resolve_path("outside-name-with-more-than-fifty-nine-characters-which-would-truncate",
                            root_lba, root_secs, &corrupt) != 0);

    char long_dir_name[FPFS_NAME_LEN + 1];
    __builtin_memset(long_dir_name, 'd', FPFS_NAME_LEN);
    long_dir_name[FPFS_NAME_LEN] = '\0';
    CHECK(fpfs_mkdir(root_lba, root_secs, long_dir_name) == 0);
    fpfs_dirent_t long_dir;
    CHECK(fpfs_find(root_lba, root_secs, long_dir_name, &long_dir) == 0);
    CHECK(fpfs_create(long_dir.start_lba, long_dir.size / FPFS_SECTOR_SIZE,
                      "x", payload, 1) == 0);
    char joined_long_component[FPFS_NAME_LEN + 2];
    __builtin_memcpy(joined_long_component, long_dir_name, FPFS_NAME_LEN);
    joined_long_component[FPFS_NAME_LEN] = 'x';
    joined_long_component[FPFS_NAME_LEN + 1] = '\0';
    CHECK(fpfs_resolve_path(joined_long_component, root_lba, root_secs, &corrupt) != 0);

    CHECK(fpfs_mkdir(root_lba, root_secs, "source") == 0);
    fpfs_dirent_t source;
    CHECK(fpfs_find(root_lba, root_secs, "source", &source) == 0);
    uint32_t source_secs = source.size / FPFS_SECTOR_SIZE;
    CHECK(fpfs_mkdir(source.start_lba, source_secs, "child") == 0);
    fpfs_dirent_t child;
    CHECK(fpfs_find(source.start_lba, source_secs, "child", &child) == 0);
    CHECK(fpfs_delete(child.start_lba, child.size / FPFS_SECTOR_SIZE, "..") != 0);
    CHECK(bitmap[source.start_lba / 8] & (1U << (source.start_lba % 8)));
    CHECK(fpfs_create(source.start_lba, source_secs, "move_crash", payload, 1) == 0);
    uint32_t destination_slot = 0;
    CHECK(fpfs_find_free_slot(root_lba, root_secs, &destination_slot) == 0);
    fail_commit_lba = abs_root_lba + destination_slot / FPFS_DIRENTS_PER_SEC;
    fail_commit_count = 1;
    CHECK(fpfs_move(source.start_lba, source_secs, root_lba, root_secs,
                    "move_crash") != 0);
    CHECK(fpfs_is_read_only());

    fake_capacity = TEST_DISK_SECTORS;
    CHECK(fpfs_init() == 0);
    CHECK(fpfs_is_read_only());
    CHECK(fpfs_set_read_only(0) == 0);
    CHECK(fpfs_find(root_lba, root_secs, "move_crash", &ent) == 0);
    CHECK(fpfs_find(source.start_lba, source_secs, "move_crash", &ent) == 1);

    /* Phase 2 checks: refuse deleting non-empty dir; safe tag-preserving overwrite */
    CHECK(fpfs_delete(root_lba, root_secs, "source") != 0);
    CHECK(fpfs_find(root_lba, root_secs, "source", &ent) == 0);
    int tag_id = fpfs_tag_create("keep");
    CHECK(tag_id >= 0);
    CHECK(fpfs_find(root_lba, root_secs, "move_crash", &ent) == 0);
    CHECK(fpfs_tag_set(&ent, root_lba, root_secs, "keep") == 0);
    uint8_t updated[16] = "hello_updated!";
    CHECK(fpfs_write(root_lba, root_secs, "move_crash", updated, 14) == 0);
    CHECK(fpfs_find(root_lba, root_secs, "move_crash", &ent) == 0);
    CHECK(ent.size == 14 && ent.tag_count == 1 && ent.tags[0] == (uint8_t)tag_id);
    uint8_t readback[16] = {0};
    CHECK(fpfs_read(&ent, readback, sizeof(readback)) == 14);
    CHECK(__builtin_memcmp(readback, updated, 14) == 0);

    /* Stage 1B checks: growable chained directory extents, batched tx, project write scope */
    CHECK(fpfs_mkdir(root_lba, root_secs, "growdir") == 0);
    fpfs_dirent_t growdir;
    CHECK(fpfs_find(root_lba, root_secs, "growdir", &growdir) == 0);
    uint32_t grow_lba = growdir.start_lba;
    uint32_t grow_secs = growdir.size / FPFS_SECTOR_SIZE;

    /* Create 25 files inside a 4-sector (15-slot) directory using batched tx */
    running = &editor;
    CHECK(fpfs_tx_begin() == 0);
    uint32_t bm_writes_before = write_calls;
    for (int fi = 0; fi < 25; fi++)
    {
        char fn[16];
        fn[0] = 'f';
        fn[1] = (char)('0' + (fi / 10));
        fn[2] = (char)('0' + (fi % 10));
        fn[3] = '\0';
        uint8_t dat[4] = { (uint8_t)fi, 'O', 'K', 0 };
        CHECK(fpfs_create(grow_lba, grow_secs, fn, dat, 4) == 0);
    }
    uint32_t writes_during_tx = write_calls - bm_writes_before;
    CHECK(fpfs_tx_commit() == 0);
    CHECK(write_calls == bm_writes_before + writes_during_tx + 1);

    /* Verify all 25 files + '..' are readable via readdir & resolve_path and dir_lba never moved */
    static fpfs_dirent_t entries[40];
    int got_cnt = fpfs_readdir(grow_lba, grow_secs, entries, 40);
    CHECK(got_cnt == 26);
    fpfs_dirent_t f24;
    CHECK(fpfs_resolve_path("/growdir/f24", root_lba, root_secs, &f24) == 0);
    uint8_t f24_buf[4] = {0};
    CHECK(fpfs_read(&f24, f24_buf, 4) == 4 && f24_buf[0] == 24);

    /* Project-directory write scope in RO mode: allow inside /growdir, block / and /kernel.bin */
    CHECK(fpfs_set_read_only(1) == 0);
    CHECK(fpfs_project_scope_enter("/") != 0);
    CHECK(fpfs_project_scope_enter("/growdir") == 0);
    CHECK(fpfs_create(root_lba, root_secs, "escape.txt", payload, 1) != 0);
    CHECK(fpfs_mkdir(grow_lba, grow_secs, "subproj") == 0);
    fpfs_dirent_t subproj;
    CHECK(fpfs_find(grow_lba, grow_secs, "subproj", &subproj) == 0);
    CHECK(fpfs_create(subproj.start_lba, subproj.size / FPFS_SECTOR_SIZE, "nested.txt", "hi", 2) == 0);
    CHECK(fpfs_rename(subproj.start_lba, subproj.size / FPFS_SECTOR_SIZE, "nested.txt", "nested2.txt") == 0);
    CHECK(fpfs_delete(subproj.start_lba, subproj.size / FPFS_SECTOR_SIZE, "nested2.txt") == 0);
    CHECK(fpfs_delete(grow_lba, grow_secs, "subproj") == 0);
    fpfs_project_scope_leave();
    CHECK(fpfs_mkdir(grow_lba, grow_secs, "blocked_after_leave") != 0);

    /* Delete all 25 files and delete grown directory, verifying all chained extents are freed */
    CHECK(fpfs_set_read_only(0) == 0);
    for (int fi = 0; fi < 25; fi++)
    {
        char fn[16];
        fn[0] = 'f';
        fn[1] = (char)('0' + (fi / 10));
        fn[2] = (char)('0' + (fi % 10));
        fn[3] = '\0';
        CHECK(fpfs_delete(grow_lba, grow_secs, fn) == 0);
    }
    CHECK(fpfs_delete(root_lba, root_secs, "growdir") == 0);
    CHECK(fpfs_find(root_lba, root_secs, "growdir", &ent) == 1);
    running = (0);

    uint32_t mounted_at = fpfs_mount_generation();
    fpfs_media_removed();
    CHECK(fpfs_mount_generation() != mounted_at);
    CHECK(!fpfs_get_super() && fpfs_is_read_only() && storage_is_read_only());
    CHECK(fpfs_set_read_only(0) != 0);
    CHECK(storage_write_sectors(abs_root_lba, 1, disk) != 0);
    storage_set_ops(&fake_ops);
    CHECK(fpfs_init() == 0 && fpfs_is_read_only());

    fpfs_super_t *super = (fpfs_super_t *)&disk[TEST_PARTITION_LBA * FPFS_SECTOR_SIZE];
    super->reserved[0] = 0xAA;
    CHECK(fpfs_init() == 0);
    CHECK(fpfs_set_read_only(0) != 0);
    CHECK(fpfs_is_read_only());

    fake_capacity = TEST_PARTITION_LBA + TEST_PARTITION_SECTORS - 1;
    CHECK(fpfs_init() != 0);
    CHECK(fpfs_is_read_only());
    CHECK(out_of_bounds_reads == 0);
    return 0;
}
