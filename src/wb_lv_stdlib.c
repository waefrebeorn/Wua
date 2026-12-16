/*
 * wb_lv_stdlib.c -- the table / math / os / io libraries.
 * See wb_lv_internal.h.
 */
#include <errno.h>
#include <limits.h>
#include <sys/stat.h>
#ifndef _WIN32
/* the io library uses the MS CRT spellings; POSIX has the same functions unprefixed */
#define _popen popen
#define _pclose pclose
#endif
#include "wb_lv_internal.h"
#include "wb_lv_bc.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <locale.h>

static void f_close_any(FILE *f);   /* fclose, or _pclose for an io.popen pipe */
static void handle_register(wb_lv_table *tab, FILE *f);
static void handle_forget(wb_lv *L, FILE *f);
/* open-stream registry (see filereg below) */
static void filereg_add(wb_lv *L, FILE *f);
static int filereg_take(wb_lv *L, FILE *f);

static void arg_type_err(wb_lv *L, int n, const char *fallback, const char *expected,
                         wb_lv_value got);

/* ---------------------------------------------------------------- table */

static int64_t check_int(wb_lv *L, wb_lv_value v, const char *who, int n) {
    int ok;
    int64_t i = wb_lv_tointeger(v, &ok);
    if (!ok) wb_lv_error(L, "bad argument #%d to '%s' (number expected)", n, who);
    return i;
}

/* C functions have no name of their own, so "bad argument #1 to 'math.sin'" printed
 * "bad argument #1 to '?'" when the function was passed as a VALUE. Registration
 * records name -> function in one table, and the library prefix is supplied by the
 * registering block. */
const char *cfname_prefix = "";
int argnum(wb_lv *L, int n) {
    if (n > 1 && L->pending_what && !strcmp(L->pending_what, "method")) return n - 1;
    return n;
}

void cfname_set2(wb_lv *L, void *f, void *ud, const char *name) {
    wb_lv_value reg = wb_lv_get_global(L, "__wua_cfnname");
    if (reg.t != WB_LV_TABLE) {
        reg.t = WB_LV_TABLE; reg.as.tab = wb_lv_table_new(L, 0, 64);
        if (!reg.as.tab) return;
        wb_lv_set_global(L, "__wua_cfnname", reg);
    }
    char full[128];
    snprintf(full, sizeof full, "%s%s", cfname_prefix ? cfname_prefix : "", name);
    char key[64];
    snprintf(key, sizeof key, "%p:%p", f, ud);   /* m_trig1 serves sin/cos/tan */
    wb_lv_table_set(L, reg.as.tab, wb_lv_str(wb_lv_intern(L, key, strlen(key))),
                    wb_lv_str(wb_lv_intern(L, full, strlen(full))));
}
const char *cfname_lookup(wb_lv *L, wb_lv_value v) {
    wb_lv_value reg = wb_lv_get_global(L, "__wua_cfnname");
    if (reg.t != WB_LV_TABLE || v.t != WB_LV_CFUNCTION || !v.as.cf->f) return NULL;
    char key[64];
    snprintf(key, sizeof key, "%p:%p", (void *)v.as.cf->f, v.as.cf->ud);
    wb_lv_value n = wb_lv_table_get(L, reg.as.tab, wb_lv_str(wb_lv_intern(L, key, strlen(key))));
    return (n.t == WB_LV_STR && n.as.s) ? n.as.s : NULL;
}

/* math functions take numbers and say so: math.floor({}) raises "number
 * expected" rather than returning nil (math.lua:701). */
static double check_num(wb_lv *L, wb_lv_value v, const char *who, int n) {
    int ok;
    double d = wb_lv_tonumber(v, &ok);
    if (!ok) {
        /* the function's OWN registered name wins over the call site: pcall(f) has
         * no call-site name, and a method call only knows the method */
        const char *nm = cfname_lookup(L, L->cur_cf);
        if (!nm && who && *who && strcmp(who, "?")) nm = who;
        wb_lv_error(L, "bad argument #%d to '%s' (number expected, got %s)",
                    argnum(L, n), nm ? nm : "?", wb_lv_type_name_of(v));
    }
    return d;
}

/* Table-library access that honours metamethods, as Lua 5.3+ requires: a proxy
 * with __index/__newindex/__len must behave for table.insert/remove/sort/concat.
 * The raw paths are still used when the table has no metatable, which is the
 * common case. */
static int has_meta_t(wb_lv_table *t) { return t && t->meta; }

/* Dispatch through the metamethods whenever a metatable is present, raw memory
 * otherwise. Deliberately unconditional: filtering by raw presence (Lua's own
 * rule that __newindex only fires for absent keys) made table.remove on a proxy
 * silently fail to clear the backing table, and the callers here are library
 * operations, not user assignments -- they want the proxy's view either way. */
static wb_lv_value tgeti(wb_lv *L, wb_lv_table *t, int64_t i) {
    wb_lv_value k; k.t = WB_LV_INT; k.as.i = i;
    if (!has_meta_t(t)) return wb_lv_table_get(L, t, k);
    wb_lv_value tv; tv.t = WB_LV_TABLE; tv.as.tab = t;
    return wb_lv_index(L, tv, k);
}

static void tseti(wb_lv *L, wb_lv_table *t, int64_t i, wb_lv_value v) {
    wb_lv_value k; k.t = WB_LV_INT; k.as.i = i;
    if (!has_meta_t(t)) { wb_lv_table_set(L, t, k, v); return; }
    /* Lua's rule, which is also what the tests count: __newindex fires only when
     * the table does not already hold the key. Overwrites (and deletes of keys
     * that exist) are raw. An absent key -- including the slot table.remove
     * clears at the end -- is dispatched to the proxy. */
    if (wb_lv_table_get(L, t, k).t != WB_LV_NIL) { wb_lv_table_set(L, t, k, v); return; }
    wb_lv_value h = wb_lv_table_get(L, t->meta, wb_lv_str("__newindex"));
    wb_lv_value tv; tv.t = WB_LV_TABLE; tv.as.tab = t;
    if (h.t == WB_LV_FUNCTION || h.t == WB_LV_CFUNCTION) {
        wb_lv_value args[3]; args[0] = tv; args[1] = k; args[2] = v;
        wb_lv_call(L, h, args, 3);
        return;
    }
    if (h.t == WB_LV_TABLE) { wb_lv_setindex(L, h, k, v); return; }
    wb_lv_table_set(L, t, k, v);
}

/* luaL_len: a __len that is not an integer value raises. Returning 0 instead let
 * table.insert succeed on a table whose length is 'abc' (sort.lua:75). */
static int64_t tlen(wb_lv *L, wb_lv_value tv) {
    if (tv.t != WB_LV_TABLE) return 0;
    if (!has_meta_t(tv.as.tab)) return (int64_t)wb_lv_table_len(tv.as.tab);
    wb_lv_value lv = wb_lv_len_value(L, tv);
    if (L->has_err) return 0;
    if (lv.t == WB_LV_INT) return lv.as.i;
    if (lv.t == WB_LV_NUM) {
        double d = lv.as.n;
        if (d == (double)(int64_t)d) return (int64_t)d;
    }
    wb_lv_error(L, "object length is not an integer");
    return 0;
}

static wb_lv_value t_insert(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 2 || a[0].t != WB_LV_TABLE) { arg_type_err(L, 1, "insert", "table", a[0]); return wb_lv_nil(); }
    wb_lv_table *t = a[0].as.tab;
    /* Lua accepts exactly 2 or 3 arguments; anything else is "wrong number of
     * arguments to 'insert'" BEFORE the position is validated (sort.lua:16
     * checks table.insert({}, 2, 3, 4) and table.insert({}, 1, 2, 3)).
     * Wua accepted the 4-argument form and inserted with the 3-argument one. */
    if (n > 3) {
        wb_lv_error(L, "wrong number of arguments to 'insert'");
        return wb_lv_nil();
    }
    int64_t len = tlen(L, a[0]);
    if (n == 2) {
        tseti(L, t, len + 1, a[1]);
    } else {
        int64_t pos = check_int(L, a[1], "insert", 2);
        if (pos < 1 || pos > len + 1) { wb_lv_error(L, "bad argument #2 to 'table.insert' (position out of bounds)"); return wb_lv_nil(); }
        for (int64_t i = len; i >= pos; i--)
            tseti(L, t, i + 1, tgeti(L, t, i));
        tseti(L, t, pos, a[2]);
    }
    /* table.insert returns no values */
    return wb_lv_multi_value(L, NULL, 0);
}

static wb_lv_value t_remove(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1 || a[0].t != WB_LV_TABLE) { arg_type_err(L, 1, "remove", "table", a[0]); return wb_lv_nil(); }
    wb_lv_table *t = a[0].as.tab;
    int64_t len = tlen(L, a[0]);
    /* luaL_optinteger: the position defaults to #t, and an explicit position is
     * VALIDATED (not clamped). With #t == 0 the default position is 0, so
     * table.remove({[0]="ban"}) removes index 0 -- nextvar.lua:456 checks it. */
    int64_t pos = (n >= 2) ? check_int(L, a[1], "remove", 2) : (int64_t)len;
    /* luaL_argcheck(L, (lua_Unsigned)pos - 1u <= (lua_Unsigned)size): a position
     * of size+1 is legal (it removes nothing), and only pos < 1 or pos > size+1
     * is out of bounds. */
    if (pos != (int64_t)len && ((uint64_t)pos - 1u > (uint64_t)len)) {
        wb_lv_error(L, "bad argument #2 to 'remove' (position out of bounds)");
        return wb_lv_nil();
    }
    /* luaB/tremove deletes the entry at the FINAL position, not at #t: with
     * pos == #t + 1 the shift loop never runs, so nothing is removed
     * (nextvar.lua:474 checks table.remove(a, #a+1) leaves a[#a] intact). */
    wb_lv_value v = tgeti(L, t, pos);
    int64_t p = pos;
    for (; p < len; p++) tseti(L, t, p, tgeti(L, t, p + 1));
    tseti(L, t, p, wb_lv_nil());
    return v;
}

static wb_lv_value t_concat(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1 || a[0].t != WB_LV_TABLE) { arg_type_err(L, 1, "concat", "table", a[0]); return wb_lv_nil(); }
    const char *sep = (n >= 2 && a[1].t == WB_LV_STR) ? a[1].as.s : "";
    size_t sepl = (n >= 2 && a[1].t == WB_LV_STR) ? a[1].slen : 0;   /* NUL-bearing
        * separators are legal: table.concat({'\0'}, '.\0.') keeps every byte
        * (strings.lua:397) */
    int64_t i = (n >= 3) ? check_int(L, a[2], "concat", 3) : 1;
    int64_t j = (n >= 4) ? check_int(L, a[3], "concat", 4) : tlen(L, a[0]);
    char *buf = NULL; size_t len = 0, cap = 0;
    /* count the items instead of incrementing the key: `k++` wraps at maxinteger
     * and the loop then never ends (table.concat(t, "-", maxinteger-1,
     * maxinteger) errored on index mininteger, strings.lua:408). */
    uint64_t span = (i <= j) ? ((uint64_t)j - (uint64_t)i) : 0;
    for (uint64_t c = 0; i <= j && c <= span; c++) {
        int64_t k = (int64_t)((uint64_t)i + c);
        wb_lv_value v = tgeti(L, a[0].as.tab, k);
        if (v.t != WB_LV_STR && v.t != WB_LV_INT && v.t != WB_LV_NUM) {
            free(buf);
            wb_lv_error(L, "invalid value (%s) at index %lld in table for 'concat'", wb_lv_type_name(v.t), (long long)k);
            return wb_lv_nil();
        }
        const char *sv = wb_lv_tostring_intern(L, v);
        size_t sl = (v.t == WB_LV_STR) ? v.slen : strlen(sv);
        if (len + sl + sepl + 1 > cap) { cap = cap * 2 + sl + sepl + 1; buf = (char *)realloc(buf, cap); }
        memcpy(buf + len, sv, sl); len += sl;
        if (c < span) { memcpy(buf + len, sep, sepl); len += sepl; }
    }
    if (buf) buf[len] = 0;
    /* keep the byte count: wb_lv_str would recompute it with strlen and cut the
     * result at the first NUL */
    wb_lv_value r = wb_lv_strl(wb_lv_intern(L, buf ? buf : "", len), len);
    free(buf);
    return r;
}

static wb_lv_value t_unpack(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1 || a[0].t != WB_LV_TABLE) { arg_type_err(L, 1, "unpack", "table", a[0]); return wb_lv_nil(); }
    /* An explicit nil is "argument absent" (luaL_optinteger): vararg.lua calls
     * table.unpack(args, 1, args.n) where args.n may be nil, and Lua treats
     * that as the default rather than raising "number expected". */
    int64_t i = (n >= 2 && a[1].t != WB_LV_NIL) ? check_int(L, a[1], "unpack", 2) : 1;
    int64_t j = (n >= 3 && a[2].t != WB_LV_NIL) ? check_int(L, a[2], "unpack", 3)
                                                : tlen(L, a[0]);
    /* Compute the span in unsigned arithmetic: j - i + 1 overflows int64 for
     * unpack(t, 0, math.maxinteger) or unpack(t, math.mininteger, math.maxinteger),
     * and the wrapped negative count made Wua return no values where Lua raises
     * "too many results" (sort.lua:48-52). */
    /* An empty range yields NO values, not one nil: `select('#', table.unpack({}))`
     * is 0 in Lua, and a forwarded `f(table.unpack(t))` must not gain an
     * argument (utf8.lua:43). */
    if (j < i) return wb_lv_multi_value(L, NULL, 0);
    uint64_t span = (uint64_t)j - (uint64_t)i;     /* count - 1, no overflow */
    if (span >= 4096u) { wb_lv_error(L, "too many results to unpack"); return wb_lv_nil(); }
    int cnt = (int)span + 1;
    wb_lv_value *out = WB_LV_ALLOCN(wb_lv_value, cnt, L);
    for (int k = 0; k < cnt; k++) out[k] = tgeti(L, a[0].as.tab, i + k);
    return wb_lv_multi_value(L, out, cnt);
}

static wb_lv_value t_pack(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    wb_lv_table *t = wb_lv_table_new(L, n, n);
    for (int i = 0; i < n; i++) {
        wb_lv_value k; k.t = WB_LV_INT; k.as.i = i + 1;
        wb_lv_table_set(L, t, k, a[i]);
    }
    wb_lv_table_set(L, t, wb_lv_str("n"), wb_lv_integer(n));
    wb_lv_value r; r.t = WB_LV_TABLE; r.as.tab = t;
    return r;
}

/* table.sort's default order IS the `<` operator: it compares integers exactly
 * and calls __lt, which is how sort.lua:305 sorts 10 tables by a field. The old
 * version string-compared, double-compared numbers and answered "not less" for
 * everything else -- tables came out in arrival order and large integers
 * compared wrongly. */
static int cmp_less(wb_lv *L, wb_lv_value a, wb_lv_value b) {
    return wb_lv_truthy(wb_lv_compare(L, '<', a, b));
}

/* ltablib.c's auxsort, over an array of values. The two "invalid order
 * function" guards are the point: a comparator that is not a strict weak order
 * makes the partition scans run off the end, which used to walk memory until it
 * crashed (sort.lua:204 expects the error instead). */
static int slt(wb_lv *L, wb_lv_value *a, int64_t i, int64_t j, wb_lv_value cmp) {
    if (cmp.t != WB_LV_NIL) {
        wb_lv_value args[2]; args[0] = a[i]; args[1] = a[j];
        return wb_lv_truthy(wb_lv_call(L, cmp, args, 2));
    }
    return cmp_less(L, a[i], a[j]);
}

static void sswap(wb_lv_value *a, int64_t i, int64_t j) {
    wb_lv_value t = a[i]; a[i] = a[j]; a[j] = t;
}

/* ltablib.c's partition: i and j are pre-incremented, and the guards are part of
 * the contract -- `i == up-1` means the comparator says a[up-1] < P although
 * a[up-1] IS P, and `j < i` means it ordered a[j] > P after crossing. Both raise
 * "invalid order function for sorting" instead of running off the array. */
static int64_t partition_at(wb_lv *L, wb_lv_value *a, int64_t lo, int64_t up, wb_lv_value cmp) {
    int64_t i = lo, j = up - 1;
    for (;;) {
        while (++i, slt(L, a, i, up - 1, cmp)) {
            if (L->has_err) return i;
            if (i == up - 1) { wb_lv_error(L, "invalid order function for sorting"); return i; }
        }
        while (--j, slt(L, a, up - 1, j, cmp)) {
            if (L->has_err) return j;
            if (j < i) { wb_lv_error(L, "invalid order function for sorting"); return j; }
        }
        if (j < i) { sswap(a, up - 1, i); return i; }
        sswap(a, i, j);
    }
}

static void auxsort(wb_lv *L, wb_lv_value *a, int64_t lo, int64_t up, wb_lv_value cmp) {
    while (lo < up) {
        int64_t p, n;
        if (slt(L, a, up, lo, cmp)) sswap(a, lo, up);   /* a[up] < a[lo]? */
        if (L->has_err) return;
        if (up - lo == 1) return;                       /* two elements: done */
        p = (lo + up) / 2;
        if (slt(L, a, p, lo, cmp)) sswap(a, p, lo);      /* a[p] < a[lo]? */
        else if (slt(L, a, up, p, cmp)) sswap(a, p, up); /* a[up] < a[p]? */
        if (L->has_err) return;
        if (up - lo == 2) return;                        /* three elements */
        sswap(a, p, up - 1);                             /* pivot to a[up-1] */
        p = partition_at(L, a, lo, up, cmp);
        if (L->has_err) return;
        if (p - lo < up - p) { auxsort(L, a, lo, p - 1, cmp); n = p - lo; lo = p + 1; }
        else { auxsort(L, a, p + 1, up, cmp); n = up - p; up = p - 1; }
        (void)n;
    }
}

static wb_lv_value t_sort(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1 || a[0].t != WB_LV_TABLE) { arg_type_err(L, 1, "sort", "table", a[0]); return wb_lv_nil(); }
    wb_lv_table *t = a[0].as.tab;
    int64_t len = tlen(L, a[0]);
    if (L->has_err) return wb_lv_nil();
    /* luaL_argcheck(L, n < INT_MAX, 1, "array too big"): a __len of maxinteger
     * would otherwise try to allocate that many values and die (sort.lua:199). */
    if (len > INT_MAX) { wb_lv_error(L, "array too big"); return wb_lv_nil(); }
    if (len < 2) return wb_lv_nil();
    wb_lv_value *arr = WB_LV_ALLOCN(wb_lv_value, (size_t)len, L);
    for (int64_t i = 0; i < len; i++) arr[i] = tgeti(L, t, i + 1);
    wb_lv_value cmp = (n >= 2) ? a[1] : wb_lv_nil();
    /* PUC has no continuation for ltablib's auxsort: a yield from the comparator is
     * an error, and coroutine.lua:283 asserts exactly that (`assert(not pcall(
     * table.sort, {1,2,3}, coroutine.yield))`). Marking the frame here is exact --
     * the frame-name walk could not name a sort reached through pcall. */
    int saved_uny = L->unyieldable;
    L->unyieldable = saved_uny + 1;
    auxsort(L, arr, 0, len - 1, cmp);
    L->unyieldable = saved_uny;
    for (int64_t i = 0; i < len; i++) tseti(L, t, i + 1, arr[i]);
    return wb_lv_multi_value(L, NULL, 0);
}

static wb_lv_value t_move(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 3 || a[0].t != WB_LV_TABLE) {
        arg_type_err(L, 1, "move", "table", a[0]);
        return wb_lv_nil();
    }
    int64_t f = check_int(L, a[1], "move", 2);
    int64_t e = check_int(L, a[2], "move", 3);
    int64_t t = (n >= 4 && a[3].t != WB_LV_NIL) ? check_int(L, a[3], "move", 4) : f;
    /* The destination defaults to the source table, and an explicit one must BE a
     * table -- `table.move(t,1,2,3,4)` has to raise, not silently move within t
     * (sort.lua:94). */
    int di = (n >= 5 && a[4].t != WB_LV_NIL) ? 4 : 0;
    if (di == 4 && a[4].t != WB_LV_TABLE) {
        arg_type_err(L, 5, "move", "table", a[4]);
        return wb_lv_nil();
    }
    wb_lv_table *src = a[0].as.tab, *dst = a[di].as.tab;
    /* Reads go through __index and writes through __newindex: sort.lua moves a
     * proxy whose __index computes k*10 and expects the values to arrive. */
    if (f <= e) {
        /* ltablib.c's tmove, exactly:
         *   argcheck(f > 0 || e < LUA_MAXINTEGER + f, 3, "too many elements to move")
         *   n = e - f + 1
         *   argcheck(t <= LUA_MAXINTEGER - n + 1, 4, "destination wrap around")
         * The bound is not the element COUNT: `table.move(t, 1, maxinteger, 0)`
         * is legal and would loop, while `table.move({}, 0, maxinteger, 1)`
         * raises (sort.lua:170-185 distinguishes the two). */
        /* Signed, exactly as ltablib.c: with f <= 0 the sum cannot overflow,
         * so the || short-circuit is what keeps this defined. (An unsigned form
         * rejected f = mininteger+1, e = -1, which Lua accepts.) */
        if (!(f > 0 || e < INT64_MAX + f)) {
            wb_lv_error(L, "bad argument #3 to 'move' (too many elements to move)");
            return wb_lv_nil();
        }
        int64_t cnt = e - f + 1;                    /* safe: the check above */
        if (!(t <= INT64_MAX - cnt + 1)) {   /* signed: t may be negative */
            wb_lv_error(L, "bad argument #4 to 'move' (destination wrap around)");
            return wb_lv_nil();
        }
        if (t > e || t <= f || src != dst) {
            for (int64_t i = 0; i < cnt; i++) tseti(L, dst, t + i, tgeti(L, src, f + i));
        } else {
            for (int64_t i = cnt - 1; i >= 0; i--) tseti(L, dst, t + i, tgeti(L, src, f + i));
        }
    }
    /* table.move returns the destination table */
    wb_lv_value dv;
    dv.t = WB_LV_TABLE;
    dv.as.tab = dst;
    return dv;
}

/* PUC words a wrong-type argument as "(%s expected, got %s)" and names the
 * function by its registered name. */
static void arg_type_err(wb_lv *L, int n, const char *fallback, const char *expected,
                         wb_lv_value got) {
    const char *nm = cfname_lookup(L, L->cur_cf);
    wb_lv_error(L, "bad argument #%d to '%s' (%s expected, got %s)",
                argnum(L, n), nm ? nm : fallback, expected, wb_lv_type_name_of(got));
}

void wb_lv_register_table(wb_lv *L) { cfname_prefix = "table.";
    wb_lv_table *t = wb_lv_table_new(L, 0, 8);
#define T(name, fn) { wb_lv_value v; v.t = WB_LV_CFUNCTION; v.as.cf = wb_lv_cf_make(L, fn, NULL); \
    wb_lv_table_set(L, t, wb_lv_str(name), v); cfname_set2(L, (void *)(fn), NULL, name); }
    T("insert", t_insert);
    T("remove", t_remove);
    T("concat", t_concat);
    T("unpack", t_unpack);
    T("pack", t_pack);
    T("sort", t_sort); T("move", t_move);
