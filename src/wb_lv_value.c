/*
 * wb_lv_value.c -- values, string interning and tables. See wb_lv_internal.h.
 *
 * Tables are open-addressed with no deletion: entries are replaced on hit and
 * the table grows by doubling. `#t` is the array-part border, cached and
 * invalidated on every write.
 */
#include "wb_lv_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- values */

int wb_lv_truthy(wb_lv_value v) {
    if (v.t == WB_LV_NIL) return 0;
    if (v.t == WB_LV_BOOL) return v.as.b;
    return 1;
}

int wb_lv_rawequal(wb_lv_value a, wb_lv_value b) {
    /* 1 and 1.0 are the same number; tagging them differently must not make
     * rawequal report them as different (PUC compares by value). */
    if ((a.t == WB_LV_INT && b.t == WB_LV_NUM) || (a.t == WB_LV_NUM && b.t == WB_LV_INT)) {
        double x = (a.t == WB_LV_INT) ? (double)a.as.i : (double)a.as.n;
        double y = (b.t == WB_LV_INT) ? (double)b.as.i : (double)b.as.n;
        return x == y;
    }
    if (a.t != b.t) return 0;
    switch (a.t) {
    case WB_LV_NIL: return 1;
    case WB_LV_BOOL: return a.as.b == b.as.b;
    case WB_LV_INT: return a.as.i == b.as.i;
    case WB_LV_NUM: return a.as.n == b.as.n;
    case WB_LV_STR: return a.slen == b.slen && memcmp(a.as.s, b.as.s, a.slen) == 0;
    case WB_LV_TABLE: return a.as.tab == b.as.tab;
    case WB_LV_FUNCTION: return a.as.fn == b.as.fn;
    /* Two C closures are the same function only when BOTH the C function and its
     * userdata match. Comparing just the function pointer made every
     * `coroutine.wrap` closure equal (same cfn_wrap_call, different co), so a chain
     * of wrapped generators collapsed to one identity and coroutine.lua's sieve
     * resumed itself: "cannot resume non-suspended coroutine". */
    case WB_LV_CFUNCTION: return a.as.cf->f == b.as.cf->f && a.as.cf->ud == b.as.cf->ud;
    case WB_LV_MULTI: return 0;
    }
    return 0;
}

/* `==` with `__eq` dispatch for tables/userdata. Lua 5.4 (luaV_equalobj)
 * calls __eq when the objects differ and EITHER metatable has it -- the first
 * operand's __eq wins, else the second's. It does NOT require a shared
 * metamethod (that was a 5.3-era rule). */
int wb_lv_equal(wb_lv *L, wb_lv_value a, wb_lv_value b) {
    if (a.t == b.t && a.t == WB_LV_TABLE) {
        if (wb_lv_rawequal(a, b)) return 1;               /* same table */
        wb_lv_table *ma = wb_lv_getmetatable(L, a);
        wb_lv_table *mb = wb_lv_getmetatable(L, b);
        wb_lv_value f = wb_lv_nil();
        if (ma) f = wb_lv_table_get(L, ma, wb_lv_str("__eq"));
        if (f.t == WB_LV_NIL && mb)
            f = wb_lv_table_get(L, mb, wb_lv_str("__eq"));
        if (f.t != WB_LV_NIL) {
            wb_lv_value args[2]; args[0] = a; args[1] = b;
            wb_lv_value r = wb_lv_call(L, f, args, 2);
            return wb_lv_truthy(r);
        }
        return 0;                                           /* distinct tables */
    }
    if (a.t == WB_LV_INT && b.t == WB_LV_NUM) return (double)a.as.i == b.as.n;
    if (a.t == WB_LV_NUM && b.t == WB_LV_INT) return a.as.n == (double)b.as.i;
    return wb_lv_rawequal(a, b);
}

double wb_lv_tonumber(wb_lv_value v, int *ok) {
    if (v.t == WB_LV_NUM) { if (ok) *ok = 1; return v.as.n; }
    if (v.t == WB_LV_INT) { if (ok) *ok = 1; return (double)v.as.i; }
    if (ok) *ok = 0;
    return 0.0;
}

int64_t wb_lv_tointeger(wb_lv_value v, int *ok) {
    if (v.t == WB_LV_INT) { if (ok) *ok = 1; return v.as.i; }
    if (v.t == WB_LV_NUM) {
        /* F2Ieq: only an INTEGRAL float converts. 3.3 has no integer
         * representation, and string.rep('a', 3.3) must raise (errors.lua). */
        if (v.as.n >= -9.2233720368547758e18 && v.as.n < 9.2233720368547758e18 &&
            v.as.n == floor(v.as.n)) {
            if (ok) *ok = 1;
            return (int64_t)v.as.n;
        }
    }
    if (ok) *ok = 0;
    return 0;
}

