/*
 * wb_lv_arena.c -- the interpreter's arena, a bump-allocating slab pool.
 *
 * Every interpreter allocation goes through one arena so lifetimes are simple
 * (everything lives until wb_lv_free) and there is no per-object free. Memory
 * is carved out of a chain of slabs (one calloc per slab), and each request is
 * a zeroed pointer bump -- NOT one malloc/calloc per block. See wb_lv_internal.h.
 */
#include "wb_lv_internal.h"
#include "wb_budget.h"      /* thirdparty/wubuhive -- the only wb_ header in the tree */

#include <stdlib.h>
#include <string.h>

#define WB_LV_SLAB  65536            /* default slab payload, bytes */
#define WB_LV_ALIGN 16

/* Opt-in byte budget (WUA_MEMLIMIT_MB). A limit is the only way this interpreter can
 * refuse a program instead of dying with it: the arena never reclaims, so the moment the
 * process is out of memory the reason is gone. Charging is per allocation through the
 * hive's budget module, which owns used/peak/over -- Wua does not reimplement the
 * accounting, it asks the substrate. */
void wb_lv_arena_budget_init(wb_lv *L) {
    const char *e = getenv("WUA_MEMLIMIT_MB");
    if (!e || !*e) return;
    long mb = atol(e);
    if (mb <= 0) return;
    (void)wb_lv_set_memlimit(L, (size_t)mb * 1024u * 1024u);
}

/* Host API: bound the interpreter's memory from the embedding program instead of the
 * environment. Returns 1 when the budget is in force, 0 when it could not be created. */
int wb_lv_set_memlimit(wb_lv *L, size_t bytes) {
    if (!L) return 0;
    if (L->mem_budget) { free(L->mem_budget); L->mem_budget = NULL; L->budget_arena = NULL; }
    if (bytes == 0) return 1;                     /* 0 = remove the limit */
    wb_budget_set *b = (wb_budget_set *)calloc(1, sizeof(*b));
    if (!b) return 0;
    wb_budget_init(b);
    wb_budget *a = wb_budget_add(b, "arena", bytes);
    if (!a) { free(b); return 0; }
    L->mem_budget = b;
    L->budget_arena = a;
    return 1;
}

void *wb_lv_arena_alloc(wb_lv *L, size_t n) {
    if (L->prof_on) L->prof.alloc++;
    size_t need = (n + WB_LV_ALIGN - 1) & ~(size_t)(WB_LV_ALIGN - 1);
    if (need == 0) need = WB_LV_ALIGN;
    if (L->mem_budget) {
        wb_budget_charge((wb_budget_set *)L->mem_budget, "arena", need);
        if (wb_budget_over((wb_budget_set *)L->mem_budget, "arena")) {
            wb_lv_error(L, "not enough memory");
            return NULL;
        }
    }
    L->gc_alloc_since += need;
    anode *slab = L->arena_slab;
    if (!slab || slab->used + need > slab->cap) {
        /* full or no slab yet: spawn a new one. Oversized requests (<anode> +
         * need > SLAB) get a dedicated slab so a big string/array does not
         * waste a whole 64K block. */
        size_t sz = need > WB_LV_SLAB ? need : WB_LV_SLAB;
        slab = (anode *)calloc(1, sizeof(anode) + sz);
        if (!slab) {
            /* The arena never reclaims, so this is the only place the whole
             * engine can run out: raise where every caller can catch it rather
             * than handing NULL up to a write (heavy.lua) and losing the reason. */
            wb_lv_error(L, "not enough memory");
            return NULL;
        }
        slab->cap = sz; slab->used = 0;
        slab->next = L->root; L->root = slab;
        L->arena_slab = slab;
        L->arena_bytes += sizeof(anode) + sz;
    }
    /* bump, then zero exactly the region handed out (calloc parity) */
    void *p = (char *)(slab + 1) + slab->used;
    L->arena_used += need;
    memset(p, 0, n);
    slab->used += need;
    return p;
}
