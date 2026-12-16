/*
 * wb_lv.h -- WuBu LV: slerm-Lua.
 *
 * A from-scratch Lua 5.4 reimplementation for C11 speed + control: the
 * substrate that lets people write mods and lets other games be slermed into
 * the world space. No third-party runtime, no GC dependency -- one arena.
 *
 * The language surface is Lua 5.4: integers and floats, the full operator
 * set, multiple returns, varargs, metatables and metamethods, `goto`, and
 * pcall-based error isolation. The standard library is the base library plus
 * string (with Lua patterns), table, math, and a minimal os/io.
 *
 * Coroutines are not implemented; they need a separate execution model.
 */
#ifndef WB_LV_H
#define WB_LV_H

#include <stdint.h>
#include <string.h>
#include <stddef.h>

typedef struct wb_lv       wb_lv;
typedef struct wb_lv_value wb_lv_value;
typedef struct wb_lv_func  wb_lv_func;
typedef struct wb_lv_table wb_lv_table;

typedef wb_lv_value (*wb_lv_cfn)(wb_lv *L, wb_lv_value *args, int nargs, void *ud);

/* --------------------------------------------------------------- values */
typedef enum {
    WB_LV_NIL = 0, WB_LV_BOOL, WB_LV_INT, WB_LV_NUM, WB_LV_STR, WB_LV_TABLE,
    WB_LV_FUNCTION, WB_LV_CFUNCTION, WB_LV_MULTI,
} wb_lv_type;

/* 16 BYTES, and the field ORDER is what makes that possible: putting the 8-byte union
 * first lets the 4-byte length and the 4-byte tag occupy the bytes a tag-first layout
 * would have spent on padding. It was 24 bytes (tag, pad, union, size_t len) and every
 * register write moved 50% more memory than PUC's TValue -- measured as the remaining
 * per-instruction cost (5.15 ns vs 1.6 ns at IDENTICAL instruction counts,
 * docs/perf-research.md 417). The length is 32-bit now: a >4 GB Lua string is not a
 * case this engine supports.
 *
 * Dropping the length ENTIRELY would need every string value to carry an interned
 * header, and that means an lua_State at every construction site (wb_lv_str() has none):
 * ~350 call sites, not the 73 `.slen` uses. Not worth it; the reorder is free. */
/* A C function and its upvalue, kept OUT of the value union on purpose: as a 16-byte member it
 * forced every value to 24 bytes, and 24 vs PUC's 16 is exactly the 1.5x in
 * docs/memory-budget.md (1,000,000 integers: 24,597 KB against 16,384 KB). Behind a pointer the
 * union is 8 bytes and a value is 16 -- the same size as PUC's TValue -- at the cost of one
 * small arena block per C function, of which there are a few hundred. */
struct wb_lv_cf { wb_lv_cfn f; void *ud; };

struct wb_lv_value {
    union {
        int         b;
        int64_t     i;
        double      n;
        const char *s;
        wb_lv_table *tab;
        wb_lv_func  *fn;
        struct wb_lv_cf *cf;
        struct wb_lv_multi *multi;
    } as;
    unsigned slen;                   /* byte length when t == WB_LV_STR       */
    wb_lv_type t;
};

#define wb_lv_nil()      ((wb_lv_value){.t=WB_LV_NIL})
#define wb_lv_bool(B)    ((wb_lv_value){.t=WB_LV_BOOL, .as.b=(B)})
#define wb_lv_integer(N) ((wb_lv_value){.t=WB_LV_INT,  .as.i=(int64_t)(N)})
#define wb_lv_number(N)  ((wb_lv_value){.t=WB_LV_NUM,  .as.n=(N)})
#define wb_lv_str(S)     ((wb_lv_value){.t=WB_LV_STR,  .as.s=(S), .slen=(S)?(size_t)strlen(S):0})
#define wb_lv_strl(S,N) ((wb_lv_value){.t=WB_LV_STR,  .as.s=(S), .slen=(size_t)(N)})

const char *wb_lv_type_name(wb_lv_type t);
const char *wb_lv_type_name_of(wb_lv_value v);   /* Lua-visible: coroutine => "thread" */
int    wb_lv_truthy(wb_lv_value v);
int    wb_lv_equal(wb_lv *L, wb_lv_value a, wb_lv_value b);
int    wb_lv_rawequal(wb_lv_value a, wb_lv_value b);

/* Bundle n values into ONE wb_lv_value, so a host function can return several
 * values at once (Lua's multiple returns). n == 0 yields nil; n == 1 is the
 * single value itself. The array is copied, so it may be on the caller's
 * stack. */
wb_lv_value wb_lv_multi_value(wb_lv *L, wb_lv_value *v, int n);

/* --------------------------------------------------------------- state */
wb_lv *wb_lv_new(void);          /* state + base library                        */
wb_lv *wb_lv_alloc(void);        /* state only (tests / embedders)               */
void         wb_lv_free(wb_lv *L);
/* Build the C function + upvalue pair a WB_LV_CFUNCTION value points at. Hosts and tests that
 * construct such values directly need this: the pair lives behind a pointer so that a value is
 * 16 bytes rather than 24 (see struct wb_lv_cf above). */