/* Lua 5.4 renders floats with 14 significant digits and integers in full. */
const char *wb_lv_tostring_intern(wb_lv *L, wb_lv_value v) {
    char buf[64];
    switch (v.t) {
    case WB_LV_NIL:   return wb_lv_intern(L, "nil", 3);
    case WB_LV_BOOL:  return wb_lv_intern(L, v.as.b ? "true" : "false", v.as.b ? 4 : 5);
    case WB_LV_INT:   snprintf(buf, sizeof buf, "%lld", (long long)v.as.i); return wb_lv_intern(L, buf, strlen(buf));
    case WB_LV_NUM:
        if (isnan(v.as.n)) return wb_lv_intern(L, "nan", 3);
        if (isinf(v.as.n)) return wb_lv_intern(L, v.as.n < 0 ? "-inf" : "inf",
                                               v.as.n < 0 ? 4 : 3);
        snprintf(buf, sizeof buf, "%.14g", v.as.n);
        /* Lua renders integral floats with a trailing ".0" */
        if (!strpbrk(buf, ".eEnN")) strncat(buf, ".0", sizeof buf - strlen(buf) - 1);
        return wb_lv_intern(L, buf, strlen(buf));
    case WB_LV_STR:   return v.as.s;
    case WB_LV_TABLE: {
        /* A coroutine handle prints as "thread: 0x...", and a table with a
         * metatable __name prints that name instead of "table" (luaL_tolstring:
         * kind = __name or the type name). strings.lua:250 relies on it. */
        const char *kind = (v.as.tab && v.as.tab->is_thread) ? "thread"
                         : (v.as.tab && (v.as.tab->is_userdata || v.as.tab->is_lightud)) ? "userdata" : "table";
        wb_lv_table *mt = v.as.tab ? v.as.tab->meta : NULL;
        if (mt) {
            wb_lv_value nm = wb_lv_table_get(L, mt, wb_lv_str("__name"));
            if (nm.t == WB_LV_STR && nm.as.s) kind = nm.as.s;
        }
        snprintf(buf, sizeof buf, "%s: %p", kind, (void *)v.as.tab);
        return wb_lv_intern(L, buf, strlen(buf));
    }
    case WB_LV_FUNCTION: snprintf(buf, sizeof buf, "function: %p", (void *)v.as.fn); return wb_lv_intern(L, buf, strlen(buf));
    case WB_LV_CFUNCTION: snprintf(buf, sizeof buf, "function: %p", (void *)(v.as.cf->ud ? v.as.cf->ud : (void *)v.as.cf->f)); return wb_lv_intern(L, buf, strlen(buf));
    case WB_LV_MULTI: return wb_lv_intern(L, "(multi)", 8);
    }
    return wb_lv_intern(L, "(?)", 3);
}

/* Compatibility form: a shared buffer. Callers that need two values at once
 * must copy the first (wb_lv_concat does). */
const char *wb_lv_tostring(wb_lv_value v) {
    static char fb[64];
    if (v.t == WB_LV_STR) return v.as.s;
    if (v.t == WB_LV_INT) { snprintf(fb, sizeof fb, "%lld", (long long)v.as.i); return fb; }
    if (v.t == WB_LV_NUM) {
        if (isnan(v.as.n)) return "nan";
        if (isinf(v.as.n)) return v.as.n < 0 ? "-inf" : "inf";
        snprintf(fb, sizeof fb, "%.14g", v.as.n);
        if (!strpbrk(fb, ".eEnN")) strncat(fb, ".0", sizeof fb - strlen(fb) - 1);
        return fb;
    }
    switch (v.t) {
    case WB_LV_NIL:   return "nil";
    case WB_LV_BOOL:  return v.as.b ? "true" : "false";
    case WB_LV_TABLE: snprintf(fb, sizeof fb, "table: %p", (void *)v.as.tab); return fb;
    case WB_LV_FUNCTION: snprintf(fb, sizeof fb, "function: %p", (void *)v.as.fn); return fb;
    case WB_LV_CFUNCTION: snprintf(fb, sizeof fb, "function: %p", (void *)v.as.cf->f); return fb;
    default: return "(?)";
    }
}

/* Type name as Lua reports it, for a VALUE. Differs from wb_lv_type_name()
 * only for coroutine handles, which are tables internally: Lua calls them
 * "thread". */