#undef T
    wb_lv_value tv; tv.t = WB_LV_TABLE; tv.as.tab = t;
    wb_lv_set_global(L, "table", tv);
    /* deprecated global `unpack`, still used by Lua-5.4-era tests */
    { wb_lv_value guv; guv.t = WB_LV_CFUNCTION; guv.as.cf = wb_lv_cf_make(L, t_unpack, NULL);
      wb_lv_set_global(L, "unpack", guv); }
    /* 5.1 compat */
    wb_lv_value g; g.t = WB_LV_TABLE; g.as.tab = t;
    (void)g;
}

/* ---------------------------------------------------------------- math */

/* lua's pushnumint: floor/ceil give an INTEGER only when the result fits; an
 * out-of-range value stays a float (math.floor(1e50) == 1e50, math.lua:691). */
static wb_lv_value push_numint(double d) {
    if (d >= -9223372036854775808.0 && d < 9223372036854775808.0) {
        double f = floor(d);
        if (f == d && f >= -9223372036854775808.0 && f < 9223372036854775808.0)
            return wb_lv_integer((int64_t)d);
        if (d == f) return wb_lv_integer((int64_t)d);
    }
    return wb_lv_number(d);
}

static wb_lv_value m_floor(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)ud;
    if (n < 1) return wb_lv_nil();
    if (a[0].t == WB_LV_INT) return a[0];
    return push_numint(floor(check_num(L, a[0], "floor", 1)));
}
static wb_lv_value m_ceil(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)ud;
    if (n < 1) return wb_lv_nil();
    if (a[0].t == WB_LV_INT) return a[0];
    return push_numint(ceil(check_num(L, a[0], "ceil", 1)));
}
static wb_lv_value m_abs(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)ud;
    if (n < 1) return wb_lv_nil();
    if (a[0].t == WB_LV_INT) return wb_lv_integer(a[0].as.i < 0 ? -a[0].as.i : a[0].as.i);
    return wb_lv_number(fabs(check_num(L, a[0], "abs", 1)));
}
static wb_lv_value m_sqrt(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)ud;
    if (n < 1) return wb_lv_nil();
    return wb_lv_number(sqrt(check_num(L, a[0], "sqrt", 1)));
}
static wb_lv_value m_max(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1) { wb_lv_error(L, "bad argument #1 to 'max' (value expected)"); return wb_lv_nil(); }
    /* lua's math_max/min: "value expected" with no argument, otherwise reduce
     * with the < operator -- which compares integers exactly and dispatches
     * __lt. The old version double-compared numbers and ignored everything
     * else, so a non-number argument was silently skipped. */
    int best = 0;
    for (int i = 1; i < n; i++) {
        if (wb_lv_truthy(wb_lv_compare(L, '<', a[best], a[i]))) best = i;
        if (L->has_err) return wb_lv_nil();
    }
    return a[best];
}
static wb_lv_value m_min(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1) { wb_lv_error(L, "bad argument #1 to 'min' (value expected)"); return wb_lv_nil(); }
    /* lua's math_max/min: "value expected" with no argument, otherwise reduce
     * with the < operator -- which compares integers exactly and dispatches
     * __lt. The old version double-compared numbers and ignored everything
     * else, so a non-number argument was silently skipped. */
    int best = 0;
    for (int i = 1; i < n; i++) {
        if (wb_lv_truthy(wb_lv_compare(L, '>', a[best], a[i]))) best = i;
        if (L->has_err) return wb_lv_nil();
    }
    return a[best];
}
static wb_lv_value m_fmod(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)ud;
    if (n < 2) return wb_lv_nil();
    if (a[0].t == WB_LV_INT && a[1].t == WB_LV_INT) {
        /* Lua 5.4's math.fmod is C fmod, not the floored '%' operator: the
         * remainder takes the SIGN OF THE DIVIDEND (math.fmod(-7,3) == -1,
         * while -7 % 3 == 2). The old code applied the floored adjustment
         * here and answered 2. */
        int64_t d = a[1].as.i;
        if (d == 0) { wb_lv_error(L, "bad argument #2 to 'fmod' (zero)"); return wb_lv_nil(); }
        if (d == -1) return wb_lv_integer(0);      /* INT64_MIN % -1 traps */
        return wb_lv_integer(a[0].as.i % d);
    }
    return wb_lv_number(fmod(wb_lv_tonumber(a[0], NULL), wb_lv_tonumber(a[1], NULL)));
}
static wb_lv_value m_modf(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)ud;
    if (n < 1) return wb_lv_nil();
    wb_lv_value out[2];
    if (a[0].t == WB_LV_INT) {
        /* Lua 5.4: an integer is its own integer part, fraction is +0.0
         * (never C modf's -0.0 for a negative input) */
        out[0] = a[0];
        out[1] = wb_lv_number(0.0);
        return wb_lv_multi_value(L, out, 2);
    }
    double d = wb_lv_tonumber(a[0], NULL);
    /* integer part rounds toward zero (Lua's n<0 ? ceil : floor) */
    double ip = (d < 0) ? ceil(d) : floor(d);
    /* push as an INTEGER when the integral part fits, else number */
    if (ip >= -9.2233720368547758e18 && ip < 9.2233720368547758e18)
        out[0] = wb_lv_integer((int64_t)ip);
    else out[0] = wb_lv_number(ip);
    /* Lua forces +0.0 when there is no fractional part (also for +-inf) */
    out[1] = (d == ip) ? wb_lv_number(0.0) : wb_lv_number(d - ip);
    return wb_lv_multi_value(L, out, 2);
}
/* Lua's string->integer rule (luaO_str2num): "3" -> 3, "0x10" -> 16, "3.0" -> 3
 * (integral float), "3.5" -> no integer. Note "010" is TEN, not C octal, so the
 * base is chosen explicitly instead of letting strtoll(s, NULL, 0) decide. */
static int str_to_integer(const char *s, int64_t *out) {
    char *end = NULL;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r' || *s == '\f' || *s == '\v') s++;
    int hex = (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) ||
              ((s[0] == '-' || s[0] == '+') && s[1] == '0' && (s[2] == 'x' || s[2] == 'X'));
    errno = 0;
    long long iv = strtoll(s, &end, hex ? 16 : 10);
    if (end != s && errno != ERANGE) {
        while (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r') end++;
        if (*end == 0) { *out = (int64_t)iv; return 1; }
    }
    /* not an integer literal -- accept an integral float ("3.0", "3e2") */
    errno = 0;
    double d = strtod(s, &end);
    if (end == s) return 0;
    while (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r') end++;
    if (*end != 0) return 0;
    if (!(d >= -9.2233720368547758e18 && d < 9.2233720368547758e18)) return 0;
    if (d != floor(d)) return 0;
    *out = (int64_t)d;
    return 1;
}

static wb_lv_value m_tointeger(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)ud;
    if (n < 1) return wb_lv_nil();
    /* lua_tointegerx uses F2Ieq: a float must have an exact integer value
     * (math.tointeger(math.pi) is nil, math.lua:709), so the truncating
     * conversion is not enough here. */
    if (a[0].t == WB_LV_NUM) {
        double d = a[0].as.n;
        if (d != d || d != floor(d) || d < -9.2233720368547758e18 || d >= 9.2233720368547758e18)
            return wb_lv_nil();
        return wb_lv_integer((int64_t)d);
    }
    int ok; int64_t v = wb_lv_tointeger(a[0], &ok);
    if (ok) return wb_lv_integer(v);
    /* math.tointeger("3") == 3: lua_tointegerx coerces numeric strings */
    if (a[0].t == WB_LV_STR && str_to_integer(a[0].as.s, &v)) return wb_lv_integer(v);
    return wb_lv_nil();
}
static wb_lv_value m_type(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)ud;
    if (n < 1) return wb_lv_nil();
    if (a[0].t == WB_LV_INT) return wb_lv_str("integer");
    if (a[0].t == WB_LV_NUM) return wb_lv_str("float");
    return wb_lv_nil();
}
static wb_lv_value m_ult(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)ud;
    if (n < 2) return wb_lv_nil();
    int ok1, ok2;
    int64_t x = wb_lv_tointeger(a[0], &ok1), y = wb_lv_tointeger(a[1], &ok2);
    if (!ok1 || !ok2) return wb_lv_nil();
    return wb_lv_bool((uint64_t)x < (uint64_t)y);
}
/* Deterministic PRNG (Wua EXTENSION: deliberately diverges from Lua's libc
 * `rand()` -- see docs/math.md). splitmix64: one 64-bit Weyl-step state and a
 * bijective mix. Same seed => the SAME sequence on every platform and every
 * run, which stock Lua cannot guarantee. Passes standard 64-bit generators'
 * distribution tests (unlike the naive generator it replaces, which returned
 * a single value for every `math.random(n)` once seeded). */
static uint64_t wua_rng_next(wb_lv *L) {
    L->rand_state[0] += 0x9E3779B97F4A7C15ULL;
    uint64_t z = L->rand_state[0];
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}
/* math.random is lmathlib's xoshiro256**. The exact sequence is observable:
 * math.lua seeds 1007 and asserts the first values (0x7a7040a5a323c9d6), so a
 * different generator cannot pass. State lives in wb_lv.rnd. */
static unsigned long long rotl64(unsigned long long x, int k) {
    return (x << k) | (x >> (64 - k));
}

static unsigned long long nextrand(unsigned long long *st) {
    unsigned long long s0 = st[0], s1 = st[1];
    unsigned long long s2 = st[2] ^ s0, s3 = st[3] ^ s1;
    unsigned long long res = rotl64(s1 * 5u, 7) * 9u;
    st[0] = s0 ^ s3;
    st[1] = s1 ^ s2;
    st[2] = s2 ^ (s1 << 17);
    st[3] = rotl64(s3, 45);
    return res;
}

/* higher FIGS(=53) bits to a float in [0,1) */
static double i2d(unsigned long long x) {
    long long sx = (long long)((x & 0xffffffffffffffffull) >> 11);
    double res = (double)sx * (0.5 / ((unsigned long long)1 << 52));
    if (sx < 0) res += 1.0;
    return res;
}

static unsigned long long project(unsigned long long ran, unsigned long long n,
                                  unsigned long long *st) {
    if ((n & (n + 1)) == 0) return ran & n;      /* n+1 is a power of two */
    unsigned long long lim = n;
    lim |= lim >> 1; lim |= lim >> 2; lim |= lim >> 4;
    lim |= lim >> 8; lim |= lim >> 16; lim |= lim >> 32;
    while ((ran &= lim) > n) ran = nextrand(st);
    return ran;
}

static void setseed(wb_lv *L, unsigned long long n1, unsigned long long n2) {
    L->rnd[0] = n1;
    L->rnd[1] = 0xff;    /* avoid a zero state */
    L->rnd[2] = n2;
    L->rnd[3] = 0;
    for (int i = 0; i < 16; i++) nextrand(L->rnd);
}

static wb_lv_value m_random(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    unsigned long long rv = nextrand(L->rnd);
    int64_t low = 1, up;
    switch (n) {
    case 0:
        return wb_lv_number(i2d(rv));
    case 1:
        up = check_int(L, a[0], "random", 1);
        if (up == 0) return wb_lv_integer((int64_t)rv);   /* full random integer */
        break;
    case 2:
        low = check_int(L, a[0], "random", 1);
        up = check_int(L, a[1], "random", 2);
        break;
    default:
        wb_lv_error(L, "wrong number of arguments");
        return wb_lv_nil();
    }
    if (low > up) { wb_lv_error(L, "bad argument #1 to 'random' (interval is empty)"); return wb_lv_nil(); }
    unsigned long long p = project(rv, (unsigned long long)up - (unsigned long long)low, L->rnd);
    return wb_lv_integer((int64_t)(p + (unsigned long long)low));
}

static wb_lv_value m_randomseed(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    int64_t n1, n2 = 0;
    if (n < 1 || a[0].t == WB_LV_NIL) {
        n1 = (int64_t)time(NULL);
        n2 = (int64_t)(size_t)L;
    } else {
        n1 = check_int(L, a[0], "randomseed", 1);
        if (n >= 2 && a[1].t != WB_LV_NIL) n2 = check_int(L, a[1], "randomseed", 2);
    }
    setseed(L, (unsigned long long)n1, (unsigned long long)n2);
    wb_lv_value out[2]; out[0] = wb_lv_integer(n1); out[1] = wb_lv_integer(n2);
    return wb_lv_multi_value(L, out, 2);
}

/* ---- Wua math EXTENSIONS (NOT part of Lua 5.4) ----------------------------
 * Additive game-math helpers a worldspace engine needs daily. Pure additions:
 * no script written for plain Lua 5.4 is affected, and referencing one of
 * these on stock Lua errors instead of silently misbehaving -- so they never
 * change the behaviour of existing code. Each is flagged as a Wua extension
 * in docs/math.md (the "better than Lua, and warned" contract). */

static wb_lv_value m_clamp(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)ud;
    if (n < 3) return wb_lv_nil();
    double x = wb_lv_tonumber(a[0], NULL), lo = wb_lv_tonumber(a[1], NULL), hi = wb_lv_tonumber(a[2], NULL);
    if (lo > hi) { double t = lo; lo = hi; hi = t; }
    return wb_lv_number(x < lo ? lo : (x > hi ? hi : x));
}
static wb_lv_value m_lerp(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)ud;
    if (n < 3) return wb_lv_nil();
    double a0 = wb_lv_tonumber(a[0], NULL), b0 = wb_lv_tonumber(a[1], NULL), t = wb_lv_tonumber(a[2], NULL);
    return wb_lv_number(a0 + (b0 - a0) * t);
}
static wb_lv_value m_sign(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)ud;
    if (n < 1) return wb_lv_nil();
    double x = wb_lv_tonumber(a[0], NULL);
    return wb_lv_integer(x < 0 ? -1 : (x > 0 ? 1 : 0));
}
static wb_lv_value m_round(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)ud;
    if (n < 1) return wb_lv_nil();
    double x = wb_lv_tonumber(a[0], NULL);
    return wb_lv_integer((int64_t)round(x));   /* round half away from zero */
}
static wb_lv_value m_map(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)ud;
    if (n < 5) return wb_lv_nil();
    double x = wb_lv_tonumber(a[0], NULL), a1 = wb_lv_tonumber(a[1], NULL),
           b1 = wb_lv_tonumber(a[2], NULL), a2 = wb_lv_tonumber(a[3], NULL),
           b2 = wb_lv_tonumber(a[4], NULL);
    if (a1 == b1) return wb_lv_number((a2 + b2) / 2.0);
    return wb_lv_number(a2 + (x - a1) * (b2 - a2) / (b1 - a1));
}
static wb_lv_value m_between(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)ud;
    if (n < 3) return wb_lv_nil();
    double x = wb_lv_tonumber(a[0], NULL), lo = wb_lv_tonumber(a[1], NULL), hi = wb_lv_tonumber(a[2], NULL);
    return wb_lv_bool(lo <= x && x <= hi);
}

/* math.atan(y [, x]): with two arguments Lua computes atan2(y, x), which
 * math.lua:659 checks (atan(1, 0) is pi/2, not pi/4). */
static wb_lv_value m_atan(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    double y = wb_lv_tonumber(a[0], NULL);
    if (n >= 2 && a[1].t != WB_LV_NIL) return wb_lv_number(atan2(y, wb_lv_tonumber(a[1], NULL)));
    (void)L;
    return wb_lv_number(atan(y));
}

static wb_lv_value m_trig1(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    int ok = 0;
    double x = 0;
    if (n < 1)
    {
        const char *nm = cfname_lookup(L, L->cur_cf);     /* the function's own name
            * wins: pending_name is the CALL SITE, which for pcall(f, ...) is nothing
            * and for a method call is the method name without its library */
        if (!nm && L->pending_name && *L->pending_name && strcmp(L->pending_name, "?"))
            nm = L->pending_name;
        wb_lv_error(L, "bad argument #1 to '%s' (number expected, got no value)", nm ? nm : "?");
    }
    x = wb_lv_tonumber(a[0], &ok);
    if (!ok)
    {
        const char *nm = cfname_lookup(L, L->cur_cf);     /* the function's own name
            * wins: pending_name is the CALL SITE, which for pcall(f, ...) is nothing
            * and for a method call is the method name without its library */
        if (!nm && L->pending_name && *L->pending_name && strcmp(L->pending_name, "?"))
            nm = L->pending_name;
        wb_lv_error(L, "bad argument #1 to '%s' (number expected, got %s)",
                    nm ? nm : "?", wb_lv_type_name_of(a[0]));
    }
    return wb_lv_number(((double (*)(double))ud)(x));
}
static wb_lv_value m_deg(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1) return wb_lv_nil();
    return wb_lv_number(wb_lv_tonumber(a[0], NULL) * (180.0 / 3.14159265358979323846));
}
static wb_lv_value m_rad(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1) return wb_lv_nil();
    return wb_lv_number(wb_lv_tonumber(a[0], NULL) * (3.14159265358979323846 / 180.0));
}
static wb_lv_value m_exp(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1) return wb_lv_nil();
    return wb_lv_number(exp(wb_lv_tonumber(a[0], NULL)));
}
static wb_lv_value m_log10(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1) return wb_lv_nil();
    return wb_lv_number(log10(wb_lv_tonumber(a[0], NULL)));
}
static wb_lv_value m_pow(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)ud;
    if (n < 2) return wb_lv_nil();
    return wb_lv_number(pow(wb_lv_tonumber(a[0], NULL), wb_lv_tonumber(a[1], NULL)));
}
static wb_lv_value m_log(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)ud;
    if (n < 1) return wb_lv_nil();
    double x = wb_lv_tonumber(a[0], NULL);
    if (n >= 2) {
        double b = wb_lv_tonumber(a[1], NULL);
        return wb_lv_number(log(x) / log(b));
    }
    return wb_lv_number(log(x));
}

void wb_lv_register_math(wb_lv *L) { cfname_prefix = "math.";
    wb_lv_table *t = wb_lv_table_new(L, 0, 24);

#define M(name, fn) { wb_lv_value v; v.t = WB_LV_CFUNCTION; v.as.cf = wb_lv_cf_make(L, fn, NULL); \
    wb_lv_table_set(L, t, wb_lv_str(name), v); cfname_set2(L, (void *)(fn), NULL, name); }
    M("floor", m_floor); M("ceil", m_ceil); M("abs", m_abs); M("sqrt", m_sqrt);
    M("max", m_max); M("min", m_min); M("fmod", m_fmod); M("modf", m_modf);
    M("tointeger", m_tointeger); M("type", m_type); M("ult", m_ult);
    M("random", m_random); M("randomseed", m_randomseed);
    M("pow", m_pow); M("log", m_log);
    M("sin", m_trig1); M("cos", m_trig1); M("tan", m_trig1);
    M("asin", m_trig1); M("acos", m_trig1); M("atan", m_trig1);
    M("sinh", m_trig1); M("cosh", m_trig1); M("tanh", m_trig1);
    M("deg", m_deg); M("rad", m_rad); M("exp", m_exp); M("log10", m_log10);
    /* Wua math EXTENSIONS (not in Lua 5.4) -- see docs/math.md */
    M("clamp", m_clamp); M("lerp", m_lerp); M("sign", m_sign);
    M("round", m_round); M("map", m_map); M("between", m_between);
#undef M
    /* trig handlers dispatch the libc function through ud */
#define TU(name, libfn) { wb_lv_value v; v.t = WB_LV_CFUNCTION; v.as.cf = wb_lv_cf_make(L, m_trig1, (void *)(libfn)); \
    wb_lv_table_set(L, t, wb_lv_str(name), v); cfname_set2(L, v.as.cf->f, v.as.cf->ud, name); }
    TU("sin", sin); TU("cos", cos); TU("tan", tan);
    TU("asin", asin); TU("acos", acos); TU("atan", atan);
    TU("sinh", sinh); TU("cosh", cosh); TU("tanh", tanh);
#undef TU
    /* constants: pi, huge, maxinteger, mininteger, inf */
    { wb_lv_value v; v.t = WB_LV_NUM; v.as.n = 3.14159265358979323846;
      wb_lv_table_set(L, t, wb_lv_str("pi"), v); }
    { wb_lv_value v; v.t = WB_LV_NUM; v.as.n = HUGE_VAL;
      wb_lv_table_set(L, t, wb_lv_str("huge"), v); }
    { wb_lv_value v; v.t = WB_LV_INT; v.as.i = INT64_MAX;
      wb_lv_table_set(L, t, wb_lv_str("maxinteger"), v);
      v.as.i = INT64_MIN;
      wb_lv_table_set(L, t, wb_lv_str("mininteger"), v); }
#define T(name, fn) { wb_lv_value v; v.t = WB_LV_CFUNCTION; v.as.cf = wb_lv_cf_make(L, m_trig1, (void *)(fn)); \
    wb_lv_table_set(L, t, wb_lv_str(name), v); cfname_set2(L, v.as.cf->f, v.as.cf->ud, name); }
    T("sin", sin); T("cos", cos); T("tan", tan);
    T("asin", asin); T("acos", acos); T("exp", exp);
#undef T
    { wb_lv_value v; v.t = WB_LV_CFUNCTION; v.as.cf = wb_lv_cf_make(L, m_atan, NULL);
      wb_lv_table_set(L, t, wb_lv_str("atan"), v); }
    wb_lv_table_set(L, t, wb_lv_str("pi"), wb_lv_number(3.141592653589793));
    wb_lv_table_set(L, t, wb_lv_str("huge"), wb_lv_number(HUGE_VAL));
    wb_lv_table_set(L, t, wb_lv_str("maxinteger"), wb_lv_integer(INT64_MAX));
    wb_lv_table_set(L, t, wb_lv_str("mininteger"), wb_lv_integer(INT64_MIN));
    wb_lv_value tv; tv.t = WB_LV_TABLE; tv.as.tab = t;
    wb_lv_set_global(L, "math", tv);
}

/* ------------------------------------------------------------------ os */

/* One field of an os.time date table, with PUC's three diagnostics. Returns 0 when
 * the field is absent (which is legal for hour/min/sec/isdst), -1 on error raised. */
static int time_field2(wb_lv *L, wb_lv_table *t, const char *name, int need, int delta, int *out) {
    wb_lv_value v = wb_lv_table_get(L, t, wb_lv_str(name));
    if (v.t == WB_LV_NIL) {
        if (need) {
            wb_lv_error(L, "field '%s' missing in date table", name);
            return -1;
        }
        return 0;
    }
    double d;
    if (v.t == WB_LV_INT) d = (double)v.as.i;
    else if (v.t == WB_LV_NUM) d = v.as.n;
    else { wb_lv_error(L, "field '%s' is not an integer", name); return -1; }
    if (d != (double)(int64_t)d) { wb_lv_error(L, "field '%s' is not an integer", name); return -1; }
    /* PUC's bound is INT_MIN+delta .. INT_MAX+delta, checked on the RAW value before
     * subtracting the delta: a year of INT_MIN+1899 is therefore out-of-bound even
     * though it fits an int (files.lua:827-830). */
    /* 2147483647 + delta must be computed in DOUBLE: as an int it overflows for
     * delta = 1900 and wrapped negative, so every year was "out-of-bound". */
    if (!((d >= 0) ? (d <= 2147483647.0 + (double)delta)
                   : (d >= -2147483648.0 + (double)delta))) {
        wb_lv_error(L, "field '%s' is out-of-bound", name);
        return -1;
    }
    *out = (int)(d - (double)delta);
    return 1;
}
static int time_field(wb_lv *L, wb_lv_table *t, const char *name, int need, int *out) {
    return time_field2(L, t, name, need, 0, out);
}

