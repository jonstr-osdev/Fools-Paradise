/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - Shell command implementations
/  - Ported from bootable-barebones commands.c → expanded
/
*//*************************************************************************************/

#include "shell/commands.h"
#include "video/console.h"
#include "video/color.h"
#include "stdlib/string.h"
#include "stdlib/stdio.h"
#include "stdlib/stdlib.h"
#include "arch/pit.h"
#include "arch/rtc.h"
#include "arch/apic.h"
#include "arch/asm.h"
#include "drivers/speaker.h"
#include "drivers/keyboard.h"
#include "mm/pmm.h"
#include "task/task.h"
#include "sym/sym.h"
#include "shell/shell.h"
#include "proc/paradise.h"
#include "lang/lang.h"
#include "fs/fpfs.h"
#include "drivers/xhci.h"
#include "drivers/ata.h"
#include "drivers/input.h"
#include "dbg.h"

#define CMD_MAX_DIRENTS     16      /* max entries for ls/find buffers */
#define CMD_CAT_BUF_SIZE    4096    /* max bytes to read for cat */

/* ---- forward declarations ---- */

static void cmd_help(const char *args);
static void cmd_clear(const char *args);
static void cmd_echo(const char *args);
static void cmd_time(const char *args);
static void cmd_uptime(const char *args);
static void cmd_beep(const char *args);
static void cmd_mem(const char *args);
static void cmd_rand(const char *args);
static void cmd_panic(const char *args);
static void cmd_timers(const char *args);
static void cmd_tasks(const char *args);
static void cmd_spawn(const char *args);
static void cmd_paradise(const char *args);
static void cmd_sym(const char *args);
static void cmd_ls(const char *args);
static void cmd_cat(const char *args);
static void cmd_fsmkdir(const char *args);
static void cmd_tag(const char *args);
static void cmd_untag(const char *args);
static void cmd_tags(const char *args);
static void cmd_fsfind(const char *args);
static void cmd_write(const char *args);
static void cmd_cd(const char *args);
static void cmd_pwd(const char *args);
static void cmd_rm(const char *args);
static void cmd_mv(const char *args);
static void cmd_run(const char *args);
static void cmd_usb(const char *args);
static void cmd_ro(const char *args);
static void cmd_rw(const char *args);
static void cmd_drive(const char *args);

/* ---- command table ---- */

static cmd_t commands[] = {
    {"help",   cmd_help,   "Prints this help message"},
    {"clear",  cmd_clear,  "Clears the screen"},
    {"echo",   cmd_echo,   "echo <message> - Print a message"},
    {"time",   cmd_time,   "Displays current RTC wall clock"},
    {"uptime", cmd_uptime, "Shows time since boot"},
    {"beep",   cmd_beep,   "beep [freq] [ms] - PC speaker beep"},
    {"mem",    cmd_mem,    "Shows memory usage (pages + heap)"},
    {"rand",   cmd_rand,   "Prints a random number"},
    {"panic",  cmd_panic,  "Trigger a kernel panic (test)"},
    {"timers", cmd_timers, "Show PIT, APIC, and software timer status"},
    {"tasks",  cmd_tasks,  "List all tasks"},
    {"spawn",  cmd_spawn,  "spawn [name] - Create a test task"},
    {"paradise", cmd_paradise, "Launch Paradise (JIT/language env)"},
    {"sym",      cmd_sym,      "sym [name] - Show symbols or lookup a symbol"},
    {"ls",       cmd_ls,       "ls [path] - List directory contents"},
    {"cat",      cmd_cat,      "cat <file> - Print file contents"},
    {"mkdir",    cmd_fsmkdir,  "mkdir <name> - Create a directory"},
    {"tag",      cmd_tag,      "tag <file> <tag> - Add tag to file"},
    {"untag",    cmd_untag,    "untag <file> <tag> - Remove tag from file"},
    {"tags",     cmd_tags,     "tags [file] - List all tags or file tags"},
    {"find",     cmd_fsfind,   "find <tag> - Find files by tag"},
    {"write",    cmd_write,    "write <file> <text> - Create/overwrite file with text"},
    {"cd",       cmd_cd,       "cd <path> - Change working directory"},
    {"pwd",      cmd_pwd,      "pwd - Print working directory"},
    {"rm",       cmd_rm,       "rm <file> - Delete a file or empty dir"},
    {"mv",       cmd_mv,       "mv <src> <dst> - Rename or move a file"},
    {"run",      cmd_run,      "run <file> - Compile and load a MOSL file"},
    {"usb",      cmd_usb,      "Show USB/xHCI controller and device status"},
    {"drive",    cmd_drive,    "drive [select <index>] - list or select a storage drive"},
    {"ro",       cmd_ro,       "ro - refuse FPFS writes"},
    {"rw",       cmd_rw,       "rw - allow writes inside the mounted FPFS partition"},
    {0, 0, 0}
};