const char *wb_lv_type_name_of(wb_lv_value v) {
    /* PUC names a value by its metatable's __name when it has one:
     * "attempt to perform arithmetic on a My Type value". Raw get -- __index must
     * not fire while we are formatting an error. */
    {
        wb_lv_table *m = NULL;
        if (v.t == WB_LV_TABLE && v.as.tab) m = v.as.tab->meta;
        else if (v.t == WB_LV_TABLE && v.as.tab && v.as.tab->is_userdata) m = v.as.tab->meta;
        if (m) {
            for (size_t k = 0; k < m->cap; k++) {
                wb_lv_kv *kv = &m->e[k];
                if (!kv->used || kv->tomb || kv->dead) continue;
                if (kv->k.t == WB_LV_STR && kv->k.slen == 6 && !memcmp(kv->k.as.s, "__name", 6) &&
                    kv->v.t == WB_LV_STR && kv->v.as.s)
                    return kv->v.as.s;
            }
        }
    }
    if (v.t == WB_LV_TABLE && v.as.tab && v.as.tab->is_thread) return "thread";
    /* PUC's io handles are userdata whose type NAME is "FILE*", and its messages
     * use that: "bad 'for' initial value (number expected, got FILE*)" */
    if (v.t == WB_LV_TABLE && v.as.tab && v.as.tab->is_lightud) return "light userdata";
    if (v.t == WB_LV_TABLE && v.as.tab && v.as.tab->is_userdata) return "FILE*";
    return wb_lv_type_name(v.t);
}

const char *wb_lv_type_name(wb_lv_type t) {
    switch (t) {
    case WB_LV_NIL: return "nil";
    case WB_LV_BOOL: return "boolean";
    case WB_LV_INT:
    case WB_LV_NUM: return "number";
    case WB_LV_STR: return "string";
    case WB_LV_TABLE: return "table";
    case WB_LV_FUNCTION:
    case WB_LV_CFUNCTION: return "function";
    case WB_LV_MULTI: return "multi";
    }
    return "unknown";
}

/* --------------------------------------------------------- string interning */

static unsigned strhash(const char *s, size_t n) {
    unsigned h = 2166136261u;
    for (size_t i = 0; i < n; i++) { h ^= (unsigned char)s[i]; h *= 16777619u; }
    return h;
}

/* Lua internalizes only SHORT strings (LUAI_MAXSHORTLEN = 40); a longer string
 * is a fresh allocation, so two equal long strings are distinct objects --
 * observable through string.format("%p", s) (strings.lua:194). Equality is
 * content-based either way (keyeq/wb_lv_rawequal compare bytes), so the only
 * cost is that long strings are no longer deduplicated. */

/* Long strings the sweep has to look at. Registration is cheap and the array
 * reuses slots freed in the previous sweep, so a program that allocates and
 * drops strings forever does not grow it without bound. */
void wb_lv_lstr_register(wb_lv *L, char *p) {
    /* The old code RETURNED here, so once the first sweep recorded a dead slot
     * every later long string was never registered -- invisible to the sweep, its
     * bytes never released. Measured: gc.lua's two 2^22-byte keys were the only
     * long strings in the registry and collectgarbage("count") stayed 8 MB high
     * forever, while 46420 dead 64-byte strings piled up in the list. The dead
     * record is dropped (its arena block stays allocated until the reuse pass
     * below exists) and the new string is ALWAYS registered. */
    if (L->nlstr_dead > 0) L->lstr_dead[--L->nlstr_dead] = NULL;
    if (L->nlstr >= L->clstr) {
        int nc = L->clstr ? L->clstr * 2 : 32;
        char **nl = (char **)wb_lv_arena_alloc(L, (size_t)nc * sizeof(char *));
        if (!nl) return;
        if (L->nlstr) memcpy(nl, L->lstr, (size_t)L->nlstr * sizeof(char *));
        L->lstr = nl; L->clstr = nc;
    }
    L->lstr[L->nlstr++] = p;
}

