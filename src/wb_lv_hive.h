/*
 * wb_lv_hive.h -- stable-slot slab for Wua (the hivememory pattern, embedded).
 *
 * The same design as WuBuHIVE's wb_hive (docs/wua-hivememory.md):
 *
 *   block:  elems  -- cap * elem_size bytes, inline (vector locality)
 *           skip   -- one byte per slot: 1 = dropped
 *   hive:   fixed-capacity blocks linked together, a LIFO freelist of dropped
 *           slots, and a live count.
 *
 * The one property everything else depends on:
 *
 *   A live slot's address NEVER MOVES -- from emit() until drop(). No
 *   compaction, no realloc, no copy on growth.
 *
 * That is what a variable cell needs (docs/plan-variable-cells.md) and what a
 * scope needs: a scope that is dropped is a MARKED slot, not memory that still
 * looks valid (the locals.lua coroutine crash, item 419).
 *
 * Allocation goes through caller-provided callbacks so the header stays
 * dependency-free: Wua passes its arena, WuBuHIVE passes malloc.
 *
 * C11, no deps.
 */
#ifndef WB_LV_HIVE_H
#define WB_LV_HIVE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct wb_lv_hive_block {
    unsigned char *elems;               /* cap * elem_size, inline */
    uint8_t       *skip;                /* cap bytes: 1 = dropped */
    size_t         live, cap;
    size_t         nused;               /* high-water mark: slots [0,nused) have
                                         * been handed out at least once. skip[]
                                         * marks DROPPED slots, so it cannot tell
                                         * a never-used slot from a live one --
                                         * without this the emit path overwrote
                                         * live elements (measured: 75 of 100). */
    struct wb_lv_hive_block *next;
} wb_lv_hive_block;

typedef void *(*wb_lv_hive_alloc_fn)(void *user, size_t bytes);
typedef void  (*wb_lv_hive_free_fn)(void *user, void *ptr);

typedef struct {
    size_t   elem_size, block_cap;
    wb_lv_hive_block *head, *tail;
    size_t   nblocks, live;
    /* LIFO freelist of dropped slots, as (block, slot) pairs packed into two
     * parallel arrays -- a dropped slot is reused before a new block is made. */
    wb_lv_hive_block **fblk;
    size_t  *fslot;
    size_t   nfree, fcap;
    wb_lv_hive_alloc_fn alloc;
    wb_lv_hive_free_fn  free;
    void    *user;
    /* accounting, so a scope's cost is a number and not a guess */
    size_t   emits, reuses, drops, blocks_made;
} wb_lv_hive;

static int wb_lv_hive_init(wb_lv_hive *h, size_t elem_size, size_t block_cap,
                           wb_lv_hive_alloc_fn alloc, wb_lv_hive_free_fn free, void *user) {
    if (!h || !alloc || elem_size == 0) return 0;
    memset(h, 0, sizeof *h);
    h->elem_size = elem_size;
    h->block_cap = block_cap ? block_cap : 32;
    h->alloc = alloc;
    h->free = free;
    h->user = user;
    return 1;
}

static void wb_lv_hive_clear(wb_lv_hive *h) {
    if (!h) return;
    wb_lv_hive_block *b = h->head;
    while (b) {
        wb_lv_hive_block *n = b->next;
        if (h->free) { h->free(h->user, b->elems); h->free(h->user, b->skip); h->free(h->user, b); }
        b = n;
    }
    if (h->free) { h->free(h->user, h->fblk); h->free(h->user, h->fslot); }
    memset(h, 0, sizeof *h);
}

static wb_lv_hive_block *wb_lv_hive_new_block(wb_lv_hive *h) {
    wb_lv_hive_block *b = (wb_lv_hive_block *)h->alloc(h->user, sizeof *b);
    if (!b) return NULL;
    b->cap = h->block_cap;
    b->elems = (unsigned char *)h->alloc(h->user, b->cap * h->elem_size);
    b->skip = (uint8_t *)h->alloc(h->user, b->cap);
    if (!b->elems || !b->skip) {
        if (h->free) { h->free(h->user, b->elems); h->free(h->user, b->skip); h->free(h->user, b); }
        return NULL;
    }
    memset(b->skip, 0, b->cap);
    b->live = 0;
    b->nused = 0;
    b->next = NULL;
    if (h->tail) h->tail->next = b; else h->head = b;
    h->tail = b;
    h->nblocks++;
    h->blocks_made++;
    return b;
}

static int wb_lv_hive_push_free(wb_lv_hive *h, wb_lv_hive_block *b, size_t slot) {
    if (h->nfree >= h->fcap) {
        size_t nc = h->fcap ? h->fcap * 2 : 32;
        wb_lv_hive_block **nb = (wb_lv_hive_block **)h->alloc(h->user, nc * sizeof *nb);
        size_t *ns = (size_t *)h->alloc(h->user, nc * sizeof *ns);
        if (!nb || !ns) {
            if (h->free) { h->free(h->user, nb); h->free(h->user, ns); }
            return 0;
        }
        if (h->nfree) {
            memcpy(nb, h->fblk, h->nfree * sizeof *nb);
            memcpy(ns, h->fslot, h->nfree * sizeof *ns);
        }
        if (h->free) { h->free(h->user, h->fblk); h->free(h->user, h->fslot); }
        h->fblk = nb; h->fslot = ns; h->fcap = nc;
    }
    h->fblk[h->nfree] = b;
    h->fslot[h->nfree] = slot;
    h->nfree++;
    return 1;
}