/* ---- handlers ---- */

static void cmd_help(const char *args)
{
    (void) args;

    con_puts_color("~ Available commands ~\n", THEME_HEADING);
    for (int i = 0; commands[i].name; i++) 
    {
        cprintf(THEME_ACCENT, "  %-8s", commands[i].name);
        printf(" %s\n", commands[i].help);
    }
}

static void cmd_clear(const char *args)
{
    (void) args;
    con_clear();
}

static void cmd_ro(const char *args)
{
    (void)args;
    if (fpfs_set_read_only(1) != 0)
    {
        con_puts_color("FPFS is not mounted\n", THEME_ERROR);
        return;
    }
    con_puts_color("FPFS writes disabled\n", COL_GREEN);
}

static void cmd_rw(const char *args)
{
    (void)args;
    if (fpfs_set_read_only(0) != 0)
    {
        con_puts_color("FPFS cannot be made writable; check mount and recovery state\n", THEME_ERROR);
        return;
    }
    con_puts_color("FPFS writes enabled inside the mounted partition\n", COL_YELLOW);
}

static void cmd_echo(const char *args)
{
    con_puts(args);
    con_putchar('\n');
}

static void cmd_time(const char *args)
{
    (void)args;
    rtc_time_t t;
    rtc_read(&t);
    printf("%04u-%02u-%02u %02u:%02u:%02u\n", (unsigned)t.year, (unsigned)t.month, (unsigned)t.day, (unsigned)t.hour, (unsigned)t.minute, (unsigned)t.second);
}

static void cmd_uptime(const char *args)
{
    (void)args;
    unsigned long secs = pit_get_uptime_secs();
    unsigned long mins = secs / 60;
    unsigned long hrs  = mins / 60;
    printf("up %lu:%02lu:%02lu  (%lu ticks)\n", hrs, mins % 60, secs % 60, pit_get_ticks());
}

static void cmd_beep(const char *args)
{
    uint32_t freq = SPEAKER_DEFAULT_FREQ;
    uint32_t ms   = SPEAKER_DEFAULT_MS;

    /* parse optional freq */
    if (*args)
    {
        uint32_t v = 0;
        const char *p = args;
        while (*p >= '0' && *p <= '9')
        {
            v = v * 10 + (*p - '0');
            p++;
        }
        if (v > 0) 
        {
            freq = v;
        }

        /* skip whitespace, parse optional duration */
        while (isspace(*p))
        {
            p++;
        }
        if (*p)
        {
            uint32_t d = 0;
            while (*p >= '0' && *p <= '9')
            {
                d = d * 10 + (*p - '0');
                p++;
            }
            if (d > 0) 
            {
                ms = d;
            }
        }
    }

    printf("beep %u Hz, %u ms\n", freq, ms);
    speaker_beep(freq, ms);
}

