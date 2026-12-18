/* Exercise the real heap with a bounded physical pool and no privileged instructions. */
#include "task/task.h"
#include "arch/asm.h"
#include "dbg.h"
#define cpu_save_cli() 0
#define cpu_restore_flags(f) ((void)(f))
#define dbg_serial(s) ((void)(s))
#define dbg_hex64(v) ((void)(v))
#define malloc os_malloc
#define free os_free
#define calloc os_calloc
#define realloc os_realloc
#define srand os_srand
#define rand os_rand
#include "../../kernel/stdlib/stdlib.c"

#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
char _kernel_end[1];
task_t *task_current(void) { return 0; }
heap_t *task_get_heap(task_t *t) { return &t->heap; }
void pmm_init(uint64_t end, e820_entry_t *map, uint32_t n)
{ (void)end; (void)map; (void)n; }

#define N 8192
static _Alignas(4096) unsigned char pool[N][PAGE_SIZE];
static uint64_t used[N], cursor, live, limit = N;
static int bad_free, reject_metadata;
void *pmm_alloc_pages(uint64_t count)
{
    if (count > limit || count > N - cursor) return 0;
    uint64_t i = cursor;
    used[i] = count;
    live += count;
    cursor += count;
    return pool[i];
}
void *pmm_alloc(void) { return reject_metadata ? 0 : pmm_alloc_pages(1); }
void pmm_free_bulk(void *ptr, uint64_t count)
{
    uint64_t i = ((uintptr_t)ptr - (uintptr_t)pool) / PAGE_SIZE;
    if (i >= N || ptr != pool[i] || used[i] != count) { bad_free++; return; }
    used[i] = 0;
    live -= count;
}
void pmm_free(void *ptr) { pmm_free_bulk(ptr, 1); }

int main(void)
{
    heap_t h = {0};
    for (int i = 0; i < 90000; ++i)
        CHECK(heap_alloc(&h, 128));
    CHECK(h.owned.runs[0].pages == 4 && h.owned.count < 40);
    CHECK(h.owned.runs[h.owned.count-1].pages == 512);
    heap_destroy(&h);
    CHECK(!live && !bad_free);

    /* Simulate fragmented RAM, then deny the overflow metadata page. */
    limit = 1;
    for (int i = 0; i < HEAP_RUNS_PER_BATCH; ++i)
        CHECK(heap_alloc(&h, PAGE_SIZE - HDR_SIZE));
    reject_metadata = 1;
    CHECK(!heap_alloc(&h, PAGE_SIZE - HDR_SIZE));
    CHECK(live == HEAP_RUNS_PER_BATCH);
    reject_metadata = 0;
    void *last = 0;
    for (int i = 0; i < 300; ++i)
    {
        last = heap_alloc(&h, PAGE_SIZE - HDR_SIZE);
        CHECK(last);
    }
    CHECK(h.owned.next && h.owned.next->next);
    heap_free(&h, last);
    CHECK(!heap_validate(&h, "overflow"));
    CHECK(!heap_alloc(&h, PAGE_SIZE * 2));
    heap_destroy(&h);
    CHECK(!live && !bad_free);
    return 0;
}
