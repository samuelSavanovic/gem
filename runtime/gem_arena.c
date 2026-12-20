/* per-process bump allocator; blocks are mmap'd so a dead process's memory goes straight back to the OS */

#include <sys/mman.h>
#include <unistd.h>

#include "gem.h"
#include "stb_ds.h"

GemArena gem_global_arena;
size_t gem_reset_threshold = GEM_ARENA_RESET_THRESHOLD;
size_t gem_idle_reset_threshold = GEM_ARENA_IDLE_RESET_THRESHOLD;
size_t gem_idle_reset_gap;

#define GEM_ARENA_INITIAL_BLOCK (64 * 1024)
#define GEM_ARENA_MAX_BLOCK    (1024 * 1024)
#define GEM_ARENA_OVER_SLACK ((size_t)16 << 20)
#define GEM_ARENA_ALIGN        16

static size_t gem_arena_page_size(void) {
    static size_t cached = 0;
    if (cached == 0) {
        long ps = sysconf(_SC_PAGESIZE);
        cached = (ps > 0) ? (size_t)ps : 4096;
    }
    return cached;
}

/* mappings we hold (arena blocks, process stacks); spawn checks it against gem_map_limit, so spawn fails first */
long gem_runtime_maps = 0;

static GemArenaBlock *gem_arena_new_block(size_t min_cap) {
    size_t cap = min_cap;
    if (cap < GEM_ARENA_INITIAL_BLOCK) cap = GEM_ARENA_INITIAL_BLOCK;
    size_t total = sizeof(GemArenaBlock) + cap;
    size_t ps = gem_arena_page_size();
    total = (total + ps - 1) & ~(ps - 1);
    cap = total - sizeof(GemArenaBlock);

    GemArenaBlock *block = (GemArenaBlock *)mmap(
        NULL, total, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANON, -1, 0);
    if (block == MAP_FAILED) {
        fprintf(stderr, "gem: out of memory (%zu bytes)\n", total);
        exit(1);
    }
    gem_runtime_maps++;
    block->next = NULL;
    block->cap = cap;
    block->used = 0;
    block->dirty = 0;
    return block;
}

void gem_arena_init(GemArena *arena) {
    GemArenaBlock *block = gem_arena_new_block(GEM_ARENA_INITIAL_BLOCK);
    arena->current = block;
    arena->head = block;
    arena->table_list = NULL;
    arena->buffer_list = NULL;
    arena->lo = block->data;
    arena->hi = block->data + block->cap;
    arena->bytes_allocated = 0;
    arena->bytes_freed = 0;
    arena->rem = NULL;
    arena->rem_len = 0;
    arena->rem_cap = 0;
    arena->pin_seq = 0;
    arena->ret_min = 0;
    arena->ret_at = 0;
    arena->wait_clock = 0;
    arena->mapped = sizeof(GemArenaBlock) + block->cap;
    arena->max_memory = 0;
    arena->over_memory = 0;
    arena->over_at = 0;
    arena->over_from = 0;
}

static size_t gem_arena_over_slack(const GemArena *arena) {
    size_t slack = arena->max_memory / 4;
    return slack < GEM_ARENA_OVER_SLACK ? slack : GEM_ARENA_OVER_SLACK;
}

/* checked when a block is mapped, after a reset and when the limit changes */
void gem_arena_check_limit(GemArena *arena) {
    if (!arena->max_memory || arena->mapped <= arena->max_memory) return;
    if (!arena->over_memory) {
        if (arena->bytes_allocated < arena->over_from) return;
        arena->over_at = arena->mapped + gem_arena_over_slack(arena);
        arena->over_memory = gem_arena_over_level(arena);
        arena->wait_clock = gem_mut_clock + 1;
    } else if (arena->mapped > arena->over_at) {
        arena->over_memory = GEM_OVER_JUDGED;
        gem_arena_force_yield(arena);
    }
}

int gem_arena_still_over(GemArena *arena) {
    if (arena->max_memory && arena->bytes_allocated - arena->bytes_freed > arena->max_memory) return 1;
    if (arena->over_memory) {
        size_t gap = gem_arena_over_slack(arena);
        arena->over_memory = 0;
        arena->over_from = arena->bytes_allocated + (gap < gem_reset_threshold ? gap : gem_reset_threshold);
    }
    return 0;
}

/* after a reset: one that leaves it far past the limit ends the grace */
void gem_arena_recheck_limit(GemArena *arena) {
    if (!arena->over_memory) {
        gem_arena_check_limit(arena);
    } else if (gem_arena_still_over(arena)) {
        size_t slack = gem_arena_over_slack(arena);
        size_t used = arena->bytes_allocated - arena->bytes_freed;
        if (arena->over_at > arena->mapped + slack) arena->over_at = arena->mapped + slack;
        if (used - arena->max_memory > slack) {
            arena->over_memory = GEM_OVER_JUDGED;
            gem_arena_force_yield(arena);
        }
    }
}