struct wb_lv_cf *wb_lv_cf_make(struct wb_lv *L, wb_lv_cfn f, void *ud);

/* Bound the interpreter's memory, in bytes (0 removes the limit). Every arena allocation
 * is charged to the hive substrate's budget (thirdparty/wubuhive); the first charge past
 * the limit raises "not enough memory" where the script can catch it. Returns 1 when the
 * budget is in force. WUA_MEMLIMIT_MB does the same from the environment. */
int          wb_lv_set_memlimit(wb_lv *L, size_t bytes);

/* Header in front of every long string: the sweep marks reachable ones and
 * accounts the rest as gone (gc.lua:465). */
#ifndef WB_LV_MAXSHORTLEN
#define WB_LV_MAXSHORTLEN 40u        /* LUAI_MAXSHORTLEN: strings longer than this
                                      * are heap objects, not interned atoms */
#endif
typedef struct { size_t len; unsigned char mark; size_t gen; } lstrhdr;
#define WB_LV_LSTRHDR(s) ((lstrhdr *)((char *)(s) - sizeof(lstrhdr)))
void wb_lv_lstr_register(wb_lv *L, char *p);
const char *wb_lv_intern(wb_lv *L, const char *bytes, size_t len);

/* number / string coercion. `ok` (may be NULL) reports whether the value WAS
 * a number; string parsing happens only where Lua allows it. */
double      wb_lv_tonumber(wb_lv_value v, int *ok);
int64_t     wb_lv_tointeger(wb_lv_value v, int *ok);
const char *wb_lv_tostring(wb_lv_value v);            /* shared buffer; copy */
const char *wb_lv_tostring_intern(wb_lv *L, wb_lv_value v);  /* interned */

/* --------------------------------------------------------------- tables */
wb_lv_table *wb_lv_table_new(wb_lv *L, int narr, int nrec);
void         wb_lv_table_set(wb_lv *L, wb_lv_table *t, wb_lv_value k, wb_lv_value v);
/* Bulk contiguous store (table-constructor list / SETLIST): grows the array to
 * the full extent and writes every value, nil holes included, so #t is correct.
 * Not a replacement for wb_lv_table_set -- that keeps PUC's sparse-assignment
 * hole behaviour for single t[k]=v writes. */
void         wb_lv_table_set_range(wb_lv *L, wb_lv_table *t, int64_t start,
                                   const wb_lv_value *vals, int nvals);
void         wb_lv_table_extend(wb_lv *L, wb_lv_table *t, int64_t new_alen);
wb_lv_value  wb_lv_table_get(wb_lv *L, const wb_lv_table *t, wb_lv_value k);
size_t       wb_lv_table_len(const wb_lv_table *t);

/* metatables */
wb_lv_table *wb_lv_getmetatable(wb_lv *L, wb_lv_value v);
void         wb_lv_setmetatable(wb_lv *L, wb_lv_table *t, wb_lv_table *meta);
int          wb_lv_has_meta(wb_lv *L, wb_lv_value v, const char *event);

/* --------------------------------------------------------------- driver */
const char *wb_lv_run(wb_lv *L, const char *src, const char *chunkname);
/* Same, with the script's arguments: they become the chunk's `...` and the `arg` table. */
const char *wb_lv_run_args(wb_lv *L, const char *src, const char *chunkname,
                          int nargs, char **args);
/* Length-aware: the source may contain embedded NUL bytes (files/strings), so
 * pass the real byte count instead of letting the caller strlen it. */
const char *wb_lv_run_args_n(wb_lv *L, const char *src, size_t len,
                            const char *chunkname, int nargs, char **args);
void        wb_lv_register_global(wb_lv *L, const char *name, wb_lv_cfn fn, void *ud);
wb_lv_value wb_lv_get_global(wb_lv *L, const char *name);
void        wb_lv_set_global(wb_lv *L, const char *name, wb_lv_value v);

/* host-driven call: invoke a function value (e.g. step) with args.
 * Returns the FIRST result (or nil). Use wb_lv_call_multi for all of them. */
wb_lv_value wb_lv_call(wb_lv *L, wb_lv_value fn, wb_lv_value *args, int nargs);

/* Same call, every result: returns the count and sets *out to an arena-
 * allocated array valid until the next call on this state. Returns 0 (with
 * *out == NULL) when the call raised -- check L's error via wb_lv_pcall, or
 * read the message from the __lv_last_error global it stashes. A host function
 * returning several values (wb_lv_multi_value) expands to all of them, exactly
 * as a Lua function's do. */
int wb_lv_call_multi(wb_lv *L, wb_lv_value fn, wb_lv_value *args, int nargs,
                     wb_lv_value **out);

/* --------------------------------------------------------------- library */
void wb_lv_register_builtins(wb_lv *L);   /* base library                      */
void wb_lv_openlibs(wb_lv *L);            /* base + string + table + math + io  */
const char *wb_lv_version(void);

/* error isolation: returns 0 on success, 1 if the call raised. */
int wb_lv_pcall(wb_lv *L, wb_lv_value fn, wb_lv_value *args, int nargs,
                wb_lv_value *out, int *nout);

#endif /* WB_LV_H */