/* Emit one slot. Its address is stable until wb_lv_hive_drop. */
static void *wb_lv_hive_emit(wb_lv_hive *h) {
    if (!h) return NULL;
    if (h->nfree) {
        h->nfree--;
        wb_lv_hive_block *b = h->fblk[h->nfree];
        size_t slot = h->fslot[h->nfree];
        b->skip[slot] = 0;
        b->live++;
        h->live++;
        h->emits++; h->reuses++;
        return b->elems + slot * h->elem_size;
    }
    /* Fresh slots come from the tail block's high-water mark only: a slot that
     * was never used has skip == 0, indistinguishable from a live one, so the
     * "first non-dropped slot" scan would hand out live memory. Dropped slots
     * are reused from the freelist, above. */
    wb_lv_hive_block *b = h->tail;
    if (!b || b->nused >= b->cap) {
        b = wb_lv_hive_new_block(h);
        if (!b) return NULL;
    }
    size_t slot = b->nused++;
    b->live++;
    h->live++;
    h->emits++;
    return b->elems + slot * h->elem_size;
}

/* Which block/slot a pointer names. Returns 0 when it is not a live slot. */
static int wb_lv_hive_locate(const wb_lv_hive *h, const void *ptr, wb_lv_hive_block **out_b, size_t *out_slot) {
    if (!h || !ptr) return 0;
    const unsigned char *p = (const unsigned char *)ptr;
    for (wb_lv_hive_block *b = h->head; b; b = b->next) {
        const unsigned char *lo = b->elems, *hi = b->elems + b->cap * h->elem_size;
        if (p >= lo && p < hi) {
            size_t off = (size_t)(p - lo);
            if (off % h->elem_size) return 0;
            size_t slot = off / h->elem_size;
            if (b->skip[slot]) return 0;
            if (out_b) *out_b = b;
            if (out_slot) *out_slot = slot;
            return 1;
        }
    }
    return 0;
}

static int wb_lv_hive_drop(wb_lv_hive *h, void *ptr) {
    wb_lv_hive_block *b = NULL; size_t slot = 0;
    if (!wb_lv_hive_locate(h, ptr, &b, &slot)) return 0;
    b->skip[slot] = 1;
    b->live--; h->live--; h->drops++;
    wb_lv_hive_push_free(h, b, slot);
    return 1;
}

/* Walk the live slots in emit-block order. fn returns non-zero to stop.
 * Returns the number visited. */
static size_t wb_lv_hive_foreach(wb_lv_hive *h, int (*fn)(void *elem, void *user), void *user) {
    size_t n = 0;
    if (!h || !fn) return 0;
    for (wb_lv_hive_block *b = h->head; b; b = b->next) {
        for (size_t i = 0; i < b->nused; i++) {
            if (b->skip[i]) continue;             /* one read to skip a hole */
            n++;
            if (fn(b->elems + i * h->elem_size, user)) return n;
        }
    }
    return n;
}

static size_t wb_lv_hive_live(const wb_lv_hive *h) { return h ? h->live : 0; }

/* Bytes actually held: every block's capacity, whether full or not. This is the
 * number a budget and collectgarbage("count") must use -- capacity is what the
 * process pays for, not the live count. */
static size_t wb_lv_hive_bytes(const wb_lv_hive *h) {
    if (!h) return 0;
    return h->nblocks * (h->block_cap * h->elem_size + h->block_cap + sizeof(wb_lv_hive_block))
         + h->fcap * (sizeof(wb_lv_hive_block *) + sizeof(size_t));
}

/* The invariant that makes a dropped scope a marked slot rather than garbage
 * that still looks valid. Returns 1 when consistent. */
static int wb_lv_hive_validate(const wb_lv_hive *h) {
    if (!h) return 0;
    size_t live = 0, nblocks = 0;
    for (const wb_lv_hive_block *b = h->head; b; b = b->next) {
        size_t bl = 0;
        for (size_t i = 0; i < b->cap; i++) {
            if (i >= b->nused) continue;   /* never handed out: not part of the hive */
            if (!b->skip[i]) bl++;
        }
        if (bl != b->live) return 0;
        live += bl;
        nblocks++;
    }
    if (live != h->live) return 0;
    if (nblocks != h->nblocks) return 0;
    /* every freelist entry must be a dropped slot in a real block */
    for (size_t i = 0; i < h->nfree; i++) {
        wb_lv_hive_block *b = h->fblk[i];
        size_t slot = h->fslot[i];
        if (!b || slot >= b->cap || !b->skip[slot]) return 0;
    }
    return 1;
}

#endif /* WB_LV_HIVE_H */