GemArenaBlock *gem_arena_append_block(GemArena *arena, GemArenaBlock *after, size_t min_cap) {
    GemArenaBlock *nb = gem_arena_new_block(min_cap);
    arena->mapped += sizeof(GemArenaBlock) + nb->cap;
    after->next = nb;
    arena->current = nb;
    if (nb->data < arena->lo) arena->lo = nb->data;
    if (nb->data + nb->cap > arena->hi) arena->hi = nb->data + nb->cap;
    return nb;
}

#ifdef GEM_DEBUG
/* debug: freed blocks sit PROT_NONE for a while, so a dangling pointer faults instead of reading reused memory */
#define GEM_QUARANTINE_BLOCKS 256
static struct { void *p; size_t n; } gem_quarantine[GEM_QUARANTINE_BLOCKS];
static int gem_quarantine_next = 0;

static void gem_arena_unmap(void *p, size_t n) {
    if (mprotect(p, n, PROT_NONE) != 0) {
        munmap(p, n);
        gem_runtime_maps--;
        return;
    }
    if (gem_quarantine[gem_quarantine_next].p) {
        munmap(gem_quarantine[gem_quarantine_next].p, gem_quarantine[gem_quarantine_next].n);
        gem_runtime_maps--;
    }
    gem_quarantine[gem_quarantine_next].p = p;
    gem_quarantine[gem_quarantine_next].n = n;
    gem_quarantine_next = (gem_quarantine_next + 1) % GEM_QUARANTINE_BLOCKS;
}
#else
static void gem_arena_unmap(void *p, size_t n) {
    munmap(p, n);
    gem_runtime_maps--;
}
#endif

size_t gem_arena_free_blocks(GemArenaBlock *block) {
    size_t n = 0;
    while (block) {
        GemArenaBlock *next = block->next;
        n += sizeof(GemArenaBlock) + block->cap;
        gem_arena_unmap(block, sizeof(GemArenaBlock) + block->cap);
        block = next;
    }
    return n;
}

void gem_strlen_error(size_t n, const char *who) {
    char buf[160];
    snprintf(buf, sizeof(buf), "%s%sa string of %zu bytes is over the limit of %d bytes",
             who ? who : "", who ? ": " : "", n, GEM_MAX_STRLEN);
    gem_error(buf);
}

void gem_buffer_reserve(GemBuffer *b, size_t extra, const char *who) {
    size_t need = (size_t)b->len + extra;
    if (need < (size_t)b->cap) return;
    gem_strlen_check(need, who);
    size_t cap = b->cap > 16 ? (size_t)b->cap : 16;
    while (cap <= need) cap *= 2;
    if (cap > (size_t)INT_MAX) cap = (size_t)INT_MAX;
    char *data = (char *)gem_alloc(cap);
    memcpy(data, b->data, (size_t)b->len);
    b->data = data;
    b->cap = (int)cap;
}

GemBuffer *gem_buffer_alloc(int cap) {
    GemArena *a = gem_current_arena();
    GemBuffer *b = (GemBuffer *)gem_arena_alloc(a, sizeof(GemBuffer));
    b->cap = cap;
    b->len = 0;
    b->data = (char *)gem_arena_alloc(a, (size_t)cap);
    b->arena_next = a->buffer_list;
    a->buffer_list = b;
    return b;
}

void *gem_arena_alloc(GemArena *arena, size_t size) {
    size = (size + (GEM_ARENA_ALIGN - 1)) & ~(GEM_ARENA_ALIGN - 1);
    if (size == 0) size = GEM_ARENA_ALIGN;
    arena->bytes_allocated += size;

    GemArenaBlock *block = arena->current;
    if (block->used + size <= block->cap) {
        void *ptr = block->data + block->used;
        /* callers expect zeroed memory; only bytes a reset gave back are dirty */
        if (block->used < block->dirty) {
            size_t n = block->dirty - block->used;
            memset(ptr, 0, n < size ? n : size);
        }
        block->used += size;
        return ptr;
    }

    size_t next_cap = block->cap * 2;
    if (next_cap > GEM_ARENA_MAX_BLOCK) next_cap = GEM_ARENA_MAX_BLOCK;
    if (next_cap < size) next_cap = size;

    GemArenaBlock *new_block = gem_arena_new_block(next_cap);
    arena->mapped += sizeof(GemArenaBlock) + new_block->cap;
    block->next = new_block;
    arena->current = new_block;

    if (new_block->data < arena->lo) arena->lo = new_block->data;
    char *end = new_block->data + new_block->cap;
    if (end > arena->hi) arena->hi = end;

    void *ptr = new_block->data + new_block->used;   /* fresh mmap: zeroed */
    new_block->used += size;
    if (arena->max_memory) gem_arena_check_limit(arena);
    return ptr;
}


size_t gem_arena_mapped_bytes(const GemArena *arena) {
    return arena->mapped;
}

void gem_arena_destroy(GemArena *arena) {
    GemTable *t = arena->table_list;
    while (t) {
        GemTable *next = t->arena_next;
        gem_str_index_free(&t->str_index);
        t = next;
    }
    arena->table_list = NULL;
    arena->buffer_list = NULL;
    free(arena->rem);
    arena->rem = NULL;
    arena->rem_len = arena->rem_cap = 0;

    gem_arena_free_blocks(arena->head);
    arena->mapped = 0;
    arena->head = NULL;
    arena->current = NULL;
}