static void cmd_mem(const char *args)
{
    (void) args;

    /* page allocator stats */
    uint64_t free_pg  = pmm_free_pages();
    uint64_t total_pg = pmm_total_pages();
    uint64_t used_pg  = total_pg - free_pg;

    cprintf(THEME_HEADING, "~ Physical Memory ~\n");
    printf("  Total : %lu pages (%lu KB)\n", total_pg, total_pg * 4);
    printf("  Used  : %lu pages (%lu KB)\n", used_pg, used_pg * 4);
    cprintf(THEME_ACCENT, "  Free  : %lu pages (%lu KB)\n", free_pg, free_pg * 4);

    /* heap stats */
    uint64_t heap_free_bytes, heap_free_blocks;
    heap_stats(&heap_free_bytes, &heap_free_blocks);

    cprintf(THEME_HEADING, "~ Heap ~\n");
    printf("  Free blocks : %lu\n", heap_free_blocks);
    printf("  Free bytes  : %lu\n", heap_free_bytes);
}

static void cmd_rand(const char *args)
{
    (void) args;
    printf("%u\n", rand());
}

static void cmd_panic(const char *args)
{
    (void) args;
    /* import at call site to avoid circular header deps */
    extern void panic(const char *msg);
    panic("user-triggered test panic");
}

static void cmd_timers(const char *args)
{
    (void) args;

    /* PIT */
    cprintf(THEME_HEADING, "~ PIT ~\n");
    printf("  Rate      : %lu Hz\n", pit_get_hz());
    uint64_t us = pit_timestamp_us();
    printf("  Uptime    : %lu.%03lu s\n", (unsigned long)(us / 1000000), (unsigned long)((us % 1000000) / 1000));
    printf("  Tickless  : available\n");

    /* APIC */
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

    /* Software timers */
    cprintf(THEME_HEADING, "~ Software Timers ~\n");
    int count = timer_active_count();
    printf("  Active    : %d / %d\n", count, PIT_MAX_TIMERS);
    if (count > 0)
    {
        printf("  Nearest   : %lu ms\n", timer_nearest_ms());
    }
}

static void cmd_tasks(const char *args)
{
    (void) args;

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
    const char *name = (*args) ? args : "test";

    int id = task_create(name, test_task_fn);
    if (id < 0)
    {
        con_puts_color("Failed to create task\n", THEME_ERROR);
        return;
    }

    printf("Spawned task '%s' (id=%d)\n", name, id);
    shell_suppress_prompt();
}