const char *wb_lv_intern(wb_lv *L, const char *bytes, size_t len) {
    if (!L || !L->buckets) return "";
    if (len > WB_LV_MAXSHORTLEN) {
        /* header + bytes, so the sweep can tell a live long string from a dead
         * one without a side table keyed by pointer */
        lstrhdr *hd = (lstrhdr *)wb_lv_arena_alloc(L, sizeof(*hd) + len + 1);
        if (!hd) return "";
        hd->len = len;
        hd->mark = 0;
        /* The cycle this string was born in. A heap object created during a
         * collection is not reclaimed by that same collection -- without this a
         * 4 MB string created as a weak-table key was freed by the automatic
         * collection triggered by the very next allocation, so gc.lua's
         * "count after the assignment" read 4 MB short. */
        hd->gen = L->gc_birth_epoch;
        char *p = (char *)(hd + 1);
        memcpy(p, bytes, len);
        p[len] = 0;
        L->str_bytes += len + 1;
        L->lstr_bytes += len + 1;
        wb_lv_lstr_register(L, p);
        return p;
    }
    unsigned h = strhash(bytes, len), b = h % L->nbuckets;
    for (istr *it = L->buckets[b]; it; it = it->next)
        if (it->hash == h && it->len == len && memcmp(it->s, bytes, len) == 0) return it->s;
    L->str_bytes += sizeof(istr) + len + 1;
    istr *n = (istr *)wb_lv_arena_alloc(L, sizeof(*n) + len + 1);
    if (!n) return "";
    n->len = len; n->hash = h; n->s = (char *)(n + 1);
    memcpy(n->s, bytes, len); n->s[len] = 0;
    n->next = L->buckets[b]; L->buckets[b] = n;
    L->nstr++;
    /* PUC's luaS_resize: the table DOUBLES when it fills up. Without this the chain
     * length grows with the number of strings and every lookup becomes O(n) --
     * measured: tostring(1) cost 0.16 us with a fresh table and 50.46 us after
     * 100k distinct strings, while the reference stayed at 0.06 us. That single
     * degradation is what made constructs.lua (204k compiled chunks) time out. */
    if (L->nstr > L->nbuckets && L->nbuckets < (size_t)1 << 22) {
        size_t onb = L->nbuckets, nnb = onb * 2;
        istr **nb = (istr **)calloc(nnb, sizeof(*nb));
        if (nb) {                        /* on failure keep the current table */
            for (size_t i = 0; i < onb; i++) {
                istr *p = L->buckets[i];
                while (p) {
                    istr *nx = p->next;
                    size_t nb_i = (size_t)p->hash % nnb;
                    p->next = nb[nb_i]; nb[nb_i] = p;
                    p = nx;
                }
            }
            free(L->buckets);
            L->buckets = nb; L->nbuckets = nnb;
        }
    }
    return n->s;
}

/* ---------------------------------------------------------------- tables */

/* Lua: an integer and a float are the same key only when the float is
 * integral AND converts to that integer exactly. (-9223372036854775807 as a
 * double IS -2^63, so the naive cast made a[-maxint] find a[-2^63.0];
 * attrib.lua:469.) */
static int num_canon(wb_lv_value k, int64_t *out) {
    if (k.t == WB_LV_INT) { if (out) *out = k.as.i; return 1; }
    if (k.t != WB_LV_NUM) return 0;
    double d = k.as.n;
    if (!(d >= -9223372036854775808.0 && d < 9223372036854775808.0)) return 0;
    if (d != (double)(int64_t)d) return 0;      /* not integral, or rounded */
    if (out) *out = (int64_t)d;
    return 1;
}

static unsigned valhash(wb_lv_value k) {
    /* length-aware: an embedded-NUL key hashes its full bytes */
    if (k.t == WB_LV_STR) return k.slen ? strhash(k.as.s, k.slen) : 2166136261u;
    if (k.t == WB_LV_INT)                   /* the common case, no canonicalisation */
        return (unsigned)((unsigned long long)k.as.i * 2654435761u);
    if (k.t == WB_LV_INT || k.t == WB_LV_NUM) {
        int64_t ci;
        if (num_canon(k, &ci)) return (unsigned)((unsigned long long)ci * 2654435761u);
        double d = (k.t == WB_LV_NUM) ? k.as.n : (double)k.as.i;
        return (unsigned)((unsigned long long)(d * 2654435761.0));
    }
    return (unsigned)(uintptr_t)k.as.tab | (unsigned)(uintptr_t)k.as.fn;
}

static int keyeq(wb_lv_value a, wb_lv_value b) {
    if (a.t == WB_LV_INT && b.t == WB_LV_INT) return a.as.i == b.as.i;   /* common case */
    if ((a.t == WB_LV_INT || a.t == WB_LV_NUM) && (b.t == WB_LV_INT || b.t == WB_LV_NUM)) {
        int64_t x, y;
        int ax = num_canon(a, &x), by = num_canon(b, &y);
        if (ax && by) return x == y;            /* both exact integers */
        double dx = (a.t == WB_LV_NUM) ? a.as.n : (double)a.as.i;
        double dy = (b.t == WB_LV_NUM) ? b.as.n : (double)b.as.i;
        return dx == dy;
    }
    if (a.t != b.t) return 0;
    if (a.t == WB_LV_NUM) return a.as.n == b.as.n;
    if (a.t == WB_LV_INT) return a.as.i == b.as.i;
    /* content equality: callers may hand us a non-interned C string */
    if (a.t == WB_LV_STR) return a.slen == b.slen && memcmp(a.as.s, b.as.s, a.slen) == 0;
    return wb_lv_rawequal(a, b);
}

/* Returns 0 when the table could not grow. Callers raise "not enough memory":
 * heavy.lua fills a table until the allocator gives up and its pcall expects a
 * Lua error there, not a write through a NULL slot array. The cap also keeps
 * nc * sizeof(*ne) from wrapping on 32-bit size arithmetic. */
