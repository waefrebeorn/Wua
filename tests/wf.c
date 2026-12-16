/* wf.c -- the minimal host the parity runner uses: run one Lua file, report the error.
 *
 * It lives in the repo so a script can be timed against THIS interpreter without going
 * through the suite runner's temp directory (which is pruned, and gone by the time anyone
 * wants to compare numbers).
 *
 *     make wf && ./build/wf.exe bench.lua
 *
 * Anything needing the full stack budget must be built with the same defines the runner uses:
 * -DWB_LV_MAX_EVAL_DEPTH=2000 -DWB_LV_MAX_CALL=2000 -Wl,--stack,33554432
 */
#include "wb_lv.h"

#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: wf <file.lua>\n");
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) {
        fprintf(stderr, "cannot open %s\n", argv[1]);
        return 2;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1);
    if (!b) return 2;
    size_t got = fread(b, 1, (size_t)n, f);
    b[got] = 0;
    fclose(f);

    wb_lv *L = wb_lv_new();
    const char *err = wb_lv_run_args_n(L, b, got, argv[1], argc - 2, argv + 2);
    free(b);
    if (err) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    wb_lv_free(L);
    return 0;
}