static void cmd_paradise(const char *args)
{
    /* skip leading whitespace */
    while (*args == ' ')
    {
        args++;
    }

    if (*args)
    {
        paradise_set_path(args);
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
    sym_table_t *tbl = task_current()->sym;

    if (*args)
    {
        /* exact match first */
        symbol_t *s = sym_lookup(tbl, args);
        if (s)
        {
            const char *tstr = "?";
            switch (s->type)
            {
            case SYM_FUNC:  
                tstr = "func"; 
                 break;

            case SYM_VAR:   
                tstr = "var";   
                break;

            case SYM_CONST:     
                tstr = "const"; 
                break;

            }

            cprintf(THEME_ACCENT, "  %016lx", s->addr);
            printf(" %-5s %s", tstr, s->name);
            if (s->sig[0])
            {
                printf("  %s", s->sig);
            }
            printf("\n");
            return;
        }

        /* no exact match -- prefix search */
        int prefix_len = (int)strlen(args);
        int found = 0;
        sym_table_t *cur = tbl;
        while (cur)
        {
            for (uint32_t i = 0; i < SYM_HASH_BUCKETS; i++)
            {
                symbol_t *p = cur->buckets[i];
                while (p)
                {
                    if (strncmp(p->name, args, (size_t)prefix_len) == 0)
                    {
                        cprintf(THEME_ACCENT, "  %016lx", p->addr);
                        printf(" %-5s %s", sym_type_str(p->type), p->name);
                        if (p->sig[0])
                        {
                            printf("  %s", p->sig);
                        }
                        printf("\n");
                        found++;
                    }
                    p = p->chain;
                }
            }
            cur = cur->parent;
        }

        if (!found)
        {
            con_puts_color("No symbols matching: ", THEME_ERROR);
            con_puts(args);
            con_putchar('\n');
        }
        else
        {
            printf("  (%d matches)\n", found);
        }

        return;
    }

    /* no args: dump all symbols */
    printf("  (%d symbols total)\n", sym_count_all(tbl));
    sym_dump_all(tbl);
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

/* split_first_word: extract the first whitespace-delimited word from *argsp
   into buf (up to bufsize-1 chars), advance *argsp past trailing whitespace.
   Returns buf. */
static const char *split_first_word(const char **argsp, char *buf, int bufsize)
{
    const char *p = *argsp;
    int i = 0;
    while (*p && !isspace(*p) && i < bufsize - 1)
    {
        buf[i++] = *p++;
    }
    buf[i] = '\0';
    while (*p && isspace(*p))
    {
        p++;
    }
    *argsp = p;
    return buf;
}

static void cmd_err_not_found(const char *name)
{
    con_puts_color("File not found: ", THEME_ERROR);
    con_puts(name);
    con_putchar('\n');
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

    /* optional path argument */
    if (*args)
    {
        fpfs_dirent_t d;
        if (fpfs_resolve_path(args, me->cwd_lba, me->cwd_secs, &d) < 0)
        {
            con_puts_color("No such directory: ", THEME_ERROR);
            con_puts(args); con_putchar('\n');

            return;
        }
        if (!(d.flags & FPFS_FLAG_DIR))
        {
            con_puts_color("Not a directory: ", THEME_ERROR);
            con_puts(args); con_putchar('\n');

            return;
        }
        dir_lba  = d.start_lba;
        dir_secs = fpfs_dir_secs(&d);
    }

    fpfs_dirent_t entries[CMD_MAX_DIRENTS];
    int n = fpfs_readdir(dir_lba, dir_secs, entries, CMD_MAX_DIRENTS);
    if (n < 0) 
    { 
        con_puts_color("readdir failed\n", THEME_ERROR); 
        return; 
    }

    cprintf(THEME_HEADING, "~ %s ~\n", *args ? args : me->cwd_path);
    printf("  %-6s %-10s %s\n", "Type", "Size", "Name");

    for (int i = 0; i < n; i++)
    {
        const char *type = (entries[i].flags & FPFS_FLAG_DIR) ? "<DIR>" : "file";
        cprintf(THEME_ACCENT, "  %-6s", type);
        printf(" %-10u %s", entries[i].size, entries[i].name);

        /* show tags inline */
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
}

static void cmd_cat(const char *args)
{
    if (!*args) 
    { 
        con_puts("Usage: cat <filename>\n"); 
        return; 
    }

    const fpfs_super_t *sb = cmd_require_fpfs();
    if (!sb) 
    {
        return;
    }

    task_t *me = task_current();
    fpfs_dirent_t ent;

    /* try path resolution first, fall back to CWD lookup */
    if (fpfs_resolve_path(args, me->cwd_lba, me->cwd_secs, &ent) < 0)
    {
        cmd_err_not_found(args);
        return;
    }

    if (ent.flags & FPFS_FLAG_DIR)
    {
        con_puts_color("Cannot cat a directory\n", THEME_ERROR);
        return;
    }

    /* read up to CMD_CAT_BUF_SIZE for display */
    char buf[CMD_CAT_BUF_SIZE];
    uint32_t toread = ent.size < sizeof(buf) - 1 ? ent.size : sizeof(buf) - 1;
    if (fpfs_read(&ent, buf, toread) < 0)
    {
        con_puts_color("Read failed\n", THEME_ERROR);
        return;
    }
    buf[toread] = '\0';
    con_puts(buf);
    if (toread > 0 && buf[toread - 1] != '\n')
    {
        con_putchar('\n');
    }
}

static void cmd_fsmkdir(const char *args)
{
    if (!*args) 
    { 
        con_puts("Usage: mkdir <name>\n"); 
        return; 
    }

    const fpfs_super_t *sb = cmd_require_fpfs();
    if (!sb) 
    {
        return;
    }

    task_t *me = task_current();
    fpfs_dirent_t parent;
    const char *basename;

    if (fpfs_resolve_parent(args, me->cwd_lba, me->cwd_secs, &parent, &basename) < 0)
    {
        con_puts_color("Invalid path\n", THEME_ERROR);
        return;
    }

    uint32_t p_secs = fpfs_dir_secs(&parent);

    if (fpfs_mkdir(parent.start_lba, p_secs, basename) < 0)
    {
        con_puts_color("mkdir failed\n", THEME_ERROR);
        return;
    }
    printf("Created directory: %s\n", args);
}

static void cmd_write(const char *args)
{
    if (!*args) 
    { 
        con_puts("Usage: write <file> <text>\n"); 
        return; 
    }

    /* split: first word = filename, rest = content */
    char name[FPFS_NAME_LEN + 1];
    split_first_word(&args, name, sizeof(name));

    if (!*args) 
    { 
        con_puts("Usage: write <file> <text>\n"); 
        return; 
    }

    const fpfs_super_t *sb = cmd_require_fpfs();
    if (!sb) 
    {
        return;
    }

    task_t *me = task_current();
    fpfs_dirent_t parent;
    const char *basename;

    if (fpfs_resolve_parent(name, me->cwd_lba, me->cwd_secs, &parent, &basename) < 0)
    {
        con_puts_color("Invalid path\n", THEME_ERROR);
        return;
    }

    uint32_t p_secs = fpfs_dir_secs(&parent);

    uint32_t len = strlen(args);
    if (fpfs_write(parent.start_lba, p_secs, basename, args, len) < 0)
    {
        con_puts_color("write failed\n", THEME_ERROR);
        return;
    }
    printf("Wrote %u bytes to %s\n", len, name);
}

static void cmd_tag_op(const char *args, int set)
{
    const char *usage = set ? "Usage: tag <file> <tagname>\n" : "Usage: untag <file> <tagname>\n";
    if (!*args)
    {
        con_puts(usage);
        return;
    }

    char name[FPFS_NAME_LEN + 1];
    split_first_word(&args, name, sizeof(name));

    if (!*args)
    {
        con_puts(usage);
        return;
    }

    const fpfs_super_t *sb = cmd_require_fpfs();
    if (!sb)
    {
        return;
    }

    task_t *me = task_current();
    fpfs_dirent_t parent;
    const char *basename;

    if (fpfs_resolve_parent(name, me->cwd_lba, me->cwd_secs, &parent, &basename) < 0)
    {
        con_puts_color("Invalid path\n", THEME_ERROR);
        return;
    }

    uint32_t p_secs = fpfs_dir_secs(&parent);

    fpfs_dirent_t ent;
    if (fpfs_find(parent.start_lba, p_secs, basename, &ent) != 0)
    {
        cmd_err_not_found(name);
        return;
    }

    if (set)
    {
        if (fpfs_tag_set(&ent, parent.start_lba, p_secs, args) < 0)
        {
            con_puts_color("Failed to set tag\n", THEME_ERROR);
            return;
        }
        printf("Tagged '%s' with '%s'\n", name, args);
    }
    else
    {
        if (fpfs_tag_unset(&ent, parent.start_lba, p_secs, args) < 0)
        {
            con_puts_color("Failed to unset tag\n", THEME_ERROR);
            return;
        }
        printf("Removed tag '%s' from '%s'\n", args, name);
    }
}

static void cmd_tag(const char *args)
{
    cmd_tag_op(args, 1);
}

static void cmd_untag(const char *args)
{
    cmd_tag_op(args, 0);
}

static void cmd_tags(const char *args)
{
    const fpfs_super_t *sb = cmd_require_fpfs();
    if (!sb) 
    {
        return;
    }

    if (*args)
    {
        /* show tags for a specific file */
        task_t *me = task_current();
        fpfs_dirent_t ent;
        if (fpfs_resolve_path(args, me->cwd_lba, me->cwd_secs, &ent) < 0)
        {
            cmd_err_not_found(args);
            return;
        }

        cprintf(THEME_HEADING, "~ Tags for '%s' ~\n", args);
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

    /* no args: show all defined tags */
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

static void cmd_fsfind(const char *args)
{
    if (!*args) 
    { 
        con_puts("Usage: find <tagname>\n"); 
        return; 
    }

    fpfs_dirent_t results[CMD_MAX_DIRENTS];
    int n = fpfs_find_by_tag(args, results, CMD_MAX_DIRENTS);
    if (n < 0 ) 
    { 
        con_puts_color("Search failed\n", THEME_ERROR); return; 
    }

    if (n == 0) 
    { 
        printf("No files tagged '%s'\n", args); return; 
    }

    cprintf(THEME_HEADING, "~ Files tagged '%s' ~\n", args);
    for (int i = 0; i < n; i++)
    {
        const char *type = (results[i].flags & FPFS_FLAG_DIR) ? "<DIR>" : "file";
        cprintf(THEME_ACCENT, "  %-6s", type);
        printf(" %-10u %s\n", results[i].size, results[i].name);
    }

    printf("  (%d results)\n", n);
}

/* ---- cd / pwd / rm / mv ---- */

static void cmd_cd(const char *args)
{
    if (!*args) 
    { 
        con_puts("Usage: cd <path>\n"); 
        return; 
    }

    const fpfs_super_t *sb = cmd_require_fpfs();
    if (!sb) 
    {
        return;
    }

    task_t *me = task_current();
    fpfs_dirent_t d;

    if (fpfs_resolve_path(args, me->cwd_lba, me->cwd_secs, &d) < 0)
    {
        con_puts_color("No such directory: ", THEME_ERROR);
        con_puts(args); con_putchar('\n');

        return;
    }

    if (!(d.flags & FPFS_FLAG_DIR))
    {
        con_puts_color("Not a directory: ", THEME_ERROR);
        con_puts(args); con_putchar('\n');

        return;
    }

    me->cwd_lba  = d.start_lba;
    me->cwd_secs = fpfs_dir_secs(&d);

    /* update cwd_path */
    if (args[0] == '/')
    {
        /* absolute */
        strncpy(me->cwd_path, args, sizeof(me->cwd_path) - 1);
    }
    else if (args[0] == '.' && args[1] == '.' && (args[2] == '\0' || args[2] == '/'))
    {
        /* navigate up: trim last component from cwd_path */
        /* find last '/' that isn't the leading one */
        int len = strlen(me->cwd_path);
        if (len > 1)
        {
            int i = len - 1;
            if (me->cwd_path[i] == '/')
            {
                i--;   /* skip trailing slash */
            }

            while (i > 0 && me->cwd_path[i] != '/')
            {
                i--;
            }

            if (i == 0)
            {
                i = 1;  /* keep leading '/' */
            }
            me->cwd_path[i] = '\0';
        }
        /* if we're at root, it's already "/" */
    }
    else
    {
        /* relative: append /name */
        int len = strlen(me->cwd_path);
        if (len > 1 || me->cwd_path[0] != '/')
        {
            /* add separator if cwd isn't just "/" */
            if (len > 0 && me->cwd_path[len - 1] != '/')
            {
                if (len < 254)
                {
                    me->cwd_path[len++] = '/';
                }
            }
        }
        else if (len == 1 && me->cwd_path[0] == '/')
        {
            /* cwd is "/" -- just append without extra slash */
        }

        strncpy(me->cwd_path + len, args, sizeof(me->cwd_path) - 1 - len);
    }
}

static void cmd_pwd(const char *args)
{
    (void)args;
    task_t *me = task_current();
    printf("%s\n", me->cwd_path);
}

static void cmd_rm(const char *args)
{
    if (!*args) 
    { 
        con_puts("Usage: rm <file>\n"); 
        return; 
    }

    const fpfs_super_t *sb = cmd_require_fpfs();
    if (!sb) 
    {
        return;
    }

    task_t *me = task_current();
    fpfs_dirent_t parent;
    const char *basename;

    if (fpfs_resolve_parent(args, me->cwd_lba, me->cwd_secs, &parent, &basename) < 0)
    {
        con_puts_color("Invalid path\n", THEME_ERROR);
        return;
    }

    uint32_t p_secs = fpfs_dir_secs(&parent);

    if (fpfs_delete(parent.start_lba, p_secs, basename) < 0)
    {
        con_puts_color("rm failed: ", THEME_ERROR);
        con_puts(args); con_putchar('\n');

        return;
    }

    printf("Removed: %s\n", args);
}

static void cmd_mv(const char *args)
{
    if (!*args) 
    { 
        con_puts("Usage: mv <src> <dst>\n"); 
        return; 
    }

    /* split: first word = source, second = destination */
    char src[FPFS_NAME_LEN + 1];
    split_first_word(&args, src, sizeof(src));

    if (!*args) 
    { 
        con_puts("Usage: mv <src> <dst>\n"); 
        return; 
    }

    const fpfs_super_t *sb = cmd_require_fpfs();
    if (!sb) 
    {
        return;
    }

    task_t *me = task_current();

    /* resolve source's parent and basename */
    fpfs_dirent_t src_parent;
    const char *src_base;
    if (fpfs_resolve_parent(src, me->cwd_lba, me->cwd_secs, &src_parent, &src_base) < 0)
    {
        con_puts_color("Invalid source path\n", THEME_ERROR);
        return;
    }

    uint32_t sp_secs = fpfs_dir_secs(&src_parent);

    /* check if destination is a directory (move into) or a new name (rename) */
    fpfs_dirent_t dst_entry;
    if (fpfs_resolve_path(args, me->cwd_lba, me->cwd_secs, &dst_entry) == 0 &&
        (dst_entry.flags & FPFS_FLAG_DIR))
    {
        /* destination is an existing dir -- move file into it */
        uint32_t dp_secs = fpfs_dir_secs(&dst_entry);

        if (fpfs_move(src_parent.start_lba, sp_secs, dst_entry.start_lba, dp_secs, src_base) < 0)
        {
            con_puts_color("mv failed\n", THEME_ERROR);
            return;
        }
    }
    else
    {
        /* destination is a new name -- rename in same directory */
        fpfs_dirent_t dst_parent;
        const char *dst_base;
        if (fpfs_resolve_parent(args, me->cwd_lba, me->cwd_secs, &dst_parent, &dst_base) < 0)
        {
            con_puts_color("Invalid destination path\n", THEME_ERROR);
            return;
        }

        uint32_t dp_secs = fpfs_dir_secs(&dst_parent);

        if (src_parent.start_lba == dst_parent.start_lba)
        {
            /* same directory -- rename */
            if (fpfs_rename(src_parent.start_lba, sp_secs, src_base, dst_base) < 0)
            {
                con_puts_color("rename failed\n", THEME_ERROR);
                return;
            }
        }
        else
        {
            /* different directories -- move then rename if needed */
            if (fpfs_move(src_parent.start_lba, sp_secs, dst_parent.start_lba, dp_secs, src_base) < 0)
            {
                con_puts_color("mv failed\n", THEME_ERROR);
                return;
            }
            /* rename if basename differs */
            if (strcmp(src_base, dst_base) != 0)
            {
                fpfs_rename(dst_parent.start_lba, dp_secs, src_base, dst_base);
            }
        }
    }

    printf("Moved: %s -> %s\n", src, args);
}

/* ---- usb -- xHCI controller and device status ---- */

static void cmd_usb(const char *args)
{
    (void) args;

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
        bool ccs = (portsc & 1) != 0;
        if (ccs)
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
            con_puts("Usage: drive select <index>\n");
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
        con_puts("Usage: drive [list | select <index>]\n");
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
    con_puts("Select with: drive select <index>\n");
}

/* ---- run <file> -- compile and load a MOSL source file ---- */

static void cmd_run(const char *args)
{
    if (!*args)
    {
        con_puts("Usage: run <file> [args...]\n");
        return;
    }

    const fpfs_super_t *sb = cmd_require_fpfs();
    if (!sb)
    {
        return;
    }

    /* split: first token = file path, rest = launch args */
    char path_buf[256];
    strncpy(path_buf, args, sizeof(path_buf) - 1);
    path_buf[sizeof(path_buf) - 1] = '\0';
    char *file_path = path_buf;
    char *file_args = path_buf;
    while (*file_args && *file_args != ' ')
    {
        file_args++;
    }
    if (*file_args)
    {
        *file_args++ = '\0';
        while (*file_args == ' ')
        {
            file_args++;
        }
    }

    task_t *me = task_current();
    fpfs_dirent_t ent;

    if (fpfs_resolve_path(file_path, me->cwd_lba, me->cwd_secs, &ent) < 0)
    {
        cmd_err_not_found(file_path);
        return;
    }

    if (ent.flags & FPFS_FLAG_DIR)
    {
        con_puts_color("Cannot run a directory\n", THEME_ERROR);
        return;
    }

    if (ent.size == 0)
    {
        con_puts_color("File is empty\n", THEME_ERROR);
        return;
    }

    /* read source into heap buffer */
    char *src = malloc(ent.size + 1);
    if (!src)
    {
        con_puts_color("Out of memory\n", THEME_ERROR);
        return;
    }

    dbg_printf("RUN: reading %u bytes from FPFS...\r\n", ent.size);
    if (fpfs_read(&ent, src, ent.size) < 0)
    {
        con_puts_color("Read failed\n", THEME_ERROR);
        free(src);
        return;
    }
    src[ent.size] = '\0';
    dbg_printf("RUN: read OK, compiling '%s'...\r\n", file_path);

    /* set launch args on task for duration of execution */
    task_set_cmdline(me, args);

    compiler_entry(me, src, file_path);
    free(src);

    /* clear launch args after execution */
    me->argc = 0;
    me->cmdline[0] = '\0';

    dbg_printf("RUN: compile done\r\n");
}

/* ---- command dispatcher ---- */

void cmd_execute(const char *input)
{
    char cmd[CMD_MAX_LEN];
    memset(cmd, 0, sizeof(cmd));

    size_t i = 0;

    /* extract command word */
    while (*input && !isspace(*input) && i < CMD_MAX_LEN - 1) 
    {
        cmd[i++] = *input++;
    }
    cmd[i] = '\0';

    /* skip whitespace to find arguments */
    while (*input && isspace(*input))
    {
        input++;
    }

    /* empty input -- no command to run */
    if (cmd[0] == '\0')
    {
        return;
    }

    /* look up and dispatch */
    for (i = 0; commands[i].name; i++)
    {
        if (strcmp(cmd, commands[i].name) == 0) 
        {
            if (strcmp(input, "-h") == 0 || strcmp(input, "--help") == 0) 
            {
                con_puts(commands[i].help);
                con_putchar('\n');
                return;
            }

            commands[i].handler(input);

            return;
        }
    }

    /* symbol fallback: if a MOSL function matches, call it */
    sym_table_t *tbl = task_current()->sym;
    if (tbl)
    {
        symbol_t *s = sym_lookup(tbl, cmd);
        if (s && s->type == SYM_FUNC)
        {
            void (*fn)(const char *) = (void (*)(const char *))(uintptr_t)s->addr;
            fn(input);
            return;
        }
    }

    con_puts_color("Unknown command: ", THEME_ERROR);
    con_puts_color(cmd, THEME_ERROR);
    con_putchar('\n');
}