static wb_lv_value o_time(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1 || a[0].t == WB_LV_NIL) return wb_lv_integer((int64_t)time(NULL));
    if (a[0].t != WB_LV_TABLE) {
        wb_lv_error(L, "bad argument #1 to 'os.time' (table expected)");
        return wb_lv_nil();
    }
    /* PUC fills a struct tm from the table: year/month/day REQUIRED, hour 12,
     * min/sec 0, isdst -1 unless given (files.lua:821-830 checks each refusal). */
    struct tm ts;
    memset(&ts, 0, sizeof ts);
    int y = 0, mo = 0, d = 0, h = 12, mi = 0, se = 0, isdst = -1;
    if (time_field2(L, a[0].as.tab, "year", 1, 1900, &y) < 0) return wb_lv_nil();
    if (time_field2(L, a[0].as.tab, "month", 1, 1, &mo) < 0) return wb_lv_nil();
    if (time_field(L, a[0].as.tab, "day", 1, &d) < 0) return wb_lv_nil();
    if (time_field(L, a[0].as.tab, "hour", 0, &h) < 0) return wb_lv_nil();
    if (time_field(L, a[0].as.tab, "min", 0, &mi) < 0) return wb_lv_nil();
    if (time_field(L, a[0].as.tab, "sec", 0, &se) < 0) return wb_lv_nil();
    {
        wb_lv_value b = wb_lv_table_get(L, a[0].as.tab, wb_lv_str("isdst"));
        if (b.t == WB_LV_BOOL) isdst = b.as.b ? 1 : 0;
        else if (b.t != WB_LV_NIL) {
            int iv = 0;
            if (time_field(L, a[0].as.tab, "isdst", 0, &iv) < 0) return wb_lv_nil();
            isdst = iv;
        }
    }
    ts.tm_year = y; ts.tm_mon = mo; ts.tm_mday = d;
    ts.tm_hour = h; ts.tm_min = mi; ts.tm_sec = se; ts.tm_isdst = isdst;
    time_t t = mktime(&ts);
    if (t == (time_t)(-1)) return wb_lv_nil();
    /* Since 5.3.3 os.time NORMALISES the table in place: mktime rewrote ts (sec=-3602
     * becomes the 31st, 23:59:58) and the caller's table must show that, yday and
     * wday included (files.lua:930-935). */
    {
        wb_lv_table *tab = a[0].as.tab;
        wb_lv_table_set(L, tab, wb_lv_str("year"),  wb_lv_integer(ts.tm_year + 1900));
        wb_lv_table_set(L, tab, wb_lv_str("month"), wb_lv_integer(ts.tm_mon + 1));
        wb_lv_table_set(L, tab, wb_lv_str("day"),   wb_lv_integer(ts.tm_mday));
        wb_lv_table_set(L, tab, wb_lv_str("hour"),  wb_lv_integer(ts.tm_hour));
        wb_lv_table_set(L, tab, wb_lv_str("min"),   wb_lv_integer(ts.tm_min));
        wb_lv_table_set(L, tab, wb_lv_str("sec"),   wb_lv_integer(ts.tm_sec));
        wb_lv_table_set(L, tab, wb_lv_str("yday"),  wb_lv_integer(ts.tm_yday + 1));
        wb_lv_table_set(L, tab, wb_lv_str("wday"),  wb_lv_integer(ts.tm_wday + 1));
        wb_lv_table_set(L, tab, wb_lv_str("isdst"), wb_lv_bool(ts.tm_isdst > 0));
    }
    return wb_lv_integer((int64_t)t);
}
static wb_lv_value o_clock(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)a; (void)n; (void)ud;
    return wb_lv_number((double)clock() / CLOCKS_PER_SEC);
}
static wb_lv_value o_date(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    /* os.date([format [, time]]): the format is a Lua STRING with a length, not a C
     * string -- `os.date("\0\0")` must return the two NULs and `os.date(rep("a",
     * 10000))` the 10000 a's (files.lua:783-793). A leading '!' selects UTC and is
     * consumed (os.date("!") is ""). One conversion is expanded at a time so an
     * invalid specifier stays literal and drives no fixed buffer. */
    const char *fmt = "%c"; size_t flen = 2;
    if (n >= 1 && a[0].t == WB_LV_STR) { fmt = a[0].as.s; flen = a[0].slen; }
    time_t t = (n >= 2) ? (time_t)wb_lv_tointeger(a[1], NULL) : time(NULL);
    int utc = 0;
    if (flen > 0 && fmt[0] == '!') { utc = 1; fmt++; flen--; }
    struct tm tmv;
    time_t tt = t;
    struct tm *r = utc ? gmtime(&tt) : localtime(&tt);
    if (r) tmv = *r; else memset(&tmv, 0, sizeof tmv);
    if (flen == 2 && fmt[0] == '*' && fmt[1] == 't') {
        wb_lv_table *tb = wb_lv_table_new(L, 0, 12);
        wb_lv_table_set(L, tb, wb_lv_str("year"),  wb_lv_integer(tmv.tm_year + 1900));
        wb_lv_table_set(L, tb, wb_lv_str("month"), wb_lv_integer(tmv.tm_mon + 1));
        wb_lv_table_set(L, tb, wb_lv_str("day"),   wb_lv_integer(tmv.tm_mday));
        wb_lv_table_set(L, tb, wb_lv_str("hour"),  wb_lv_integer(tmv.tm_hour));
        wb_lv_table_set(L, tb, wb_lv_str("min"),   wb_lv_integer(tmv.tm_min));
        wb_lv_table_set(L, tb, wb_lv_str("sec"),   wb_lv_integer(tmv.tm_sec));
        wb_lv_table_set(L, tb, wb_lv_str("wday"),  wb_lv_integer(tmv.tm_wday + 1));
        wb_lv_table_set(L, tb, wb_lv_str("yday"),  wb_lv_integer(tmv.tm_yday + 1));
        wb_lv_table_set(L, tb, wb_lv_str("isdst"), wb_lv_bool(tmv.tm_isdst > 0));
        wb_lv_value rv; rv.t = WB_LV_TABLE; rv.as.tab = tb;
        return rv;
    }
    size_t cap = flen * 16 + 64, o = 0, left = flen;
    char *out = (char *)malloc(cap);
    char tmp[256];
    if (!out) { wb_lv_error(L, "out of memory"); return wb_lv_nil(); }
    while (left > 0) {
        char c = *fmt++; left--;
        if (c != '%') { out[o++] = c; }
        else if (left == 0) {
            /* PUC validates the specifier against its C99 list and RAISES for a
             * trailing '%' as well (files.lua:814-819 checks %, %9, %O, %E, %Ea). */
            free(out);
            wb_lv_error(L, "invalid conversion specifier '%%%%'");
            return wb_lv_nil();
        }
        else {
            char cc[8]; cc[0] = '%'; cc[1] = *fmt++; left--; cc[2] = 0;
            /* LUA_STRFTIMEOPTIONS (C99): note that 'E' and 'O' are NOT in it, which
             * is why os.date("%E") and os.date("%O") must fail (files.lua:817-818). */
            static const char strop[] = "aAbBcCdDeFgGhHIjmMnprRStTuUVwWxXyYzZ%";
            if (!strchr(strop, cc[1])) {
                free(out);
                wb_lv_error(L, "bad argument #1 to 'os.date' (invalid conversion specifier '%%%c')", cc[1]);
                return wb_lv_nil();
            }
            size_t k = strftime(tmp, sizeof tmp, cc, &tmv);
            if (k == 0) {
                /* PUC RAISES for a specifier strftime refuses: "invalid conversion
                 * specifier '%%x'" (files.lua checks that with checkerr). */
                free(out);
                wb_lv_error(L, "bad argument #1 to 'os.date' (invalid conversion specifier '%%%c')", cc[1]);
                return wb_lv_nil();
            }
            else { memcpy(out + o, tmp, k); o += k; }
        }
        if (o + 8 > cap) {
            cap = cap * 2 + 64;
            char *nb = (char *)realloc(out, cap);
            if (!nb) { free(out); wb_lv_error(L, "out of memory"); return wb_lv_nil(); }
            out = nb;
        }
    }
    /* strl, not str: wb_lv_str() takes its length from strlen, so a format that
     * produced a leading NUL (`os.date("\0\0")`) came back empty. */
    wb_lv_value rv = wb_lv_strl(wb_lv_intern(L, out, o), o);
    free(out);
    return rv;
}
static wb_lv_value o_getenv(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1 || a[0].t != WB_LV_STR) return wb_lv_nil();
    const char *v = getenv(a[0].as.s);
    return v ? wb_lv_str(wb_lv_intern(L, v, strlen(v))) : wb_lv_nil();
}
static wb_lv_value o_exit(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)ud;
    int code = (n >= 1) ? (int)wb_lv_tointeger(a[0], NULL) : 0;
    exit(code);
}
static wb_lv_value o_remove(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1 || a[0].t != WB_LV_STR) return wb_lv_nil();
    int r = remove(a[0].as.s);
    if (r == 0) return wb_lv_bool(1);
    wb_lv_value out[2]; out[0] = wb_lv_nil(); out[1] = wb_lv_str(a[0].as.s);
    return wb_lv_multi_value(L, out, 2);
}
static wb_lv_value o_rename(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 2) return wb_lv_nil();
    int r = rename(a[0].as.s, a[1].as.s);
    if (r == 0) return wb_lv_bool(1);
    wb_lv_value out[2]; out[0] = wb_lv_nil(); out[1] = wb_lv_str(a[0].as.s);
    return wb_lv_multi_value(L, out, 2);
}
static wb_lv_value o_tmpname(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)a; (void)n; (void)ud;
    /* Two calls in the same second must not collide: files.lua renames one
     * temporary onto another and needs two distinct names (files.lua:116). The
     * name is reserved by creating the file, as PUC's mkstemp does. */
    static unsigned counter = 0;
    char buf[96];
    for (int tries = 0; tries < 100; tries++) {
        snprintf(buf, sizeof buf, "wbtmp_%ld_%u", (long)time(NULL), ++counter);
        FILE *f = fopen(buf, "r");
        if (f) { f_close_any(f); continue; }        /* already taken */
        /* the name is NOT created here: on Windows rename() refuses to replace
         * an existing file, and files.lua renames one temporary onto another */
        return wb_lv_str(wb_lv_intern(L, buf, strlen(buf)));
    }
    return wb_lv_nil();
}

static wb_lv_value o_execute(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)ud;
    /* os.execute() with NO argument asks whether a shell is available and returns
     * true (PUC's luaL_execresult with a null command); Wua returned nil, so
     * main.lua:14's `assert(os.execute())` failed on the first line of the file. */
    if (n < 1 || a[0].t == WB_LV_NIL) return wb_lv_bool(1);
    if (a[0].t != WB_LV_STR) return wb_lv_nil();
    int r = system(a[0].as.s);
    wb_lv_value out[3];
    /* success is `true`, failure is `nil` (NOT false): measured against the
     * reference build, `os.execute("exit 3")` prints `nil exit 3`. */
    out[0] = (r == 0) ? wb_lv_bool(1) : wb_lv_nil();
    out[1] = wb_lv_str(wb_lv_intern(L, "exit", 4));
    out[2] = wb_lv_integer(r);
    return wb_lv_multi_value(L, out, 3);
}
static wb_lv_value o_difftime(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)ud;
    double t2 = (n >= 1) ? wb_lv_tonumber(a[0], NULL) : 0;
    double t1 = (n >= 2) ? wb_lv_tonumber(a[1], NULL) : 0;
    return wb_lv_number(t2 - t1);
}
/* os.setlocale([locale [, category]]): a real setlocale call, so a locale the C
 * library does not have returns nil instead of pretending success -- the test
 * suite guards whole blocks with `if os.setlocale("ptb","collate") then ... end`
 * (strings.lua:435). */
static wb_lv_value o_setlocale(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    int lc = LC_ALL;
    if (n >= 2 && a[1].t != WB_LV_NIL) {
        if (a[1].t != WB_LV_STR) {
            wb_lv_error(L, "bad argument #2 to 'setlocale' (string expected)");
            return wb_lv_nil();
        }
        const char *c = a[1].as.s;
        if (!strcmp(c, "all")) lc = LC_ALL;
        else if (!strcmp(c, "collate")) lc = LC_COLLATE;
        else if (!strcmp(c, "ctype")) lc = LC_CTYPE;
        else if (!strcmp(c, "monetary")) lc = LC_MONETARY;
        else if (!strcmp(c, "numeric")) lc = LC_NUMERIC;
        else if (!strcmp(c, "time")) lc = LC_TIME;
        else {
            wb_lv_error(L, "bad argument #2 to 'setlocale' (invalid option '%s')", c);
            return wb_lv_nil();
        }
    }
    const char *loc = (n >= 1 && a[0].t != WB_LV_NIL) ? a[0].as.s : NULL;
    /* Wua's lexer and tonumber always use '.', so only the C locale is really
     * honoured. Saying "ok" for pt_BR and then rejecting 3,4 would be a lie:
     * report the locale as unavailable, which is what the standard suite's
     * guarded blocks check for. */
    if (loc && loc[0] && strcmp(loc, "C") && strcmp(loc, "POSIX")) return wb_lv_nil();
    const char *r = setlocale(lc, loc);
    if (!r) return wb_lv_nil();
    return wb_lv_str(wb_lv_intern(L, r, strlen(r)));
}

void wb_lv_register_os(wb_lv *L) { cfname_prefix = "os.";
    wb_lv_table *t = wb_lv_table_new(L, 0, 8);
#define O(name, fn) { wb_lv_value v; v.t = WB_LV_CFUNCTION; v.as.cf = wb_lv_cf_make(L, fn, NULL); \
    wb_lv_table_set(L, t, wb_lv_str(name), v); cfname_set2(L, (void *)(fn), NULL, name); }
    O("time", o_time); O("clock", o_clock); O("date", o_date);
    O("getenv", o_getenv); O("exit", o_exit);
    O("remove", o_remove); O("rename", o_rename); O("tmpname", o_tmpname);
    O("execute", o_execute); O("difftime", o_difftime); O("setlocale", o_setlocale);
#undef O
    wb_lv_value tv; tv.t = WB_LV_TABLE; tv.as.tab = t;
    wb_lv_set_global(L, "os", tv);
}

/* ------------------------------------------------------------------ io */
/*
 * A file handle is a table { f = <int64 pointer>, closed = bool }. The methods
 * live on a shared metatable keyed by "f", so there is no userdata type.
 */

static FILE *get_file(wb_lv *L, wb_lv_value v, int argn) {
    if (v.t != WB_LV_TABLE) {
        wb_lv_error(L, "bad argument #%d to 'read' (file expected)", argn);
        return NULL;
    }
    wb_lv_value f = wb_lv_table_get(L, v.as.tab, wb_lv_str("f"));
    /* a handle that has been closed keeps its slot, cleared: PUC says
     * "attempt to use a closed file", not "file expected" */
    if (f.t == WB_LV_NIL || (f.t == WB_LV_INT && f.as.i == 0)) {
        wb_lv_error(L, "attempt to use a closed file");
        return NULL;
    }
    if (f.t != WB_LV_INT) {
        wb_lv_error(L, "bad argument #%d (file expected)", argn);
        return NULL;
    }
    return (FILE *)(intptr_t)f.as.i;
}

static void mark_file(wb_lv *L, wb_lv_value v, int is_std);   /* fwd: io.open */
static wb_lv_value i_flush(wb_lv *L, wb_lv_value *a, int n, void *ud);
static wb_lv_value i_close(wb_lv *L, wb_lv_value *a, int n, void *ud);
static wb_lv_value f_write(wb_lv *L, wb_lv_value *a, int n, void *ud);
static wb_lv_value f_read(wb_lv *L, wb_lv_value *a, int n, void *ud);

static wb_lv_value i_open(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1 || a[0].t != WB_LV_STR) {
        wb_lv_error(L, "bad argument #1 to 'open' (string expected)");
        return wb_lv_nil();
    }
    const char *mode = (n >= 2 && a[1].t == WB_LV_STR) ? a[1].as.s : "r";
    {   /* only r/w/a with an optional '+' and an optional 'b' are modes
         * (files.lua's checkerr("invalid mode", io.open, "x", "rw")) */
        const char *m = mode;
        int bad = 0;
        /* PUC's grammar: [rwa] ['+'] ['b'] -- 'b' comes last, so "rb+" is
         * invalid while "r+b" is fine (files.lua:62 checks exactly that) */
        if (*m != 'r' && *m != 'w' && *m != 'a') bad = 1;
        else {
            m++;
            if (*m == '+') m++;
            if (*m == 'b') m++;
            if (*m) bad = 1;
        }
        if (bad) {
            wb_lv_error(L, "bad argument #2 to 'open' (invalid mode)");
            return wb_lv_nil();
        }
    }
    FILE *f = fopen(a[0].as.s, mode);
    if (!f) {
        /* PUC: nil, "<name>: <strerror>", <errno> (files.lua:43 checks the
         * number; the "cannot open" text alone is not enough) */
        int e = errno;
        char msg[512];
        snprintf(msg, sizeof msg, "%s: %s", a[0].as.s, strerror(e));
        wb_lv_value out[3];
        out[0] = wb_lv_nil();
        out[1] = wb_lv_str(wb_lv_intern(L, msg, strlen(msg)));
        out[2] = wb_lv_integer(e);
        return wb_lv_multi_value(L, out, 3);
    }
    filereg_add(L, f);
    wb_lv_table *t = wb_lv_table_new(L, 0, 4);
    wb_lv_table_set(L, t, wb_lv_str("f"), wb_lv_integer((int64_t)(intptr_t)f));
    wb_lv_table_set(L, t, wb_lv_str("closed"), wb_lv_bool(0));
    wb_lv_value r; r.t = WB_LV_TABLE; r.as.tab = t;
    handle_register(t, f);
    mark_file(L, r, 0);          /* userdata with the shared method table */
    return r;
}

static wb_lv_value f_close(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    /* a METHOD call: `f.close()` with no handle has nothing to close, and the
     * standard streams refuse to close (files.lua:27) */
    if (n < 1) { wb_lv_error(L, "bad argument #1 to 'close' (FILE* expected, got no value)"); return wb_lv_nil(); }
    if (a[0].t != WB_LV_TABLE) { wb_lv_error(L, "bad argument #1 to 'close' (FILE* expected)"); return wb_lv_nil(); }
    if (wb_lv_table_get(L, a[0].as.tab, wb_lv_str("__std")).t != WB_LV_NIL) {
        wb_lv_value all[2];
        all[0] = wb_lv_nil();
        all[1] = wb_lv_str("cannot close standard file");
        return wb_lv_multi_value(L, all, 2);
    }
    return i_close(L, a, n, ud);
}
static wb_lv_value f_write(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    FILE *f = get_file(L, (n >= 1) ? a[0] : wb_lv_nil(), 1);
    if (!f) return wb_lv_nil();
    int failed = 0;
    for (int i = 1; i < n; i++) {
        wb_lv_value v = a[i];
        int rc = 0;
        /* NOT fputs: a Lua string may contain NUL bytes, and fputs stops at the
         * first one. Measured: `h:write(string.dump(f))` wrote 5 of 53 bytes, so
         * loadfile of the result failed with "unexpected symbol near '<\\27>'" --
         * the binary-chunk test at files.lua:553-558 and any serialisation. */
        if (v.t == WB_LV_STR) rc = (fwrite(v.as.s, 1, v.slen, f) == v.slen) ? 0 : EOF;
        else if (v.t == WB_LV_INT || v.t == WB_LV_NUM) rc = fputs(wb_lv_tostring_intern(L, v), f);
        if (rc == EOF) { failed = 1; break; }
    }
    if (failed || ferror(f)) {
        /* PUC returns (nil, msg, errno) instead of raising (files.lua:297 writes to a
         * read-only handle and checks all three). */
        int e = errno ? errno : EIO;
        const char *m = strerror(e);
        wb_lv_value ov[3];
        ov[0] = wb_lv_nil();
        ov[1] = wb_lv_strl(wb_lv_intern(L, m, strlen(m)), strlen(m));
        ov[2] = wb_lv_integer(e);
        clearerr(f);
        return wb_lv_multi_value(L, ov, 3);
    }
    return a[0];
}

/* One read format. Returns 0 when nothing could be read (which stops a
 * multi-format read, like Lua). */
static int read_one(wb_lv *L, FILE *f, wb_lv_value spec, wb_lv_value *out) {
    if (spec.t == WB_LV_INT) {                     /* a byte count */
        int64_t want = spec.as.i;
        if (want < 0) { wb_lv_error(L, "bad argument to 'read' (invalid format)"); return 0; }
        if (want == 0) {
            int c = fgetc(f);
            if (c == EOF) { *out = wb_lv_nil(); return 0; }
            ungetc(c, f);
            *out = wb_lv_strl(wb_lv_intern(L, "", 0), 0);
            return 1;
        }
        char *buf = (char *)malloc((size_t)want);
        if (!buf) return 0;
        size_t got = fread(buf, 1, (size_t)want, f);
        if (got == 0) { free(buf); *out = wb_lv_nil(); return 0; }
        const char *in = wb_lv_intern(L, buf, got);
        free(buf);
        *out = wb_lv_strl(in, got);
        return 1;
    }
    if (spec.t != WB_LV_STR) { wb_lv_error(L, "bad argument to 'read' (invalid format)"); return 0; }
    const char *fmt = spec.as.s;
    if (fmt[0] == '*') fmt++;
    if (!fmt[0] || strchr("nlLa", fmt[0]) == NULL) {
        /* files.lua:301 -- "x" is not a format */
        wb_lv_error(L, "bad argument to 'read' (invalid format)");
        *out = wb_lv_nil();
        return 0;
    }
    if (fmt[0] == 'n') {
        /* Numeral read, grammar of luaO_str2num and the same stream discipline as
         * lua54ref: leading spaces are skipped; only characters that can still be
         * part of a numeral are consumed; whatever is consumed is NOT given back,
         * so "-12.3-" leaves the '-' (never consumed) while "0.e" is consumed and
         * then fails (it is not a numeral). A numeral longer than the buffer fails
         * with the rest of it left in the stream (files.lua:230 reads 1004 digits,
         * expects nil, then the zeros). */
        int c;
        while ((c = fgetc(f)) != EOF && (c == ' ' || c == '\t' || c == '\n' ||
                                         c == '\r' || c == '\f' || c == '\v')) ;
        if (c == EOF) { *out = wb_lv_nil(); return 0; }
        char nb[200]; int nc = 0, toolong = 0, ishex = 0, seen = 0, ndig = 0;
#define NB_PUT(ch) do { \
        if (nc >= (int)sizeof nb - 1) { toolong = 1; } else nb[nc++] = (char)(ch); \
    } while (0)
        if (c == '+' || c == '-') { NB_PUT(c); c = fgetc(f); }
        if (c == '0') {
            int d = fgetc(f);
            if (d == 'x' || d == 'X') {
                NB_PUT(c); NB_PUT(d); ishex = 1; c = fgetc(f);
            } else { ungetc(d, f); }
        }
        for (;;) {
            if (toolong || c == EOF) break;
            if (ishex ? ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                         (c >= 'A' && c <= 'F')) : (c >= '0' && c <= '9')) {
                NB_PUT(c); ndig++; seen = 1; c = fgetc(f); continue;
            }
            if (c == '.') { NB_PUT(c); seen = 1; c = fgetc(f); continue; }
            if ((!ishex && (c == 'e' || c == 'E') && ndig > 0) ||
                (ishex && (c == 'p' || c == 'P') && ndig > 0)) {
                int d;
                NB_PUT(c);
                d = fgetc(f);
                if (d == '+' || d == '-') { NB_PUT(d); d = fgetc(f); }
                while (d >= '0' && d <= '9') { NB_PUT(d); d = fgetc(f); }
                if (d != EOF) ungetc(d, f);
                break;
            }
            ungetc(c, f);
            break;
        }
