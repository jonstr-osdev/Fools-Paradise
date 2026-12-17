/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - Builtin MOSL shell commands (exported directly to Fool's hash table)
/  - Typed arguments with defaults replace legacy text-splitting cmd_execute()
/
*//*************************************************************************************/

#include "include/export.h"
#include "video/console.h"
#include "video/color.h"
#include "stdlib/string.h"
#include "stdlib/stdio.h"
#include "stdlib/stdlib.h"
#include "arch/pit.h"
#include "arch/rtc.h"
#include "arch/apic.h"
#include "drivers/speaker.h"
#include "mm/pmm.h"
#include "task/task.h"
#include "video/win_api.h"
#include "proc/paradise.h"
#include "lang/lang.h"
#include "fs/fpfs.h"
#include "drivers/xhci.h"
#include "drivers/ata.h"
#include "drivers/input.h"

#define CMD_MAX_DIRENTS  128    /* max entries for ls/find buffers */
#define CMD_CAT_MAX_SIZE (256 * 1024) /* max bytes to read for cat */

/* ---- help table ---- */

static const struct {
    const char *name;
    const char *desc;
} _help_items[] = {
    {"help",     "Prints this help message"},
    {"clear",    "Clears the screen"},
    {"echo",     "echo(str msg) - Print a message"},
    {"time",     "Displays current RTC wall clock"},
    {"uptime",   "Shows time since boot"},
    {"beep",     "beep(freq, ms) - PC speaker beep"},
    {"mem",      "Shows memory usage (pages + heap)"},
    {"rand",     "rand() - Returns a pseudo-random u32"},
    {"panic",    "panic(str msg) - Trigger a kernel panic"},
    {"timers",   "Show PIT, APIC, and software timer status"},
    {"tasks",    "List all tasks"},
    {"spawn",    "spawn(str name) - Create a test task"},
    {"paradise", "paradise(str name) - Launch Paradise (JIT/language env)"},
    {"sym",      "sym(str name) - Show symbols or lookup a symbol"},
    {"forget",   "forget(str name) - Remove symbol from current table"},
    {"load",     "load(str path) - Compile MOSL file into Fool's table"},
    {"run",      "run(str file, str args) - Run a MOSL program in a child task"},
    {"ls",       "ls(str path) - List directory contents"},
    {"cat",      "cat(str file) - Print file contents"},
    {"mkdir",    "mkdir(str name) - Create a directory"},
    {"tag",      "tag(str file, str tag) - Add tag to file"},
    {"untag",    "untag(str file, str tag) - Remove tag from file"},
    {"tags",     "tags(str file) - List all tags or file tags"},
    {"find",     "find(str tag) - Find files by tag"},
    {"write",    "write(str file, str text) - Create/overwrite file with text"},
    {"cd",       "cd(str path) - Change working directory"},
    {"pwd",      "pwd() - Print working directory"},
    {"rm",       "rm(str file) - Delete a file or empty dir"},
    {"mv",       "mv(str src, str dst) - Rename or move a file"},
    {"browse",   "Open interactive FPFS file browser"},
    {"popup",    "popup(str code) - Run MOSL snippet in popup task"},
    {"usb",      "Show USB/xHCI controller and device status"},
    {"drive",    "drive(\"select <index>\") - list or select a storage drive"},
    {"ro",       "ro() - refuse FPFS writes"},
    {"rw",       "rw() - allow writes inside the mounted FPFS partition"},
    {0, 0}
};

static void cmd_help(void)
{
    con_puts_color("~ Available commands ~\n", THEME_HEADING);
    for (int i = 0; _help_items[i].name; i++)
    {
        cprintf(THEME_ACCENT, "  %-8s", _help_items[i].name);
        printf(" %s\n", _help_items[i].desc);
    }
}

static void cmd_clear(void)
{
    task_t *me = task_current();
    window_t *w = win_current();
    if (w && me && me->sink[TASK_CHAN_OUT].emit == win_sink_emit)
    {
        win_clear(w);
        return;
    }
    if (!me || !me->console_detached)
    {
        con_clear();
    }
}

static void cmd_ro(void)
{
    if (fpfs_set_read_only(1) != 0)
    {
        con_puts_color("FPFS is not mounted\n", THEME_ERROR);
        return;
    }
    con_puts_color("FPFS writes disabled\n", COL_GREEN);
}

static void cmd_rw(void)
{
    if (fpfs_set_read_only(0) != 0)
    {
        con_puts_color("FPFS cannot be made writable; check mount and recovery state\n", THEME_ERROR);
        return;
    }
    con_puts_color("FPFS writes enabled inside the mounted partition\n", COL_YELLOW);
}

static void cmd_echo(const char *msg)
{
    con_puts(msg ? msg : "");
    con_putchar('\n');
}

static void cmd_time(void)
{
    rtc_time_t t;
    rtc_read(&t);
    printf("%04u-%02u-%02u %02u:%02u:%02u\n",
           (unsigned)t.year, (unsigned)t.month, (unsigned)t.day,
           (unsigned)t.hour, (unsigned)t.minute, (unsigned)t.second);
}

static void cmd_uptime(void)
{
    unsigned long secs = pit_get_uptime_secs();
    unsigned long mins = secs / 60;
    unsigned long hrs  = mins / 60;
    printf("up %lu:%02lu:%02lu  (%lu ticks)\n", hrs, mins % 60, secs % 60, pit_get_ticks());
}

static void cmd_beep(i64 freq, i64 ms)
{
    uint32_t f = (freq > 0) ? (uint32_t)freq : SPEAKER_DEFAULT_FREQ;
    uint32_t d = (ms > 0)   ? (uint32_t)ms   : SPEAKER_DEFAULT_MS;

    printf("beep %u Hz, %u ms\n", f, d);
    speaker_beep(f, d);
}

static void cmd_mem(void)
{
    uint64_t free_pg  = pmm_free_pages();
    uint64_t total_pg = pmm_total_pages();
    uint64_t used_pg  = total_pg - free_pg;

    cprintf(THEME_HEADING, "~ Physical Memory ~\n");
    printf("  Total : %lu pages (%lu KB)\n", total_pg, total_pg * 4);
    printf("  Used  : %lu pages (%lu KB)\n", used_pg, used_pg * 4);
    cprintf(THEME_ACCENT, "  Free  : %lu pages (%lu KB)\n", free_pg, free_pg * 4);

    uint64_t heap_free_bytes, heap_free_blocks;
    heap_stats(&heap_free_bytes, &heap_free_blocks);

    cprintf(THEME_HEADING, "~ Heap ~\n");
    printf("  Free blocks : %lu\n", heap_free_blocks);
    printf("  Free bytes  : %lu\n", heap_free_bytes);
}

static void cmd_timers(void)
{
    cprintf(THEME_HEADING, "~ PIT ~\n");
    printf("  Rate      : %lu Hz\n", pit_get_hz());
    uint64_t us = pit_timestamp_us();
    printf("  Uptime    : %lu.%03lu s\n", (unsigned long)(us / 1000000), (unsigned long)((us % 1000000) / 1000));
    printf("  Tickless  : available\n");

    cprintf(THEME_HEADING, "~ APIC Timer ~\n");
    if (apic_available())
    {
        printf("  Status    : calibrated\n");
        printf("  Speed     : %u ticks/ms\n", apic_timer_ticks_per_ms());
    }
    else
    {
        printf("  Status    : not available\n");
    }

    cprintf(THEME_HEADING, "~ Software Timers ~\n");
    int count = timer_active_count();
    printf("  Active    : %d / %d\n", count, PIT_MAX_TIMERS);
    if (count > 0)
    {
        printf("  Nearest   : %lu ms\n", timer_nearest_ms());
    }
}

static void cmd_tasks(void)
{
    cprintf(THEME_HEADING, "~ Tasks ~\n");
    printf("  %-4s %-16s %s\n", "ID", "Name", "State");

    task_t *root = task_get_root();
    task_t *t = root;
    do
    {
        const char *st;
        switch (t->state)
        {
        case TASK_READY:
            st = "ready";
            break;
        case TASK_RUNNING:
            st = "running";
            break;
        case TASK_SLEEPING:
            st = "sleeping";
            break;
        default:
            st = "?";
            break;
        }

        cprintf(THEME_ACCENT, "  %-4u", t->id);
        printf(" %-16s %s\n", t->name, st);

        t = t->next;
    } while (t != root);

    printf("  (%d active)\n", task_count());
}

static void test_task_fn(void)
{
    task_t *me = task_current();
    printf("[%s] started (id=%u)\n", me->name, me->id);

    for (int i = 0; i < 3; i++)
    {
        printf("[%s] tick %d\n", me->name, i);
        task_yield();
    }

    printf("[%s] exiting\n", me->name);
}

static void cmd_spawn(const char *args)
{
    const char *name = (args && *args) ? args : "test";

    int id = task_create(name, test_task_fn);
    if (id < 0)
    {
        con_puts_color("Failed to create task\n", THEME_ERROR);
        return;
    }

    printf("Spawned task '%s' (id=%d)\n", name, id);
}

static void cmd_paradise(const char *args)
{
    if (args)
    {
        while (*args == ' ')
        {
            args++;
        }
        if (*args)
        {
            paradise_set_path(args);
        }
    }

    int id = task_create("Paradise", paradise_entry);
    if (id < 0)
    {
        con_puts_color("Failed to create Paradise\n", THEME_ERROR);
        return;
    }

    printf("Launching Paradise (id=%d)\n", id);
}

static void cmd_sym(const char *args)
{
    hash_dump_matching(task_current()->ht, args ? args : "");
}

/* ---- filesystem helpers ---- */

static const fpfs_super_t *cmd_require_fpfs(void)
{
    const fpfs_super_t *sb = fpfs_get_super();
    if (!sb)
    {
        con_puts_color("FPFS not mounted\n", THEME_ERROR);
    }
    return sb;
}

static inline uint32_t fpfs_dir_secs(const fpfs_dirent_t *d)
{
    uint32_t s = d->size / FPFS_SECTOR_SIZE;
    return s ? s : FPFS_ROOT_DIR_SECS;
}

static void cmd_err_not_found(const char *name)
{
    con_puts_color("File not found: ", THEME_ERROR);
    con_puts(name);
    con_putchar('\n');
}

static bool _cmd_resolve_parent(const char *path, fpfs_dirent_t *parent,
                                const char **basename, uint32_t *p_secs)
{
    if (!cmd_require_fpfs())
    {
        return false;
    }
    task_t *me = task_current();
    if (fpfs_resolve_parent(path, me->cwd_lba, me->cwd_secs, parent, basename) < 0)
    {
        con_puts_color("Invalid path\n", THEME_ERROR);
        return false;
    }
    *p_secs = fpfs_dir_secs(parent);
    return true;
}

/* ---- filesystem commands ---- */

static void cmd_ls(const char *args)
{
    const fpfs_super_t *sb = cmd_require_fpfs();
    if (!sb)
    {
        return;
    }

    task_t *me = task_current();
    uint32_t dir_lba  = me->cwd_lba;
    uint32_t dir_secs = me->cwd_secs;
    bool has_arg = (args && *args);

    if (has_arg)
    {
        fpfs_dirent_t d;
        if (fpfs_resolve_path(args, me->cwd_lba, me->cwd_secs, &d) < 0)
        {
            con_puts_color("No such directory: ", THEME_ERROR);
            con_puts(args);
            con_putchar('\n');
            return;
        }
        if (!(d.flags & FPFS_FLAG_DIR))
        {
            con_puts_color("Not a directory: ", THEME_ERROR);
            con_puts(args);
            con_putchar('\n');
            return;
        }
        dir_lba  = d.start_lba;
        dir_secs = fpfs_dir_secs(&d);
    }

    fpfs_dirent_t *entries = (fpfs_dirent_t *)malloc(sizeof(fpfs_dirent_t) * CMD_MAX_DIRENTS);
    if (!entries)
    {
        con_puts_color("Out of memory\n", THEME_ERROR);
        return;
    }
    int n = fpfs_readdir(dir_lba, dir_secs, entries, CMD_MAX_DIRENTS);
    if (n < 0)
    {
        free(entries);
        con_puts_color("readdir failed\n", THEME_ERROR);
        return;
    }

    cprintf(THEME_HEADING, "~ %s ~\n", has_arg ? args : me->cwd_path);
    printf("  %-6s %-10s %s\n", "Type", "Size", "Name");

    for (int i = 0; i < n; i++)
    {
        const char *type = (entries[i].flags & FPFS_FLAG_DIR) ? "<DIR>" : "file";
        cprintf(THEME_ACCENT, "  %-6s", type);
        printf(" %-10u %s", entries[i].size, entries[i].name);

        if (entries[i].tag_count > 0)
        {
            const fpfs_tag_t *tags = fpfs_get_tags();
            printf("  [");
            for (int t = 0; t < entries[i].tag_count; t++)
            {
                uint8_t tid = entries[i].tags[t];
                if (tid && tags[tid].in_use)
                {
                    if (t > 0)
                    {
                        printf(",");
                    }
                    printf("%s", tags[tid].name);
                }
            }
            printf("]");
        }

        printf("\n");
    }

    printf("  (%d entries)\n", n);
    free(entries);
}

static void cmd_cat(const char *file)
{
    if (!file || !*file)
    {
        con_puts("Usage: cat(\"filename\");\n");
        return;
    }

    const fpfs_super_t *sb = cmd_require_fpfs();
    if (!sb)
    {
        return;
    }

    task_t *me = task_current();
    fpfs_dirent_t ent;

    if (fpfs_resolve_path(file, me->cwd_lba, me->cwd_secs, &ent) < 0)
    {
        cmd_err_not_found(file);
        return;
    }

    if (ent.flags & FPFS_FLAG_DIR)
    {
        con_puts_color("Cannot cat a directory\n", THEME_ERROR);
        return;
    }

    uint32_t toread = ent.size < CMD_CAT_MAX_SIZE ? ent.size : CMD_CAT_MAX_SIZE;
    char *buf = (char *)malloc(toread + 1);
    if (!buf)
    {
        con_puts_color("Out of memory\n", THEME_ERROR);
        return;
    }
    if (toread > 0 && fpfs_read(&ent, buf, toread) < 0)
    {
        free(buf);
        con_puts_color("Read failed\n", THEME_ERROR);
        return;
    }
    buf[toread] = '\0';
    con_puts(buf);
    if (toread > 0 && buf[toread - 1] != '\n')
    {
        con_putchar('\n');
    }
    if (ent.size > CMD_CAT_MAX_SIZE)
    {
        cprintf(THEME_ACCENT, "... truncated (%u / %u bytes shown)\n", toread, ent.size);
    }
    free(buf);
}

static void cmd_fsmkdir(const char *name)
{
    if (!name || !*name)
    {
        con_puts("Usage: mkdir(\"name\");\n");
        return;
    }

    fpfs_dirent_t parent;
    const char *basename;
    uint32_t p_secs;
    if (!_cmd_resolve_parent(name, &parent, &basename, &p_secs))
    {
        return;
    }

    if (fpfs_mkdir(parent.start_lba, p_secs, basename) < 0)
    {
        con_puts_color("mkdir failed\n", THEME_ERROR);
        return;
    }
    printf("Created directory: %s\n", name);
}

static void cmd_write(const char *file, const char *text)
{
    if (!file || !*file || !text || !*text)
    {
        con_puts("Usage: write(\"file\", \"text\");\n");
        return;
    }

    fpfs_dirent_t parent;
    const char *basename;
    uint32_t p_secs;
    if (!_cmd_resolve_parent(file, &parent, &basename, &p_secs))
    {
        return;
    }

    uint32_t len = strlen(text);
    if (fpfs_write(parent.start_lba, p_secs, basename, text, len) < 0)
    {
        con_puts_color("write failed\n", THEME_ERROR);
        return;
    }
    printf("Wrote %u bytes to %s\n", len, file);
}

static void cmd_tag_op(const char *file, const char *tagname, int set)
{
    const char *usage = set ? "Usage: tag(\"file\", \"tagname\");\n"
                            : "Usage: untag(\"file\", \"tagname\");\n";
    if (!file || !*file || !tagname || !*tagname)
    {
        con_puts(usage);
        return;
    }

    fpfs_dirent_t parent;
    const char *basename;
    uint32_t p_secs;
    if (!_cmd_resolve_parent(file, &parent, &basename, &p_secs))
    {
        return;
    }

    fpfs_dirent_t ent;
    if (fpfs_find(parent.start_lba, p_secs, basename, &ent) != 0)
    {
        cmd_err_not_found(file);
        return;
    }

    if (set)
    {
        if (fpfs_tag_set(&ent, parent.start_lba, p_secs, tagname) < 0)
        {
            con_puts_color("Failed to set tag\n", THEME_ERROR);
            return;
        }
        printf("Tagged '%s' with '%s'\n", file, tagname);
    }
    else
    {
        if (fpfs_tag_unset(&ent, parent.start_lba, p_secs, tagname) < 0)
        {
            con_puts_color("Failed to unset tag\n", THEME_ERROR);
            return;
        }
        printf("Removed tag '%s' from '%s'\n", tagname, file);
    }
}

static void cmd_tag(const char *file, const char *tagname)
{
    cmd_tag_op(file, tagname, 1);
}

static void cmd_untag(const char *file, const char *tagname)
{
    cmd_tag_op(file, tagname, 0);
}

static void cmd_tags(const char *file)
{
    const fpfs_super_t *sb = cmd_require_fpfs();
    if (!sb)
    {
        return;
    }

    if (file && *file)
    {
        task_t *me = task_current();
        fpfs_dirent_t ent;
        if (fpfs_resolve_path(file, me->cwd_lba, me->cwd_secs, &ent) < 0)
        {
            cmd_err_not_found(file);
            return;
        }

        cprintf(THEME_HEADING, "~ Tags for '%s' ~\n", file);
        const fpfs_tag_t *tags = fpfs_get_tags();
        if (ent.tag_count == 0)
        {
            printf("  (none)\n");
            return;
        }

        for (int t = 0; t < ent.tag_count; t++)
        {
            uint8_t tid = ent.tags[t];
            if (tid && tags[tid].in_use)
            {
                cprintf(THEME_ACCENT, "  %s\n", tags[tid].name);
            }
        }
        return;
    }

    cprintf(THEME_HEADING, "~ Global Tag Table ~\n");
    const fpfs_tag_t *tags = fpfs_get_tags();
    int count = 0;

    for (int i = 1; i < FPFS_MAX_TAGS; i++)
    {
        if (tags[i].in_use)
        {
            cprintf(THEME_ACCENT, "  [%3d] %s\n", i, tags[i].name);
            count++;
        }
    }
    printf("  (%d tags defined)\n", count);
}

static void cmd_fsfind(const char *tagname)
{
    if (!tagname || !*tagname)
    {
        con_puts("Usage: find(\"tagname\");\n");
        return;
    }

    fpfs_dirent_t *results = (fpfs_dirent_t *)malloc(sizeof(fpfs_dirent_t) * CMD_MAX_DIRENTS);
    if (!results)
    {
        con_puts_color("Out of memory\n", THEME_ERROR);
        return;
    }
    int n = fpfs_find_by_tag(tagname, results, CMD_MAX_DIRENTS);
    if (n < 0)
    {
        free(results);
        con_puts_color("Search failed\n", THEME_ERROR);
        return;
    }

    if (n == 0)
    {
        free(results);
        printf("No files tagged '%s'\n", tagname);
        return;
    }

    cprintf(THEME_HEADING, "~ Files tagged '%s' ~\n", tagname);
    for (int i = 0; i < n; i++)
    {
        const char *type = (results[i].flags & FPFS_FLAG_DIR) ? "<DIR>" : "file";
        cprintf(THEME_ACCENT, "  %-6s", type);
        printf(" %-10u %s\n", results[i].size, results[i].name);
    }

    printf("  (%d results)\n", n);
    free(results);
}

/* ---- cd / pwd / rm / mv ---- */

static void cmd_cd(const char *path)
{
    if (!path || !*path)
    {
        con_puts("Usage: cd(\"path\");\n");
        return;
    }

    const fpfs_super_t *sb = cmd_require_fpfs();
    if (!sb)
    {
        return;
    }

    task_t *me = task_current();
    fpfs_dirent_t d;

    if (fpfs_resolve_path(path, me->cwd_lba, me->cwd_secs, &d) < 0)
    {
        con_puts_color("No such directory: ", THEME_ERROR);
        con_puts(path);
        con_putchar('\n');
        return;
    }

    if (!(d.flags & FPFS_FLAG_DIR))
    {
        con_puts_color("Not a directory: ", THEME_ERROR);
        con_puts(path);
        con_putchar('\n');
        return;
    }

    me->cwd_lba  = d.start_lba;
    me->cwd_secs = fpfs_dir_secs(&d);

    /* Normalize CWD path cleanly (handles /, ., .., ../subdir) */
    char norm[TASK_CWD_PATH_MAX];
    size_t nlen = 1;
    norm[0] = '/';
    if (path[0] != '/' && me->cwd_path[0] == '/' && me->cwd_path[1] != '\0')
    {
        size_t blen = strlen(me->cwd_path);
        if (blen >= sizeof(norm))
        {
            blen = sizeof(norm) - 1;
        }
        memcpy(norm, me->cwd_path, blen);
        nlen = blen;
        while (nlen > 1 && norm[nlen - 1] == '/')
        {
            nlen--;
        }
    }

    const char *p = path;
    while (*p)
    {
        while (*p == '/')
        {
            p++;
        }
        if (!*p)
        {
            break;
        }
        const char *seg = p;
        while (*p && *p != '/')
        {
            p++;
        }
        size_t slen = (size_t)(p - seg);
        if (slen == 1 && seg[0] == '.')
        {
            continue;
        }
        if (slen == 2 && seg[0] == '.' && seg[1] == '.')
        {
            while (nlen > 1 && norm[nlen - 1] != '/')
            {
                nlen--;
            }
            if (nlen > 1)
            {
                nlen--;
            }
            continue;
        }
        size_t need_slash = (nlen > 1) ? 1 : 0;
        if (nlen + need_slash >= sizeof(norm) - 1)
        {
            break;
        }
        if (need_slash)
        {
            norm[nlen++] = '/';
        }
        size_t avail = sizeof(norm) - 1 - nlen;
        if (slen > avail)
        {
            slen = avail;
        }
        memcpy(norm + nlen, seg, slen);
        nlen += slen;
    }
    norm[nlen] = '\0';
    memcpy(me->cwd_path, norm, nlen + 1);
}

static void cmd_pwd(void)
{
    task_t *me = task_current();
    printf("%s\n", me->cwd_path);
}

static void cmd_rm(const char *file)
{
    if (!file || !*file)
    {
        con_puts("Usage: rm(\"file\");\n");
        return;
    }

    fpfs_dirent_t parent;
    const char *basename;
    uint32_t p_secs;
    if (!_cmd_resolve_parent(file, &parent, &basename, &p_secs))
    {
        return;
    }

    if (fpfs_delete(parent.start_lba, p_secs, basename) < 0)
    {
        con_puts_color("rm failed: ", THEME_ERROR);
        con_puts(file);
        con_putchar('\n');
        return;
    }

    printf("Removed: %s\n", file);
}

static void cmd_mv(const char *src, const char *dst)
{
    if (!src || !*src || !dst || !*dst)
    {
        con_puts("Usage: mv(\"src\", \"dst\");\n");
        return;
    }

    fpfs_dirent_t src_parent;
    const char *src_base;
    uint32_t sp_secs;
    if (!_cmd_resolve_parent(src, &src_parent, &src_base, &sp_secs))
    {
        return;
    }

    task_t *me = task_current();
    fpfs_dirent_t dst_entry;
    if (fpfs_resolve_path(dst, me->cwd_lba, me->cwd_secs, &dst_entry) == 0 &&
        (dst_entry.flags & FPFS_FLAG_DIR))
    {
        uint32_t dp_secs = fpfs_dir_secs(&dst_entry);
        if (fpfs_move(src_parent.start_lba, sp_secs, dst_entry.start_lba, dp_secs, src_base) < 0)
        {
            con_puts_color("mv failed\n", THEME_ERROR);
            return;
        }
    }
    else
    {
        fpfs_dirent_t dst_parent;
        const char *dst_base;
        if (fpfs_resolve_parent(dst, me->cwd_lba, me->cwd_secs, &dst_parent, &dst_base) < 0)
        {
            con_puts_color("Invalid destination path\n", THEME_ERROR);
            return;
        }

        uint32_t dp_secs = fpfs_dir_secs(&dst_parent);
        if (src_parent.start_lba == dst_parent.start_lba)
        {
            if (fpfs_rename(src_parent.start_lba, sp_secs, src_base, dst_base) < 0)
            {
                con_puts_color("rename failed\n", THEME_ERROR);
                return;
            }
        }
        else
        {
            if (fpfs_move(src_parent.start_lba, sp_secs, dst_parent.start_lba, dp_secs, src_base) < 0)
            {
                con_puts_color("mv failed\n", THEME_ERROR);
                return;
            }
            if (strcmp(src_base, dst_base) != 0)
            {
                fpfs_rename(dst_parent.start_lba, dp_secs, src_base, dst_base);
            }
        }
    }

    printf("Moved: %s -> %s\n", src, dst);
}

/* ---- usb / drive ---- */

static void cmd_usb(void)
{
    if (!xhci_is_alive())
    {
        con_puts("No xHCI controller -- PS/2 mode\n");
        return;
    }

    static const char *state_names[] = { "RUNNING", "ERROR", "RECOVERING", "DEAD" };
    u8 st = xhci_get_state();
    const char *sname = (st < 4) ? state_names[st] : "UNKNOWN";

    pci_device_t *pci = xhci_get_pci_dev();
    printf("xHCI  state=%s  BAR0=0x%llx  max_slots=%u  max_ports=%u\n",
           sname, xhci_get_bar0(), xhci_get_max_slots(), xhci_max_port_count());
    if (pci)
    {
        printf("PCI   0x%X:0x%X.0x%x  vendor=0x%X  device=0x%X\n",
               pci->bus, pci->dev, pci->func, pci->vendor_id, pci->device_id);
    }

    u8 input_src = input_get_source();
    const char *src_name = "NONE";
    if (input_src == INPUT_SRC_USB)
    {
        src_name = "USB";
    }
    else if (input_src == INPUT_SRC_PS2)
    {
        src_name = "PS/2";
    }
    printf("Input source=%s\n", src_name);

    u8 ports = xhci_max_port_count();
    for (u8 p = 0; p < ports; p++)
    {
        u32 portsc = xhci_port_status(p);
        if (portsc & 1)
        {
            u8 speed = (portsc >> 10) & 0xF;
            static const char *speeds[] = { "?", "Full", "Low", "High", "Super" };
            const char *sp = (speed < 5) ? speeds[speed] : "?";
            printf("  Port %u: connected  speed=%s  PORTSC=0x%X\n", p, sp, portsc);
        }
    }
}

static void cmd_drive(const char *args)
{
    if (!args)
    {
        args = "";
    }
    while (*args == ' ')
    {
        args++;
    }
    if (strncmp(args, "select", 6) == 0 && (args[6] == ' ' || args[6] == '\0'))
    {
        args += 6;
        while (*args == ' ')
        {
            args++;
        }
        if (!*args)
        {
            con_puts("Usage: drive(\"select <index>\");\n");
            return;
        }
        int index = 0;
        while (*args >= '0' && *args <= '9')
        {
            index = index * 10 + (*args++ - '0');
        }
        while (*args == ' ')
        {
            args++;
        }
        if (*args || fpfs_select_storage(index) != 0)
        {
            con_puts_color("Drive selection failed; the previous drive remains selected.\n", THEME_ERROR);
            return;
        }
        printf("Mounted storage drive %d read-only. Use rw only when you intend to write.\n", index);
        return;
    }
    if (*args && strcmp(args, "list") != 0)
    {
        con_puts("Usage: drive(\"list\"); or drive(\"select <index>\");\n");
        return;
    }

    int active = storage_get_active_device();
    int boot = storage_get_boot_device();
    for (int i = 0; i < storage_get_device_count(); i++)
    {
        char name[STORAGE_DEVICE_NAME_MAX];
        uint8_t kind = 0;
        int removable = 0, ready = 0;
        uint64_t sectors = 0;
        if (storage_get_device_info(i, name, sizeof(name), &kind, &removable,
                                    &ready, &sectors) != 0)
        {
            continue;
        }
        printf("%c%c %d: %-16s %s%s sectors=%llu kind=%u\n",
               i == active ? '*' : ' ', i == boot ? 'B' : ' ', i, name,
               ready ? "ready" : "not-ready", removable ? " removable" : "",
               sectors, kind);
    }
    con_puts("Select with: drive(\"select <index>\");\n");
}

/* ---- Direct typed MOSL exports ---- */

MOSL_EXPORT_NAMED("help",     cmd_help,     "() -> U0");
MOSL_EXPORT_NAMED("clear",    cmd_clear,    "() -> U0");
MOSL_EXPORT_NAMED("echo",     cmd_echo,     "(str msg = \"\") -> U0");
MOSL_EXPORT_NAMED("time",     cmd_time,     "() -> U0");
MOSL_EXPORT_NAMED("uptime",   cmd_uptime,   "() -> U0");
MOSL_EXPORT_NAMED("beep",     cmd_beep,     "(i64 freq = 0, i64 ms = 0) -> U0");
MOSL_EXPORT_NAMED("mem",      cmd_mem,      "() -> U0");
MOSL_EXPORT_NAMED("timers",   cmd_timers,   "() -> U0");
MOSL_EXPORT_NAMED("tasks",    cmd_tasks,    "() -> U0");
MOSL_EXPORT_NAMED("spawn",    cmd_spawn,    "(str name = \"\") -> U0");
MOSL_EXPORT_NAMED("paradise", cmd_paradise, "(str name = \"\") -> U0");
MOSL_EXPORT_NAMED("sym",      cmd_sym,      "(str name = \"\") -> U0");
MOSL_EXPORT_NAMED("ls",       cmd_ls,       "(str path = \"\") -> U0");
MOSL_EXPORT_NAMED("cat",      cmd_cat,      "(str file = \"\") -> U0");
MOSL_EXPORT_NAMED("mkdir",    cmd_fsmkdir,  "(str name = \"\") -> U0");
MOSL_EXPORT_NAMED("tag",      cmd_tag,      "(str file = \"\", str tag = \"\") -> U0");
MOSL_EXPORT_NAMED("untag",    cmd_untag,    "(str file = \"\", str tag = \"\") -> U0");
MOSL_EXPORT_NAMED("tags",     cmd_tags,     "(str file = \"\") -> U0");
MOSL_EXPORT_NAMED("find",     cmd_fsfind,   "(str tag = \"\") -> U0");
MOSL_EXPORT_NAMED("write",    cmd_write,    "(str file = \"\", str text = \"\") -> U0");
MOSL_EXPORT_NAMED("cd",       cmd_cd,       "(str path = \"\") -> U0");
MOSL_EXPORT_NAMED("pwd",      cmd_pwd,      "() -> U0");
MOSL_EXPORT_NAMED("rm",       cmd_rm,       "(str file = \"\") -> U0");
MOSL_EXPORT_NAMED("mv",       cmd_mv,       "(str src = \"\", str dst = \"\") -> U0");
MOSL_EXPORT_NAMED("usb",      cmd_usb,      "() -> U0");
MOSL_EXPORT_NAMED("drive",    cmd_drive,    "(str args = \"\") -> U0");
MOSL_EXPORT_NAMED("ro",       cmd_ro,       "() -> U0");
MOSL_EXPORT_NAMED("rw",       cmd_rw,       "() -> U0");