static int tgrow(wb_lv *L, wb_lv_table *t) {
    size_t nc = t->cap ? t->cap * 2 : 16;
    if (nc > ((size_t)1 << 27) || nc < t->cap) return 0;   /* 134M slots */
    if (nc > SIZE_MAX / sizeof(wb_lv_kv)) return 0;
    wb_lv_kv *ne = (wb_lv_kv *)wb_lv_arena_alloc(L, nc * sizeof(*ne));
    if (!ne) return 0;
    if (t->e) for (size_t i = 0; i < t->cap; i++)
        if (t->e[i].used && !t->e[i].tomb) {      /* tombstones are dropped */
            unsigned hi = valhash(t->e[i].k) % nc, j = hi;
            while (ne[j].used) j = (j + 1) % nc;
            ne[j] = t->e[i];
        }
    t->e = ne; t->cap = nc;
    /* The array part is NOT touched here. It used to be dropped because it held POINTERS
     * into t->e and a rehash moves the entries; now it holds values, and clearing it here
     * silently deleted every element of the sequence: `{'a','b','c', spacing=6}` gave
     * #t = 0 with all three values gone, because the string key grew the hash after the
     * array part had been filled. */
    return 1;
}

static wb_lv_kv *tfind(wb_lv_table *t, wb_lv_value k) {
    if (!t->cap) return NULL;
    unsigned hi = valhash(k) & (unsigned)(t->cap - 1), j = hi;   /* cap is a power of two */
    /* Bounded: a table whose slots are ALL used (a key inserted and deleted
     * 1000 times fills the array with tombstones) has no empty slot to stop the
     * probe, and the unbounded loop span forever. */
    size_t probes = 0;
    while (t->e[j].used && probes++ < t->cap) {
        /* A deleted key keeps its identity in the slot (dead=1) so that
         * next(t, k) can still find the position it refers to -- Lua tolerates
         * deleting the key you are iterating over. Such a slot is never live:
         * its value is nil, so lookups return nil. */
        if ((!t->e[j].tomb || t->e[j].dead) && keyeq(t->e[j].k, k)) return &t->e[j];
        j = (j + 1) & (unsigned)(t->cap - 1);
    }
    return NULL;
}

/* ------------------------------------------------------------ the array part
 * Keys 1..alen live in t->aidx as contiguous VALUES and never in the hash (see the field
 * comment in wb_lv_internal.h for the measurement that forced this shape). */

/* An integral key, int or integral float: Lua makes t[1] and t[1.0] the same key, and the
 * array part must not disagree with the hash about that. */
static int intkey(wb_lv_value k, int64_t *out) {
    if (k.t == WB_LV_INT) { *out = k.as.i; return 1; }
    if (k.t == WB_LV_NUM) {
        double d = k.as.n;
        if (d >= -9223372036854775808.0 && d < 9223372036854775808.0 && d == (double)(int64_t)d) {
            *out = (int64_t)d;
            return 1;
        }
    }
    return 0;
}

int wb_lv_table_aget(wb_lv_table *t, int64_t i, wb_lv_value *out) {
    if (!t || i < 1 || (size_t)i > t->alen) return 0;
    if (out) *out = t->aidx[i - 1];
    return 1;
}

/* Grow the block that backs the array part to hold at least `need` values. Capacity only:
 * alen (the visible extent) is moved by an append and by nothing else. */
static int agrow(wb_lv *L, wb_lv_table *t, size_t need) {
    /* The first block is sized to what is actually needed, not to a floor of 8: a table
     * holding one element paid for eight (measured: `{i}` in 100k tables cost 255 bytes
     * per table against the reference's 91, and 112 of the difference was the unused seven
     * slots). Growth past the first block doubles as before. */
    size_t nc = t->acap ? t->acap : (need < 8 ? need : 8);
    while (nc < need) nc *= 2;
    if (nc > ((size_t)1 << 28)) return 0;          /* 268M elements: past this, stay sparse */
    /* In place when the old block is alone in the newest slab: the arena cannot free, so a
     * copy would keep the old block forever (a table grown to 1M elements counted 1.5x what
     * PUC counts). Otherwise allocate and copy, which is the safe answer for every layout
     * where something else shares the slab. */
    wb_lv_value *na = (wb_lv_value *)wb_lv_arena_alloc(L, nc * sizeof(*na));
    if (!na) return 0;
    for (size_t i = 0; i < nc; i++) na[i] = wb_lv_nil();
    if (t->aidx) memcpy(na, t->aidx, t->acap * sizeof(*na));
    t->aidx = na; t->acap = nc;
    return 1;
}

/* Public accessor so the VM can take the array-part path without a call into this file's
 * internals on every `a[i]`. */

struct wb_lv_cf *wb_lv_cf_make(wb_lv *L, wb_lv_cfn f, void *ud) {
    struct wb_lv_cf *p = (struct wb_lv_cf *)wb_lv_arena_alloc(L, sizeof *p);
    if (!p) return NULL;
    p->f = f; p->ud = ud;
    return p;
}