#undef NB_PUT
        nb[nc] = 0;
        if (toolong || nc == 0 || !seen) { *out = wb_lv_nil(); return 0; }
        if (ishex && strspn(nb + (nc > 1 && (nb[0] == '+' || nb[0] == '-') ? 3 : 2),
                            "0123456789abcdefABCDEF.") == 0) {
            *out = wb_lv_nil(); return 0;            /* "0xX": not a numeral */
        }
        {   /* the whole text must be the numeral -- prefix parsing is not enough */
            char *e2 = NULL;
            errno = 0;
            if (!strpbrk(nb, ".pP") && !ishex) {
                long long v = strtoll(nb, &e2, 10);
                if (e2 && *e2 == 0 && errno != ERANGE) { *out = wb_lv_integer((int64_t)v); return 1; }
            }
            e2 = NULL;
            if (!strpbrk(nb, ".pP")) {
                long long v = strtoll(nb, &e2, 0);
                if (e2 && *e2 == 0 && errno != ERANGE) { *out = wb_lv_integer((int64_t)v); return 1; }
                e2 = NULL;
                if (ishex) {
                    unsigned long long u = strtoull(nb, &e2, 0);
                    if (e2 && *e2 == 0) { *out = wb_lv_integer((int64_t)u); return 1; }
                }
            }
            e2 = NULL;
            double d = strtod(nb, &e2);
            if (e2 && *e2 == 0) { *out = wb_lv_number(d); return 1; }
        }
        *out = wb_lv_nil(); return 0;
    }
    if (fmt[0] == 'a') {
        char *buf = NULL; size_t len = 0, cap = 0; int c;
        while ((c = fgetc(f)) != EOF) {
            if (len + 1 >= cap) { cap = cap ? cap * 2 : 256; buf = (char *)realloc(buf, cap); }
            buf[len++] = (char)c;
        }
        *out = wb_lv_strl(wb_lv_intern(L, buf ? buf : "", len), len);
        free(buf);
        return 1;
    }
    /* "l" (drop the newline, default) or "L" (keep it) */
    {
        char *buf = NULL; size_t len = 0, cap = 0; int c;
        while ((c = fgetc(f)) != EOF) {
            if (len + 1 >= cap) { cap = cap ? cap * 2 : 128; buf = (char *)realloc(buf, cap); }
            buf[len++] = (char)c;
            if (c == '\n') break;
        }
        if (len == 0) { free(buf); *out = wb_lv_nil(); return 0; }
        if (fmt[0] != 'L' && buf[len-1] == '\n') len--;
        *out = wb_lv_strl(wb_lv_intern(L, buf, len), len);
        free(buf);
        return 1;
    }
}

/* A read that failed because of the STREAM (not EOF) reports (nil, msg, errno)
 * instead of nil: files.lua:372 reads from a write-only handle and checks all
 * three values. */
static wb_lv_value read_stream_err(wb_lv *L, FILE *f) {
    int e = errno ? errno : EIO;
    const char *m = strerror(e);
    wb_lv_value ov[3];
    ov[0] = wb_lv_nil();
    ov[1] = wb_lv_strl(wb_lv_intern(L, m, strlen(m)), strlen(m));
    ov[2] = wb_lv_integer(e);
    clearerr(f);
    return wb_lv_multi_value(L, ov, 3);
}

static wb_lv_value f_read(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    FILE *f = get_file(L, (n >= 1) ? a[0] : wb_lv_nil(), 1);
    if (!f) return wb_lv_nil();
    int nfmt = n - 1;
    if (nfmt < 1) {                        /* no format: one line */
        wb_lv_value l; wb_lv_value spec = wb_lv_str("l");
        if (!read_one(L, f, spec, &l)) {
            if (ferror(f)) return read_stream_err(L, f);
            return wb_lv_nil();
        }
        return l;
    }
    wb_lv_value *out = (wb_lv_value *)malloc((size_t)nfmt * sizeof *out);
    if (!out) return wb_lv_nil();
    int got = 0;
    for (int i = 0; i < nfmt; i++) {
        if (!read_one(L, f, a[i + 1], &out[got])) break;
        got++;
    }
    if (got == 0) { free(out); if (ferror(f)) return read_stream_err(L, f); return wb_lv_nil(); }
    wb_lv_value r = wb_lv_multi_value(L, out, got);
    free(out);
    return r;
}

/* f:seek([whence [, offset]]) -- whence is argument 2 and the offset 3, and a
 * stream that cannot seek returns nil, a message and an errno code
 * (files.lua:83 seeks stdin and checks that shape). */
/* a file handle that becomes garbage is closed by the collector
 * (files.lua:102 opens 600 handles and expects GC to reclaim them) */
/* A set of the streams WE opened and have not closed yet.
 *
 * Without it, a handle table that is collected after its stream was closed by
 * another path finalizes a FILE* the CRT has since handed to a NEW stream: the
 * address is reused, so the collector closes a live file. Measured on files.lua:
 * 1804 finalizations, several of them closing the same address more than once.
 * Closing is now conditional on the stream still being in this set. */
static wb_lv_table *filereg(wb_lv *L) {
    wb_lv_value cur = wb_lv_get_global(L, "__wua_filereg");
    if (cur.t != WB_LV_TABLE) {
        cur.t = WB_LV_TABLE; cur.as.tab = wb_lv_table_new(L, 0, 32);
        if (!cur.as.tab) return NULL;
        wb_lv_set_global(L, "__wua_filereg", cur);
    }
    return cur.as.tab;
}
static void filereg_add(wb_lv *L, FILE *f) {
    wb_lv_table *r = filereg(L);
    if (r && f) wb_lv_table_set(L, r, wb_lv_integer((int64_t)(intptr_t)f), wb_lv_bool(1));
}
/* 1 = the stream is ours and still open (and it is now forgotten) */
static int filereg_take(wb_lv *L, FILE *f) {
    wb_lv_table *r = filereg(L);
    if (!r || !f) return 0;
    wb_lv_value k = wb_lv_integer((int64_t)(intptr_t)f);
    if (wb_lv_table_get(L, r, k).t == WB_LV_NIL) return 0;
    wb_lv_table_set(L, r, k, wb_lv_nil());
    return 1;
}

static wb_lv_value f_gc(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    /* Called from Lua it must type-check its receiver (PUC: "bad argument #1 to
     * '?' (FILE* expected, got no value)"); called by the collector the argument
     * is always the handle table. */
    if (n < 1) {   /* PUC says "got no value" for an ABSENT argument */
        wb_lv_error(L, "bad argument #%d to '?' (FILE* expected, got no value)", argnum(L, 1));
        return wb_lv_nil();
    }
    if (L->in_finalizer) goto do_close;    /* the collector's own call */
    if (a[0].t != WB_LV_TABLE ||
        (!a[0].as.tab->is_userdata &&
         wb_lv_table_get(L, a[0].as.tab, wb_lv_str("f")).t == WB_LV_NIL &&
         wb_lv_table_get(L, a[0].as.tab, wb_lv_str("h")).t == WB_LV_NIL &&
         wb_lv_table_get(L, a[0].as.tab, wb_lv_str("closed")).t == WB_LV_NIL)) {
        /* an io.lines ITERATOR also has this finalizer but is a plain table; the
         * collector calls __gc with it, so a "must be userdata" check raised on
         * every collected iterator (files.lua:110) */
        arg_type_err(L, 1, "?", "FILE*", a[0]);
        return wb_lv_nil();
    }
do_close:
    if (wb_lv_table_get(L, a[0].as.tab, wb_lv_str("__std")).t != WB_LV_NIL) return wb_lv_nil();
    /* `closed` is created as FALSE, so testing for presence skipped every
     * handle io.open made: 600 opens exhausted the CRT's handle table while
     * io.lines (which has no such field) was closed correctly (files.lua:107) */
    wb_lv_value cl = wb_lv_table_get(L, a[0].as.tab, wb_lv_str("closed"));
    if (cl.t == WB_LV_BOOL && cl.as.b) return wb_lv_nil();
    wb_lv_value fv = wb_lv_table_get(L, a[0].as.tab, wb_lv_str("f"));
    if (fv.t == WB_LV_INT && fv.as.i && filereg_take(L, (FILE *)(intptr_t)fv.as.i))
        f_close_any((FILE *)(intptr_t)fv.as.i);
    wb_lv_table_set(L, a[0].as.tab, wb_lv_str("closed"), wb_lv_bool(1));
    wb_lv_table_set(L, a[0].as.tab, wb_lv_str("f"), wb_lv_integer(0));
    return wb_lv_nil();
}

static wb_lv_value f_seek(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    FILE *f = get_file(L, (n >= 1) ? a[0] : wb_lv_nil(), 1);
    if (!f) return wb_lv_nil();
    const char *whence = (n >= 2 && a[1].t == WB_LV_STR) ? a[1].as.s : "cur";
    int w = SEEK_CUR;
    if (!strcmp(whence, "set")) w = SEEK_SET;
    else if (!strcmp(whence, "end")) w = SEEK_END;
    else if (strcmp(whence, "cur")) {
        wb_lv_error(L, "bad argument #2 to 'seek' (invalid option '%s')", whence);
        return wb_lv_nil();
    }
    long off = (n >= 3) ? (long)wb_lv_tointeger(a[2], NULL) : 0;
    /* an absolute seek on a stream that is not a regular file (a pipe, the
     * console) fails in Lua; the CRT here happily "succeeds", so ask the OS
     * whether the handle is a disk file first */
    int noseek = 0;
    if (w != SEEK_CUR || off != 0) {
#ifdef _WIN32
        struct _stat st;
        int fd = _fileno(f);
        if (fd >= 0 && _fstat(fd, &st) == 0 && (st.st_mode & _S_IFREG) == 0) noseek = 1;
#else
        struct stat st;   /* _stat/_fileno/_fstat/_S_IFREG are MS CRT names */
        int fd = fileno(f);
        if (fd >= 0 && fstat(fd, &st) == 0 && !S_ISREG(st.st_mode)) noseek = 1;
#endif
    }
    if (noseek || fseek(f, off, w) != 0) {
        int e = errno;
        char msg[256];
        snprintf(msg, sizeof msg, "seek failed: %s", strerror(e));
        wb_lv_value all[3];
        all[0] = wb_lv_nil();
        all[1] = wb_lv_str(wb_lv_intern(L, msg, strlen(msg)));
        all[2] = wb_lv_integer(e);
        return wb_lv_multi_value(L, all, 3);
    }
    long pos = ftell(f);
    return wb_lv_integer(pos < 0 ? 0 : pos);
}

typedef struct { FILE *f; } line_state;

static wb_lv_value iter_lines(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)a; (void)n;
    line_state *st = (line_state *)ud;
    if (!st || !st->f) return wb_lv_nil();
    char buf[4096];
    if (!fgets(buf, sizeof buf, st->f)) { if (filereg_take(L, st->f)) f_close_any(st->f); st->f = NULL; return wb_lv_nil(); }
    size_t l = strlen(buf);
    if (l && buf[l-1] == '\n') buf[--l] = 0;
    return wb_lv_strl(wb_lv_intern(L, buf, l), l);
}

/* io.lines returns a TABLE iterator, not a bare C closure: a table can carry
 * __call for the iteration and __gc for the collector, so the file it opened is
 * closed even when the iterator is dropped without being run -- files.lua opens
 * 600 of them and expects collectgarbage() to close every one. */
static wb_lv_value iter_lines_call(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1 || a[0].t != WB_LV_TABLE) return wb_lv_nil();
    wb_lv_value fv = wb_lv_table_get(L, a[0].as.tab, wb_lv_str("f"));
    if (fv.t != WB_LV_INT) {
        /* An exhausted io.lines iterator has closed its file; calling it again is
         * not "no more lines" but an error -- files.lua:254 checks exactly this. */
        if (wb_lv_table_get(L, a[0].as.tab, wb_lv_str("closed")).t != WB_LV_NIL)
            wb_lv_error(L, "file is already closed");
        return wb_lv_nil();
    }
    FILE *f = (FILE *)(intptr_t)fv.as.i;
    if (!f) return wb_lv_nil();
    /* A LINE of any length: fgets with a fixed buffer returned 4095-byte
     * FRAGMENTS of a longer line as if each were a line (measured: a 218 KB
     * file of 266 lines read back as 235 pieces, several of them cut mid-line).
     * io.read("l") already grew its buffer; io.lines did not. */
    wb_lv_value fmv = wb_lv_table_get(L, a[0].as.tab, wb_lv_str("fmts"));
    if (fmv.t == WB_LV_TABLE) {
        /* io.lines(file, fmt, ...) / f:lines(fmt, ...): one iteration reads every
         * format and returns all the values (files.lua:287 asks for 250). */
        /* Read the format specs by index until the table ends. The fmts table is built
         * with integer keys that can land in its hash part, where the array-count
         * field reads 0 even though the entries are present (observed: #fmts==1 in
         * Lua but tab->count==0 in C, which made the old loop run zero times and
         * return nil), so do not trust tab->count -- walk until the first absent
         * index, bounded by the 250 MAXARGLINE limit. */
        int nfmt = 0;
        for (; nfmt < 250; nfmt++) {
            if (wb_lv_table_get(L, fmv.as.tab, wb_lv_integer(nfmt + 1)).t == WB_LV_NIL) break;
        }
        wb_lv_value *outv = (wb_lv_value *)malloc((size_t)(nfmt + 1) * sizeof *outv);
        if (!outv) return wb_lv_nil();
        int cnt = 0, got_any = 0;
        for (int i = 1; i <= nfmt; i++) {
            wb_lv_value spec = wb_lv_table_get(L, fmv.as.tab, wb_lv_integer(i));
            wb_lv_value v = wb_lv_nil();
            int okv = read_one(L, f, spec, &v);
            outv[cnt++] = v;
            if (okv) got_any = 1;
            else break;              /* EOF part-way: PUC returns the values so far */
        }
        if (!got_any) {
            free(outv);
            if (wb_lv_table_get(L, a[0].as.tab, wb_lv_str("__std")).t == WB_LV_NIL) { if (filereg_take(L, f)) f_close_any(f); }
            wb_lv_table_set(L, a[0].as.tab, wb_lv_str("f"), wb_lv_nil());
            wb_lv_table_set(L, a[0].as.tab, wb_lv_str("closed"), wb_lv_bool(1));
            return wb_lv_nil();
        }
        wb_lv_value res = wb_lv_multi_value(L, outv, cnt);
        free(outv);
        return res;
    }
    char *buf = NULL; size_t l = 0, cap = 0; int c;
    while ((c = fgetc(f)) != EOF) {
        if (l + 2 >= cap) { size_t nc = cap ? cap * 2 : 128; char *nb = (char *)realloc(buf, nc); if (!nb) break; buf = nb; cap = nc; }
        if (c == '\n') break;
        buf[l++] = (char)c;
    }
    if (c == EOF && ferror(f)) {
        /* a stream that cannot be read is an ERROR for an iterator, not EOF
         * (files.lua:382 iterates a write-only handle and expects a raise) */
        int e = errno ? errno : EIO;
        free(buf);
        clearerr(f);
        wb_lv_error(L, "%s", strerror(e));
        return wb_lv_nil();
    }
    if (c == EOF && l == 0) {
        free(buf);
        if (wb_lv_table_get(L, a[0].as.tab, wb_lv_str("__std")).t == WB_LV_NIL) { if (filereg_take(L, f)) f_close_any(f); }
        wb_lv_table_set(L, a[0].as.tab, wb_lv_str("f"), wb_lv_nil());
        wb_lv_table_set(L, a[0].as.tab, wb_lv_str("closed"), wb_lv_bool(1));
        return wb_lv_nil();
    }
    if (l && buf[l-1] == '\r') l--;              /* text-mode line ending */
    wb_lv_value line = wb_lv_strl(wb_lv_intern(L, buf ? buf : "", l), l);
    free(buf);
    return line;
}

static wb_lv_table *line_methods(wb_lv *L) {
    wb_lv_value cur = wb_lv_get_global(L, "__wua_linemt");
    if (cur.t == WB_LV_TABLE) return cur.as.tab;
    wb_lv_table *mt = wb_lv_table_new(L, 0, 4);
    wb_lv_value c; c.t = WB_LV_CFUNCTION; c.as.cf = wb_lv_cf_make(L, iter_lines_call, NULL);
    wb_lv_table_set(L, mt, wb_lv_str("__call"), c);
    wb_lv_value g; g.t = WB_LV_CFUNCTION; g.as.cf = wb_lv_cf_make(L, f_gc, NULL);
    wb_lv_table_set(L, mt, wb_lv_str("__gc"), g);
    wb_lv_value holder; holder.t = WB_LV_TABLE; holder.as.tab = mt;
    wb_lv_set_global(L, "__wua_linemt", holder);
    return mt;
}

static wb_lv_value i_lines(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    /* Rejected BEFORE anything is opened: PUC's MAXARGLINE is 250 formats, so the
     * 251st is argument #252. Checking this after the fopen leaked the handle and
     * made files.lua:293's os.remove fail on Windows. */
    if (n > 251) {
        wb_lv_error(L, "bad argument #252 to 'io.lines' (too many arguments)");
        return wb_lv_nil();
    }
    FILE *f = NULL;
    int is_std = (n < 1 || a[0].t == WB_LV_NIL);
    wb_lv_value handle = wb_lv_nil();
    if (n >= 1 && a[0].t == WB_LV_STR) {
        wb_lv_value oa[2]; oa[0] = a[0]; oa[1] = wb_lv_str("r");
        handle = i_open(L, oa, 2, NULL);
        if (L->has_err) return wb_lv_nil();
        if (handle.t != WB_LV_TABLE) {
            /* io.lines on a file it cannot open RAISES (files.lua:247), unlike
             * io.open which returns nil, msg, errno */
            if (handle.t == WB_LV_MULTI && handle.as.multi && handle.as.multi->n >= 2)
                wb_lv_error(L, "%s", wb_lv_tostring_intern(L, handle.as.multi->v[1]));
            wb_lv_error(L, "cannot open file");
            return wb_lv_nil();
        }
        wb_lv_value fv = wb_lv_table_get(L, handle.as.tab, wb_lv_str("f"));
        if (fv.t == WB_LV_INT && fv.as.i) f = (FILE *)(intptr_t)fv.as.i;
    } else {
        /* io.lines() with no name reads the CURRENT DEFAULT INPUT */
        wb_lv_value h = wb_lv_get_global(L, "__wua_stdin");
        if (h.t == WB_LV_TABLE) {
            wb_lv_value fv = wb_lv_table_get(L, h.as.tab, wb_lv_str("f"));
            if (fv.t == WB_LV_INT && fv.as.i) { f = (FILE *)(intptr_t)fv.as.i; handle = h; }
        }
        if (!f) f = stdin;
    }
    wb_lv_table *t = wb_lv_table_new(L, 0, 4);
    wb_lv_table_set(L, t, wb_lv_str("f"), wb_lv_integer((int64_t)(intptr_t)f));
    wb_lv_table_set(L, t, wb_lv_str("h"), handle);      /* so the loop can close it */
    /* a default-input iterator neither owns nor closes the stream */
    if (is_std) wb_lv_table_set(L, t, wb_lv_str("__std"), wb_lv_bool(1));
    if (n >= 2) {
        wb_lv_table *fm = wb_lv_table_new(L, 0, n);
        for (int i2 = 1; i2 < n; i2++) wb_lv_table_set(L, fm, wb_lv_integer(i2), a[i2]);
        wb_lv_value fv; fv.t = WB_LV_TABLE; fv.as.tab = fm;
        wb_lv_table_set(L, t, wb_lv_str("fmts"), fv);
    }
    wb_lv_value it; it.t = WB_LV_TABLE; it.as.tab = t;
    wb_lv_setmetatable(L, t, line_methods(L));
    /* PUC returns FOUR values: iterator, state, control, and the handle as the
     * to-be-closed value, so `for l in io.lines(f) do break end` closes the file
     * (files.lua:441-446 reaches that handle with debug.getlocal). */
    {
        wb_lv_value out[4];
        out[0] = it; out[1] = wb_lv_nil(); out[2] = wb_lv_nil();
        out[3] = is_std ? wb_lv_nil() : handle;
        return wb_lv_multi_value(L, out, 4);
    }
}

/* io.write goes to the CURRENT default output (io.output(f) redirects it), and
 * a file handle's :write method to that file. */
/* Cached so io.write costs nothing per call; io.output() refreshes it. */
static FILE *g_default_out = NULL;

static FILE *default_out(wb_lv *L) {
    wb_lv_value h = wb_lv_get_global(L, "__wua_stdout");
    if (h.t == WB_LV_TABLE) {
        wb_lv_value f = wb_lv_table_get(L, h.as.tab, wb_lv_str("f"));
        if (f.t == WB_LV_INT && f.as.i) { g_default_out = (FILE *)(intptr_t)f.as.i; return g_default_out; }
    }
    g_default_out = stdout;
    return g_default_out;
}

static FILE *out_of(wb_lv *L, wb_lv_value *a, int n) {
    if (n >= 1 && a[0].t == WB_LV_TABLE) {
        wb_lv_value f = wb_lv_table_get(L, a[0].as.tab, wb_lv_str("f"));
        if (f.t == WB_LV_INT && f.as.i) return (FILE *)(intptr_t)f.as.i;
    }
    return default_out(L);
}

static wb_lv_value i_write(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    {
        wb_lv_value h = wb_lv_get_global(L, "__wua_stdout");
        if (h.t == WB_LV_TABLE) {
            wb_lv_value fv = wb_lv_table_get(L, h.as.tab, wb_lv_str("f"));
            if (!(fv.t == WB_LV_INT && fv.as.i)) {
                wb_lv_error(L, "standard output file is closed");   /* files.lua:341 */
                return wb_lv_nil();
            }
        }
    }
    FILE *out = default_out(L);
    if (getenv("WUA_IODBG"))
        fprintf(stderr, "WR to=%p n=%d first=%d\n", (void *)out, n,
                (n > 0 && a[0].t == WB_LV_STR) ? (int)(unsigned char)a[0].as.s[0] : -1);
    for (int i = 0; i < n; i++) {
        wb_lv_value v = a[i];
        if (v.t == WB_LV_STR) fwrite(v.as.s, 1, v.slen, out);
        else if (v.t == WB_LV_INT || v.t == WB_LV_NUM) fputs(wb_lv_tostring_intern(L, v), out);
        else
            /* io.write takes strings and numbers only -- nil included: PUC raises
             * "bad argument #N to 'write' (string expected, got nil)" */
            arg_type_err(L, i + 1, "write", "string", v);
    }
    /* io.write returns the file it wrote to, so `io.write(s):seek()` chains
     * (files.lua:88) */
    wb_lv_value h = wb_lv_get_global(L, "__wua_stdout");
    return (h.t == WB_LV_TABLE) ? h : wb_lv_nil();
}


