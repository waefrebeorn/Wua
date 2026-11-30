/* Tests the one property the rest of Wua will depend on: a live slot's address
 * never moves, a dropped slot is marked, and dropped slots are reused before
 * new blocks are made (docs/wua-hivememory.md). */
#include "../src/wb_lv_hive.h"
#include <stdio.h>
#include <stdlib.h>

static void *a(void *u, size_t n) { (void)u; return malloc(n); }
static void  f(void *u, void *p) { (void)u; free(p); }

static int sum_cb(void *elem, void *user) { *(int *)user += *(int *)elem; return 0; }

int main(void) {
    int fails = 0;
    wb_lv_hive h;
    wb_lv_hive_init(&h, sizeof(int), 4, a, f, NULL);

    /* 100 live slots across several blocks; every address recorded */
    int *keep[100];
    for (int i = 0; i < 100; i++) {
        keep[i] = (int *)wb_lv_hive_emit(&h);
        *keep[i] = i;
    }
    int moved = 0;
    for (int i = 0; i < 100; i++) if (*keep[i] != i) moved++;
    printf("stable: %s (moved %d)\n", moved ? "FAIL" : "ok", moved);
    if (moved) fails++;

    /* drop the odd slots, then emit again: the freelist must be used first */
    size_t blocks_before = h.nblocks;
    for (int i = 1; i < 100; i += 2) wb_lv_hive_drop(&h, keep[i]);
    int *again[50];
    for (int i = 0; i < 50; i++) again[i] = (int *)wb_lv_hive_emit(&h);
    printf("reuse: %zu emits, %zu reuses, blocks %zu -> %zu %s\n",
           h.emits, h.reuses, blocks_before, h.nblocks,
           (h.reuses == 50 && h.nblocks == blocks_before) ? "ok" : "FAIL");
    if (!(h.reuses == 50 && h.nblocks == blocks_before)) fails++;

    /* the survivors still hold their values */
    int bad = 0;
    for (int i = 0; i < 100; i += 2) if (*keep[i] != i) bad++;
    printf("survivors: %s (bad %d)\n", bad ? "FAIL" : "ok", bad);
    if (bad) fails++;

    /* foreach visits exactly the live slots, skipping holes */
    int total = 0;
    size_t visited = wb_lv_hive_foreach(&h, sum_cb, &total);
    printf("foreach: visited %zu live %zu %s\n", visited, wb_lv_hive_live(&h),
           visited == wb_lv_hive_live(&h) ? "ok" : "FAIL");
    if (visited != wb_lv_hive_live(&h)) fails++;

    /* a dropped pointer no longer locates, a live one does. `again[0]` is not
     * the right probe: it names a slot that was just re-emitted, so it is LIVE
     * again -- dropping it first is what makes the check meaningful. */
    int *dead = (int *)wb_lv_hive_emit(&h);
    wb_lv_hive_drop(&h, dead);
    printf("locate: dropped %s live %s\n",
           wb_lv_hive_locate(&h, dead, NULL, NULL) ? "FAIL" : "ok",
           wb_lv_hive_locate(&h, keep[0], NULL, NULL) ? "ok" : "FAIL");
    if (wb_lv_hive_locate(&h, dead, NULL, NULL) || !wb_lv_hive_locate(&h, keep[0], NULL, NULL)) fails++;

    printf("validate: %s\n", wb_lv_hive_validate(&h) ? "ok" : "FAIL");
    if (!wb_lv_hive_validate(&h)) fails++;

    printf("bytes: %zu over %zu blocks\n", wb_lv_hive_bytes(&h), h.nblocks);
    wb_lv_hive_clear(&h);
    printf(fails ? "FAILED %d\n" : "all ok\n", fails);
    return fails != 0;
}