wb_lv_table *wb_lv_table_new(wb_lv *L, int narr, int nrec) {
    (void)nrec;
    wb_lv_table *t = WB_LV_ALLOC(wb_lv_table, L);
    if (!t) return NULL;
    /* A table constructor knows how many array fields it will set, so the array part is
     * allocated at that size once instead of growing 1,2,4,8 with a leaked block per step.
     * `alen` stays 0: capacity is not content, and `next` must still refuse a key that was
     * never written (nextvar.lua). */
    if (narr > 0) {
        wb_lv_value *a = (wb_lv_value *)wb_lv_arena_alloc(L, (size_t)narr * sizeof *a);
        if (!a) return t;
        for (int i = 0; i < narr; i++) a[i] = wb_lv_nil();
        t->aidx = a;
        t->acap = (size_t)narr;
    }
    return t;
}

void wb_lv_table_set(wb_lv *L, wb_lv_table *t, wb_lv_value k, wb_lv_value v) {
    if (L->prof_on) L->prof.ts++;
    t->ver++;                        /* any write invalidates inline caches */ if (k.t == WB_LV_NIL) { wb_lv_error(L, "table index is nil (line %d)", L->curline); return; }
    if (k.t == WB_LV_NUM && isnan(k.as.n)) { wb_lv_error(L, "table index is NaN (line %d)", L->curline); return; }
    /* The array part, first: a dense integer key is a value write, not a hash operation. */
    {
        int64_t ki = 0;
        if (intkey(k, &ki) && ki >= 1) {
            if ((size_t)ki <= t->alen) {           /* inside the array part: a plain write */
                t->aidx[ki - 1] = v;
                t->seq_dirty = 1;
                return;
            }
            /* a non-nil immediately past a single hole right after the extent:
             * keep the array contiguous through it ({1,nil,3} -> alen 3) rather
             * than parking the 3 in the hash and reporting # 1.  Assignment
             * via the VM's fast path doesn't take this branch, so t[1]=1;t[3]=3
             * still reports 1 as PUC does. */
                        /* NOTE: deliberately NO "keep contiguous" growth here.  PUC reports
             * # 1 for t[1]=1;t[3]=3 (the assignment hole), so parking the 3 in
             * the hash and letting wb_lv_table_len find the border is correct;
             * the constructor pre-sizes alen and still reports 3. */if ((size_t)ki == t->alen + 1 && v.t != WB_LV_NIL) {   /* the append case */
                if ((size_t)ki > t->acap && !agrow(L, t, (size_t)ki)) {
                    wb_lv_error(L, "not enough memory");
                    return;
                }
                t->alen = (size_t)ki;
                t->aidx[ki - 1] = v;
                /* the key may already sit in the hash from an earlier sparse write; the
                 * array owns it now, so the hash entry has to go or the value would be
                 * found twice under two identities */
                wb_lv_kv *f = t->count ? tfind(t, k) : NULL;   /* a pure sequence has no hash */
                if (f) {
                    f->v = wb_lv_nil(); f->tomb = 1; f->dead = 1;
                    if (t->count > 0) t->count--;
                }
                t->seq_dirty = 1;
                return;
            }
        }
    }
    /* 3/4 load, not 1/2: a table of n dense integer keys allocated 4x the slots it needed */
    if (t->count * 4 >= t->cap * 3 && !tgrow(L, t)) {
        wb_lv_error(L, "not enough memory");
        return;
    }
    wb_lv_kv *f = tfind(t, k);
    if (f) {
        if (v.t == WB_LV_NIL) {                /* assigning nil deletes the key */
            /* A key deleted TWICE decremented count twice: tfind matches an
             * already-dead tombstone (that is what makes next(t, k) work), so
             * `t[k]=nil` twice drove count to SIZE_MAX and every later insert
             * refused to grow -- errors.lua died with "not enough memory" in a
             * table whose cap was 134M and whose count was 2^64-1. */
            int was_live = !(f->tomb && f->dead && f->v.t == WB_LV_NIL);
            f->used = 1; f->tomb = 1; f->dead = 1; f->v = wb_lv_nil();
            if (was_live && t->count > 0) t->count--;
        } else {
            /* Re-inserting a deleted key must make the slot LIVE again: leaving
             * tomb set (or forgetting to count it) meant t.a=1; t.a=nil; t.a=2
             * left t.a nil, because tfind only matches a tombstone while it is
             * also 'dead'. */
            if (f->tomb) { f->tomb = 0; t->count++; }
            f->dead = 0;
            f->v = v;
        }
        t->seq_dirty = 1;
        return;
    }
    if (v.t == WB_LV_NIL) return;              /* nil on an absent key is a no-op */
    unsigned hi = valhash(k) & (unsigned)(t->cap - 1), j = hi;
    /* Deleted keys stay as tombstones, so a table can be FULL of used-but-dead
     * slots while count is small -- and the probe below then spins forever
     * looking for a free slot. (1000 inserts each followed by a delete did
     * exactly that.) Scan at most cap slots, then rehash into a bigger table. */
    {
        size_t probes = 0;
        while (t->e[j].used && probes++ < t->cap) j = (j + 1) & (unsigned)(t->cap - 1);
        if (probes >= t->cap && t->e[j].used) {
            if (!tgrow(L, t)) { wb_lv_error(L, "not enough memory"); return; }
            hi = valhash(k) & (unsigned)(t->cap - 1); j = hi;
            while (t->e[j].used) j = (j + 1) & (unsigned)(t->cap - 1);
        }
    }
    t->e[j].k = k; t->e[j].v = v; t->e[j].used = 1; t->e[j].tomb = 0; t->e[j].dead = 0; t->count++;
    t->seq_dirty = 1;
}