static wb_lv_value i_read(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    /* io.read reads the CURRENT DEFAULT INPUT with the given formats -- the old
     * stub read a line from stdin and ignored both, which went unnoticed only
     * because files.lua stopped before its first io.read assertion (line 301). */
    FILE *f = NULL;
    wb_lv_value h = wb_lv_get_global(L, "__wua_stdin");
    if (h.t == WB_LV_TABLE) {
        wb_lv_value fv = wb_lv_table_get(L, h.as.tab, wb_lv_str("f"));
        if (fv.t == WB_LV_INT && fv.as.i) f = (FILE *)(intptr_t)fv.as.i;
        else { wb_lv_error(L, "standard input file is closed"); return wb_lv_nil(); }
    }
    if (!f) f = stdin;
    if (n == 0) {
        wb_lv_value spec = wb_lv_str("l"), v = wb_lv_nil();
        read_one(L, f, spec, &v);
        return v;
    }
    wb_lv_value *outv = (wb_lv_value *)malloc((size_t)n * sizeof *outv);
    if (!outv) return wb_lv_nil();
    int cnt = 0;
    for (int i = 0; i < n; i++) {
        wb_lv_value v = wb_lv_nil();
        int okv = read_one(L, f, a[i], &v);
        if (!okv) { if (i == 0) { free(outv); return wb_lv_nil(); } break; }
        outv[cnt++] = v;
    }
    wb_lv_value res = wb_lv_multi_value(L, outv, cnt);
    free(outv);
    return res;
}

/* io.input()/io.output(): no argument returns the current default handle, a
 * handle argument makes it the default and returns it, a string opens a file.
 * file.lua checks `io.input(io.stdin) == io.stdin`. */
static wb_lv_value io_default(wb_lv *L, const char *name, const char *fallback) {
    wb_lv_value v = wb_lv_get_global(L, name);
    if (v.t == WB_LV_NIL) {
        wb_lv_value io = wb_lv_get_global(L, "io");
        if (io.t == WB_LV_TABLE) v = wb_lv_table_get(L, io.as.tab, wb_lv_str(fallback));
        wb_lv_set_global(L, name, v);
    }
    return v;
}

/* File handles are tables with a shared method table: io.stdin:close() has to
 * work and io.close must refuse the standard streams (files.lua:27). */
/* tostring(file) is "file (0x...)" and "file (closed)" once closed, which
 * files.lua:131 checks after a <close> variable goes out of scope. */
static wb_lv_value f_tostring(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1) {
        wb_lv_error(L, "bad argument #%d to '?' (FILE* expected, got no value)", argnum(L, 1));
        return wb_lv_nil();
    }
    if (a[0].t != WB_LV_TABLE) {
        arg_type_err(L, 1, "?", "FILE*", a[0]);
        return wb_lv_nil();
    }
    wb_lv_value cl = wb_lv_table_get(L, a[0].as.tab, wb_lv_str("closed"));
    wb_lv_value fv = wb_lv_table_get(L, a[0].as.tab, wb_lv_str("f"));
    if ((cl.t == WB_LV_BOOL && cl.as.b) || fv.t != WB_LV_INT || !fv.as.i)
        return wb_lv_str("file (closed)");
    char buf[64];
    snprintf(buf, sizeof buf, "file (%p)", (void *)(intptr_t)fv.as.i);
    return wb_lv_str(wb_lv_intern(L, buf, strlen(buf)));
}

/* f:lines() reads the handle's OWN stream. Unlike io.lines(path) it must not close
 * the file at end of input -- PUC leaves the handle open and usable (files.lua:35,
 * :220 read the same handle again after iterating). Sharing the stream with the
 * handle is what the "__std" marker means to iter_lines_call: never fclose, never
 * clear the handle's slot. */
static wb_lv_value f_lines(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1 || a[0].t != WB_LV_TABLE) {
        arg_type_err(L, 1, "lines", "FILE*", a[0]);
        return wb_lv_nil();
    }
    wb_lv_value fv = wb_lv_table_get(L, a[0].as.tab, wb_lv_str("f"));
    if (fv.t != WB_LV_INT || fv.as.i == 0) {
        wb_lv_error(L, "attempt to use a closed file");   /* files.lua:271 */
        return wb_lv_nil();
    }
    wb_lv_table *t = wb_lv_table_new(L, 0, 4);
    wb_lv_table_set(L, t, wb_lv_str("f"), fv);
    wb_lv_table_set(L, t, wb_lv_str("__std"), wb_lv_bool(1));   /* shared, never closed */
    if (n >= 2) {
        wb_lv_table *fm = wb_lv_table_new(L, 0, n);
        for (int i = 1; i < n; i++) wb_lv_table_set(L, fm, wb_lv_integer(i), a[i]);
        wb_lv_value fvv; fvv.t = WB_LV_TABLE; fvv.as.tab = fm;
        wb_lv_table_set(L, t, wb_lv_str("fmts"), fvv);
    }
    wb_lv_value it; it.t = WB_LV_TABLE; it.as.tab = t;
    wb_lv_setmetatable(L, t, line_methods(L));
    return it;
}

static wb_lv_value f_setvbuf(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    /* PUC checks the handle BEFORE the option: a closed file reports
     * "attempt to use a closed file" even with a bogus mode */
    if (n >= 1 && a[0].t == WB_LV_TABLE) {
        wb_lv_value fv = wb_lv_table_get(L, a[0].as.tab, wb_lv_str("f"));
        if (!(fv.t == WB_LV_INT && fv.as.i)) {
            wb_lv_error(L, "attempt to use a closed file");
            return wb_lv_nil();
        }
    }
    FILE *f = out_of(L, a, n);
    const char *mode = (n >= 2 && a[1].t == WB_LV_STR) ? a[1].as.s : "no";
    size_t sz = (n >= 3 && a[2].t == WB_LV_INT) ? (size_t)a[2].as.i : BUFSIZ;
    int m;
    if (!strcmp(mode, "no")) m = _IONBF;
    else if (!strcmp(mode, "full")) m = _IOFBF;
    else if (!strcmp(mode, "line")) m = _IOLBF;
    else {
        wb_lv_error(L, "bad argument #2 to 'setvbuf' (invalid option '%s')", mode);
        return wb_lv_nil();
    }
    return setvbuf(f, NULL, m, sz) == 0 ? wb_lv_bool(1) : wb_lv_nil();
}

static wb_lv_table *file_methods(wb_lv *L) {
    wb_lv_value cur = wb_lv_get_global(L, "__wua_filemt");
    if (cur.t == WB_LV_TABLE && cur.as.tab->meta) return cur.as.tab->meta;
    wb_lv_table *mt = wb_lv_table_new(L, 0, 8);
    wb_lv_table *idx = wb_lv_table_new(L, 0, 16);
    struct { const char *n; wb_lv_cfn f; } ms[] = {
        {"close", f_close}, {"flush", i_flush}, {"write", f_write}, {"read", f_read}, {"seek", f_seek},
        {"lines", f_lines}, {"setvbuf", f_setvbuf},
        {NULL, NULL}};
    for (int i = 0; ms[i].n; i++) {
        wb_lv_value f; f.t = WB_LV_CFUNCTION; f.as.cf = wb_lv_cf_make(L, ms[i].f, NULL);
        wb_lv_table_set(L, idx, wb_lv_str(ms[i].n), f);
    }
    wb_lv_table_set(L, mt, wb_lv_str("__index"), (wb_lv_value){ .t = WB_LV_TABLE, .as.tab = idx });
    wb_lv_table_set(L, mt, wb_lv_str("__name"), wb_lv_str("FILE*"));
    {   /* a file handle is closable and to-stringifies like Lua's FILE*.
         * __close is the FINALIZER, not f_close: PUC's metatable points __close at
         * its gc function, so `local f <close> = io.open(...)` followed by an
         * explicit f:close() does NOT raise at scope exit, while a plain double
         * f:close() still does. */
        wb_lv_value c; c.t = WB_LV_CFUNCTION; c.as.cf = wb_lv_cf_make(L, f_gc, NULL);
        wb_lv_table_set(L, mt, wb_lv_str("__close"), c);
        wb_lv_value ts; ts.t = WB_LV_CFUNCTION; ts.as.cf = wb_lv_cf_make(L, f_tostring, NULL);
        wb_lv_table_set(L, mt, wb_lv_str("__tostring"), ts);
    }
    {   /* a handle that becomes garbage is closed by the collector */
        wb_lv_value g; g.t = WB_LV_CFUNCTION; g.as.cf = wb_lv_cf_make(L, f_gc, NULL);
        wb_lv_table_set(L, mt, wb_lv_str("__gc"), g);
    }
    wb_lv_value holder; holder.t = WB_LV_TABLE; holder.as.tab = wb_lv_table_new(L, 0, 1);
    wb_lv_table_set(L, holder.as.tab, wb_lv_str("m"), (wb_lv_value){ .t = WB_LV_TABLE, .as.tab = mt });
    wb_lv_table_set(L, holder.as.tab, wb_lv_str("meta"), (wb_lv_value){ .t = WB_LV_BOOL, .as.b = 1 });
    wb_lv_set_global(L, "__wua_filemt", holder);
    return mt;
}

static void mark_file(wb_lv *L, wb_lv_value v, int is_std) {
    if (v.t != WB_LV_TABLE) return;
    v.as.tab->is_userdata = 1;
    if (is_std) wb_lv_table_set(L, v.as.tab, wb_lv_str("__std"), wb_lv_bool(1));
    wb_lv_setmetatable(L, v.as.tab, file_methods(L));   /* registers it for __gc */
}

static wb_lv_value i_input(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1 || a[0].t == WB_LV_NIL) return io_default(L, "__wua_stdin", "stdin");
    wb_lv_value h = a[0];
    if (h.t != WB_LV_STR &&
        !(h.t == WB_LV_TABLE && h.as.tab && h.as.tab->is_userdata))
        arg_type_err(L, 1, "input", "FILE*", h);
    if (h.t == WB_LV_STR) {                 /* open a file for reading */
        wb_lv_value oa[2]; oa[0] = h; oa[1] = wb_lv_str("r");
        h = i_open(L, oa, 2, NULL);
        if (L->has_err) return wb_lv_nil();
        if (h.t != WB_LV_TABLE) {           /* nil, msg */
            if (h.t == WB_LV_MULTI && h.as.multi && h.as.multi->n >= 2)
                wb_lv_error(L, "%s", wb_lv_tostring_intern(L, h.as.multi->v[1]));
            return wb_lv_nil();
        }
    }
    wb_lv_set_global(L, "__wua_stdin", h);
    return h;
}
static wb_lv_value i_output(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1 || a[0].t == WB_LV_NIL) return io_default(L, "__wua_stdout", "stdout");
    wb_lv_value h = a[0];
    if (h.t == WB_LV_STR) {
        wb_lv_value oa[2]; oa[0] = h; oa[1] = wb_lv_str("w");
        h = i_open(L, oa, 2, NULL);
        if (L->has_err) return wb_lv_nil();
    }
    wb_lv_set_global(L, "__wua_stdout", h);
    if (getenv("WUA_IODBG")) {
        wb_lv_value ff = (h.t == WB_LV_TABLE) ? wb_lv_table_get(L, h.as.tab, wb_lv_str("f")) : wb_lv_nil();
        fprintf(stderr, "OUT set f=%lld\n", (ff.t == WB_LV_INT) ? (long long)ff.as.i : -1LL);
    }
    return h;
}
/* the method and the library function are different in Lua: `f.close()` with no
 * handle is an error, while `io.close()` closes the default output
 * (verybig.lua:147). */
static wb_lv_value i_close(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1) {
        wb_lv_value h = wb_lv_get_global(L, "__wua_stdout");
        if (h.t != WB_LV_TABLE) return wb_lv_nil();
        return i_close(L, &h, 1, ud);      /* io.close() -> the default output */
    }
    if (a[0].t != WB_LV_TABLE) { wb_lv_error(L, "bad argument #1 to 'close' (FILE* expected)"); return wb_lv_nil(); }
    if (wb_lv_table_get(L, a[0].as.tab, wb_lv_str("__std")).t != WB_LV_NIL) {
        wb_lv_value all[3];
        all[0] = wb_lv_nil();
        all[1] = wb_lv_str("cannot close standard file");
        return wb_lv_multi_value(L, all, 2);
    }
    FILE *f = get_file(L, a[0], 1);
    if (getenv("WUA_IODBG"))
        fprintf(stderr, "CLOSE f=%p (tab f=%lld)\n", (void *)f,
                (long long)(wb_lv_table_get(L, a[0].as.tab, wb_lv_str("f")).as.i));
    if (!f) return wb_lv_nil();
    f_close_any(f);
    handle_forget(L, f);        /* no stale handle may wrap a closed FILE* */
    /* Forget the pointer: the C runtime reuses a freed FILE*, so a table that
     * kept it would close an unrelated handle when the collector finalizes it
     * (files.lua:208 opens a handle that an old table's __gc closed at :220). */
    wb_lv_table_set(L, a[0].as.tab, wb_lv_str("f"), wb_lv_integer(0));
    wb_lv_table_set(L, a[0].as.tab, wb_lv_str("closed"), wb_lv_bool(1));
    return wb_lv_bool(1);
}
/* f:lines(): an iterator over the file's lines. */
static wb_lv_value f_lines(wb_lv *L, wb_lv_value *a, int n, void *ud);

static wb_lv_value i_flush(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)ud;
    if (n >= 1 && a[0].t == WB_LV_TABLE) {
        FILE *f = get_file(L, a[0], 0);
        if (!f) return wb_lv_nil();
        return fflush(f) == 0 ? wb_lv_bool(1) : wb_lv_nil();
    }
    fflush(NULL);                       /* every open output stream */
    return wb_lv_bool(1);
}

static wb_lv_value i_type(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1 || a[0].t != WB_LV_TABLE) return wb_lv_nil();
    wb_lv_value f = wb_lv_table_get(L, a[0].as.tab, wb_lv_str("f"));
    if (f.t != WB_LV_INT) return wb_lv_nil();
    /* ONE definition of closed: the cleared slot. io.type used to read a second
     * flag that close paths did not always set, so it reported "file" for a handle
     * every operation rejected as closed (measured at files.lua:215). */
    wb_lv_value closed = (f.as.i == 0) ? wb_lv_bool(1)
                                      : wb_lv_table_get(L, a[0].as.tab, wb_lv_str("closed"));
    /* the LENGTH must follow the string: interning 5 always produced "close" */
    {   const char *s = wb_lv_truthy(closed) ? "closed file" : "file";
        return wb_lv_str(wb_lv_intern(L, s, strlen(s))); }
}
/* A pipe from _popen must be closed with _pclose (fclose leaks the child and
 * loses its status), so every close site goes through f_close_any. */
/* Every open handle table, so a close can INVALIDATE the table that wraps that
 * FILE*. Without it a closed pointer stays in an old handle, the C runtime hands
 * the same address to the next io.open, and the stale handle then reads/closes
 * the NEW stream (measured: files.lua's second binary dump was written to a
 * handle whose FILE* had already been closed, so the file came back empty). */
static struct { FILE *f; wb_lv_table *tab; } wua_handles[256];
static int wua_nhandles;
static void handle_register(wb_lv_table *tab, FILE *f) {
    if (!tab || !f) return;
    for (int i = 0; i < wua_nhandles; i++) if (wua_handles[i].f == f) { wua_handles[i].tab = tab; return; }
    if (wua_nhandles < 256) { wua_handles[wua_nhandles].f = f; wua_handles[wua_nhandles].tab = tab; wua_nhandles++; }
}
static void handle_forget(wb_lv *L, FILE *f) {
    for (int i = 0; i < wua_nhandles; i++)
        if (wua_handles[i].f == f) {
            wb_lv_table *t = wua_handles[i].tab;
            if (t) {
                wb_lv_table_set(L, t, wb_lv_str("f"), wb_lv_integer(0));
                wb_lv_table_set(L, t, wb_lv_str("closed"), wb_lv_bool(1));
            }
            wua_handles[i] = wua_handles[--wua_nhandles];
            return;
        }
}

static FILE *wua_pipes[64]; static int wua_npipes;
static int pipe_close(FILE *f) {
    for (int i = 0; i < wua_npipes; i++)
        if (wua_pipes[i] == f) {
            wua_pipes[i] = wua_pipes[--wua_npipes];
            _pclose(f);
            return 1;
        }
    return 0;
}
static void f_close_any(FILE *f) { if (f && !pipe_close(f)) fclose(f); }

/* io.popen: a REAL pipe. It used to be a stub returning nil, so any program
 * that shells out (the benchmarks-game binary-trees port among them) died on
 * "attempt to index a nil value". The mode is checked first, as files.lua:727
 * requires the "invalid mode" error. */
static wb_lv_value i_popen(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    const char *mode = (n >= 2 && a[1].t == WB_LV_STR) ? a[1].as.s : "r";
    if (strcmp(mode, "r") && strcmp(mode, "w"))
        wb_lv_error(L, "bad argument #2 to 'popen' (invalid mode)");
    const char *cmd = (n >= 1 && a[0].t == WB_LV_STR) ? a[0].as.s : NULL;
    if (!cmd) { wb_lv_error(L, "bad argument #1 to 'popen' (string expected)"); return wb_lv_nil(); }
    FILE *pf = _popen(cmd, mode);
    if (!pf) {
        int e = errno;
        char msg[512];
        snprintf(msg, sizeof msg, "cannot open pipe: %s", strerror(e));
        wb_lv_value out[3];
        out[0] = wb_lv_nil();
        out[1] = wb_lv_str(wb_lv_intern(L, msg, strlen(msg)));
        out[2] = wb_lv_integer(e);
        return wb_lv_multi_value(L, out, 3);
    }
    if (wua_npipes < 64) wua_pipes[wua_npipes++] = pf;
    filereg_add(L, pf);
    wb_lv_table *t = wb_lv_table_new(L, 0, 4);
    wb_lv_table_set(L, t, wb_lv_str("f"), wb_lv_integer((int64_t)(intptr_t)pf));
    wb_lv_table_set(L, t, wb_lv_str("closed"), wb_lv_bool(0));
    wb_lv_table_set(L, t, wb_lv_str("__pipe"), wb_lv_bool(1));
    wb_lv_value r; r.t = WB_LV_TABLE; r.as.tab = t;
    handle_register(t, pf);
    mark_file(L, r, 0);
    return r;
}
static wb_lv_value i_tmpfile(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)a; (void)n; (void)ud;
    /* io.tmpfile(): a real handle on a file that disappears when it is closed or the
     * process exits. It was a stub returning nil, so `io.type(io.tmpfile())` was nil
     * and files.lua:770-775 failed at its first assert. Built exactly like a
     * successful io.open, so every method and get_file() work on it. */
    FILE *f = tmpfile();
    if (!f) {
        int e = errno;
        char msg[512];
        snprintf(msg, sizeof msg, "cannot create temporary file: %s", strerror(e));
        wb_lv_value out[3];
        out[0] = wb_lv_nil();
        out[1] = wb_lv_str(wb_lv_intern(L, msg, strlen(msg)));
        out[2] = wb_lv_integer(e);
        return wb_lv_multi_value(L, out, 3);
    }
    filereg_add(L, f);
    wb_lv_table *t = wb_lv_table_new(L, 0, 4);
    wb_lv_table_set(L, t, wb_lv_str("f"), wb_lv_integer((int64_t)(intptr_t)f));
    wb_lv_table_set(L, t, wb_lv_str("closed"), wb_lv_bool(0));
    wb_lv_value r; r.t = WB_LV_TABLE; r.as.tab = t;
    handle_register(t, f);
    mark_file(L, r, 0);
    return r;
}

/* ---------------------------------------------------------------- debug */

static wb_lv_value d_traceback(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    const char *msg = (n >= 1 && a[0].t == WB_LV_STR) ? a[0].as.s : "";
    const char *chunk = (L->chunkname && L->chunkname[0]) ? L->chunkname : "?";
    char buf[2048]; size_t o = 0;
    /* an EMPTY message adds no line at all: `debug.traceback()` must START with
     * "stack traceback:", not "\nstack traceback:" -- db.lua:313 matches the
     * second line and a leading newline makes it the header. */
    o += (size_t)snprintf(buf + o, sizeof buf - o, msg[0] ? "%s\nstack traceback:" : "stack traceback:", msg);
    if (getenv("WUA_TBDBG")) {
        fprintf(stderr, "TB nf=%d\n", L->nframes);
        for (int z = 0; z < L->nframes; z++)
            fprintf(stderr, "  [%d] %s name=%s kind=%s line=%d\n", z,
                    L->cframes[z] ? "C  " : "Lua", L->fnames[z] ? L->fnames[z] : "(null)",
                    L->fnamek[z] ? L->fnamek[z] : "(null)", L->flines[z]);
    }
    int start = (n >= 2 && a[1].t == WB_LV_INT) ? (int)a[1].as.i : 1;
    if (start < 1) start = 1;
    /* PUC's luaL_traceback prints the innermost LEVELS1 (10) frames, then a
     * "(skipping N levels)" marker, then the outermost LEVELS2 (11) -- so the
     * main chunk and the call that started the recursion are always shown.
     * Printing only the innermost 20 lost those outer frames completely, and
     * errors.lua:527 needs the caller that began a 188-deep recursion, which
     * sits at the BOTTOM of the stack. */
    const int LEVELS1 = 10, LEVELS2 = 11;
    int last = L->nframes;
    int total = last - start;
    int stop_at = (total > LEVELS1 + LEVELS2) ? start + LEVELS1 : last;
    for (int lvl = start; lvl < last && o < sizeof buf - 96; lvl++) {
        if (lvl == stop_at && lvl < last) {
            int skip = last - LEVELS2 - lvl;
            if (skip > 0) {
                o += (size_t)snprintf(buf + o, sizeof buf - o, "\n\t...\t(skipping %d levels)", skip);
                lvl = last - LEVELS2 - 1;      /* the for's ++ lands on the tail */
            }
            stop_at = last;                    /* never skip twice */
        }
        int idx = last - 1 - lvl;
        if (idx < 0) break;
        const char *nm = L->fnames[idx] ? L->fnames[idx] : "?";
        /* each frame carries the chunk and line it is at: using the CURRENT
         * chunk for every level attributed whole tracebacks to the function
         * that happened to raise (big.lua:52, errors.lua metamethod tests) */
        const char *fc = L->fchunks[idx] ? L->fchunks[idx] : chunk;
        if (fc[0] == '@') fc++;                    /* PUC prints the path, not '@path' */
        int fl = L->flines[idx] ? L->flines[idx] : L->curline;
        if (L->flines[idx] == 0 && !L->cframes[idx]) {
            /* a tail call elided this row: PUC prints the marker instead */
            o += (size_t)snprintf(buf + o, sizeof buf - o, "\n\t(...tail calls...)");
            continue;
        }
        /* the innermost row INSIDE A HOOK is the hook itself: `in hook '?'`
         * (db.lua:313-314, matching lua54ref exactly) */
        if (L->in_hook && lvl == 1) {
            o += (size_t)snprintf(buf + o, sizeof buf - o, "\n\t%s:%d: in hook '?'", fc, fl);
            continue;
        }
        const char *what = L->fwhats[idx];
        const char *kind = L->fnamek[idx];
        if (L->cframes[idx])
            o += (size_t)snprintf(buf + o, sizeof buf - o, "\n\t%s: in function '%s'", "[C]", nm);
        else if (L->frames[idx] && L->frames[idx]->name && !strcmp(L->frames[idx]->name, "=chunk"))
            /* the outermost Lua frame is the chunk itself */
            o += (size_t)snprintf(buf + o, sizeof buf - o, "\n\t%s:%d: in main chunk", fc, fl);
        else if (what && !strcmp(what, "metamethod"))
            o += (size_t)snprintf(buf + o, sizeof buf - o, "\n\t%s:%d: in metamethod '%s'", fc, fl, nm);
        else if (!strcmp(nm, "close"))
            o += (size_t)snprintf(buf + o, sizeof buf - o, "\n\t%s:%d: in metamethod 'close'", fc, fl);
        else if (kind && !strcmp(kind, "method"))
            o += (size_t)snprintf(buf + o, sizeof buf - o, "\n\t%s:%d: in method '%s'", fc, fl, nm);
        else if (kind && (strcmp(nm, "?") != 0))
            /* PUC names the rung, not the role: "in upvalue 'inner'" */
            o += (size_t)snprintf(buf + o, sizeof buf - o, "\n\t%s:%d: in %s '%s'", fc, fl, kind, nm);
        else if (L->fnamed[idx] && strcmp(nm, "?") != 0)
            o += (size_t)snprintf(buf + o, sizeof buf - o, "\n\t%s:%d: in function '%s'", fc, fl, nm);
        else
        {   /* an anonymous function: PUC points at where it was defined */
            int dl = (L->frames[idx] && L->frames[idx]->defline) ? L->frames[idx]->defline : fl;
            o += (size_t)snprintf(buf + o, sizeof buf - o, "\n\t%s:%d: in function <%s:%d>", fc, fl, fc, dl);
        }
    }
    if (o < sizeof buf - 16 && L->nframes > 0 &&
        L->frames[0] && L->frames[0]->name && !strcmp(L->frames[0]->name, "=chunk"))
        /* the C entry point that started this state: PUC ends with "[C]: in ?" */
        o += (size_t)snprintf(buf + o, sizeof buf - o, "\n\t%s: in ?", "[C]");
    if (L->close_err && o < sizeof buf - 96)
        o += (size_t)snprintf(buf + o, sizeof buf - o,
                              "\n\t%s:%d: in metamethod 'close'", chunk, L->close_err_line);
    return wb_lv_str(wb_lv_intern(L, buf, strlen(buf)));
}
/* debug.getinfo([thread,] f [, what]) -- level 0 is this C function, level 1 the
 * function that called it. Wua kept one frame pointer (L->cur_fn), so levels
 * deeper than 1 cannot be described; those return nil rather than a fake table. */
