/* probe: does a host function registered by name actually get called? */
#include "wb_lv.h"
#include <stdio.h>
#include <string.h>

static wb_lv_value echo(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    fprintf(stderr, "[echo called with %d args]\n", n);
    for (int i = 0; i < n; i++) fprintf(stderr, "  arg%d = %s\n", i, wb_lv_tostring(args[i]));
    return wb_lv_nil();
}

int main(void) {
    wb_lv *L = wb_lv_new();
    wb_lv_register_global(L, "echo", echo, NULL);
    const char *e = wb_lv_run(L, "echo(3 + 4 * 2, '|', 10 - 2)\n", "t1");
    fprintf(stderr, "run returned: %s\n", e ? e : "(no error)");
    e = wb_lv_run(L, "echo((string.gsub('abc', '%a', {a='X', b='Y'})))\n", "t3");
    fprintf(stderr, "run3 returned: %s\n", e ? e : "(no error)");
    e = wb_lv_run(L, "echo(string.gsub('abc', '%a', {a='X', b='Y'}))\n", "t4");
    fprintf(stderr, "run4 returned: %s\n", e ? e : "(no error)");
    e = wb_lv_run(L, "x = 5\ny = 3\nlocal z = x + y\necho(z, '|', x * y)\n", "t2");
    fprintf(stderr, "run2 returned: %s\n", e ? e : "(no error)");
    return 0;
}