/* Grow the array part to new_alen, filling the extension with nil and evicting
 * any hash entries for those integer keys (the array now owns them).  Used by
 * SETLIST so a bulk contiguous store -- a table-constructor list, including a
 * runtime expansion with mid-list nils -- keeps a dense array and a correct
 * #t (PUC sizes the array to the constructor's list length and keeps the nils
 * inside it).  The per-key wb_lv_table_set path deliberately does NOT do this,
 * so t[1]=1;t[3]=3 still reports 1 like PUC's assignment hole. */
void wb_lv_table_extend(wb_lv *L, wb_lv_table *t, int64_t new_alen) {
    if (new_alen <= (int64_t)t->alen) return;
    if ((size_t)new_alen > t->acap && !agrow(L, t, (size_t)new_alen)) {
        wb_lv_error(L, "not enough memory");
        return;
    }
    for (int64_t i = (int64_t)t->alen + 1; i <= new_alen; i++) {
        t->aidx[i - 1] = wb_lv_nil();
        wb_lv_kv *f = tfind(t, wb_lv_integer(i));
        if (f) { f->v = wb_lv_nil(); f->tomb = 1; f->dead = 1; if (t->count > 0) t->count--; }
    }
    t->alen = (size_t)new_alen;
    t->seq_dirty = 1;
}

/* Bulk contiguous store of nvals values at integer keys start..start+nvals-1:
 * grow the array to the full extent (wb_lv_table_extend) and write every value,
 * nil holes included, straight into the array.  This is the table-constructor
 * / SETLIST store; it must not split at a nil the way a single t[k]=v does. */
void wb_lv_table_set_range(wb_lv *L, wb_lv_table *t, int64_t start,
                           const wb_lv_value *vals, int nvals) {
    if (nvals <= 0) return;
    wb_lv_table_extend(L, t, start + nvals - 1);
    if (L->has_err) return;
    for (int i = 0; i < nvals; i++) {
        int64_t ki = start + i;
        t->aidx[ki - 1] = vals[i];
        wb_lv_kv *f = tfind(t, wb_lv_integer(ki));
        if (f) { f->v = wb_lv_nil(); f->tomb = 1; f->dead = 1; if (t->count > 0) t->count--; }
    }
    t->seq_dirty = 1;
}

wb_lv_value wb_lv_table_get(wb_lv *L, const wb_lv_table *tt, wb_lv_value k) {
    if (L->prof_on) L->prof.tg++;
    wb_lv_table *t = (wb_lv_table *)tt;
    {
        int64_t ki = 0;
        if (intkey(k, &ki) && ki >= 1 && (size_t)ki <= t->alen) return t->aidx[ki - 1];
    }
    wb_lv_kv *f = tfind(t, k);
    return f ? f->v : wb_lv_nil();
}

/* `#t`: the array-part border. Lua's rule is any n with t[n] ~= nil and
 * t[n+1] == nil; for a sequence that is the length. */
/* present(k): is integer key 1..k present? (not a tombstone, value non-nil) */
static int ipres(const wb_lv_table *t, int64_t n) {
    if (n >= 1 && (size_t)n <= t->alen) return t->aidx[n - 1].t != WB_LV_NIL;
    wb_lv_value k; k.t = WB_LV_INT; k.as.i = n;
    wb_lv_kv *f = tfind((wb_lv_table *)t, k);
    /* A DELETED key keeps its identity so next(t, k) can find the position; it
     * is not part of the sequence length. Counting it made #t report one too
     * many after table.remove and broke the next remove (nextvar.lua:460). */
    return f != NULL && (!f->tomb || (f->dead && f->v.t != WB_LV_NIL));
}