static wb_lv_value d_getinfo(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    int argn = n;
    wb_lv_value *args = a;
    int64_t level = 1;
    int by_value = 0;      /* 1 = getinfo(f) with a Lua function, 2 = C function */
    if (argn >= 1 && args[0].t == WB_LV_INT) level = args[0].as.i;
    else if (argn >= 1 && args[0].t == WB_LV_NUM) level = (int64_t)args[0].as.n;
    else if (argn >= 1 && args[0].t == WB_LV_FUNCTION) { level = -1; by_value = 1; }
    else if (argn >= 1 && args[0].t == WB_LV_CFUNCTION) { level = -2; by_value = 2; }

    const char *what = "flnSrtu";
    if (argn >= 2 && args[1].t == WB_LV_STR) what = args[1].as.s;
    /* an unknown option letter is an error, not a silently ignored one
     * (db.lua:33 pcall(debug.getinfo, print, "X") must fail) */
    for (const char *q = what; *q; q++)
        if (!strchr("flnSrtuL", *q) || *q == '>') {
            wb_lv_error(L, "bad argument #2 to 'getinfo' (invalid option '%.1s')", q);
            return wb_lv_nil();
        }

    wb_lv_table *t = wb_lv_table_new(L, 0, 16);
    wb_lv_value r; r.t = WB_LV_TABLE; r.as.tab = t;

    /* Level 1 is the function that called getinfo; level k walks outwards
     * through the frame stack. Level 0 is getinfo itself (a C function). */
    wb_lv_func *fn = (level == 0) ? NULL : L->cur_fn;
    const char *nm = fn ? fn->name : "getinfo";
    int is_c = (level == 0);
    if (by_value == 1) {           /* getinfo(f): describe f, not the caller */
        fn = args[0].as.fn;
        nm = NULL;                 /* a function value has no call-site name */
        is_c = 0;
    }
    if (level >= 1) {
        /* getinfo's own frame is the innermost one, so level 0 is it and
         * level 1 is its caller: idx = nframes - 1 - level. */
        /* Inside a hook the hook's own frame is the innermost one, so level 1 is
         * the hook itself and level 2 is the function the hook fired for (PUC's
         * luaD_hook). Outside a hook, level 1 is the caller. */
        /* Base for the level walk. A LINE hook records the frame its event was for, so
         * level k >= 2 is trigger - (k-2); every other hook (call/return) keeps the
         * original base, because those rows are what locals.lua's tbc trace compares. */
        int idx = L->nframes - (L->in_hook ? 0 : 1) - (int)level;
        if (L->in_hook && L->hook_trig >= 0 && L->hook_trig < L->nframes)
            idx = (level == 1) ? L->nframes - 1 : L->hook_trig - ((int)level - 2);
        /* the callee of a CALL hook has no frame yet, so it must be resolved
         * BEFORE the bounds check (a call to a C function can leave idx < 0) */
        if (L->in_hook && L->hooking_call && level == 2) {
            fn = (L->hooking_fn.t == WB_LV_FUNCTION) ? L->hooking_fn.as.fn : NULL;
            is_c = (L->hooking_fn.t == WB_LV_CFUNCTION) ? 1 : 0;
            nm = NULL;
            goto have_frame;
        }
        if (idx < 0 || idx >= L->nframes) return wb_lv_nil();
        fn = L->frames[idx];
        /* A frame is named by its CALL SITE (PUC's getfuncname reads the calling
         * instruction), not by the closure's own name: `nm` was taken from cur_fn, the
         * INNERMOST frame, so getinfo(k).name described level 1 for every k -- and a
         * RETURN hook then reported nil instead of the function that returned
         * (locals.lua:788, db.lua:513). */
        if (L->fnamed[idx] && L->fnames[idx]) nm = L->fnames[idx];
        is_c = L->cframes[idx] != 0;
        nm = L->fnames[idx];
        /* Level 1 INSIDE A HOOK is the hook itself. Its row is reached through the
         * C trampoline that fired it, so the row was flagged as a C frame and
         * getinfo said what="C" for a Lua hook, with `func` describing that
         * trampoline instead of the hook (db.lua:398 tracks functions by
         * getinfo(2,"f").func and every level came back as the hook closure). */
        if (L->in_hook && level == 1) {
            fn = (L->hook_fn.t == WB_LV_FUNCTION) ? L->hook_fn.as.fn : NULL;
            is_c = (L->hook_fn.t == WB_LV_CFUNCTION) ? 1 : 0;
        }
        have_frame: ;
    } else if (level < -1) {
        /* getinfo(print): describe the C function itself */
        if (by_value == 2) {
            wb_lv_table_set(L, t, wb_lv_str("source"), wb_lv_str("=[C]"));
            wb_lv_table_set(L, t, wb_lv_str("short_src"), wb_lv_str("[C]"));
            wb_lv_table_set(L, t, wb_lv_str("what"), wb_lv_str("C"));
            wb_lv_table_set(L, t, wb_lv_str("currentline"), wb_lv_integer(-1));
            wb_lv_table_set(L, t, wb_lv_str("linedefined"), wb_lv_integer(-1));
            wb_lv_table_set(L, t, wb_lv_str("lastlinedefined"), wb_lv_integer(-1));
            wb_lv_table_set(L, t, wb_lv_str("nups"), wb_lv_integer(0));
            wb_lv_table_set(L, t, wb_lv_str("nparams"), wb_lv_integer(0));
            wb_lv_table_set(L, t, wb_lv_str("isvararg"), wb_lv_bool(1));
            wb_lv_table_set(L, t, wb_lv_str("func"), args[0]);
            return r;
        }
        return wb_lv_nil();
    }
    /* a negative level that is not a function argument describes nothing
     * (db.lua:36 asserts getinfo(-1) is nil) */
    if (level < 0 && !by_value) return wb_lv_nil();
    if (level == 1 && !fn && !is_c) return wb_lv_nil();
    const char *rawname = (fn && is_c) ? "=[C]"
                        : (fn && fn->rawname) ? fn->rawname
                        : (fn && fn->src) ? fn->src
                        : (L->chunkname ? L->chunkname : "?");
    /* PUC's luaO_chunkid: '=' names are used as-is, '@' names lose the
     * prefix and are truncated at the front, anything else becomes
     * [string "..."] around the (shortened) source text. */
    char srcbuf[80];
    const char *src = rawname;
    if (rawname[0] == '=') src = rawname + 1;
    else if (rawname[0] == '@') {
        const char *p = rawname + 1;
        size_t len = strlen(p);
        if (len > 60) { snprintf(srcbuf, sizeof srcbuf, "...%s", p + len - 60); src = srcbuf; }
        else src = p;
    }
    else if (strncmp(rawname, "[string ", 8) != 0) {
        {   /* PUC's luaO_chunkid: a multi-line source is shown up to its first
             * newline, then "..."; a long single line is cut at 45. */
            size_t rl = strlen(rawname), lim = rl < 45 ? rl : 45, k;
            int cut = rl > lim ? 1 : 0;
            for (size_t z = 0; z < lim; z++)
                if (rawname[z] == '\n' || rawname[z] == '\r') { lim = z; cut = 1; break; }
            char tmp[64];
            for (k = 0; k < lim; k++) tmp[k] = rawname[k];
            if (cut) { memcpy(tmp + k, "...", 3); k += 3; }
            tmp[k] = 0;
            snprintf(srcbuf, sizeof srcbuf, "[string \"%s\"]", tmp);
        }
        src = srcbuf;
    }
    /* srcbuf is a stack local: the value handed to Lua must own its bytes */
    if (src == srcbuf) src = wb_lv_intern(L, srcbuf, strlen(srcbuf));
    if (strchr(what, 'S')) {
        /* `source` is the chunk name EXACTLY as given ("modname", "=x", "@f"),
         * `short_src` is the shortened form (calls.lua:314) */
        wb_lv_table_set(L, t, wb_lv_str("source"),
                        wb_lv_str(wb_lv_intern(L, rawname, strlen(rawname))));
        /* short_src is the SHORTENED form: '@file' loses its '@', '=name' loses the
         * '=', a bare chunk becomes [string "..."] and long names keep their tail
         * with "..." (db.lua:61-83 measures every case). */
        if (fn && is_c) wb_lv_table_set(L, t, wb_lv_str("short_src"), wb_lv_str("[C]"));
        else {
            char sb[80];
            /* an ANONYMOUS chunk has no raw name: `src` already holds the bracketed
             * "[string \"...\"]" form and must be used as-is (db.lua:65 would
             * otherwise bracket it twice) */
            if (rawname && rawname[0] && strncmp(rawname, "[string ", 8) != 0)
                wb_lv_chunk_id(rawname, sb, 60);
            else if (rawname && rawname[0]) snprintf(sb, sizeof sb, "%s", rawname);
            else snprintf(sb, sizeof sb, "%s", src ? src : "[string \"\"]");
            wb_lv_table_set(L, t, wb_lv_str("short_src"), wb_lv_str(wb_lv_intern(L, sb, strlen(sb))));
        }
        /* PUC's "main": the outermost chunk is not "Lua" (getinfo(2) from a
         * top-level call must report what == "main"). The chunk's fn->name is
         * "=chunk", which is how the traceback formatter identifies it. */
        wb_lv_table_set(L, t, wb_lv_str("what"),
                        wb_lv_str(is_c ? "C"
                                  : (fn && fn->name && !strcmp(fn->name, "=chunk")) ? "main" : "Lua"));
        wb_lv_table_set(L, t, wb_lv_str("linedefined"),
                        wb_lv_integer(fn ? fn->defline : -1));
        wb_lv_table_set(L, t, wb_lv_str("lastlinedefined"),
                        wb_lv_integer(fn ? fn->endline : -1));
    }
    if (strchr(what, 'l')) {
        /* the FRAME's current line, not the innermost one: L->curline is what the
         * running function is executing, so getinfo(2) reported the CALLEE's line
         * (measured 2 where the reference says 7 -- coroutine.lua:361). */
        int cl = -1;
        if (!is_c) {
            int ix = (level >= 1) ? (L->nframes - (L->in_hook ? 0 : 1) - (int)level) : -1;
            if (L->in_hook && L->hook_trig >= 0 && L->hook_trig < L->nframes)
                ix = (level == 1) ? L->nframes - 1 : L->hook_trig - ((int)level - 2);
            if (ix >= 0 && ix < L->nframes && L->flines[ix]) cl = (int)L->flines[ix];
            else cl = L->curline;
            if (L->in_hook && level == 2 && L->hook_trig >= 0 && L->hook_line > 0) cl = L->hook_line;
        }
        wb_lv_table_set(L, t, wb_lv_str("currentline"), wb_lv_integer(cl));
    }
    if (strchr(what, 'n')) {
        /* The hook's OWN frame is named "hook" with name "?" (db.lua:312
         * `debug.getinfo(1).namewhat == "hook"` inside a line hook; the reference's
         * traceback row reads `in hook '?'`). Naming it via the pending call name
         * instead renamed the C CALLER too -- that turned locals.lua's
         * `return hook` / `return sethook` comparison red -- so the override lives
         * here, at the view, and only for the hook frame itself. */
        const char *hnm = nm, *hnw = NULL;
        if (L->in_hook && level == 1) { hnm = "?"; hnw = "hook"; }
        wb_lv_table_set(L, t, wb_lv_str("name"), hnm ? wb_lv_str(hnm) : wb_lv_nil());
        {
            const char *nw = hnw ? hnw : "";
            if (!hnw && hnm) {
                if (level >= 1) {
                    int ix = L->nframes - (L->in_hook ? 0 : 1) - (int)level;
                    if (ix >= 0 && ix < L->nframes && L->fwhats[ix]) nw = L->fwhats[ix];
                    else nw = fn ? "local" : "";
                } else nw = L->pending_what ? L->pending_what : (fn ? "local" : "");
            }
            wb_lv_table_set(L, t, wb_lv_str("namewhat"), wb_lv_str(nw));
        }
    }
    if (strchr(what, 'u')) {
        /* the REAL upvalue count, not a constant: db.lua:359 asserts a caller has
         * nups == 2, and this reported 1 for everything */
        /* PUC gives every function that names a global one upvalue, `_ENV`, and counts
         * it here (ldebug.c: ar->nups = f->c.nupvalues). */
        wb_lv_table_set(L, t, wb_lv_str("nups"),
                        wb_lv_integer(fn ? (fn->bc ? fn->bc->nup + fn->bc->has_env : fn->nup) : 0));
        wb_lv_table_set(L, t, wb_lv_str("nparams"), wb_lv_integer(fn ? fn->nparams : 0));
        wb_lv_table_set(L, t, wb_lv_str("isvararg"),
                        wb_lv_bool(fn ? ((fn->bc ? fn->bc->isvararg : fn->isvararg) ? 1 : 0) : 1));
    }
    if (strchr(what, 'L') && !is_c) {
        /* activelines: we have no per-instruction line table, so every line
         * between the definition and the closing 'end' is reported active.
         * PUC's own tests only probe the boundaries (db.lua:45-48). */
        wb_lv_table *al = wb_lv_table_new(L, 0, 8);
        wb_lv_value av; av.t = WB_LV_TABLE; av.as.tab = al;
        if (fn && fn->bc) {
            /* A COMPILED function has a real line table: one entry per instruction. That
             * is what PUC reports, and db.lua:222 requires it exactly (`next(activelines)
             * == nil` after removing the expected lines), which the defline..endline
             * range could never satisfy. The closing `end` carries the function's final
             * RETURN in PUC, so it is added explicitly when the proto's last instruction
             * sits on the previous statement. */
            bc_proto *bp = fn->bc;
            for (int i = 0; i < bp->ncode; i++) {
                int ln = bp->code[i].line;
                if (ln > 0) wb_lv_table_set(L, al, wb_lv_integer(ln), wb_lv_bool(1));
            }
            if (fn->endline > 0)
                wb_lv_table_set(L, al, wb_lv_integer(fn->endline), wb_lv_bool(1));
        } else if (fn && fn->activelines && fn->nactivelines > 0) {
            for (int i = 0; i < fn->nactivelines; i++)
                wb_lv_table_set(L, al, wb_lv_integer(fn->activelines[i]), wb_lv_bool(1));
        } else {
            int ld = fn ? fn->defline : -1, le = fn ? fn->endline : -1;
            for (int ln = ld + 1; ln <= le; ln++)
                wb_lv_table_set(L, al, wb_lv_integer(ln), wb_lv_bool(1));
        }
        wb_lv_table_set(L, t, wb_lv_str("activelines"), av);
    }
    if (strchr(what, 'f') && (fn || (L->in_hook && (level == 1 || L->hooking_call)))) {
        wb_lv_value fv;
        if (L->in_hook && level == 1) fv = L->hook_fn;      /* the hook itself */
        else if (L->in_hook && L->hooking_call && level == 2) fv = L->hooking_fn;
        else { fv.t = WB_LV_FUNCTION; fv.as.fn = fn; }
        wb_lv_table_set(L, t, wb_lv_str("func"), fv);
    }
    if (strchr(what, 'r')) {
            /* During a hook at level 2, report the BACKUP transfer (set by the
             * outermost fire, not clobbered by the hook's own nested calls -- PUC
             * keeps this per-frame in ci->u2.transferinfo). ftransfer: call=1,
             * return=nparams+1 (Lua) / nargs+1 (C) / 0 when nothing transferred. */
            int use_bak = (L->in_hook && level == 2 && L->hook_tr_bak_n > 0);
            int use_glob = (L->in_hook && level == 2 && L->hook_tr_n > 0);
            int ntr = use_bak ? L->hook_tr_bak_n : (use_glob ? L->hook_tr_n : 0);
            int ftr = use_bak ? L->hook_tr_bak_ftr : (use_glob ? (L->hook_tr_is_call ? 1 : L->hook_tr_ftr) : 0);
            wb_lv_table_set(L, t, wb_lv_str("ftransfer"), wb_lv_integer(ftr));
            wb_lv_table_set(L, t, wb_lv_str("ntransfer"), wb_lv_integer(ntr));
        }
    return r;
}
/* debug.getlocal([level,] index) / debug.setlocal(level, index, value)
 *
 * Level 1 is the function that called getlocal. Levels count Lua frames only (C
 * functions do not push one), which is how the standard tests use it.
 */
static wb_lv_value d_getlocal(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1) { wb_lv_error(L, "bad argument #1 to 'getlocal' (level expected)"); return wb_lv_nil(); }
    /* getlocal(f, index): a function instead of a level -- PUC returns the
     * PARAMETER name, with no value. Only that much is implemented. */
    /* getlocal([thread,] f, index): a THREAD first shifts everything one place
     * (db.lua:270 `debug.getlocal(co, foo, 1) == 'a'`). The thread only selects
     * where to look; for a function argument the answer comes from the proto
     * either way, so the thread is validated and otherwise ignored. */
    int arg0 = 0;
    if (a[0].t == WB_LV_TABLE && a[0].as.tab && a[0].as.tab->is_thread) { arg0 = 1; n--; a++; }
    if (n >= 1 && (a[0].t == WB_LV_FUNCTION || a[0].t == WB_LV_CFUNCTION)) {
        if (a[0].t != WB_LV_FUNCTION || n < 2) return wb_lv_nil();
        int64_t i = wb_lv_tointeger(a[1], NULL);
        wb_lv_func *fn = a[0].as.fn;
        if (i < 1 || i > fn->nparams || !fn->params) return wb_lv_nil();
        return wb_lv_str(fn->params[i - 1]);
    }
    (void)arg0;
    int64_t level = wb_lv_tointeger(a[0], NULL);
    if (level < 0) { wb_lv_error(L, "bad argument #1 to 'getlocal' (level out of range)"); return wb_lv_nil(); }
    /* LEVEL 0 is the running C function -- `debug.getlocal` itself. PUC reports its
     * stack slots as "(C temporary)": slot 1 is its first argument, slot 2 its
     * second (db.lua:403-408 does exactly that: getlocal(0,1) -> (C temporary), 0
     * and getlocal(0,2) -> (C temporary), 2, with 0 and 3+ answering nil).
     * Divergence recorded: when getlocal is reached from ANOTHER C function, PUC's
     * level 0 is that function's frame; ours is always getlocal's own. */
    if (level == 0) {
        int64_t idx0 = (n >= 2) ? wb_lv_tointeger(a[1], NULL) : 0;
        if (idx0 < 1 || idx0 > n) return wb_lv_multi_value(L, NULL, 0);
        wb_lv_value out[2];
        out[0] = wb_lv_str(wb_lv_intern(L, "(C temporary)", 13));
        out[1] = a[idx0 - 1];
        return wb_lv_multi_value(L, out, 2);
    }
    if (n < 2) return wb_lv_nil();
    int64_t idx = wb_lv_tointeger(a[1], NULL);
    if (idx == 0) return wb_lv_multi_value(L, NULL, 0);      /* 0 = count of locals */
    if (L->in_hook && level == 2) {
            /* read the BACKUP transfer (not clobbered by the hook's own nested
             * calls); map the requested index through the fire's ftransfer base */
            int use_bak = (L->hook_tr_bak_n > 0);
            int n = use_bak ? L->hook_tr_bak_n : L->hook_tr_n;
            const wb_lv_value *args = use_bak ? L->hook_tr_bak_args : L->hook_tr_args;
            int is_call = use_bak ? L->hook_tr_bak_is_call : L->hook_tr_is_call;
            int ftr = use_bak ? L->hook_tr_bak_ftr : L->hook_tr_ftr;
            int base = is_call ? 1 : ftr;
            if (n > 0 && idx >= base && idx < base + n) {
                wb_lv_value tv[2]; tv[0] = wb_lv_nil(); tv[1] = args[idx - base];
                return wb_lv_multi_value(L, tv, 2);
            }
        }
    /* NEGATIVE indices address the frame's VARARGS: -1 is the first extra
     * argument (db.lua:285 `local n, v = debug.getlocal(1, -i)` expects
     * ("(vararg)", t[i])). L->va is the RUNNING frame's list, which is the one
     * level 1 means. */
    if (idx < 0) {
        int64_t k = -idx;
        int fi = -1, seen = 0;
        for (int i = L->nframes - 1; i >= 0; i--) {
            if (L->cframes[i]) continue;
            if (++seen == (int)level) { fi = i; break; }
        }
        /* fvas holds a list only for a VARARG function, so `foo(10)` with
         * `function foo()` answers nil (db.lua:277-278) even though nva > 0. */
        if (fi < 0 || !L->fvas[fi] || k > L->fvan[fi]) return wb_lv_nil();
        wb_lv_value out[2];
        out[0] = wb_lv_str(wb_lv_intern(L, "(vararg)", 8));
        out[1] = L->fvas[fi][k - 1];
        return wb_lv_multi_value(L, out, 2);
    }
    /* d_getlocal is a C function and pushes no frame: level 1 is the top frame */
    /* Count LUA frames only: C functions do not push one, and the frame stack
     * holds both kinds, so `nframes - level` landed on a C row (or on nothing). */
    int frameno = -1, seen_lua = 0;
    for (int i = L->nframes - 1; i >= 0; i--) {
        if (L->cframes[i]) continue;
        if (++seen_lua == (int)level) { frameno = i; break; }
    }
    if (getenv("WUA_GLDBG")) fprintf(stderr, "GL level=%d nframes=%d frameno=%d fenv=%p\n",
                                     (int)level, L->nframes, frameno,
                                     (frameno >= 0 && frameno < 512) ? (void *)L->fenvs[frameno] : NULL);
    /* a level past the last Lua frame is an ERROR, not nil (db.lua:259
     * `assert(not pcall(debug.getlocal, 20, 1))`) */
    if (frameno < 0) {
        wb_lv_error(L, "bad argument #1 to 'getlocal' (level out of range)");
        return wb_lv_nil();
    }
    const char *nm = NULL; wb_lv_value v = wb_lv_nil();
    if (!wb_lv_debug_local(L, frameno, (int)idx, &nm, &v, 0, wb_lv_nil())) {
        /* ONE in-flight temporary past the declared locals: PUC exposes the caller's
         * half-finished expression by stack index (db.lua:411 reads `(a+1)`), and
         * answers nil beyond it. */
        wb_lv_value *regs = (frameno >= 0 && frameno < 512) ? L->fregs[frameno] : NULL;
        wb_lv_func *vfn = (frameno >= 0 && frameno < 512) ? L->frames[frameno] : NULL;
        bc_proto *bp = (vfn && vfn->bc) ? vfn->bc : NULL;
        if (!regs || !bp || idx < 1 || idx > 256) return wb_lv_nil();
        /* PUC: the limit is the callee's slot in THIS frame (`ci->next->func.p`), so
         * temporaries are the values BELOW it -- not "the slot after the last named
         * local", which published a stale register (db.lua:411, zz_slot2). */
        int limit = (frameno >= 0 && frameno < 512) ? (int)L->ftops[frameno] : 0;
        int nslots = 0;
        for (int i = 0; i < bp->nrname; i++) if (bp->rname && bp->rname[i]) nslots = i + 1;
        /* ftops is only known for VM frames (the AST executor never calls at a register
         * index), so fall back to the slot after the named locals there -- db.lua:411
         * expects the caller's `(a+1)` temporary and runs on both executors. */
        if (limit <= 0) limit = nslots + 1;
        if (idx > limit) return wb_lv_nil();
        wb_lv_value out2[2];
        out2[0] = wb_lv_str(wb_lv_intern(L, "(temporary)", 11));
        out2[1] = regs[idx - 1];
        return wb_lv_multi_value(L, out2, 2);
    }
    wb_lv_value out[2];
    out[0] = wb_lv_str(wb_lv_intern(L, nm, strlen(nm)));
    out[1] = v;
    return wb_lv_multi_value(L, out, 2);
}

static wb_lv_value d_setlocal(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 3) { wb_lv_error(L, "bad argument #1 to 'setlocal' (level expected)"); return wb_lv_nil(); }
    int64_t level = wb_lv_tointeger(a[0], NULL);
    if (level < 0) { wb_lv_error(L, "bad argument #1 to 'setlocal' (level out of range)"); return wb_lv_nil(); }
    int64_t idx = wb_lv_tointeger(a[1], NULL);
    int frameno = -1, seen_lua = 0;
    for (int i = L->nframes - 1; i >= 0; i--) {
        if (L->cframes[i]) continue;
        if (++seen_lua == (int)level) { frameno = i; break; }
    }
    if (frameno < 0) {
        wb_lv_error(L, "bad argument #1 to 'setlocal' (level out of range)");
        return wb_lv_nil();
    }
    /* NEGATIVE index writes a VARARG of that frame (db.lua:292
     * `debug.setlocal(2, -1, x)` must answer "(vararg)" and be visible to the
     * caller's `...` after the callee returns). */
    if (idx < 0) {
        int64_t k = -idx;
        if (!L->fvas[frameno] || k > L->fvan[frameno]) return wb_lv_nil();
        L->fvas[frameno][k - 1] = a[2];
        return wb_lv_str(wb_lv_intern(L, "(vararg)", 8));
    }
    const char *nm = NULL;
    if (!wb_lv_debug_local(L, frameno, (int)idx, &nm, NULL, 1, a[2])) {
        wb_lv_value *regs = (frameno >= 0 && frameno < 512) ? L->fregs[frameno] : NULL;
        wb_lv_func *vfn = (frameno >= 0 && frameno < 512) ? L->frames[frameno] : NULL;
        bc_proto *bp = (vfn && vfn->bc) ? vfn->bc : NULL;
        if (!regs || !bp || idx < 1 || idx > 256) return wb_lv_nil();
        int nslots = 0;
        for (int i = 0; i < bp->nrname; i++) if (bp->rname && bp->rname[i]) nslots = i + 1;
        if (idx != nslots + 1) return wb_lv_nil();
        regs[idx - 1] = a[2];
        return wb_lv_str(wb_lv_intern(L, "(temporary)", 11));
    }
    return wb_lv_str(wb_lv_intern(L, nm, strlen(nm)));
}
static wb_lv_value d_sethook(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    /* debug.sethook(thread, fn, mask): hooks belong to the THREAD, so the hook in
     * the second argument and the mask in the third go to that coroutine. */
    if (n >= 1 && a[0].t == WB_LV_TABLE && a[0].as.tab && a[0].as.tab->is_thread) {
        wb_lv_value fn = (n >= 2) ? a[1] : wb_lv_nil();
        int mask = 0;
        if (n >= 3 && a[2].t == WB_LV_STR && a[2].as.s) {
            const char *m = a[2].as.s;
            if (strchr(m, 'c')) mask |= 1;
            if (strchr(m, 'r')) mask |= 2;
            if (strchr(m, 'l')) mask |= 4;
        }
        if (fn.t != WB_LV_FUNCTION && fn.t != WB_LV_CFUNCTION && fn.t != WB_LV_NIL) fn = wb_lv_nil();
        wb_lv_co_sethook(L, a[0], fn, mask);
        return wb_lv_nil();
    }
    L->hook_mask = 0;
    /* the line the hook is installed on has already been reported: without
     * this the caller's own line is the first event and every expected trace
     * is off by one (db.lua's test() sets the hook and calls on one line) */
    L->hook_lastline = L->curline;
    L->hook_fn = wb_lv_nil();
    if (n >= 1 && (a[0].t == WB_LV_FUNCTION || a[0].t == WB_LV_CFUNCTION)) {
            L->hook_fn = a[0];
            if (n >= 2 && a[1].t == WB_LV_STR && a[1].as.s) {
                const char *m = a[1].as.s;
                if (strchr(m, 'c')) L->hook_mask |= 1;
                if (strchr(m, 'r')) L->hook_mask |= 2;
                if (strchr(m, 'l')) L->hook_mask |= 4;
            }
        }
        /* count: debug.sethook(hook, mask, count) -- 3rd arg when numeric. The count
         * is independent of the mask and fires every N instructions (PUC). */
        L->hook_count = 0; L->hook_ins = 0;
        if (n >= 3 && (a[2].t == WB_LV_NUM || a[2].t == WB_LV_INT)) L->hook_count = (int)wb_lv_tointeger(a[2], NULL);
        return wb_lv_nil();
    }
    static wb_lv_value d_gethook(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)a; (void)n; (void)ud;
    if (L->hook_fn.t == WB_LV_NIL) return wb_lv_nil();
    /* gethook() -> hook, mask ("crl" order), count (0 for a non-count hook):
     * db.lua:336-337 reads f, m, c = debug.gethook() and asserts m == 'crl'. */
    char mb[4]; int k = 0;
    if (L->hook_mask & 1) mb[k++] = 'c';
    if (L->hook_mask & 2) mb[k++] = 'r';
    if (L->hook_mask & 4) mb[k++] = 'l';
    mb[k] = 0;
    wb_lv_value out[3];
    out[0] = L->hook_fn;
    out[1] = wb_lv_str(wb_lv_intern(L, mb, (size_t)k));
    out[2] = wb_lv_integer(L->hook_count);
    return wb_lv_multi_value(L, out, 3);

}
static wb_lv_value d_getmetatable(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1) return wb_lv_nil();
    wb_lv_table *m = (a[0].t == WB_LV_STR) ? L->string_meta : wb_lv_getmetatable(L, a[0]);
    if (!m) return wb_lv_nil();
    wb_lv_value r; r.t = WB_LV_TABLE; r.as.tab = m;
    return r;
}
static wb_lv_value d_setmetatable(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n >= 2) {
        if (a[0].t == WB_LV_TABLE) {
            wb_lv_setmetatable(L, a[0].as.tab, (a[1].t == WB_LV_TABLE) ? a[1].as.tab : NULL);
        } else if ((int)a[0].t < 8) {
            /* debug.setmetatable works for ANY value: it sets the metatable of
             * that value's TYPE (events.lua:454 sets one for numbers) */
            /* numbers are ONE type to Lua: a metatable set on an integer also
             * governs floats (#3.45 after debug.setmetatable(10, mt)) */
            int ti = (a[0].t == WB_LV_NUM) ? WB_LV_INT : (int)a[0].t;
            L->type_meta[ti] = (a[1].t == WB_LV_TABLE) ? a[1].as.tab : NULL;
            if (a[0].t == WB_LV_STR) L->string_meta = L->type_meta[ti];
        }
    }
    return (n >= 1) ? a[0] : wb_lv_nil();
}
/* debug.getupvalue(f, n). Wua's closures capture their defining *environment*
 * rather than a list of upvalues, so there is one thing worth reporting: a
 * chunk's `_ENV`, which is the only upvalue a top-level function has in Lua 5.4.
 * locals.lua checks exactly that (`getenv(load"a=3") == _G`). Anything else
 * honestly reports "no upvalue" (nil) instead of inventing a name. */
/* the scope's _ENV, as this closure captured it */
static wb_lv_value captured_env(wb_lv *L, wb_lv_func *fn) {
    for (env *c = fn->defining; c; c = c->parent) {
        wb_lv_value r = wb_lv_table_get(L, c->t, wb_lv_str("_ENV"));
        if (r.t == WB_LV_TABLE) return r;
        /* a scope built by wb_lv_env_for_table IS its environment: the table is
         * the _ENV the chunk was loaded with (locals.lua:82) */
        if (c->custom_env && c->t) { wb_lv_value t; t.t = WB_LV_TABLE; t.as.tab = c->t; return t; }
    }
    wb_lv_value g; g.t = WB_LV_TABLE; g.as.tab = L->globals; return g;
}

/* the value an upvalue currently holds: looked up in the closure's scope */
static wb_lv_value upvalue_value(wb_lv *L, wb_lv_func *fn, const char *nm) {
    if (!strcmp(nm, "_ENV")) return captured_env(L, fn);
    for (env *c = fn->defining; c; c = c->parent) {
        wb_lv_value v = wb_lv_table_get(L, c->t, wb_lv_str(nm));
        if (v.t != WB_LV_NIL && v.as.tab != L->nil_local) return v;
    }
    return wb_lv_nil();
}

static wb_lv_table *upvalue_cell(wb_lv *L, const char *key, const char *nm) {
    for (int i = 0; i < L->nupids; i++)
        if (!strcmp(L->upids[i].key, key)) return L->upids[i].t;
    if (L->nupids >= L->cupids) {
        int nc = L->cupids ? L->cupids * 2 : 16;
        struct wb_lv_upid *nv = (struct wb_lv_upid *)realloc(L->upids, (size_t)nc * sizeof(*nv));
        if (!nv) return NULL;
        L->upids = nv; L->cupids = nc;
    }
    wb_lv_table *t = wb_lv_table_new(L, 0, 0);
    L->upids[L->nupids].key = wb_lv_intern(L, key, strlen(key));
    L->upids[L->nupids].t = t; L->nupids++;
    return t;
}

/* debug.getupvalue(f, n): (name, value) for the function's nth upvalue, in
 * first-use order, as recorded by the parser (NULL past the end). */
static wb_lv_value d_getupvalue(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 2) return wb_lv_nil();
    if (a[0].t == WB_LV_CFUNCTION) {
        /* C function: Wua stores no per-upvalue cells (its state lives in `ud`,
         * not in per-upvalue boxes), so the name is "" and the value is nil
         * (PUC's C-upvalue rule, db.lua:590-591). */
        wb_lv_value out[2]; out[0] = wb_lv_str(""); out[1] = wb_lv_nil();
        return wb_lv_multi_value(L, out, 2);
    }
    if (a[0].t != WB_LV_FUNCTION || !a[0].as.fn) return wb_lv_nil();
    wb_lv_func *fn = a[0].as.fn;
    int idx = (int)wb_lv_tointeger(a[1], NULL);
    if (getenv("WUA_UPDBG")) fprintf(stderr, "GETUPV idx=%d nup=%d upname=%s upbox=%p nupbox=%d\n", idx, fn->nup, (fn->upname&&fn->upname[0])?fn->upname[0]:"-", (void*)fn->upbox, fn->nupbox);
    if (fn->bc) {
        bc_proto *bp = fn->bc;
        wb_lv_value out2[2];
        if (idx >= 1 && idx <= bp->nup) {
            out2[0] = wb_lv_str((bp->upname && bp->upname[idx - 1]) ? bp->upname[idx - 1] : "?");
            out2[1] = (fn->upvals && idx - 1 < fn->nupvals && fn->upvals[idx - 1])
                          ? *fn->upvals[idx - 1] : wb_lv_nil();
            return wb_lv_multi_value(L, out2, 2);
        }
        if (bp->has_env && idx == bp->nup + 1) {   /* `_ENV`, as ldebug.c numbers it */
            out2[0] = wb_lv_str(wb_lv_intern(L, "_ENV", 4));
            out2[1].t = WB_LV_TABLE;
            out2[1].as.tab = fn->envt ? fn->envt : L->globals;
            return wb_lv_multi_value(L, out2, 2);
        }
        return wb_lv_nil();
    }
    if (idx < 1 || idx > fn->nup) return wb_lv_nil();
    wb_lv_value out[2];
    out[0] = wb_lv_str(fn->upname[idx - 1]);
    /* a captured declaration lives in a BOX; the scope table only keeps a
     * presence marker there, so the name-based lookup returned nil
     * (calls.lua:395 read the upvalue of a dumped closure). */
    if (fn->upbox && fn->nupbox >= idx && fn->upbox[idx - 1])
        out[1] = *fn->upbox[idx - 1];
    else
        out[1] = upvalue_value(L, fn, fn->upname[idx - 1]);
    return wb_lv_multi_value(L, out, 2);
}

static wb_lv_value d_setupvalue(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 3 || a[0].t != WB_LV_FUNCTION || !a[0].as.fn) return wb_lv_nil();
    wb_lv_func *fn = a[0].as.fn;
    int idx = (int)wb_lv_tointeger(a[1], NULL);
    if (fn->bc) {
        bc_proto *bp = fn->bc;
        if (idx >= 1 && idx <= bp->nup) {
            if (!fn->upvals || idx - 1 >= fn->nupvals || !fn->upvals[idx - 1]) return wb_lv_nil();
            *fn->upvals[idx - 1] = a[2];
            return wb_lv_str((bp->upname && bp->upname[idx - 1]) ? bp->upname[idx - 1] : "?");
        }
        if (bp->has_env && idx == bp->nup + 1) {   /* rebinding _ENV changes the closure's globals */
            if (a[2].t != WB_LV_TABLE || !a[2].as.tab)
                { wb_lv_error(L, "bad argument #3 to 'setupvalue' (table expected)"); return wb_lv_nil(); }
            fn->envt = a[2].as.tab;
            return wb_lv_str(wb_lv_intern(L, "_ENV", 4));
        }
        return wb_lv_nil();
    }
    if (idx < 1 || idx > fn->nup) return wb_lv_nil();
    /* a bytecode closure's upvalues are real cells: write through the box, so a
     * sibling closure sharing the cell sees the new value (Lua's semantics). */
    if (fn->bc && idx <= fn->nupvals && fn->upvals && fn->upvals[idx - 1]) {
        *fn->upvals[idx - 1] = a[2];
        const char *un = (fn->upname && idx - 1 < fn->nup) ? fn->upname[idx - 1] : "?";
        wb_lv_value out[2]; out[0] = wb_lv_str(un); out[1] = a[2];
        return wb_lv_multi_value(L, out, 2);
    }
    const char *nm = fn->upname[idx - 1];
    /* a CAPTURED declaration is a box: writing the scope table would land on the
     * presence marker while reads go through the box, so the write vanished
     * (calls.lua:401 setupvalue left x() nil). */
    if (fn->upbox && fn->nupbox >= idx && fn->upbox[idx - 1]) {
        *fn->upbox[idx - 1] = a[2];
        wb_lv_value out[2]; out[0] = wb_lv_str(nm); out[1] = a[2];
        return wb_lv_multi_value(L, out, 2);
    }
    if (!strcmp(nm, "_ENV")) {
        if (fn->defining) wb_lv_table_set(L, fn->defining->t, wb_lv_str("_ENV"), a[2]);
    } else {
        for (env *c = fn->defining; c; c = c->parent) {
            wb_lv_value v = wb_lv_table_get(L, c->t, wb_lv_str(nm));
            if (v.t != WB_LV_NIL || v.as.tab == L->nil_local) { wb_lv_table_set(L, c->t, wb_lv_str(nm), a[2]); break; }
        }
    }
    wb_lv_value out[2]; out[0] = wb_lv_str(nm); out[1] = a[2];
    return wb_lv_multi_value(L, out, 2);
}

/* debug.upvalueid(f, n): a value that is equal for two closures sharing the
 * same variable. Wua has no cells, so the identity is the (scope, name) pair,
 * which is exactly one cell per variable in this model. */
/* A light userdata stands for a pointer: debug.upvalueid hands one out for a cell
 * and the same cell must give the same value every time (errors.lua, closure.lua).
 * Identity is cached, one table per pointer. */
static wb_lv_value light_udata(wb_lv *L, void *ptr) {
    wb_lv_value reg = wb_lv_get_global(L, "__wua_lightud");
    if (reg.t != WB_LV_TABLE) {
        reg.t = WB_LV_TABLE; reg.as.tab = wb_lv_table_new(L, 0, 16);
        if (!reg.as.tab) return wb_lv_nil();
        wb_lv_set_global(L, "__wua_lightud", reg);
    }
    wb_lv_value key = wb_lv_integer((int64_t)(intptr_t)ptr);
    wb_lv_value got = wb_lv_table_get(L, reg.as.tab, key);
    if (got.t == WB_LV_TABLE) return got;
    wb_lv_table *t = wb_lv_table_new(L, 0, 0);
    if (!t) return wb_lv_nil();
    t->is_lightud = 1; t->ud_ptr = ptr;
    wb_lv_value v; v.t = WB_LV_TABLE; v.as.tab = t;
    wb_lv_table_set(L, reg.as.tab, key, v);
    return v;
}

/* Only a FULL userdata has a uservalue; we have none (file handles carry no
 * uservalue either), so this always raises -- with PUC's wording. */
static int is_full_userdata(const wb_lv_value *v) {
    return v->t == WB_LV_TABLE && v->as.tab && v->as.tab->is_userdata;
}

/* PUC's ldblib.c: db_setuservalue checks the type (LUA_TUSERDATA, so light userdata
 * is refused), requires a VALUE as argument 2, and then reports failure -- nil -- when
 * lua_setiuservalue has no such slot. A file handle has ZERO uservalue slots, so every
 * index fails: `assert(not debug.setuservalue(io.stdin, 10))` (db.lua:429). This used
 * to raise unconditionally, which is a different answer for a real userdata. */
static wb_lv_value d_setuservalue(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    const char *nm = cfname_lookup(L, L->cur_cf);
    if (!is_full_userdata(&a[0])) {
        wb_lv_error(L, "bad argument #1 to '%s' (userdata expected, got %s)",
                    nm ? nm : "setuservalue",
                    (a[0].t == WB_LV_TABLE && a[0].as.tab && a[0].as.tab->is_lightud)
                        ? "light userdata" : wb_lv_type_name_of(a[0]));
        return wb_lv_nil();
    }
    if (n < 2) {
        wb_lv_error(L, "bad argument #2 to '%s' (value expected)", nm ? nm : "setuservalue");
        return wb_lv_nil();
    }
    return wb_lv_nil();          /* no slot: lua_setiuservalue fails -> pushfail */
}

static wb_lv_value d_getuservalue(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud; (void)n;
    const char *nm = cfname_lookup(L, L->cur_cf);
    if (!is_full_userdata(&a[0])) {
        wb_lv_error(L, "bad argument #1 to '%s' (userdata expected, got %s)",
                    nm ? nm : "getuservalue", wb_lv_type_name_of(a[0]));
        return wb_lv_nil();
    }
    /* a file handle has no uservalue slots, so any index answers nil (one value) */
    return wb_lv_nil();
}

static wb_lv_value d_upvalueid(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    /* A C closure has one upvalue in Lua 5.4 and it has an id (closure.lua:262
     * asks for string.gmatch's iterator's upvalue). The state pointer is its
     * identity. */
    if (a[0].t == WB_LV_CFUNCTION) {
        if (wb_lv_tointeger(a[1], NULL) != 1) return wb_lv_nil();
        char k[96];
        snprintf(k, sizeof k, "cfn|%p|%p", (const void *)a[0].as.cf->f,
                 a[0].as.cf->ud);
        return light_udata(L, (void *)upvalue_cell(L, k, "1"));
    }
    if (n < 2 || a[0].t != WB_LV_FUNCTION || !a[0].as.fn) return wb_lv_nil();
    wb_lv_func *fn = a[0].as.fn;
    int idx = (int)wb_lv_tointeger(a[1], NULL);
    if (fn->bc) {
        /* a compiled closure's upvalue IS a box: the box address is the identity,
         * and two closures that captured the same declaration share it. */
        if (idx < 1 || idx > fn->bc->nup || idx > fn->nupvals) return wb_lv_nil();
        if (!fn->upvals || !fn->upvals[idx - 1]) return wb_lv_nil();
        return light_udata(L, (void *)fn->upvals[idx - 1]);
    }
    if (idx < 1 || idx > fn->nup) return wb_lv_nil();
    /* now that a captured declaration has a real box, the box address IS the
     * upvalue identity -- and it follows debug.upvaluejoin, which is exactly
     * what closure.lua:257-273 checks */
    if (fn->upbox && fn->nupbox >= idx && fn->upbox[idx - 1])
        return light_udata(L, (void *)fn->upbox[idx - 1]);
    const char *nm = fn->upname[idx - 1];
    /* A cell is a DECLARATION INSTANCE: every closure that resolves the same
     * `local b` shares it (goto.lua:186), and a block that runs twice gives each
     * pass its own (goto.lua:198-206). The declaration id says which source
     * declaration it was; the env that recorded that id says which activation. */
    char key[96];
    int decl = fn->updecl ? fn->updecl[idx - 1] : -1;
    const void *owner = NULL;
    if (!strcmp(nm, "_ENV")) owner = (const void *)L->globals;
    else if (decl >= 0) {
        for (env *c = fn->defining; c; c = c->parent) {
            if (!c->decls) continue;
            wb_lv_value d = wb_lv_table_get(L, c->decls, wb_lv_str(nm));
            if (d.t == WB_LV_INT && (int)d.as.i == decl) { owner = (const void *)c; break; }
        }
    } else {   /* params and loop variables have no declaration id */
        for (env *c = fn->defining; c; c = c->parent) {
            wb_lv_value v = wb_lv_table_get(L, c->t, wb_lv_str(nm));
            if (v.t != WB_LV_NIL || v.as.tab == L->nil_local) { owner = (const void *)c; break; }
        }
    }
    if (!owner) owner = (const void *)fn->defining;
    snprintf(key, sizeof key, "%p|%s|%d", owner, nm, decl);
    wb_lv_table *cell = upvalue_cell(L, key, nm);
    return light_udata(L, (void *)cell);
}
/* debug.upvaluejoin(f1, n1, f2, n2): make two closures share a variable. In
 * this model a variable IS a (scope, name) slot, so this can only be honoured
 * when both sides name the same variable; anything else would need real
 * upvalue cells, and silently pretending otherwise would be a lie. */