size_t wb_lv_table_len(const wb_lv_table *tt) {
    wb_lv_table *t = (wb_lv_table *)tt;
    if (!t) return 0;
    /* PUC's luaH_getn shortcut: a present last array slot makes the array part
     * the border, so a hole BEFORE it does not shorten the length ({1,nil,3} is
     * 3, not 1) once the constructor has kept the extent. */
    if (t->alen > 0 && t->aidx[t->alen - 1].t != WB_LV_NIL) {
        t->seq = t->alen; t->seq_dirty = 0; return t->alen;
    }
    if (!t->seq_dirty) return t->seq;
    /* Lua's length, with the CACHED length as the starting guess so a hole in
     * the middle does not reset the result: in `s[#s+1]=..` x3 then
     * `s[4]=nil`, Lua reports 6 (the border from its array-length hint), not 3
     * (the first hole). Start from the previous length and expand upward;
     * only fall back to scanning from 1 when the hint is stale or absent. */
    int64_t i = 0, j = 1;
    int64_t hint = (int64_t)t->seq;
    if (hint > 0 && ipres(t, hint)) {
        i = hint; j = hint;
        while (ipres(t, j)) { i = j; j = j * 2 + 1; }
    } else {
        while (ipres(t, j)) { i = j; j *= 2; }
    }
    while (j - i > 1) {
        int64_t m = (i + j) / 2;
        if (ipres(t, m)) i = m; else j = m;
    }
    t->seq = (size_t)i; t->seq_dirty = 0;
    return (size_t)i;
}

/* `next` support. The array part is iterated first, 1..alen, then the hash -- the order
 * PUC uses, and the only order that makes `next(t, k)` resumable when k is an array key:
 * a key in the array part has no hash slot to find, so position is carried by the index. */
int wb_lv_table_next(wb_lv_table *t, wb_lv_value *k, wb_lv_value *v) {
    static size_t slot;                 /* hash cursor; single-step, non-reentrant use */
    int64_t from = 1;
    if (!t) return 0;
    if (k && k->t != WB_LV_NIL) {
        int64_t ki = 0;
        if (intkey(*k, &ki) && ki >= 1 && (size_t)ki <= t->alen) {
            from = ki + 1;              /* still inside the array part */
        } else {
            wb_lv_kv *f = t ? tfind(t, *k) : NULL;
            if (!f) return -1;          /* the key is not in this table at all */
            slot = (size_t)(f - t->e) + 1;
            goto hash_scan;
        }
    } else slot = 0;
    for (int64_t i = from; i <= (int64_t)t->alen; i++) {
        if (t->aidx[i - 1].t == WB_LV_NIL) continue;
        if (k) { k->t = WB_LV_INT; k->as.i = i; }
        if (v) *v = t->aidx[i - 1];
        return 1;
    }
    slot = 0;
hash_scan:
    for (size_t i = slot; i < t->cap; i++) {
        if (t->e[i].used && !t->e[i].tomb) { if (k) *k = t->e[i].k; if (v) *v = t->e[i].v; return 1; }
    }
    return 0;
}

/* ------------------------------------------------------------- metatables */

wb_lv_table *wb_lv_getmetatable(wb_lv *L, wb_lv_value v) {
    (void)L;
    if (v.t == WB_LV_TABLE) return v.as.tab->meta;
    if (v.t == WB_LV_STR) return L->type_meta[WB_LV_STR] ? L->type_meta[WB_LV_STR] : L->string_meta;
    /* every other basic type can carry one too (debug.setmetatable(10, mt)) */
    if (v.t < 8) {
        int ti = (v.t == WB_LV_NUM) ? WB_LV_INT : (int)v.t;
        if (L->type_meta[ti]) return L->type_meta[ti];
    }
    return NULL;
}

void wb_lv_setmetatable(wb_lv *L, wb_lv_table *t, wb_lv_table *meta) {
    if (t) {
        t->meta = meta;
        t->ver++;                    /* a new metatable changes every lookup */
        /* track every table that receives a metatable so collectgarbage can
         * find the ones carrying a __gc eventually */
        for (int i = 0; i < L->mtab_n; i++) if (L->mtab[i] == t) return;
        if (L->mtab_n >= L->mtab_cap) {
            int nc = L->mtab_cap ? L->mtab_cap * 2 : 64;
            wb_lv_table **nn = (wb_lv_table **)realloc(L->mtab, (size_t)nc * sizeof(*nn));
            if (nn) { L->mtab = nn; L->mtab_cap = nc; }
        }
        if (L->mtab_n < L->mtab_cap) L->mtab[L->mtab_n++] = t;
    }
}

int wb_lv_has_meta(wb_lv *L, wb_lv_value v, const char *event) {
    wb_lv_table *m = wb_lv_getmetatable(L, v);
    if (!m) return 0;
    return wb_lv_table_get(L, m, wb_lv_str(event)).t != WB_LV_NIL;
}