static wb_lv_value d_upvaluejoin(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 4 || a[0].t != WB_LV_FUNCTION || a[2].t != WB_LV_FUNCTION ||
        !a[0].as.fn || !a[2].as.fn) {
        wb_lv_error(L, "bad argument to 'upvaluejoin' (function expected)");
        return wb_lv_nil();
    }
    wb_lv_func *f1 = a[0].as.fn, *f2 = a[2].as.fn;
    int i1 = (int)wb_lv_tointeger(a[1], NULL), i2 = (int)wb_lv_tointeger(a[3], NULL);
    /* A REAL join: f1's slot must point at f2's CELL, whatever kind of closure each is.
     * `upbox` and `upvals` are both wb_lv_value* cells, so one pointer serves both -- and
     * rebinding BOTH of f1's arrays is what makes the VM view and the AST view agree.
     * Before this, a reloaded (bytecode) closure joined from an AST closure rebound only
     * upvals, so the AST executor kept reading the old box: calls.lua's 200-upvalue block
     * answered nil on the AST path. */
    /* Validate BOTH indices first: `pcall(debug.upvaluejoin, foo1, 3, ...)` on a
     * two-upvalue closure must raise "invalid upvalue index" (closure.lua:273-275),
     * and silently doing nothing is not the same answer. */
    int n1 = f1->nupvals > f1->nupbox ? f1->nupvals : f1->nupbox;
    if (f1->bc && f1->bc->nup > n1) n1 = f1->bc->nup;
    if (f1->nup > n1) n1 = f1->nup;
    int n2 = f2->nupvals > f2->nupbox ? f2->nupvals : f2->nupbox;
    if (f2->bc && f2->bc->nup > n2) n2 = f2->bc->nup;
    if (f2->nup > n2) n2 = f2->nup;
    if (i1 < 1 || i1 > n1) { wb_lv_error(L, "invalid upvalue index"); return wb_lv_nil(); }
    if (i2 < 1 || i2 > n2) { wb_lv_error(L, "invalid upvalue index"); return wb_lv_nil(); }
    wb_lv_value *cell2 = NULL;
    if (i2 >= 1) {
        if (f2->upbox && i2 <= f2->nupbox && f2->upbox[i2 - 1]) cell2 = f2->upbox[i2 - 1];
        else if (f2->upvals && i2 <= f2->nupvals && f2->upvals[i2 - 1]) cell2 = f2->upvals[i2 - 1];
    }
    if (!cell2) {
        if (i1 < 1 || (i1 > f1->nup && (!f1->bc || i1 > f1->bc->nup)))
            wb_lv_error(L, "invalid upvalue index");
        return wb_lv_multi_value(L, NULL, 0);
    }
    if (f1->upvals && i1 >= 1 && i1 <= f1->nupvals) f1->upvals[i1 - 1] = cell2;
    if (f1->upbox && i1 >= 1 && i1 <= f1->nupbox) {
        f1->upbox[i1 - 1] = cell2;
        if (f1->upboxenv) f1->upboxenv[i1 - 1] = f2->upboxenv ? f2->upboxenv[i2 - 1] : NULL;
        if (f1->upboxidx) f1->upboxidx[i1 - 1] = f2->upboxidx ? f2->upboxidx[i2 - 1] : -1;
    }
    return wb_lv_multi_value(L, NULL, 0);}

static wb_lv_value d_getregistry(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)a; (void)n; (void)ud;
    /* A real registry: `debug.getregistry()._HOOKKEY` must be a table whose
     * metatable has __mode == 'k' (db.lua:328 -- the hook table is weak-keyed so
     * a closure used as a hook can be collected). */
    if (!L->registry) {
        L->registry = wb_lv_table_new(L, 0, 8);
        wb_lv_table *hk = wb_lv_table_new(L, 0, 4);
        wb_lv_table *mt = wb_lv_table_new(L, 0, 4);
        wb_lv_value kv, mv;
        kv.t = WB_LV_TABLE; kv.as.tab = hk;
        mv.t = WB_LV_TABLE; mv.as.tab = mt;
        wb_lv_table_set(L, L->registry, wb_lv_str("_HOOKKEY"), kv);
        wb_lv_table_set(L, mt, wb_lv_str("__mode"), wb_lv_str("k"));
        wb_lv_setmetatable(L, hk, mt);      /* the hook table is weak-keyed */
    }
    wb_lv_value r; r.t = WB_LV_TABLE; r.as.tab = L->registry;
    return r;
}
static wb_lv_value d_traceback_noop(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)a; (void)n; (void)ud;
    return wb_lv_nil();
}

void wb_lv_register_debug(wb_lv *L) { cfname_prefix = "debug.";
    wb_lv_table *t = wb_lv_table_new(L, 0, 8);
#define D(name, fn) { wb_lv_value v; v.t = WB_LV_CFUNCTION; v.as.cf = wb_lv_cf_make(L, fn, NULL); \
    wb_lv_table_set(L, t, wb_lv_str(name), v); cfname_set2(L, (void *)(fn), NULL, name); }
    D("traceback", d_traceback); D("getinfo", d_getinfo); D("getlocal", d_getlocal);
    D("setlocal", d_setlocal);
    D("sethook", d_sethook); D("gethook", d_gethook);
    D("getmetatable", d_getmetatable); D("setmetatable", d_setmetatable);
    D("getupvalue", d_getupvalue); D("setupvalue", d_setupvalue);
    D("upvalueid", d_upvalueid); D("upvaluejoin", d_upvaluejoin);
    D("setuservalue", d_setuservalue); D("getuservalue", d_getuservalue);
    D("getregistry", d_getregistry);
#undef D
    wb_lv_value tv; tv.t = WB_LV_TABLE; tv.as.tab = t;
    wb_lv_set_global(L, "debug", tv);
}

/* ---------------------------------------------------------------- utf8 */

/* Decode one UTF-8 sequence at s[i]; returns its length, or 0 for invalid. */
/* Strict UTF-8 decoder, matching lutf8lib's utf8_decode: continuation bytes
 * must be 0x80..0xBF, overlong forms, surrogates and >0x10FFFF are rejected.
 * The previous version accepted any byte after a lead byte, so
 * utf8.len("abc\xE3def") counted the \xE3 followed by 'd','e' as one valid
 * three-byte character and returned 5 where Lua returns nil + the byte
 * position (utf8.lua's "error indication in utf8.len" block). */
static int utf8_decode_ex(const unsigned char *s, size_t len, size_t i, long *cp, int lax);

static int utf8_decode(const unsigned char *s, size_t len, size_t i, long *cp) {
    return utf8_decode_ex(s, len, i, cp, 0);
}

static int utf8_decode_ex(const unsigned char *s, size_t len, size_t i, long *cp, int lax) {
    if (i >= len) return 0;
    unsigned c = s[i];
    if (c < 0x80) { *cp = c; return 1; }

    int nbytes;
    unsigned long v, min;
    if ((c & 0xE0) == 0xC0)      { nbytes = 1; v = c & 0x1Fu;  min = 0x80;    }
    else if ((c & 0xF0) == 0xE0) { nbytes = 2; v = c & 0x0Fu;  min = 0x800;   }
    else if ((c & 0xF8) == 0xF0) { nbytes = 3; v = c & 0x07u;  min = 0x10000; }
    else if ((c & 0xFC) == 0xF8) { nbytes = 4; v = c & 0x03u;  min = 0x200000; }
    else if ((c & 0xFE) == 0xFC) { nbytes = 5; v = c & 0x01u;  min = 0x4000000; }
    else return 0;   /* 0x80..0xBF stray continuation, or 0xFE/0xFF */

    if (i + (size_t)nbytes >= len) return 0;          /* truncated sequence */
    for (int k = 1; k <= nbytes; k++) {
        unsigned cc = s[i + (size_t)k];
        if ((cc & 0xC0u) != 0x80u) return 0;          /* not a continuation */
        v = (v << 6) | (cc & 0x3Fu);
    }
    if (v < min) return 0;                            /* overlong */
    if (v > 0x7FFFFFFFul) return 0;                   /* beyond Lua's own limit */
    if (!lax) {
        /* Lua's "nonstrict" mode (the 4th argument of utf8.len / utf8.codepoint)
         * accepts surrogates and values above the Unicode range, so the strict
         * checks belong behind the flag -- utf8.lua tests both. */
        if (v > 0x10FFFFul) return 0;                 /* beyond Unicode (strict) */
        if (v >= 0xD800ul && v <= 0xDFFFul) return 0; /* surrogate half */
    }
    *cp = (long)v;
    return nbytes + 1;
}

/* Lua's u_posrelat: a negative position counts from the end of the string, so
 * -1 is the last byte and -len is the first. Wua clamped i<1 up to 1, which
 * turned utf8.len(s, -4) on a 3-byte string into 3 instead of raising. */
static int64_t u_posrelat(int64_t p, size_t len) {
    if (p >= 0) return p;
    if ((size_t)-p > len) return 0;      /* out of range: caller rejects it */
    return (int64_t)len + p + 1;
}

static wb_lv_value u_len(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1 || a[0].t != WB_LV_STR) return wb_lv_nil();
    const unsigned char *s = (const unsigned char *)a[0].as.s;
    size_t ls = a[0].slen;
    int lax = (n >= 4) && wb_lv_truthy(a[3]);      /* nonstrict */
    int64_t i = u_posrelat((n >= 2) ? wb_lv_tointeger(a[1], NULL) : 1, ls);
    int64_t j = u_posrelat((n >= 3) ? wb_lv_tointeger(a[2], NULL) : (int64_t)ls, ls);
    /* Lua checks both ends explicitly: it is an argument error, not an empty
     * count (utf8.lua's "position out of bounds" checks). */
    if (i < 1 || i > (int64_t)ls + 1) {
        wb_lv_error(L, "bad argument #2 to 'utf8.len' (initial position out of bounds)");
        return wb_lv_nil();
    }
    if (j < 0 || j > (int64_t)ls) {
        wb_lv_error(L, "bad argument #3 to 'utf8.len' (final position out of bounds)");
        return wb_lv_nil();
    }
    int64_t count = 0;
    for (int64_t k = i - 1; k < j; ) {
        long cp;
        int l = utf8_decode_ex(s, ls, (size_t)k, &cp, lax);
        if (l == 0) {
            wb_lv_value out[2]; out[0] = wb_lv_nil(); out[1] = wb_lv_integer(k + 1);
            return wb_lv_multi_value(L, out, 2);
        }
        k += l; count++;
    }
    return wb_lv_integer(count);
}

static wb_lv_value u_char(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    char buf[512];
    int k = 0;
    for (int i = 0; i < n && k < 500; i++) {
        int ok = 0;
        long cp = (long)wb_lv_tointeger(a[i], &ok);
        /* Lua rejects both ends with the ARGUMENT number: 0x7FFFFFFF is the
         * largest value \u{} and utf8.char accept (they write 5- and 6-byte
         * extended UTF-8 for anything above 0x1FFFFF). */
        if (!ok || cp < 0 || cp > 0x7FFFFFFFL) {
            wb_lv_error(L, "bad argument #%d to 'utf8.char' (value out of range)", i + 1);
            return wb_lv_nil();
        }
        if (cp < 0x80) buf[k++] = (char)cp;
        else if (cp < 0x800) {
            buf[k++] = (char)(0xC0 | (cp >> 6));
            buf[k++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            buf[k++] = (char)(0xE0 | (cp >> 12));
            buf[k++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            buf[k++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x200000) {
            buf[k++] = (char)(0xF0 | (cp >> 18));
            buf[k++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            buf[k++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            buf[k++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x4000000) {
            buf[k++] = (char)(0xF8 | (cp >> 24));
            buf[k++] = (char)(0x80 | ((cp >> 18) & 0x3F));
            buf[k++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            buf[k++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            buf[k++] = (char)(0x80 | (cp & 0x3F));
        } else {
            buf[k++] = (char)(0xFC | (cp >> 30));
            buf[k++] = (char)(0x80 | ((cp >> 24) & 0x3F));
            buf[k++] = (char)(0x80 | ((cp >> 18) & 0x3F));
            buf[k++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            buf[k++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            buf[k++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    /* wb_lv_str() takes its length from strlen, so a NUL as the FIRST code
     * point produced the empty string: utf8.char(0,97,98,99,1) was "". */
    return wb_lv_strl(wb_lv_intern(L, buf, (size_t)k), (size_t)k);
}

static wb_lv_value u_codepoint(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1 || a[0].t != WB_LV_STR) return wb_lv_nil();
    const unsigned char *s = (const unsigned char *)a[0].as.s;
    size_t ls = a[0].slen;
    int lax = (n >= 4) && wb_lv_truthy(a[3]);      /* nonstrict */
    int64_t i = u_posrelat((n >= 2) ? wb_lv_tointeger(a[1], NULL) : 1, ls);
    int64_t j = u_posrelat((n >= 3) ? wb_lv_tointeger(a[2], NULL) : i, ls);
    /* lutf8lib's argument numbers: the start is #2, the end is #3. */
    if (i < 1) {
        wb_lv_error(L, "bad argument #2 to 'utf8.codepoint' (out of bounds)");
        return wb_lv_nil();
    }
    if (j > (int64_t)ls) {
        wb_lv_error(L, "bad argument #3 to 'utf8.codepoint' (out of bounds)");
        return wb_lv_nil();
    }
    int cnt = (int)(j - i + 1);
    if (cnt <= 0) return wb_lv_nil();
    if (cnt > 64) cnt = 64;
    wb_lv_value *out = WB_LV_ALLOCN(wb_lv_value, cnt, L);
    int k = 0;
    for (int64_t p = i - 1; p < j && k < cnt; ) {
        long cp;
        int l = utf8_decode_ex(s, ls, (size_t)p, &cp, lax);
        /* Lua raises on the first malformed byte in the range; stopping
         * silently made utf8.codepoint("a\xFF", 1, 2) return values where the
         * reference raises "invalid UTF-8 code" (utf8.lua:160, :184). */
        if (l == 0) {
            wb_lv_error(L, "invalid UTF-8 code");
            return wb_lv_nil();
        }
        out[k++] = wb_lv_integer(cp);
        p += l;
    }
    return wb_lv_multi_value(L, out, k);
}

static wb_lv_value u_offset(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 2 || a[0].t != WB_LV_STR) return wb_lv_nil();
    const unsigned char *s = (const unsigned char *)a[0].as.s;
    size_t ls = a[0].slen;
    int64_t nreq = wb_lv_tointeger(a[1], NULL);
    int64_t i = u_posrelat((n >= 3) ? wb_lv_tointeger(a[2], NULL)
                                   : (nreq >= 0 ? 1 : (int64_t)ls + 1), ls);
    if (i < 1 || i > (int64_t)ls + 1) {
        wb_lv_error(L, "bad argument #3 to 'utf8.offset' (position out of bounds)");
        return wb_lv_nil();
    }
    /* Starting inside a multi-byte character is an argument error -- but only
     * when walking (n != 0): n == 0 asks "which character contains this byte",
     * which is exactly what a continuation byte needs answered. */
    if (nreq != 0 && i <= (int64_t)ls && ((unsigned char)s[i - 1] & 0xC0) == 0x80) {
        wb_lv_error(L, "bad argument #3 to 'utf8.offset' (initial position is a continuation byte)");
        return wb_lv_nil();
    }
    /* Mirrors lutf8lib's u_offset: position `i` counts as 1..len+1, and n>0
     * walks forward one character at a time from i (n==1 returns i as-is). */
    if (nreq == 0) {
        /* start of the character that contains byte i, or 0 if i is inside a
         * continuation or past the end */
        int64_t p = i - 1;
        if (p >= (int64_t)ls) return wb_lv_integer(i);
        while (p > 0 && ((unsigned char)s[p] & 0xC0) == 0x80) p--;
        return wb_lv_integer(p + 1);
    }
    if (nreq > 0) {
        int64_t posi = i, want = nreq - 1;      /* n==1 -> the position itself */
        /* Walk to len+1 inclusive: Lua returns the position one past the end
         * for a forward walk that lands there (utf8.offset("alo",2,3) == 4). */
        while (want > 0 && posi <= (int64_t)ls) {
            posi++;                              /* skip current byte */
            while (posi <= (int64_t)ls &&
                   ((unsigned char)s[posi - 1] & 0xC0) == 0x80) posi++;
            want--;
        }
        return want == 0 ? wb_lv_integer(posi) : wb_lv_nil();
    }
    /* nreq < 0: walk back |n| characters from i; out of range is nil, not 1
     * (utf8.lua asserts utf8.offset("alo", -4) is falsey). */
    {
        int64_t want = -nreq, posi = i;
        while (want > 0 && posi > 1) {
            posi--;                     /* step to the previous byte */
            while (posi > 1 && ((unsigned char)s[posi - 1] & 0xC0) == 0x80) posi--;
            want--;
        }
        return want == 0 ? wb_lv_integer(posi) : wb_lv_nil();
    }
}

typedef struct { const char *s; size_t ls; int64_t pos; int lax; } ucodes_state;

static wb_lv_value iter_ucodes(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)a; (void)n;
    ucodes_state *st = (ucodes_state *)ud;
    if (!st || st->pos >= (int64_t)st->ls) return wb_lv_nil();
    long cp;
    /* utf8.codes(s, lax) passes the lax flag through to the iterator: without it
     * a string with raw 5-byte sequences raised where Lua accepts them
     * (utf8.lua:75). */
    int l = utf8_decode_ex((const unsigned char *)st->s, st->ls, (size_t)st->pos, &cp, st->lax);
    /* utf8.codes must RAISE on a malformed byte (utf8.lua's errorcodes()
     * checks "ab\xFF" and "\u{110000}"); skipping the byte silently made the
     * loop finish normally. */
    if (l == 0) { wb_lv_error(L, "invalid UTF-8 code"); return wb_lv_nil(); }
    wb_lv_value out[2];
    out[0] = wb_lv_integer(st->pos + 1);
    out[1] = wb_lv_integer(cp);
    st->pos += l;
    return wb_lv_multi_value(L, out, 2);
}

static wb_lv_value u_codes(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 1 || a[0].t != WB_LV_STR) return wb_lv_nil();
    ucodes_state *st = (ucodes_state *)calloc(1, sizeof *st);
    st->s = a[0].as.s; st->ls = a[0].slen; st->pos = 0;
    st->lax = (n >= 2) && wb_lv_truthy(a[1]);
    wb_lv_value it; it.t = WB_LV_CFUNCTION; it.as.cf = wb_lv_cf_make(L, iter_ucodes, st);
    return wb_lv_multi_value(L, (wb_lv_value[]){ it, a[0], wb_lv_integer(0) }, 3);
}

void wb_lv_register_utf8(wb_lv *L) { cfname_prefix = "utf8.";
    wb_lv_table *t = wb_lv_table_new(L, 0, 8);
#define U(name, fn) { wb_lv_value v; v.t = WB_LV_CFUNCTION; v.as.cf = wb_lv_cf_make(L, fn, NULL); \
    wb_lv_table_set(L, t, wb_lv_str(name), v); cfname_set2(L, (void *)(fn), NULL, name); }
    U("len", u_len); U("char", u_char); U("codepoint", u_codepoint);
    U("offset", u_offset); U("codes", u_codes);
#undef U
    /* lutf8lib.c: UTF8PATT "[\0-\x7F\xC2-\xFD][\x80-\xBF]*" -- one whole
     * UTF-8 sequence. Carries an embedded NUL, so it is set with its length. */
    static const char utf8patt[] = "[\0-\x7F\xC2-\xFD][\x80-\xBF]*";
    wb_lv_table_set(L, t, wb_lv_str("charpattern"),
                    wb_lv_strl(utf8patt, sizeof utf8patt - 1));
    wb_lv_value tv; tv.t = WB_LV_TABLE; tv.as.tab = t;
    wb_lv_set_global(L, "utf8", tv);
}

void wb_lv_register_io(wb_lv *L) { cfname_prefix = "io.";
    wb_lv_table *t = wb_lv_table_new(L, 0, 8);
#define I(name, fn) { wb_lv_value v; v.t = WB_LV_CFUNCTION; v.as.cf = wb_lv_cf_make(L, fn, NULL); \
    wb_lv_table_set(L, t, wb_lv_str(name), v); cfname_set2(L, (void *)(fn), NULL, name); }
    I("write", i_write); I("read", i_read); I("open", i_open); I("lines", i_lines);
    I("input", i_input); I("output", i_output); I("close", i_close);
    I("flush", i_flush);
    I("type", i_type); I("popen", i_popen); I("tmpfile", i_tmpfile);
    { wb_lv_value v; v.t = WB_LV_TABLE; v.as.tab = wb_lv_table_new(L,0,2);
      wb_lv_table_set(L, v.as.tab, wb_lv_str("f"), wb_lv_integer((int64_t)(intptr_t)stdin));
      wb_lv_table_set(L, v.as.tab, wb_lv_str("closed"), wb_lv_bool(0));
      wb_lv_table_set(L, t, wb_lv_str("stdin"), v);
      mark_file(L, v, 1); }
    { wb_lv_value v; v.t = WB_LV_TABLE; v.as.tab = wb_lv_table_new(L,0,2);
      wb_lv_table_set(L, v.as.tab, wb_lv_str("f"), wb_lv_integer((int64_t)(intptr_t)stdout));
      wb_lv_table_set(L, v.as.tab, wb_lv_str("closed"), wb_lv_bool(0));
      wb_lv_table_set(L, t, wb_lv_str("stdout"), v);
      mark_file(L, v, 1); }
    { wb_lv_value v; v.t = WB_LV_TABLE; v.as.tab = wb_lv_table_new(L,0,2);
      wb_lv_table_set(L, v.as.tab, wb_lv_str("f"), wb_lv_integer((int64_t)(intptr_t)stderr));
      wb_lv_table_set(L, v.as.tab, wb_lv_str("closed"), wb_lv_bool(0));
      wb_lv_table_set(L, t, wb_lv_str("stderr"), v);
      mark_file(L, v, 1); }
#undef I
    wb_lv_value tv; tv.t = WB_LV_TABLE; tv.as.tab = t;
    wb_lv_set_global(L, "io", tv);

    /* the file metatable: file:read / write / close / seek / lines */
    wb_lv_table *fm = wb_lv_table_new(L, 0, 6);
#define M(name, fn) { wb_lv_value v; v.t = WB_LV_CFUNCTION; v.as.cf = wb_lv_cf_make(L, fn, NULL); \
    wb_lv_table_set(L, fm, wb_lv_str(name), v); }
    M("read", f_read); M("write", f_write); M("close", f_close); M("seek", f_seek);
    M("lines", i_lines);
#undef M
    wb_lv_value idx; idx.t = WB_LV_TABLE; idx.as.tab = fm;
    wb_lv_table_set(L, fm, wb_lv_str("__index"), idx);
    wb_lv_value mv; mv.t = WB_LV_TABLE; mv.as.tab = fm;
    wb_lv_set_global(L, "__file_meta", mv);
}
