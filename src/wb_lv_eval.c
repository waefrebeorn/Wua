/*
 * wb_lv_eval.c -- the tree-walking evaluator: scopes, calls, operators with
 * metamethod dispatch, multiple returns, varargs, and error isolation.
 * See wb_lv_internal.h.
 */
#include "wb_lv_internal.h"
#include "wb_lv_bc.h"

#include <errno.h>
#include <math.h>
#include <locale.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- errors */

void wb_lv_set_err(wb_lv *L, const char *fmt, ...) {
    if (!L || L->has_err) return;
    va_list ap; va_start(ap, fmt);
    vsnprintf(L->err, sizeof L->err, fmt, ap);
    va_end(ap);
    L->has_err = 1;
}

/* Raise. If a pcall catch point is active, unwind to it; otherwise just mark
 * the state and let the eval loop stop at the next check. */
/* Lua formats a runtime error as "chunkname:line: message". Wua's call sites
 * already append " (line N)" to the text, so the formatter strips that suffix
 * and hoists the position to the front, which is both what Lua prints and what
 * the suite matches on (":1: attempt to assign to const variable 'x'"). */
void wb_lv_format_err(char *out, size_t cap, const char *chunk, int line, const char *msg) {
    if (!chunk || !*chunk) chunk = "?";
    /* '@file' and '=name' are source markers, not part of the printed name */
    int marked = (chunk[0] == '@' || chunk[0] == '=');
    /* keep the MARKED spelling: the shortener needs it to tell a file name from raw chunk
     * text. Passing the stripped name made wb_lv_chunk_id wrap it, so an error inside
     * `load(src, "@mychunk.lua")` read `[string "mychunk.lua"]:1:` where PUC reads
     * `mychunk.lua:1:`. */
    const char *chunk_raw = chunk;
    if (marked) chunk++;
    /* Already positioned (assert() re-raises the message it was given): do not
     * prefix a second "chunk:line:" -- it printed twice otherwise. */
    size_t cl = strlen(chunk);
    /* `out` is usually the very buffer `msg` points into (L->err), so these
     * copies must be overlap-safe: snprintf("%s", msg + 1) onto itself produced
     * a NUL followed by "1.lua:1: ..." -- the first byte eaten, the rest
     * shifted. memmove is defined for that. */
    if (marked && (msg[0] == '@' || msg[0] == '=') &&
        !strncmp(msg + 1, chunk, cl) && msg[cl + 1] == ':') {
        size_t m = strlen(msg + 1) + 1;
        if (m > cap) m = cap;
        memmove(out, msg + 1, m);               /* already carries the name */
        return;
    }
    if (!strncmp(msg, chunk, cl) && msg[cl] == ':') {
        if (out != msg) snprintf(out, cap, "%s", msg);
        return;
    }
    /* PUC shortens the source name at MESSAGE time (luaG_addinfo), not at load
     * time: L->chunkname keeps the raw name so `debug.getinfo(f).source` can still
     * report "@file" / the chunk text while messages show "file" / [string "..."] */
    {
        char cid[80];
        /* already-shortened names ("[string \"...\"]") and "?" (= no source) are used
         * verbatim; everything else is shortened (a chunk whose TEXT starts with '[',
         * i.e. "[[a]]", must still become [string "[[a]]"]) */
        if (chunk && strncmp(chunk, "[string \"", 9) != 0 && strcmp(chunk, "?") != 0) {
            wb_lv_chunk_id(chunk_raw ? chunk_raw : "?", cid, 60);
            chunk = cid;
        }
    }
    size_t n = strlen(msg);
    char tail[40];
    snprintf(tail, sizeof tail, " (line %d)", line);
    size_t tn = strlen(tail);
    if (n >= tn && !strcmp(msg + n - tn, tail)) n -= tn;
    /* A chain of __close handlers re-prefixes the message once per level, so a deep
     * cascade builds a multi-KB string. Truncating from the FRONT kept the outer
     * "file:line:" noise and threw away the reason at the end -- cstack.lua:108 looks
     * for "C stack overflow" in exactly that position. Keep the TAIL when the buffer
     * is too small: the innermost cause is the part that has to survive. */
    int need = snprintf(NULL, 0, "%s:%d: %.*s", chunk, line, (int)n, msg);
    if (need > 0 && (size_t)need >= cap) {
        char *tmp = (char *)malloc((size_t)need + 1);
        if (tmp) {
            snprintf(tmp, (size_t)need + 1, "%s:%d: %.*s", chunk, line, (int)n, msg);
            size_t keep = cap - 1;
            memmove(out, tmp + (size_t)need - keep, keep);
            out[keep] = 0;
            free(tmp);
            return;
        }
    }
    snprintf(out, cap, "%s:%d: %.*s", chunk, line, (int)n, msg);
}

void wb_lv_error(wb_lv *L, const char *fmt, ...) {
    if (wb_lv_env_cached("WUA_TRACE") && !L->has_err) {
        va_list ap0; va_start(ap0, fmt);
        char raw0[400]; vsnprintf(raw0, sizeof raw0, fmt, ap0); va_end(ap0);
        fprintf(stderr, "ERRV [%s] at %s:%d\n", raw0, L->chunkname ? L->chunkname : "?", L->curline);
        for (int k = L->nframes - 1; k >= 0 && k >= L->nframes - 12; k--)
            fprintf(stderr, "  [%d] %s%s:%u\n", k, L->cframes[k] ? "C " : "Lua ",
                    L->fnames[k] ? L->fnames[k] : "?", (unsigned)L->flines[k]);
    }
    if (!L->has_err) {
        char raw[1024];      /* the message may already be a multi-KB chain */
        va_list ap; va_start(ap, fmt);
        vsnprintf(raw, sizeof raw, fmt, ap);
        va_end(ap);
        /* PUC's luaL_error adds luaL_where(L,1); for a C function that is the
         * empty string, so "bad argument #1 to 'math.sin'" carries NO position. */
        /* PUC prefixes Lua-runtime errors and syntax errors (luaG_addinfo) but
         * adds NO position to C-library errors, including "bad argument"
         * (luaL_where(L,1) is empty when the C function itself is at level 1,
         * as when pcall calls it).  cur_fn != NULL means a Lua function is the
         * running frame -> prefix; a bare C frame with no parser " near '<token>'"
         * syntax marker -> bare message. */
        int lua_running = (L->cur_fn != NULL);
        int syntax = strstr(raw, " near '") != NULL;
        if (lua_running || syntax) {
            if (L->cur_fn && L->cur_fn->strip) {
                /* no debug info: PUC reports "?:-1:" and cannot name the variable */
                wb_lv_format_err(L->err, sizeof L->err, "?", -1, raw);
            } else {
                /* ATTRIBUTION: an empty name means someone left L->chunkname empty (a chunk
                 * loaded as `load(src, "")` does exactly that), and the message then reads
                 * ":91: ..." with no file at all -- which is what made db.lua's failures
                 * unreadable. Fall back to the running function's own source. */
                const char *echunk = L->chunkname;
                if (!echunk || !*echunk) {
                    if (L->nframes > 0 && L->frames[L->nframes - 1] && L->frames[L->nframes - 1]->src)
                        echunk = L->frames[L->nframes - 1]->src;
                    else if (L->cur_fn && L->cur_fn->src) echunk = L->cur_fn->src;
                }
                wb_lv_format_err(L->err, sizeof L->err, echunk, L->curline, raw);
            }
        } else {
            /* C-library error (runtime or "bad argument"): PUC adds no position. */
            snprintf(L->err, sizeof L->err, "%s", raw);
        }
        L->has_err = 1;
    }
    if (L->njmp > 0) longjmp(L->jmp[L->njmp - 1], 1);
}

/* Raise a VALUE, as error(obj) does: Lua returns the original object, not a
 * stringified copy. */
static void wua_dbg_dump(wb_lv *L, const char *msg) {
    if (!wb_lv_env_cached("WUA_TRACE")) return;
    fprintf(stderr, "ERROR [%s] at %s:%d\n", msg ? msg : "?", L->chunkname ? L->chunkname : "?", L->curline);
    for (int i = L->nframes - 1; i >= 0 && i >= L->nframes - 14; i--)
        fprintf(stderr, "  [%d] %s%s:%u\n", i, L->cframes[i] ? "C " : "Lua ",
                L->fnames[i] ? L->fnames[i] : "?", (unsigned)L->flines[i]);
}

void wb_lv_error_value(wb_lv *L, wb_lv_value v) {
    if (!L->has_err) {
        wua_dbg_dump(L, "value");
        L->has_err = 1;
        L->err_obj = v;
        L->has_err_obj = 1;
        snprintf(L->err, sizeof L->err, "%s", wb_lv_tostring_intern(L, v));
    }
    if (L->njmp > 0) longjmp(L->jmp[L->njmp - 1], 1);
}

jmp_buf *wb_lv_push_catch(wb_lv *L) {
    if (L->njmp >= L->jmpcap) {
        int nc = L->jmpcap ? L->jmpcap * 2 : 8;
        jmp_buf *n = (jmp_buf *)realloc(L->jmp, (size_t)nc * sizeof(jmp_buf));
        if (!n) return NULL;
        L->jmp = n;
        L->jmpcap = nc;
    }
    return &L->jmp[L->njmp++];
}
void wb_lv_pop_catch(wb_lv *L) { if (L->njmp > 0) L->njmp--; }

/* --------------------------------------------------------------- scopes */

/* A declared local whose value is nil needs a representation: environments are
 * tables, and wb_lv_table_set(x, k, nil) DELETES k. Before this sentinel,
 * `local a` and `local a = nil` registered nothing at all, so reads fell through
 * to the global of the same name and writes landed there too -- constructs.lua's
 * `local a; a = 3; local a = nil` printed 3 and left _G.a == 3. The sentinel is
 * a private marker table, never visible to scripts (env tables are not _ENV). */
static wb_lv_value env_nil_marker(wb_lv *L) {
    if (!L->nil_local) L->nil_local = wb_lv_table_new(L, 0, 0);
    wb_lv_value v; v.t = WB_LV_TABLE; v.as.tab = L->nil_local;
    return v;
}

static int env_boxidx(wb_lv *L, env *e, const char *name) {
    if (!e->cellmap) return -1;
    wb_lv_value r = wb_lv_table_get(L, e->cellmap, wb_lv_str(name));
    return (r.t == WB_LV_INT) ? (int)r.as.i : -1;
}

/* Box `name` in this env: seed it from the scope, leave a PRESENCE marker in `t`
 * (attempt 1 boxed without it and every declaration test stopped finding the
 * name). */
static wb_lv_value *env_box_get(wb_lv *L, env *e, const char *name, int *out_idx) {
    int idx = env_boxidx(L, e, name);
    if (idx < 0) {
        if (e->nbox >= e->boxcap) {
            int nc = e->boxcap ? e->boxcap * 2 : 4;
            wb_lv_value **nb = (wb_lv_value **)realloc(e->boxv, (size_t)nc * sizeof(*nb));
            if (!nb) return NULL;
            e->boxv = nb; e->boxcap = nc;
        }
        if (!e->cellmap) e->cellmap = wb_lv_table_new(L, 0, 4);
        wb_lv_value *b = (wb_lv_value *)WB_LV_ALLOCN(wb_lv_value, 1, L);
        if (!b || !e->cellmap) return NULL;
        wb_lv_value cur = wb_lv_table_get(L, e->t, wb_lv_str(name));
        *b = (cur.t == WB_LV_TABLE && cur.as.tab == L->nil_local) ? wb_lv_nil() : cur;
        idx = e->nbox;
        e->boxv[e->nbox++] = b;
        wb_lv_table_set(L, e->cellmap, wb_lv_str(name), wb_lv_integer(idx));
        wb_lv_table_set(L, e->t, wb_lv_str(name), env_nil_marker(L));
    }
    if (out_idx) *out_idx = idx;
    return e->boxv[idx];
}

static wb_lv_value *env_box_new(wb_lv *L, env *e, const char *name) {
    if (!e) return NULL;
    if (e->nbox >= e->boxcap) {
        int nc = e->boxcap ? e->boxcap * 2 : 4;
        wb_lv_value **nb = (wb_lv_value **)realloc(e->boxv, (size_t)nc * sizeof(*nb));
        if (!nb) return NULL;
        e->boxv = nb; e->boxcap = nc;
    }
    if (!e->cellmap) e->cellmap = wb_lv_table_new(L, 0, 4);
    if (!e->cellmap) return NULL;
    wb_lv_value *b = (wb_lv_value *)WB_LV_ALLOCN(wb_lv_value, 1, L);
    if (!b) return NULL;
    /* seed the new box from the CURRENT value: t[name] holds only a presence
     * marker once the name is boxed, so a second execution of the same
     * declaration (loop body) started nil. */
    wb_lv_value cur;
    int prev = env_boxidx(L, e, name);
    if (prev >= 0) cur = *e->boxv[prev];
    else {
        cur = wb_lv_table_get(L, e->t, wb_lv_str(name));
        if (cur.t == WB_LV_TABLE && cur.as.tab == L->nil_local) cur = wb_lv_nil();
    }
    *b = cur;
    e->boxv[e->nbox] = b;
    wb_lv_table_set(L, e->cellmap, wb_lv_str(name), wb_lv_integer(e->nbox));
    e->nbox++;
    wb_lv_table_set(L, e->t, wb_lv_str(name), env_nil_marker(L));
    if (wb_lv_env_cached("WUA_PINDBG")) fprintf(stderr, "BOXN env=%p name=%s idx=%d box=%p\n", (void*)e, name, e->nbox-1, (void*)b);
    return b;
}

static int fn_upval_index(wb_lv_func *fn, int decl) {
    if (!fn || decl < 0 || !fn->updecl) return -1;
    for (int i = 0; i < fn->nup; i++) if (fn->updecl[i] == decl) return i;
    return -1;
}

static void env_set(wb_lv *L, env *e, const char *name, wb_lv_value v) { if (L->prof_on) L->prof.envs++;
    if (!e) return;
    {
        int bi = env_boxidx(L, e, name);
        if (bi >= 0) {
            if (v.t == WB_LV_TABLE && v.as.tab == L->nil_local) v = wb_lv_nil();
            *e->boxv[bi] = v;
            return;
        }
    }
    wb_lv_table_set(L, e->t, wb_lv_str(name), (v.t == WB_LV_NIL) ? env_nil_marker(L) : v);
    /* `_ENV = t` redirects every later unresolved name in this scope, exactly
     * like `local _ENV = t` (events.lua:10 assigns the upvalue directly). */
    if (name[0] == '_' && !strcmp(name, "_ENV") && v.t == WB_LV_TABLE && v.as.tab != L->nil_local)
        e->envtbl = v.as.tab;
}

/* Record a binding in declaration order (debug.getlocal numbers them in this
 * order: params first, then locals as they are declared). A reused loop scope
 * re-declares the same names every iteration, so an existing entry is skipped. */
static void env_ord_add(wb_lv *L, env *e, const char *name) {
    if (!e || !name) return;
    for (int i = 0; i < e->nord; i++)
        if (e->ord[i] && !strcmp(e->ord[i], name)) return;
    if (e->nord >= e->cord) {
        int nc = e->cord ? e->cord * 2 : 8;
        const char **no = (const char **)realloc(e->ord, (size_t)nc * sizeof(*no));
        if (!no) return;
        e->ord = no; e->cord = nc;
    }
    e->ord[e->nord++] = name;
}

/* The table unresolved names belong to: the innermost `_ENV` visible in the
 * scope chain. Lua compiles every global access as _ENV.name, so
 * `do local _ENV = mt; A = 1 end` writes mt.A; the implicit per-call _ENV entry
 * keeps ordinary code talking to the real globals. */
static wb_lv_table *env_envtbl(wb_lv *L, env *e) {
    /* Walk the chain: `_ENV = t` (not just `local _ENV = t`) must redirect
     * lookups made from scopes that already existed when it was assigned
     * (events.lua:10-15), so a value cached at scope creation is wrong. */
    for (env *c = e; c; c = c->parent) {
        wb_lv_value r = wb_lv_table_get(L, c->t, wb_lv_str("_ENV"));
        if (r.t == WB_LV_TABLE && r.as.tab != L->nil_local) return r.as.tab;
        /* `local _ENV <const> = 11` then `X = "hi"` is `_ENV.X = "hi"`: the
         * error names the value's type (attrib.lua:446) */
        if (r.t != WB_LV_NIL && r.as.tab != L->nil_local) {
            wb_lv_error(L, "attempt to index a %s value",
                        r.t == WB_LV_INT || r.t == WB_LV_NUM ? "number"
                        : r.t == WB_LV_STR ? "string" : r.t == WB_LV_BOOL ? "boolean"
                        : r.t == WB_LV_FUNCTION || r.t == WB_LV_CFUNCTION ? "function" : "userdata");
            return L->globals;
        }
    }
    return L->globals;
}

static wb_lv_value env_get(wb_lv *L, env *e, const char *name) { if (L->prof_on) L->prof.envg++;
    for (env *c = e; c; c = c->parent) {
        int bi = env_boxidx(L, c, name);
        if (bi >= 0) return *c->boxv[bi];
        wb_lv_value r = wb_lv_table_get(L, c->t, wb_lv_str(name));
        if (r.t == WB_LV_NIL) continue;                    /* not declared here */
        if (r.t == WB_LV_TABLE && r.as.tab == L->nil_local) return wb_lv_nil();
        return r;
    }
    /* A chunk loaded with an explicit _ENV must not see the real globals: its
     * unresolved names belong to that table (and are nil if absent). */
    for (env *c = e; c; c = c->parent)
        if (c->custom_env)   /* the chunk's own _ENV may have __index, and that
                              * metamethod may yield (big.lua:29) */
            return wb_lv_index(L, (wb_lv_value){ .t = WB_LV_TABLE, .as.tab = c->t }, wb_lv_str(name));
    /* A global lives in _ENV, which may be a proxy with __index/_newindex
     * (events.lua sets _ENV = setmetatable({}, {__index=_G})). */
    return wb_lv_index(L, (wb_lv_value){ .t = WB_LV_TABLE, .as.tab = env_envtbl(L, e) }, wb_lv_str(name));
}

static void env_assign(wb_lv *L, env *e, const char *name, wb_lv_value v) {
    for (env *c = e; c; c = c->parent) {
        int bi = env_boxidx(L, c, name);
        if (bi >= 0) { *c->boxv[bi] = v; return; }
        wb_lv_value r = wb_lv_table_get(L, c->t, wb_lv_str(name));
        if (r.t != WB_LV_NIL) {          /* declared here, possibly as the nil marker */
            if (c->consts && wb_lv_table_get(L, c->consts, wb_lv_str(name)).t != WB_LV_NIL)
                wb_lv_error(L, "attempt to assign to a const variable '%s' (line %d)", name, L->curline);
            env_set(L, c, name, v);
            return;
        }
    }
    for (env *c = e; c; c = c->parent)
        if (c->custom_env) {           /* a chunk with its own _ENV writes there,
                                        * through __newindex if it has one */
            wb_lv_setindex(L, (wb_lv_value){ .t = WB_LV_TABLE, .as.tab = c->t },
                           wb_lv_str(name), v);
            return;
        }
    wb_lv_setindex(L, (wb_lv_value){ .t = WB_LV_TABLE, .as.tab = env_envtbl(L, e) }, wb_lv_str(name), v);
}

static void env_push(wb_lv *L, env *e) {
    if (L->envtop >= L->envcap) {
        int nc = L->envcap ? L->envcap * 2 : 32;
        env **nn = (env **)realloc(L->envst, (size_t)nc * sizeof(*nn));
        if (!nn) return;
        L->envst = nn; L->envcap = nc;
    }
    L->envst[L->envtop++] = e;
}
static env *new_env(wb_lv *L, env *parent) { if (L->prof_on) L->prof.newenv++;
    env *e = WB_LV_ALLOC(env, L);
    if (!e) return NULL;
    e->t = wb_lv_table_new(L, 0, 8);
    e->consts = wb_lv_table_new(L, 0, 4);
    e->parent = parent;
    e->envtbl = parent ? parent->envtbl : L->globals;   /* inherited _ENV */
    e->fnid = parent ? parent->fnid : NULL;             /* a block belongs to its
                        * function: a name declared in it is a LOCAL, not an
                        * upvalue (errors.lua's messages) */
    env_push(L, e);                 /* track active scopes for the GC       */
    return e;
}
/* `<close>` is shared with the bytecode VM: a VM frame keeps slots instead of an
 * env, so it builds a throwaway env and comes through these two. Everything below
 * keeps calling them by their old names. */
#define env_push_close wb_lv_close_push
#define env_run_close  wb_lv_close_run
void wb_lv_close_push(wb_lv *L, env *e, wb_lv_value v);
void wb_lv_close_run(wb_lv *L, env *e, int has_err, wb_lv_value errv);   /* fwd */

static void env_pop(wb_lv *L) {
    if (L->envtop > 0) {
        env *e = L->envst[--L->envtop];
        L->envst[L->envtop] = NULL;
        /* Every scope exit funnels through here, so this is where <close>
         * variables are closed -- block exit, return, break/goto, per-iteration
         * loop scopes and frame teardown all get it without extra call sites. */
        if (e && e->nclose > 0) {
            int he = L->has_err;
            wb_lv_value ev = he ? (L->has_err_obj ? L->err_obj : wb_lv_str(wb_lv_intern(L, L->err, strlen(L->err)))) : wb_lv_nil();
            L->has_err = 0;
            env_run_close(L, e, he, ev);
            if (!L->has_err) L->has_err = he;
        }
    }
}

/* ---------------------------------------------------------- value stack */

static void stk_push(wb_lv *L, wb_lv_value v) {
    if (L->sp >= L->scap) {
        int nc = L->scap ? L->scap * 2 : 64;
        wb_lv_value *n = (wb_lv_value *)wb_lv_arena_alloc(L, (size_t)nc * sizeof(*n));
        memcpy(n, L->stk, (size_t)L->sp * sizeof(*n));
        L->stk = n; L->scap = nc;
    }
    L->stk[L->sp++] = v;
}

/* Build a WB_LV_MULTI value from an array (arena-allocated). */
wb_lv_value wb_lv_multi_value(wb_lv *L, wb_lv_value *v, int n) {
    /* n == 0 is a real result: "no values", which is how `select(3, 'a', 'b')`,
     * an empty `return`, or a C function returning nothing must look to the
     * caller. Returning a plain nil here gave every such call ONE nil, so
     * pcall(select, 3, 'a', 'b') produced (true, nil) instead of (true). */
    if (n < 0) n = 0;
    struct wb_lv_multi *m = (struct wb_lv_multi *)
        wb_lv_arena_alloc(L, sizeof(struct wb_lv_multi) + (size_t)n * sizeof(wb_lv_value));
    if (!m) return wb_lv_nil();
    m->n = n;
    if (v && n) memcpy(m->v, v, (size_t)n * sizeof(wb_lv_value));
    wb_lv_value r; r.t = WB_LV_MULTI; r.as.multi = m;
    return r;
}

/* ------------------------------------------------------------- operators */

static int coerce_num(wb_lv_value v, wb_lv_value *out);   /* fwd: strings -> numbers */

static int64_t to_int(wb_lv *L, wb_lv_value v, int *ok) {
    if (v.t == WB_LV_INT) { if (ok) *ok = 1; return v.as.i; }
    if (v.t == WB_LV_STR) {
        /* Lua coerces numeric strings for bitwise operators too, and the value
         * must be an exact integer ("10" & 1 == 0, "1.5" & 1 is an error). */
        wb_lv_value cv;
        if (!coerce_num(v, &cv)) { if (ok) *ok = 0; return 0; }
        return to_int(L, cv, ok);
    }
    if (v.t == WB_LV_NUM) {
        /* A float converts only when it has an EXACT integer value: 1.5 & 1 is
         * "number has no integer representation" in Lua, not 1. */
        if (v.as.n >= -9.2233720368547758e18 && v.as.n < 9.2233720368547758e18
            && v.as.n == floor(v.as.n)) {
            if (ok) *ok = 1; return (int64_t)v.as.n;
        }
    }
    if (ok) *ok = 0;
    return 0;
}

static const char *arith_event(int op) {
    switch (op) {
    case '+': return "__add";
    case '-': return "__sub";
    case '*': return "__mul";
    case '/': return "__div";
    case T_IDIV: return "__idiv";
    case '%': return "__mod";
    case '^': return "__pow";
    case '&': return "__band";
    case '|': return "__bor";
    case '~': return "__bxor";
    case T_SHL: return "__shl";
    case T_SHR: return "__shr";
    }
    return NULL;
}

static wb_lv_value call_meta_named(wb_lv *L, wb_lv_value f, wb_lv_value a, wb_lv_value b,
                                   const char *mm) {
    wb_lv_value args[2]; args[0] = a; args[1] = b;
    const char *sn = L->pending_name, *sw = L->pending_what;
    if (mm) { L->pending_name = mm + 2; L->pending_what = "metamethod"; }
    wb_lv_value r = wb_lv_call(L, f, args, 2);
    L->pending_name = sn; L->pending_what = sw;
    return r;
}

static wb_lv_value call_meta(wb_lv *L, wb_lv_value f, wb_lv_value a, wb_lv_value b) {
    wb_lv_value args[2]; args[0] = a; args[1] = b;
    return wb_lv_call(L, f, args, 2);
}

/* Lua coerces numeric strings in arithmetic. Returns 1 when `out` is usable. */
static int coerce_num(wb_lv_value v, wb_lv_value *out) {
    if (v.t == WB_LV_INT || v.t == WB_LV_NUM) { *out = v; return 1; }
    if (v.t != WB_LV_STR) return 0;
    const char *str = v.as.s;
    char *end = NULL;
    double d = strtod(str, &end);
    if (end == str) return 0;
    while (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r') end++;
    if (*end != 0) return 0;
    /* a plain integer literal becomes an integer */
    const char *q = str;
    while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r') q++;
    if (*q == '+' || *q == '-') q++;
    int alldig = (*q != 0);
    for (const char *r = q; *r; r++) if (*r < '0' || *r > '9') { alldig = 0; break; }
    if (alldig) {
        errno = 0;
        long long iv = strtoll(str, NULL, 10);
        *out = wb_lv_integer((int64_t)iv);
        return 1;
    }
    *out = wb_lv_number(d);
    return 1;
}

/* luaG's varinfo: Lua's "no integer representation" error names the offending
 * expression -- "(field 'huge')", "(constant '2.3')", "(local 'x')" -- because
 * the message otherwise reads identically for every bad operand. */
static int env_has_name(wb_lv *L, env *en, const char *nm) {
    wb_lv_value k = wb_lv_str(nm);
    for (; en; en = en->parent) {
        if (en->custom_env) continue;
        if (wb_lv_table_get(L, en->t, k).t != WB_LV_NIL) return 1;
    }
    return 0;
}

/* local / upvalue / global, the way PUC's messages word it: a name found in the
 * scope owned by the RUNNING function is a local; found in an enclosing function's
 * scope it is an upvalue; not found at all is a global. */
const char *wb_lv_name_kind(wb_lv *L, env *en, const char *name) {
    for (env *c = en; c; c = c->parent)
        if (wb_lv_table_get(L, c->t, wb_lv_str(name)).t != WB_LV_NIL)
            return (c->fnid && c->fnid == (void *)L->cur_fn) ? "local" : "upvalue";
    return "global";
}

/* PUC's "has no integer representation" carries the operand's name for a variable
 * or field, but NOT for a constant: `1 & 1.5` is bare, `math.huge << 1` says
 * "(field 'huge')". */
static const char *int_rep_varinfo(wb_lv *L) {
    const char *vn = wb_lv_varinfo(L, 0);
    if (vn && !strncmp(vn, " (constant", 10)) return "";
    return vn ? vn : "";
}

/* Point pending_name/what at a syntax node, the way an error about that node
 * should read: (local 'x'), (upvalue 'x'), (global 'x'), (field 'x'). */
static void set_pending_from_node(wb_lv *L, env *en, ex *n) {
    if (!n) return;
    if (n->t == N_NAME) {
        L->pending_name = n->name;
        L->pending_what = wb_lv_name_kind(L, en, n->name);
    } else if (n->t == N_INDEX && n->e2 && n->e2->t == N_STR) {
        L->pending_name = n->e2->str;
        L->pending_what = "field";
    } else {
        L->pending_name = NULL;
        L->pending_what = NULL;
    }
}

const char *wb_lv_varinfo(wb_lv *L, int which) {
    if (L->cur_fn && L->cur_fn->strip) return "";   /* stripped: no names */
    static char buf[2][96];
    char *o = buf[which ? 1 : 0];
    ex *e = which ? L->cur_right : L->cur_left;
    o[0] = 0;
    if (!e) return o;
    switch (e->t) {
    case N_NAME:
        snprintf(o, sizeof buf[0], " (%s '%s')", wb_lv_name_kind(L, (env *)L->cur_env, e->name), e->name);
        break;
    case N_INDEX:
        if (e->e2 && e->e2->t == N_STR) snprintf(o, sizeof buf[0], " (field '%s')", e->e2->str);
        else if (e->e2 && e->e2->t == N_NAME) snprintf(o, sizeof buf[0], " (field '%s')", e->e2->name);
        break;
    case N_INT: snprintf(o, sizeof buf[0], " (constant '%lld')", (long long)e->i); break;
    case N_NUM: snprintf(o, sizeof buf[0], " (constant '%g')", e->num); break;
    case N_STR: snprintf(o, sizeof buf[0], " (constant '%s')", e->str); break;
    default: break;
    }
    return o;
}

/* A stack overflow raised while a message handler is already running is a
 * SECOND overflow: PUC throws ERRERR and reports the bare fixed message
 * (errors.lua:553 checkerr("error handling", loop) inside an xpcall handler). */
void wb_lv_raise_stacker(wb_lv *L) {
    if (L->in_errhandler) {
        wb_lv_error_value(L, wb_lv_str(wb_lv_intern(L, "error in error handling", 23)));
        return;
    }
    wb_lv_error(L, "stack overflow");
}

/* `~x` for both evaluators: one definition, so the AST and the VM cannot drift. */
wb_lv_value wb_lv_unary_bnot(wb_lv *L, wb_lv_value v) {
    if (v.t == WB_LV_INT) return wb_lv_integer(~v.as.i);
    if (v.t == WB_LV_NUM || v.t == WB_LV_STR) {
        int ok; int64_t x = to_int(L, v, &ok);
        if (ok) return wb_lv_integer(~x);
        if (v.t == WB_LV_NUM) {
            wb_lv_error(L, "number%s has no integer representation (line %d)", int_rep_varinfo(L), L->curline);
            return wb_lv_nil();
        }
    }
    {
        wb_lv_table *m = wb_lv_getmetatable(L, v);
        wb_lv_value f = m ? wb_lv_table_get(L, m, wb_lv_str("__bnot")) : wb_lv_nil();
        if (f.t == WB_LV_FUNCTION || f.t == WB_LV_CFUNCTION) return call_meta(L, f, v, v);
    }
    wb_lv_error(L, "attempt to perform bitwise operation on a %s value%s (line %d)",
                wb_lv_type_name_of(v), wb_lv_varinfo(L, 0), L->curline);
    return wb_lv_nil();
}

wb_lv_value wb_lv_arith(wb_lv *L, int op, wb_lv_value a, wb_lv_value b) {
    /* Bitwise operators are integer-only and never coerce strings -- Lua raises
     * "attempt to perform bitwise operation on a string value" for "0x10"|0,
     * while arithmetic ("10"+1) does coerce. Coercing up front made Wua answer
     * 16 where the reference errors. */
    int is_bitwise = (op == '&' || op == '|' || op == '~' || op == T_SHL || op == T_SHR);
    /* Strings coerce for BOTH families (luaV_tointegerns handles strings too),
     * but only when they really do convert: "hi" & 1 must reach the metamethod
     * lookup, not an error (events.lua:169). */
    if (!is_bitwise) {
        wb_lv_value ca, cb;
        int an = coerce_num(a, &ca), bn = coerce_num(b, &cb);
        if (an && bn) { a = ca; b = cb; }
    } else if (a.t == WB_LV_STR || b.t == WB_LV_STR) {
        int ok1 = 0, ok2 = 0;
        int64_t x = to_int(L, a, &ok1), y = to_int(L, b, &ok2);
        if (ok1 && ok2) { a = wb_lv_integer(x); b = wb_lv_integer(y); }
    }

    /* metamethods first, when either operand is not a number */
    if (!(a.t == WB_LV_INT || a.t == WB_LV_NUM) || !(b.t == WB_LV_INT || b.t == WB_LV_NUM)) {
        const char *ev = arith_event(op);
        if (ev) {
            wb_lv_table *ma = wb_lv_getmetatable(L, a);
            wb_lv_table *mb = wb_lv_getmetatable(L, b);
            wb_lv_value f = ma ? wb_lv_table_get(L, ma, wb_lv_str(ev)) : wb_lv_nil();
            if (f.t == WB_LV_NIL && mb) f = wb_lv_table_get(L, mb, wb_lv_str(ev));
            if (f.t == WB_LV_FUNCTION || f.t == WB_LV_CFUNCTION)
                return call_meta_named(L, f, a, b, arith_event(op));
            if (f.t != WB_LV_NIL)
                wb_lv_error(L, "attempt to call a %s value (metamethod '%s')", wb_lv_type_name(f.t), ev + 2);
        }
        {
            int badright = (a.t == WB_LV_INT || a.t == WB_LV_NUM);
            wb_lv_error(L, "attempt to perform %s on a %s value%s",
                        is_bitwise ? "bitwise operation" : "arithmetic",
                        wb_lv_type_name_of(badright ? b : a),
                        wb_lv_varinfo(L, badright ? 1 : 0));
        }
        return wb_lv_nil();
    }

    int ai = (a.t == WB_LV_INT), bi = (b.t == WB_LV_INT);

    /* bitwise operations are integer-only */
    switch (op) {
    case '&': case '|': case '~': case T_SHL: case T_SHR: {
        int ok1, ok2;
        int64_t x = to_int(L, a, &ok1), y = to_int(L, b, &ok2);
        if (!ok1 || !ok2) {
            wb_lv_error(L, "number%s has no integer representation (line %d)", int_rep_varinfo(L), L->curline);
            return wb_lv_nil();
        }
        int64_t r = 0;
        switch (op) {
        case '&': r = x & y; break;
        case '|': r = x | y; break;
        case '~': r = x ^ y; break;
        /* A shift of 64 or more in either direction is 0; negating the count
         * would overflow for math.mininteger (luaV_shiftl). */
        case T_SHL: r = (y >= 0) ? ((y < 64) ? (int64_t)((uint64_t)x << y) : 0)
                                 : ((y > -64) ? (int64_t)((uint64_t)x >> -y) : 0); break;
        case T_SHR: r = (y >= 0) ? ((y < 64) ? (int64_t)((uint64_t)x >> y) : 0)
                                 : ((y > -64) ? (int64_t)((uint64_t)x << -y) : 0); break;
        }
        return wb_lv_integer(r);
    }
    }

    if (ai && bi) {
        int64_t x = a.as.i, y = b.as.i, r = 0;
        switch (op) {
        case '+': r = (int64_t)((uint64_t)x + (uint64_t)y); break;
        case '-': r = (int64_t)((uint64_t)x - (uint64_t)y); break;
        case '*': r = (int64_t)((uint64_t)x * (uint64_t)y); break;
        case '/': return wb_lv_number((double)x / (double)y);
        case T_IDIV:
            if (y == 0) { wb_lv_error(L, "attempt to divide by zero (line %d)", L->curline); return wb_lv_nil(); }
            /* INT64_MIN / -1 overflows int64 and raises 0xC0000095 on Windows;
             * Lua wraps and answers INT64_MIN. Same for the % below. */
            if (y == -1) return wb_lv_integer((int64_t)(0u - (uint64_t)x));
            r = x / y;
            if ((x % y != 0) && ((x < 0) != (y < 0))) r--;
            return wb_lv_integer(r);
        case '%':
            if (y == 0) { wb_lv_error(L, "attempt to perform 'n%%0' (line %d)", L->curline); return wb_lv_nil(); }
            if (y == -1) return wb_lv_integer(0);
            r = x % y;
            if (r != 0 && ((r < 0) != (y < 0))) r += y;
            return wb_lv_integer(r);
        case '^': return wb_lv_number(pow((double)x, (double)y));
        }
        return wb_lv_integer(r);
    }

    double x = (ai) ? (double)a.as.i : a.as.n;
    double y = (bi) ? (double)b.as.i : b.as.n;
    switch (op) {
    case '+': return wb_lv_number(x + y);
    case '-': return wb_lv_number(x - y);
    case '*': return wb_lv_number(x * y);
    case '/': return wb_lv_number(x / y);
    case '^': return wb_lv_number(pow(x, y));
    case T_IDIV: {
        double r = floor(x / y);
        return wb_lv_number(r);
    }
    case '%': {
        /* Lua's luaV_modfloat: exact fmod, then correct the sign so the
         * result has the divisor's sign. The naive `x - floor(x/y)*y`
         * rounds twice and diverges from Lua by ~1 ulp. */
        double r = fmod(x, y);
        if (r != 0 && ((r < 0) != (y < 0))) r += y;
        return wb_lv_number(r);
    }
    }
    return wb_lv_nil();
}

/* Exact int64/double comparison, the way luaV_lessthan does it. Going through
 * double made math.maxinteger == math.maxinteger + 0.0 true (both round to
 * 2^63) where Lua says false, and mis-ordered values near 2^53. A float that is
 * not integral, or outside the int64 range, can only lose against an integer. */
static int int_flt_equal(int64_t i, double n) {
    if (!(n >= -9223372036854775808.0 && n < 9223372036854775808.0)) return 0;
    int64_t t = (int64_t)n;
    return (double)t == n && t == i;
}

static int int_lt_flt(int64_t i, double n) {
    if (isnan(n)) return 0;
    if (n >= 9223372036854775808.0) return 1;                 /* float above every int */
    if (n < -9223372036854775808.0) return 0;                 /* float below every int */
    double f = floor(n);
    int64_t t = (int64_t)f;
    return (n == f) ? (i < t) : (i <= t);
}

static int flt_lt_int(double n, int64_t i) {
    if (isnan(n)) return 0;
    if (n >= 9223372036854775808.0) return 0;
    if (n < -9223372036854775808.0) return 1;
    /* floor() is enough for both cases: for a non-integral n, n < i iff
     * floor(n) < i. */
    return (int64_t)floor(n) < i;
}

/* lvm.c's l_strcmp: strings compare with strcoll SEGMENT BY SEGMENT, so a
 * locale set through os.setlocale affects the order of string keys -- the suite
 * checks exactly that (strings.lua:436 sorts under a collate locale). Segments
 * are split at embedded NULs, which strcoll cannot see past. */
static int l_strcmp(const char *s1, size_t l1, const char *s2, size_t l2) {
    for (;;) {
        int temp = strcoll(s1, s2);
        if (temp != 0) return temp;
        size_t zl1 = strlen(s1), zl2 = strlen(s2);
        if (zl2 == l2) return (l1 == l2) ? 0 : 1;
        if (zl1 == l1) return -1;
        l1 -= zl1 + 1; l2 -= zl2 + 1;
        s1 += zl1 + 1; s2 += zl2 + 1;
    }
}

wb_lv_value wb_lv_compare(wb_lv *L, int op, wb_lv_value a, wb_lv_value b) {
    /* equality is defined across numeric types */
    if (op == T_EQ || op == T_NE) {
        int eq;
        if (a.t == WB_LV_INT && b.t == WB_LV_INT)      eq = (a.as.i == b.as.i);
        else if (a.t == WB_LV_INT && b.t == WB_LV_NUM) eq = int_flt_equal(a.as.i, b.as.n);
        else if (a.t == WB_LV_NUM && b.t == WB_LV_INT) eq = int_flt_equal(b.as.i, a.as.n);
        else if ((a.t == WB_LV_INT || a.t == WB_LV_NUM) && (b.t == WB_LV_INT || b.t == WB_LV_NUM)) {
            double x = (a.t == WB_LV_INT) ? (double)a.as.i : a.as.n;
            double y = (b.t == WB_LV_INT) ? (double)b.as.i : b.as.n;
            eq = (x == y);
        } else eq = wb_lv_equal(L, a, b);
        return wb_lv_bool(op == T_EQ ? eq : !eq);
    }

    /* ordering */
    if (a.t == WB_LV_STR && b.t == WB_LV_STR) {
        int c = l_strcmp(a.as.s, a.slen, b.as.s, b.slen);
        switch (op) {
        case '<': return wb_lv_bool(c < 0);
        case '>': return wb_lv_bool(c > 0);
        case T_LE: return wb_lv_bool(c <= 0);
        case T_GE: return wb_lv_bool(c >= 0);
        }
    }
    if (a.t == WB_LV_INT && b.t == WB_LV_INT) {
        /* integer pairs compare exactly; going through double made
         * minint < minint+1 false (both round to the same double) */
        int64_t x = a.as.i, y = b.as.i;
        switch (op) {
        case '<': return wb_lv_bool(x < y);
        case '>': return wb_lv_bool(x > y);
        case T_LE: return wb_lv_bool(x <= y);
        case T_GE: return wb_lv_bool(x >= y);
        }
    }
    if ((a.t == WB_LV_INT || a.t == WB_LV_NUM) && (b.t == WB_LV_INT || b.t == WB_LV_NUM)) {
        int lt, le, gt;
        int eq = 0;
        if (a.t == WB_LV_INT && b.t == WB_LV_NUM) {
            lt = int_lt_flt(a.as.i, b.as.n);
            eq = int_flt_equal(a.as.i, b.as.n);
            /* NaN makes every ordering false, so gt is NOT "not le"
             * (math.lua:275: not (0/0 > mininteger)). */
            gt = !lt && !eq && !isnan(b.as.n);
        } else if (a.t == WB_LV_NUM && b.t == WB_LV_INT) {
            lt = flt_lt_int(a.as.n, b.as.i);
            eq = int_flt_equal(b.as.i, a.as.n);
            gt = !lt && !eq && !isnan(a.as.n);
        } else {                       /* both floats; NaN makes all four false */
            lt = (a.as.n < b.as.n);
            eq = (a.as.n == b.as.n);
            gt = (a.as.n > b.as.n);
        }
        switch (op) {
        case '<': return wb_lv_bool(lt);
        case '>': return wb_lv_bool(gt);
        case T_LE: return wb_lv_bool(lt || eq);
        case T_GE: return wb_lv_bool(gt || eq);
        }
    }
    /* metamethods __lt / __le. `a > b` is `b < a`, `a >= b` is `b <= a`. */
    const char *ev = (op == '<' || op == '>') ? "__lt" : "__le";
    wb_lv_value x = a, y = b;
    if (op == '>' || op == T_GE) { x = b; y = a; }
    wb_lv_table *mx = wb_lv_getmetatable(L, x);
    wb_lv_table *my = wb_lv_getmetatable(L, y);
    wb_lv_value f = mx ? wb_lv_table_get(L, mx, wb_lv_str(ev)) : wb_lv_nil();
    if (f.t == WB_LV_NIL && my) f = wb_lv_table_get(L, my, wb_lv_str(ev));
    if (f.t == WB_LV_FUNCTION || f.t == WB_LV_CFUNCTION) {
        wb_lv_value r = call_meta_named(L, f, x, y, ev);
        return wb_lv_bool(wb_lv_truthy(r));
    }
    if (f.t != WB_LV_NIL)   /* present but not callable: name the handler */
        wb_lv_error(L, "attempt to call a %s value (metamethod '%s')",
                    wb_lv_type_name(f.t), ev + 2);
    /* Lua 5.4: __le may be derived from __lt as `not (b < a)`. */
    if (op == T_LE || op == T_GE) {
        wb_lv_value x2 = a, y2 = b;
        if (op == T_GE) { x2 = b; y2 = a; }
        wb_lv_table *mx2 = wb_lv_getmetatable(L, x2);
        wb_lv_table *my2 = wb_lv_getmetatable(L, y2);
        wb_lv_value f2 = mx2 ? wb_lv_table_get(L, mx2, wb_lv_str("__lt")) : wb_lv_nil();
        if (f2.t == WB_LV_NIL && my2) f2 = wb_lv_table_get(L, my2, wb_lv_str("__lt"));
        if (f2.t == WB_LV_FUNCTION || f2.t == WB_LV_CFUNCTION) {
            wb_lv_value r = call_meta_named(L, f2, x2, y2, "__lt");
            return wb_lv_bool(!wb_lv_truthy(r));
        }
    }
    if (a.t == b.t) {
        /* PUC compares the type NAMES: two tables whose __name differs are not
         * "two table values" but "table with My Type" */
        const char *na = wb_lv_type_name_of(a), *nb = wb_lv_type_name_of(b);
        if (na && nb && strcmp(na, nb))
            wb_lv_error(L, "attempt to compare %s with %s", na, nb);
        wb_lv_error(L, "attempt to compare two %s values", na);
    }
    /* No baked "(line N)": PUC puts the location in the prefix (Lua) or omits it
     * entirely (C, e.g. inside table.sort).  Let wb_lv_error's cur_fn rule decide. */
    wb_lv_error(L, "attempt to compare %s with %s",
                wb_lv_type_name(a.t), wb_lv_type_name(b.t));
    return wb_lv_nil();
}

/* `#` returns whatever __len gives, unchanged: a __len returning a string makes
 * `#t` that string (sort.lua checks #t == 'abc'). The numeric form used by the
 * table library is a separate question, so this returns the raw value. */
wb_lv_value wb_lv_len_value(wb_lv *L, wb_lv_value v) {
    if (v.t == WB_LV_STR) return wb_lv_integer((int64_t)v.slen);
    if (v.t == WB_LV_TABLE) {
        wb_lv_table *m = wb_lv_getmetatable(L, v);
        wb_lv_value f = m ? wb_lv_table_get(L, m, wb_lv_str("__len")) : wb_lv_nil();
        if (f.t == WB_LV_FUNCTION || f.t == WB_LV_CFUNCTION) {
            /* PUC passes a unary operand TWICE (luaT_callTMres(L, TM_LEN, rb, rb, ...)),
             * so `__len = function (x, y) ... end` sees two arguments
             * (events.lua's checkcap records both) */
            wb_lv_value two[2]; two[0] = v; two[1] = v;
            return wb_lv_call(L, f, two, 2);
        }
        return wb_lv_integer((int64_t)wb_lv_table_len(v.as.tab));
    }
    /* a type metatable's __len applies to any value (#3.45 with a number
     * metatable is events.lua:458) */
    {
        wb_lv_table *m = wb_lv_getmetatable(L, v);
        wb_lv_value f = m ? wb_lv_table_get(L, m, wb_lv_str("__len")) : wb_lv_nil();
        if (f.t == WB_LV_FUNCTION || f.t == WB_LV_CFUNCTION) {
            wb_lv_value two[2]; two[0] = v; two[1] = v;
            return wb_lv_call(L, f, two, 2);
        }
    }
    wb_lv_error(L, "attempt to get length of a %s value (line %d)", wb_lv_type_name(v.t), L->curline);
    return wb_lv_nil();
}

int wb_lv_len(wb_lv *L, wb_lv_value v, size_t *out) {
    if (v.t == WB_LV_STR) { *out = v.slen; return 1; }
    if (v.t == WB_LV_TABLE) {
        wb_lv_table *m = wb_lv_getmetatable(L, v);
        wb_lv_value f = m ? wb_lv_table_get(L, m, wb_lv_str("__len")) : wb_lv_nil();
        if (f.t == WB_LV_FUNCTION || f.t == WB_LV_CFUNCTION) {
            wb_lv_value two[2]; two[0] = v; two[1] = v;   /* unary: operand twice */
            wb_lv_value r = wb_lv_call(L, f, two, 2);
            *out = (size_t)wb_lv_tonumber(r, NULL);
            return 1;
        }
        *out = wb_lv_table_len(v.as.tab);
        return 1;
    }
    {   /* a type metatable's __len applies to any value */
        wb_lv_table *m = wb_lv_getmetatable(L, v);
        wb_lv_value f = m ? wb_lv_table_get(L, m, wb_lv_str("__len")) : wb_lv_nil();
        if (f.t == WB_LV_FUNCTION || f.t == WB_LV_CFUNCTION) {
            wb_lv_value two[2]; two[0] = v; two[1] = v;
            wb_lv_value r = wb_lv_call(L, f, two, 2);
            *out = (size_t)wb_lv_tonumber(r, NULL);
            return 1;
        }
    }
    wb_lv_error(L, "attempt to get length of a %s value (line %d)", wb_lv_type_name(v.t), L->curline);
    return 0;
}

wb_lv_value wb_lv_concat(wb_lv *L, wb_lv_value a, wb_lv_value b) {
    int an = (a.t == WB_LV_STR || a.t == WB_LV_INT || a.t == WB_LV_NUM);
    int bn = (b.t == WB_LV_STR || b.t == WB_LV_INT || b.t == WB_LV_NUM);
    if (an && bn) {
        size_t la, lb;
        const char *sa, *sb;
        if (a.t == WB_LV_STR) { sa = a.as.s; la = a.slen; }
        else { sa = wb_lv_tostring_intern(L, a); la = strlen(sa); }
        if (b.t == WB_LV_STR) { sb = b.as.s; lb = b.slen; }
        else { sb = wb_lv_tostring_intern(L, b); lb = strlen(sb); }
        /* A string longer than 2^31 bytes is refused before allocating:
         * heavy.lua doubles a string until it overflows, and letting malloc
         * try means minutes of swapping instead of an immediate error. */
        if (la + lb > (size_t)0x10000000u) {   /* 256 MB: the arena never reclaims */
            wb_lv_error(L, "string length overflow");
            return wb_lv_nil();
        }
        char *buf = (char *)malloc(la + lb + 1);
        if (!buf) { wb_lv_error(L, "out of memory"); return wb_lv_nil(); }
        memcpy(buf, sa, la); memcpy(buf + la, sb, lb); buf[la + lb] = 0;
        const char *r = wb_lv_intern(L, buf, la + lb);
        free(buf);
        return wb_lv_strl(r, la + lb);
    }
    wb_lv_table *ma = wb_lv_getmetatable(L, a);
    wb_lv_table *mb = wb_lv_getmetatable(L, b);
    wb_lv_value f = ma ? wb_lv_table_get(L, ma, wb_lv_str("__concat")) : wb_lv_nil();
    if (f.t == WB_LV_NIL && mb) f = wb_lv_table_get(L, mb, wb_lv_str("__concat"));
    if (f.t == WB_LV_FUNCTION || f.t == WB_LV_CFUNCTION)
        return call_meta_named(L, f, a, b, "__concat");
    wb_lv_error(L, "attempt to concatenate a %s value (line %d)",
                wb_lv_type_name(an ? b.t : a.t), L->curline);
    return wb_lv_nil();
}

/* ------------------------------------------------------------- indexing */

wb_lv_value wb_lv_index(wb_lv *L, wb_lv_value obj, wb_lv_value key) {
    for (int loop = 0; loop < 100; loop++) {
        if (obj.t == WB_LV_TABLE) {
            wb_lv_value v = wb_lv_table_get(L, obj.as.tab, key);
            if (v.t != WB_LV_NIL) return v;
            wb_lv_table *m = obj.as.tab->meta;
            if (!m) return wb_lv_nil();
            wb_lv_value h = wb_lv_table_get(L, m, wb_lv_str("__index"));
            if (h.t == WB_LV_NIL) return wb_lv_nil();
            if (h.t == WB_LV_FUNCTION || h.t == WB_LV_CFUNCTION) {
                return call_meta_named(L, h, obj, key, "__index");
            }
            obj = h;                     /* __index is a table: repeat */
            continue;
        }
        /* every type with a metatable -- including strings -- resolves __index */
        wb_lv_table *m = (obj.t == WB_LV_STR) ? L->string_meta : wb_lv_getmetatable(L, obj);
        if (m) {
            wb_lv_value h = wb_lv_table_get(L, m, wb_lv_str("__index"));
            if (h.t == WB_LV_TABLE) {
                wb_lv_value v = wb_lv_table_get(L, h.as.tab, key);
                if (v.t != WB_LV_NIL) return v;
            } else if (h.t == WB_LV_FUNCTION || h.t == WB_LV_CFUNCTION) {
                return call_meta_named(L, h, obj, key, "__index");
            }
        }
        /* A value WITH a metatable indexes to nil when __index has no such key
         * (a string has __index = the string library, so ('_ENV').x is nil and
         * the failure happens later, on the arithmetic -- errors.lua:26). Only a
         * value with no metatable at all is an index error. */
        if (m) return wb_lv_nil();
        if (L->pending_name && *L->pending_name)
            wb_lv_error(L, "attempt to index a %s value (%s '%s')", wb_lv_type_name(obj.t),
                        L->pending_what ? L->pending_what : "global", L->pending_name);
        wb_lv_error(L, "attempt to index a %s value%s", wb_lv_type_name(obj.t), wb_lv_varinfo(L, 0));
        return wb_lv_nil();
    }
    wb_lv_error(L, "'__index' chain too long; possible loop (line %d)", L->curline);
    return wb_lv_nil();
}

void wb_lv_setindex(wb_lv *L, wb_lv_value obj, wb_lv_value key, wb_lv_value v) {
    for (int loop = 0; loop < 100; loop++) {
        if (obj.t == WB_LV_TABLE) {
            wb_lv_table *m = obj.as.tab->meta;
            /* Lua fires __newindex only when the table does NOT already hold the
             * key; overwriting an existing entry is a raw set. Dispatching
             * unconditionally made a table that merely counts writes count every
             * assignment, including array updates (nextvar.lua:519). */
            if (m && wb_lv_table_get(L, obj.as.tab, key).t != WB_LV_NIL) m = NULL;
            if (m) {
                wb_lv_value h = wb_lv_table_get(L, m, wb_lv_str("__newindex"));
                if (h.t == WB_LV_FUNCTION || h.t == WB_LV_CFUNCTION) {
                    { wb_lv_value args[3]; args[0] = obj; args[1] = key; args[2] = v;
                      const char *sn = L->pending_name, *sw = L->pending_what;
                      L->pending_name = "newindex"; L->pending_what = "metamethod";
                      wb_lv_call(L, h, args, 3);
                      L->pending_name = sn; L->pending_what = sw; }
                    return;
                }
                if (h.t == WB_LV_TABLE) { obj = h; continue; }
            }
            wb_lv_table_set(L, obj.as.tab, key, v);
            return;
        }
        { const char *pn = L->pending_name;
          if (pn && *pn) wb_lv_error(L, "attempt to index a %s value (%s '%s')",
                                     wb_lv_type_name(obj.t), L->pending_what ? L->pending_what : "global", pn);
          else wb_lv_error(L, "attempt to index a %s value%s", wb_lv_type_name(obj.t), wb_lv_varinfo(L, 0)); }
        return;
    }
    /* a __newindex chain that comes back to itself: PUC stops at MAXTAGLOOP
     * and says so (events.lua:485) */
    wb_lv_error(L, "'__newindex' chain too long; possible loop (line %d)", L->curline);
}

/* ---------------------------------------------------------------- eval */

static wb_lv_value eval_impl(wb_lv *L, ex *e, env *en);
static wb_lv_value exec(wb_lv *L, ex *e, env *en, int *was_return);
static wb_lv_value exec(wb_lv *L, ex *e, env *en, int *was_return) {
    return wb_lv_exec(L, e, en, was_return);
}

static void fire_line_hook(wb_lv *L, int line);

static wb_lv_value eval(wb_lv *L, ex *e, env *en) {
    if (L->prof_on) L->prof.eval++;
    if (!e) return wb_lv_nil();
    if (L->eval_depth >= WB_LV_MAX_EVAL_DEPTH) {
        /* PUC reports a blown C stack simply as "stack overflow"; the parser
         * keeps "too many syntax levels" for genuinely nested source. */
        wb_lv_raise_stacker(L);
        return wb_lv_nil();
    }
    int save = L->curline;
    L->curline = e->line;
    /* EXPERIMENT (reverted, measured): firing a line event at every expression
     * node over-fires -- db.lua's gap tests want {1,3,4,3,4,5} and we produced
     * {1,2,3,2,5,4,5,6}. PUC's events follow the line table of its BYTECODE, which
     * does not correspond to AST nodes one-for-one. Statements only. */
    if (L->nframes > 0 && L->nframes <= 512) L->flines[L->nframes - 1] = (unsigned short)(e->line > 65535 ? 0 : e->line);
    L->eval_depth++;
    wb_lv_value r = eval_impl(L, e, en);
    L->eval_depth--;
    L->curline = save;
    return r;
}

/* call a function value. Results are copied into an arena buffer and left to
 * the caller; returns the result count. */
/* Fire debug.sethook (locals.lua:787 records "return <name>" for each return). */
static void fire_hook(wb_lv *L, int mask_bit, const char *name) {
    if (L->in_hook || L->hook_fn.t == WB_LV_NIL || !(L->hook_mask & mask_bit)) return;
    if (L->has_err) return;
    L->in_hook = 1; L->hook_active = 1;
        if (wb_lv_env_cached("WUA_HOOKDBG")) fprintf(stderr, "EV %s name=%s line=%d nf=%d\n",
            mask_bit == 1 ? "call" : "return", name ? name : "?",
            L->curline, L->nframes);
        wb_lv_value ev = wb_lv_strl(mask_bit == 1 ? "call" : "return", mask_bit == 1 ? 4 : 6);
        wb_lv_value *out = NULL;
        /* the hook's own frame is NAMED "hook": debug.getinfo(1).namewhat == "hook"
         * and the caller row of a traceback taken inside the hook reads "hook"
         * (db.lua:312-314). */
        wb_lv_call_value(L, L->hook_fn, &ev, 1, &out);
        L->in_hook = 0; L->hook_active = 0;
        (void)name;
}

/* A line hook fires once per line CHANGE, before the statement runs, with the
 * line as the second argument (PUC's luaD_hook "line"). */
static void fire_line_hook(wb_lv *L, int line) {
    if (wb_lv_env_cached("WUA_HOOKDBG")) fprintf(stderr, "HC line=%d last=%d cur=%d\n", line, L->hook_lastline, L->curline);
    if (L->in_hook || L->hook_fn.t == WB_LV_NIL || !(L->hook_mask & 4)) return;
    if (line <= 0 || line == L->hook_lastline) return;
    if (L->has_err) return;
    if (wb_lv_env_cached("WUA_LINEDBG")) fprintf(stderr, "EVL line=%d nf=%d\n", line, L->nframes);
    L->in_hook = 1;
    L->hook_lastline = line;
    L->hook_trig = L->nframes - 1;   /* the frame this line event is for */
    L->hook_line = line;
    wb_lv_value ev[2];
    ev[0] = wb_lv_str("line");
    ev[1] = wb_lv_integer(line);
    wb_lv_value *out = NULL;
    wb_lv_call_value(L, L->hook_fn, ev, 2, &out);
    L->in_hook = 0;
        L->hook_trig = -1; L->hook_line = 0;
    }

    /* The count hook fires every `hook_count` VM instructions with event "count",
     * INDEPENDENTLY of the mask (PUC: an empty mask + a count still fires -- db.lua:597).
     * No line/back-edge gating; the VM increments hook_ins per instruction. */
    static void fire_count_hook(wb_lv *L) {
        if (L->in_hook || L->hook_fn.t == WB_LV_NIL || L->has_err) return;
        L->in_hook = 1;
        wb_lv_value ev[2];
        ev[0] = wb_lv_str("count");
        ev[1] = wb_lv_integer(0);
        wb_lv_value *out = NULL;
        wb_lv_call_value(L, L->hook_fn, ev, 2, &out);
        L->in_hook = 0;
    }
    void wb_lv_fire_count_hook(wb_lv *L) { fire_count_hook(L); }


/* The register VM calls this when an instruction introduces a new line: debug.sethook
 * with "l" must fire from VM code too (it never did -- WUA_VM=1 + a line hook printed
 * nothing at all). Defined here because the hook machinery lives in this file. */
void wb_lv_fire_line_hook(wb_lv *L, int line) { fire_line_hook(L, line); }

/* The VM's FAST PATH calls wb_lv_bc_run directly, so a Lua->Lua call never reached
 * wb_lv_call_value and never fired a "call"/"return" hook: with `debug.sethook(f,"c")`
 * arm'd, the reference counts 3 call events for outer()/inner() and we counted 1 (only
 * the C call). db.lua:398 keeps a set of the functions it saw called. `hooking_fn` is
 * what getinfo(2,"f") answers with while the hook runs. */
void wb_lv_fire_call_hook(wb_lv *L, int bit, wb_lv_value fnv) {
    int set_callee;
    /* Calling the hook is itself a call, and it overwrites the pending name/kind that
     * the ENCLOSING call site had just recorded -- which is what names the frame that is
     * about to be pushed (getinfo(1) then said "g" for a frame that is "f"). Save and
     * restore them around the hook. */
    const char *save_nm = L->pending_name, *save_what = L->pending_what;
    /* ONLY a CALL event has a not-yet-pushed callee. Setting this for a RETURN event
     * made d_getinfo answer level 2 from hooking_fn (a callee with no frame) instead of
     * the returning frame, so getinfo(2).name was nil (locals.lua:788, db.lua:513). */
    set_callee = (bit == 1) && !L->in_hook;
    if (set_callee) { L->hooking_fn = fnv; L->hooking_call = 1; }
    fire_hook(L, bit, NULL);
    L->hook_tr_args = NULL; L->hook_tr_n = 0; L->hook_tr_is_call = 0;
    if (set_callee) L->hooking_call = 0;
    L->pending_name = save_nm; L->pending_what = save_what;
}
int wb_lv_call_value(wb_lv *L, wb_lv_value fn, wb_lv_value *args, int nargs, wb_lv_value **out) {
    *out = NULL;
    /* A native closure is a C function with a GC identity: unwrap it here so the
     * call takes the SAME C-frame path a bare C function always took. Anything
     * else (skipping the frame, or a second implementation) changed __close
     * semantics through coroutine.wrap and turned locals.lua red. */
    if (fn.t == WB_LV_FUNCTION && fn.as.fn && fn.as.fn->nat) {
        wb_lv_value cf;
        cf.t = WB_LV_CFUNCTION; cf.as.cf = wb_lv_cf_make(L, fn.as.fn->nat, fn.as.fn->nat_ud);
        fn = cf;
    }
    /* debug.sethook(f, "c"): a CALL event for every function, Lua or C. It had no caller
     * at all, so "c" was silently a no-op; coroutine.lua:351 expects the call of the body
     * and of coroutine.yield (a C function) in its 6-event trace. */
    /* Only the ORIGINAL call sets the callee: the hook's own invocation (and
     * anything it calls) runs with in_hook set and must not overwrite it, or
     * getinfo(2) inside the hook describes the hook again (measured: every call
     * event stored the hook closure as its own callee). */
    int set_callee = !L->in_hook;
    if (set_callee) { L->hooking_fn = fn; L->hooking_call = 1; }
    if (!L->in_hook) { int lua_fn = (fn.t == WB_LV_FUNCTION);
                int ntr_val = lua_fn ? fn.as.fn->nparams : nargs;
                L->hook_tr_args = args; L->hook_tr_n = ntr_val; L->hook_tr_is_call = 1;
                L->hook_tr_is_c = 0; L->hook_tr_nparams = lua_fn ? fn.as.fn->nparams : nargs; L->hook_tr_nargs = nargs; L->hook_tr_ftr = 1;
                if (!L->hook_active) { L->hook_tr_bak_args = args; L->hook_tr_bak_n = ntr_val; L->hook_tr_bak_is_call = 1; L->hook_tr_bak_ftr = 1; } }
            fire_hook(L, 1, NULL);
        if (!L->in_hook) { L->hook_tr_args = NULL; L->hook_tr_n = 0; L->hook_tr_is_call = 0; }
    if (set_callee) L->hooking_call = 0;
    if (fn.t == WB_LV_CFUNCTION) {
        wb_lv_value save_cf = L->cur_cf;   /* error messages name the C function */
        L->cur_cf = fn;
        /* C functions occupy a frame too: debug.getinfo(2) inside a __close
         * handler must report the caller as "pcall" (locals.lua:444). */
        int fi = L->nframes;
        if (fi > 0) L->flines[fi - 1] = (unsigned short)(L->curline > 0 ? L->curline : 0);
        if (fi < 512) {
            L->frames[fi] = NULL;
            L->cframes[fi] = 1;
            L->fnamed[fi] = L->pending_name ? 1 : 0;
            L->fnames[fi] = L->pending_name ? L->pending_name : "?";
            L->nframes = fi + 1;
        }
        const char *cname = L->pending_name;
        wb_lv_value r = fn.as.cf->f(L, args, nargs, fn.as.cf->ud);
        if (L->nframes > fi) L->nframes = fi;
        if (!L->has_err) {
            L->hook_tr_args = (r.t == WB_LV_MULTI && r.as.multi) ? r.as.multi->v : &r;
                                    L->hook_tr_n = (r.t == WB_LV_MULTI && r.as.multi) ? (int)r.as.multi->n
                                                 : (r.t != WB_LV_NIL ? 1 : 0);
                                    L->hook_tr_is_call = 0; L->hook_tr_is_c = 1; L->hook_tr_nparams = 0; L->hook_tr_nargs = nargs;
                                    L->hook_tr_ftr = (L->hook_tr_n > 0) ? nargs + 1 : 0;
                                    if (!L->hook_active) { L->hook_tr_bak_args = L->hook_tr_args; L->hook_tr_bak_n = L->hook_tr_n; L->hook_tr_bak_is_call = 0; L->hook_tr_bak_ftr = L->hook_tr_ftr; }
                                    if (wb_lv_env_cached("WUA_HOOKDBG")) { fprintf(stderr, "C-RET r.t=%d n=%d ftr=%d vals:", r.t, L->hook_tr_n, L->hook_tr_ftr); for(int z=0;z<L->hook_tr_n;z++) fprintf(stderr," %s", wb_lv_tostring(L->hook_tr_args[z])); fprintf(stderr,"\n"); }
                                    if (L->ret_fired) { L->ret_fired = 0; }
                                    else { fire_hook(L, 2, cname); L->ret_fired = 0; }
            L->hook_tr_args = NULL; L->hook_tr_n = 0; L->hook_tr_is_call = 0;
        }
        if (L->has_err) return 0;
        if (r.t == WB_LV_MULTI && r.as.multi) {
            int n = r.as.multi->n;
            if (n <= 0) return 0;
            wb_lv_value *res = WB_LV_ALLOCN(wb_lv_value, n, L);
            memcpy(res, r.as.multi->v, (size_t)n * sizeof(*res));
            *out = res; L->cur_cf = save_cf; return n;
        }
        wb_lv_value *res = WB_LV_ALLOCN(wb_lv_value, 1, L);
        res[0] = r;
        *out = res; L->cur_cf = save_cf; return 1;
    }
    if (fn.t == WB_LV_FUNCTION) {
        int base = L->sp;
        /* PUBLISH the callee as the running function. A body reached through this path
         * (the AST executor, hooks, C callbacks into Lua) ran with `cur_fn` still
         * pointing at its CALLER -- measured as `nupvals=0 nup=1 defline=0` while the
         * executing proto was db.lua:468, so GETUPVAL found no such upvalue and the VM
         * refused the instruction (docs/official-suite-gaps.md 425). */
        wb_lv_func *save_cur = L->cur_fn;
        L->cur_fn = fn.as.fn;
        int n = wb_lv_call_lua_results(L, fn.as.fn, args, nargs);
        L->cur_fn = save_cur;
        /* A bytecode callee already fired its own RETURN event from inside bc_run, with
         * the frame still active; firing again here doubled every Lua return event
         * (probe: foo's return appeared twice, ft=4 nt=3 then ft=4 nt=0). */
        if (!L->has_err && !(fn.as.fn && fn.as.fn->bc)) {
            L->hook_tr_args = L->stk + L->ret_base; L->hook_tr_n = (n > 0 ? n : 0); L->hook_tr_is_call = 0;
                        if (L->ret_fired) { L->ret_fired = 0; }
                        else {
                            int npar = (fn.as.fn ? fn.as.fn->nparams : 0);
                            L->hook_tr_is_c = 0; L->hook_tr_nparams = npar; L->hook_tr_nargs = npar;
                            L->hook_tr_ftr = (n > 0) ? L->ret_base : 0;
                            if (!L->hook_active) { L->hook_tr_bak_args = L->hook_tr_args; L->hook_tr_bak_n = n; L->hook_tr_bak_is_call = 0; L->hook_tr_bak_ftr = L->hook_tr_ftr; }
                            if (wb_lv_env_cached("WUA_HOOKDBG")) { fprintf(stderr, "AST-RET fn=%s n=%d ftr=%d ret_base=%d vals:", fn.as.fn?fn.as.fn->name:"?", n, L->hook_tr_ftr, L->ret_base); for(int z=0;z<n;z++) fprintf(stderr," %s", wb_lv_tostring(L->stk[L->ret_base+z])); fprintf(stderr,"\n"); }
                            fire_hook(L, 2, L->pending_name ? L->pending_name : fn.as.fn->name);
                        }
                        L->hook_tr_args = NULL; L->hook_tr_n = 0; L->ret_fired = 0;
        }
        if (L->has_err) { L->sp = base; return 0; }
        if (n <= 0) { L->sp = base; return 0; }
        wb_lv_value *res = WB_LV_ALLOCN(wb_lv_value, n, L);
        memcpy(res, L->stk + base, (size_t)n * sizeof(*res));
        L->sp = base;
        *out = res; return n;
    }
    /* __call metamethod -- unwrapped ITERATIVELY, the way PUC's luaD_pretailcall does
     * with its `retry:` loop. Recursing once per link meant a chain of __call tables
     * 10000 deep (calls.lua:171-200) overflowed the C stack even under a proper tail
     * call, because the chain is traversed BEFORE the tail call exists. */
    {
        int nchain = 0, cap = 8;
        wb_lv_value *selfs = (wb_lv_value *)malloc((size_t)cap * sizeof(*selfs));
        while (selfs) {
            wb_lv_table *m = wb_lv_getmetatable(L, fn);
            if (!m) break;
            wb_lv_value h = wb_lv_table_get(L, m, wb_lv_str("__call"));
            if (h.t == WB_LV_NIL) break;
            if (nchain == cap) {
                cap *= 2;
                wb_lv_value *ns = (wb_lv_value *)realloc(selfs, (size_t)cap * sizeof(*ns));
                if (!ns) break;
                selfs = ns;
            }
            selfs[nchain++] = fn;
            fn = h;
        }
        if (selfs && nchain > 0) {
            wb_lv_value *a2 = (wb_lv_value *)malloc((size_t)(nargs + nchain) * sizeof(*a2));
            if (!a2) { free(selfs); wb_lv_error(L, "out of memory"); return 0; }
            for (int i = 0; i < nchain; i++) a2[i] = selfs[nchain - 1 - i];
            if (nargs) memcpy(a2 + nchain, args, (size_t)nargs * sizeof(*a2));
            free(selfs);
            int r = wb_lv_call_value(L, fn, a2, nargs + nchain, out);
            free(a2);
            return r;
        }
        free(selfs);
    }
    if (wb_lv_env_cached("WUA_TRACE")) fprintf(stderr, "CALLNIL fn type=%d at %s:%d\n", (int)fn.t, L->chunkname ? L->chunkname : "?", L->curline);
    /* PUC names the variable when it can: "attempt to call a number value
     * (global 'bbbb')" -- errors.lua checks for the name */
    {
        const char *vn = L->pending_name;
        if (vn && *vn) {
            const char *kind = L->pending_what ? L->pending_what : "global";
            wb_lv_error(L, "attempt to call a %s value (%s '%s')", wb_lv_type_name(fn.t), kind, vn);
        }
        wb_lv_error(L, "attempt to call a %s value (line %d)", wb_lv_type_name(fn.t), L->curline);
    }
    return 0;
}

/* growable argument vector for calls */
static wb_lv_value *args_push(wb_lv_value *a, int *n, int *cap, wb_lv_value v) {
    if (*n >= *cap) {
        *cap = *cap ? *cap * 2 : 8;
        a = (wb_lv_value *)realloc(a, (size_t)(*cap) * sizeof(*a));
    }
    a[(*n)++] = v;
    return a;
}

wb_lv_value wb_lv_eval_multi(wb_lv *L, ex *e, env *en, wb_lv_value **out, int *nout) {
    *out = NULL; *nout = 0;
    if (!e) return wb_lv_nil();

    if (e->t == N_CALL || e->t == N_METHOD) {
        wb_lv_value callee;
        wb_lv_value *args = NULL; int na = 0, acap = 0;

        if (e->t == N_METHOD) {
            set_pending_from_node(L, en, e->e1->e1);   /* receiver's name wins */
            wb_lv_value self = eval(L, e->e1->e1, en);
            if (L->has_err) return wb_lv_nil();
            wb_lv_value key = (e->e1->e2 && e->e1->e2->t == N_STR)
                                  ? wb_lv_str(e->e1->e2->str) : wb_lv_nil();
            callee = wb_lv_index(L, self, key);
            if (L->has_err) { free(args); return wb_lv_nil(); }
            args = args_push(args, &na, &acap, self);      /* implicit self */
            for (int i = 0; i < e->nlist; i++) {
                if (i == e->nlist - 1) {
                    wb_lv_value *o2 = NULL; int n2 = 0;
                    wb_lv_eval_multi(L, e->list[i], en, &o2, &n2);
                    if (L->has_err) { free(args); return wb_lv_nil(); }
                    for (int k = 0; k < n2; k++) args = args_push(args, &na, &acap, o2[k]);
                } else {
                    wb_lv_value v = eval(L, e->list[i], en);
                    if (L->has_err) { free(args); return wb_lv_nil(); }
                    args = args_push(args, &na, &acap, v);
                }
            }
        } else {
            callee = eval(L, e->e1, en);
            if (L->has_err) { free(args); return wb_lv_nil(); }
            for (int i = 0; i < e->nlist; i++) {
                if (i == e->nlist - 1) {
                    /* the last argument expands to all of its values */
                    wb_lv_value *o2 = NULL; int n2 = 0;
                    wb_lv_eval_multi(L, e->list[i], en, &o2, &n2);
                    if (L->has_err) { free(args); return wb_lv_nil(); }
                    for (int k = 0; k < n2; k++) args = args_push(args, &na, &acap, o2[k]);
                } else {
                    wb_lv_value v = eval(L, e->list[i], en);
                    if (L->has_err) { free(args); return wb_lv_nil(); }
                    args = args_push(args, &na, &acap, v);
                }
            }
        }
        /* Record the callee's syntactic name so the frame can report it as
         * debug.getinfo(level).name ("namewhat" = how it was called). */
        if (callee.t == WB_LV_NIL && wb_lv_env_cached("WUA_TRACE")) {
            fprintf(stderr, "NILCALLEE at %s:%d nframes=%d kind=%d name=%s line=%d\n", L->chunkname?L->chunkname:"?", L->curline, L->nframes,
                    e->e1 ? (int)e->e1->t : -1, (e->e1 && e->e1->t == N_NAME && e->e1->name) ? e->e1->name : "?",
                    e->e1 ? e->e1->line : -1);
            for (env *q = en; q; q = q->parent)
                fprintf(stderr, "   env=%p envtbl=%p (G=%p) has_ENV=%d setmt=%d\n", (void*)q, (void*)q->envtbl, (void*)L->globals,
                        wb_lv_table_get(L, q->t, wb_lv_str("_ENV")).t == WB_LV_TABLE,
                        q->envtbl ? (int)wb_lv_table_get(L, q->envtbl, wb_lv_str("setmetatable")).t : -1);
        }
        const char *save_pn = L->pending_name;   /* nested calls restore it */
        const char *save_pw = L->pending_what;
        if (e->t == N_CALL) {
            if (e->e1 && e->e1->t == N_NAME) {
                L->pending_name = e->e1->name;
                /* a local shadows the global: db.lua:91 checks the distinction
                 * (this is the MESSAGE vocabulary -- the traceback's more precise
                 * local/upvalue split lives in fnamek, filled per frame) */
                const char *w = "global";
                for (env *q = en; q; q = q->parent)
                    if (wb_lv_table_get(L, q->t, wb_lv_str(e->e1->name)).t != WB_LV_NIL) { w = "local"; break; }
                L->pending_what = w;
            } else if (e->e1 && e->e1->t == N_INDEX && e->e1->e2 && e->e1->e2->t == N_STR) {
                L->pending_name = e->e1->e2->str;
                L->pending_what = "field";
            }
        } else if (e->e1 && e->e1->e2 && e->e1->e2->t == N_STR) {
            /* `a.b:m()` names the RECEIVER when indexing it fails: PUC says
             * "attempt to index a number value (field 'b')" (errors.lua) */
            L->pending_name = e->e1->e2->str;      /* method name */
            L->pending_what = "method";
        }
        int nr = wb_lv_call_value(L, callee, args, na, out);
        L->pending_name = save_pn;
        L->pending_what = save_pw;
        free(args);
        if (L->has_err) return wb_lv_nil();
        *nout = nr;
        return (nr > 0) ? (*out)[0] : wb_lv_nil();
    }

    if (e->t == N_VARARG) {
        *out = L->va; *nout = L->nva;
        return (L->nva > 0) ? L->va[0] : wb_lv_nil();
    }

    wb_lv_value v = eval(L, e, en);
    *nout = 1;
    /* Arena slot, NOT the value stack: stk_push may realloc L->stk and
     * invalidate a pointer into it. */
    wb_lv_value *slot = WB_LV_ALLOC(wb_lv_value, L);
    if (slot) *slot = v;
    *out = slot;
    return v;
}

/* Proper-tail-call: evaluate a call EXPRESSION's callee + arguments without
 * invoking it, and record them as a pending tail call (L->tail). Only used for
 * a single-value `return f(...)` in tail position; the enclosing frame's loop
 * in wb_lv_call_lua_results consumes it and reuses its own depth, so deep tail
 * recursion does not grow the C stack. N_METHOD prepends self, like a normal
 * method call. Returns 1 on success (L->tail set), 0 on error (L->has_err). */
static int wb_lv_eval_multi_tail(wb_lv *L, ex *e, env *en) {
    wb_lv_value callee;
    wb_lv_value *args = NULL; int na = 0, acap = 0;
    if (e->t == N_METHOD) {
        set_pending_from_node(L, en, e->e1->e1);
        wb_lv_value self = eval(L, e->e1->e1, en);
        if (L->has_err) return 0;
        wb_lv_value key = (e->e1->e2 && e->e1->e2->t == N_STR)
                              ? wb_lv_str(e->e1->e2->str) : wb_lv_nil();
        callee = wb_lv_index(L, self, key);
        if (L->has_err) { free(args); return 0; }
        args = args_push(args, &na, &acap, self);          /* implicit self */
        for (int i = 0; i < e->nlist; i++) {
            if (i == e->nlist - 1) {
                wb_lv_value *o2 = NULL; int n2 = 0;
                wb_lv_eval_multi(L, e->list[i], en, &o2, &n2);
                if (L->has_err) { free(args); return 0; }
                for (int k = 0; k < n2; k++) args = args_push(args, &na, &acap, o2[k]);
            } else {
                wb_lv_value v = eval(L, e->list[i], en);
                if (L->has_err) { free(args); return 0; }
                args = args_push(args, &na, &acap, v);
            }
        }
    } else {
        callee = eval(L, e->e1, en);
        if (L->has_err) { free(args); return 0; }
        for (int i = 0; i < e->nlist; i++) {
            if (i == e->nlist - 1) {
                wb_lv_value *o2 = NULL; int n2 = 0;
                wb_lv_eval_multi(L, e->list[i], en, &o2, &n2);
                if (L->has_err) { free(args); return 0; }
                for (int k = 0; k < n2; k++) args = args_push(args, &na, &acap, o2[k]);
            } else {
                wb_lv_value v = eval(L, e->list[i], en);
                if (L->has_err) { free(args); return 0; }
                args = args_push(args, &na, &acap, v);
            }
        }
    }
    /* Name the callee for "attempt to call a nil value": a tail call skipped
     * this, so the message borrowed the name from the enclosing call -- inside
     * pcall every error read "(global 'pcall')" and errors.lua:27 compared the
     * wrong text (measured: "local a={}; return a.bbbb(3)" reported pcall). */
    if (e->t == N_CALL) {
        if (e->e1 && e->e1->t == N_NAME) {
            L->pending_name = e->e1->name;
            const char *w = "global";
            for (env *q = en; q; q = q->parent)
                if (wb_lv_table_get(L, q->t, wb_lv_str(e->e1->name)).t != WB_LV_NIL) { w = "local"; break; }
            L->pending_what = w;
        } else if (e->e1 && e->e1->t == N_INDEX && e->e1->e2 && e->e1->e2->t == N_STR) {
            L->pending_name = e->e1->e2->str;
            L->pending_what = "field";
        }
    } else if (e->e1 && e->e1->e2 && e->e1->e2->t == N_STR) {
        L->pending_name = e->e1->e2->str;
        L->pending_what = "method";
    }
    L->curline = e->line;      /* the message must carry the CALL's line: a
                                * tail call reported ":0" otherwise */
    L->call_line = e->line;
    L->tail_fn = callee; L->tail_args = args; L->tail_n = na;
    L->tail_name = L->pending_name; L->tail_what = L->pending_what;
    L->tail = 1;
    return 1;
}

/* Record which declaration a name in this scope came from. Closures need it to
 * tell two activations of the same `local b` apart (item 122). */
static void note_decl(wb_lv *L, env *en, const char *nm, int decl) {
    if (!en || decl < 0) return;
    if (!en->decls) en->decls = wb_lv_table_new(L, 0, 4);
    if (!en->decls) return;
    wb_lv_table_set(L, en->decls, wb_lv_str(nm), wb_lv_integer(decl));
}
static wb_lv_value eval_impl(wb_lv *L, ex *e, env *en) {
    /* Line events are per LINE OF CODE, not per statement: PUC fires one when
     * execution reaches an instruction attributed to a new line, so a statement whose
     * expression continues on later lines reports those lines too, and a table
     * constructor reports each element's line (measured: `b={\n 1,\n 2}` gives
     * 2,3,4,5 there and 2,5 here before this). Each node already carries its line. */
    /* ...but CREATING a closure is not executing its body: the function node carries the
     * line of its closing `end`, and reporting it here added an event PUC never emits
     * (measured: db.lua's `local function foo()\nend` chunk traced 3,2,4,3,5,6,7 where
     * the reference gives 3,4,3,5,6,7). */
    /* PUC's attribution (docs item 369): for `x OP y` spread over lines the
     * reference never reports the STATEMENT's line -- the store carries the
     * expression's last token, the left operand carries the OPERATOR's line. So an
     * assignment whose value is a binary/logical op does not fire its own line here
     * (the N_BINOP arm fires the operator's), and the binop suppresses its left
     * operand's event. */
    int hook_skip = (L->hook_suppress > 0);
    if (!hook_skip && e && e->t == N_ASSIGN && e->nlist > 0 && e->keys) {
        ex *first = ((ex **)e->keys)[0];
        if (first && (first->t == N_BINOP || first->t == N_AND || first->t == N_OR)) hook_skip = 1;
    }
    if ((L->hook_mask & 4) && e && e->line > 0 && !L->in_hook && e->t != N_FUNC && !hook_skip) {
        if (wb_lv_env_cached("WUA_HOOKDBG")) fprintf(stderr, "EVNODE t=%d line=%d last=%d\n", (int)e->t, e->line, L->hook_lastline);
        fire_line_hook(L, e->line);
    }
    if (!e) return wb_lv_nil();
    switch (e->t) {
    case N_CALL: case N_METHOD: {
        /* a call used as a VALUE: take its first result. Statement position
         * goes through exec(), which discards it. */
        wb_lv_value *out = NULL; int no = 0;
        wb_lv_eval_multi(L, e, en, &out, &no);
        return (no > 0) ? out[0] : wb_lv_nil();
    }
    case N_NIL: return wb_lv_nil();
    case N_TRUE: return wb_lv_bool(1);
    case N_FALSE: return wb_lv_bool(0);
    case N_INT: return wb_lv_integer(e->i);
    case N_NUM: return wb_lv_number(e->num);
    case N_STR: return wb_lv_strl(e->str, e->slen);
    case N_NAME: {
        wb_lv_func *cf = L->cur_fn;
        if (cf && cf->upbox && e->i >= 0) {
            int ui = fn_upval_index(cf, (int)e->i);
            if (wb_lv_env_cached("WUA_PINDBG") && ui >= 0) fprintf(stderr, "READN %s decl=%d ui=%d pin=%p valt=%d\n", e->name, (int)e->i, ui, (void*)(cf->upbox?cf->upbox[ui]:NULL), (cf->upbox&&cf->upbox[ui])?cf->upbox[ui]->t:-1);
            if (ui >= 0 && cf->upbox[ui]) return *cf->upbox[ui];
        }
        return env_get(L, en, e->name);
    }
    case N_PAREN: {
        /* parenthesised: exactly one value */
        if (e->e1 && (e->e1->t == N_CALL || e->e1->t == N_METHOD || e->e1->t == N_VARARG)) {
            wb_lv_value *out = NULL; int n = 0;
            wb_lv_eval_multi(L, e->e1, en, &out, &n);
            return (n > 0) ? out[0] : wb_lv_nil();
        }
        return eval(L, e->e1, en);
    }
    case N_INDEX: {
        wb_lv_value obj = eval(L, e->e1, en);
        wb_lv_value key = eval(L, e->e2, en);
        /* an index error names the BASE, not the access: `t.x` with a nil t is
         * "(local 't')", `t.a.b` is "(field 'a')" (big.lua:47) */
        L->cur_left = e->e1; L->cur_env = en;
        if (L->has_err) return wb_lv_nil();
        {   /* the base's own name wins over whatever the last subexpression left
             * behind: `aaa.bbb:ddd(9)` says (field 'bbb'), not (upvalue 'aaa') */
            const char *spn = L->pending_name, *spw = L->pending_what;
            set_pending_from_node(L, en, e->e1);
            wb_lv_value r = wb_lv_index(L, obj, key);
            if (!L->has_err) { L->pending_name = spn; L->pending_what = spw; }
            return r;
        }
    }
    case N_AND: {
        wb_lv_value a = eval(L, e->e1, en);
        if (!wb_lv_truthy(a)) return a;
        return eval(L, e->e2, en);
    }
    case N_OR: {
        wb_lv_value a = eval(L, e->e1, en);
        if (wb_lv_truthy(a)) return a;
        return eval(L, e->e2, en);
    }
    case N_UNARY: {
        wb_lv_value v = eval(L, e->e1, en);
        L->cur_left = e->e1; L->cur_env = en;   /* varinfo names the operand */
        if (L->has_err) return wb_lv_nil();
        switch (e->op) {
        case T_NOT: return wb_lv_bool(!wb_lv_truthy(v));
        case '-':
            if (v.t == WB_LV_INT) return wb_lv_integer((int64_t)(0 - (uint64_t)v.as.i));
            if (v.t == WB_LV_NUM) return wb_lv_number(-v.as.n);
            {
                wb_lv_value cv;
                if (coerce_num(v, &cv)) {
                    if (cv.t == WB_LV_INT) return wb_lv_integer((int64_t)(0 - (uint64_t)cv.as.i));
                    return wb_lv_number(-cv.as.n);
                }
            }
            /* __unm */
            {
                wb_lv_table *m = wb_lv_getmetatable(L, v);
                if (m) {
                    wb_lv_value f = wb_lv_table_get(L, m, wb_lv_str("__unm"));
                    if (f.t == WB_LV_FUNCTION || f.t == WB_LV_CFUNCTION) return call_meta(L, f, v, v);
                }
            }
            wb_lv_error(L, "attempt to perform arithmetic on a %s value%s", wb_lv_type_name_of(v), wb_lv_varinfo(L, 0));
            return wb_lv_nil();
        case '~':
            if (v.t == WB_LV_INT) return wb_lv_integer(~v.as.i);
            if (v.t == WB_LV_NUM || v.t == WB_LV_STR) {
                int ok; int64_t x = to_int(L, v, &ok);
                if (ok) return wb_lv_integer(~x);
                if (v.t == WB_LV_NUM) {
                    wb_lv_error(L, "number%s has no integer representation (line %d)", int_rep_varinfo(L), L->curline);
                    return wb_lv_nil();
                }
            }
            {   /* __bnot on a non-number, then the error */
                wb_lv_table *m = wb_lv_getmetatable(L, v);
                wb_lv_value f = m ? wb_lv_table_get(L, m, wb_lv_str("__bnot")) : wb_lv_nil();
                if (f.t == WB_LV_FUNCTION || f.t == WB_LV_CFUNCTION) return call_meta(L, f, v, v);
            }
            wb_lv_error(L, "attempt to perform bitwise operation on a %s value%s (line %d)", wb_lv_type_name_of(v), wb_lv_varinfo(L, 0), L->curline);
            return wb_lv_nil();
        case '#':
            return wb_lv_len_value(L, v);
        }
        return wb_lv_nil();
    }
    case N_BINOP: {
        /* The left operand is loaded at INFIX time in the reference, so its
         * instructions carry the OPERATOR's line -- the event for it already fired
         * on entry, and firing again for the operand's own line is exactly the extra
         * event db.lua saw (item 369). */
        L->hook_suppress++;
        wb_lv_value a = eval(L, e->e1, en);
        L->hook_suppress--;
        if (L->has_err) return wb_lv_nil();
        wb_lv_value b = eval(L, e->e2, en);
        if (L->has_err) return wb_lv_nil();
        /* the operation itself carries the operator's line again, and the STORE that
         * follows it carries the expression's last token -- the right operand's line.
         * Both are separate events in the reference (item 369). */
        if ((L->hook_mask & 4) && !L->in_hook) {
            if (e->line > 0) fire_line_hook(L, e->line);
            if (e->e2 && e->e2->line > 0 && e->e2->line != e->line)
                fire_line_hook(L, e->e2->line);
        }
        L->cur_left = e->e1; L->cur_right = e->e2; L->cur_env = en;
        if (e->op == T_CONCAT) return wb_lv_concat(L, a, b);
        if (e->op == T_EQ || e->op == T_NE || e->op == '<' || e->op == '>' ||
            e->op == T_LE || e->op == T_GE)
            return wb_lv_compare(L, e->op, a, b);
        return wb_lv_arith(L, e->op, a, b);
    }
    case N_TABLE: {
        /* The constructor pre-sizes the array part (alen) so a hole like
         * {1,nil,3} reports 3 rather than parking the tail in the hash and
         * reporting 1 (see wb_lv_value.c). When the LAST field is a call/vararg
         * it expands to n values, so alen must be (positional fields before it)
         * + n, not the field count -- a bare `{...}` used to get alen 1 and
         * border 1. NOTE: table constructors are actually built by the bytecode
         * compiler (wb_lv_bc.c), not here; this AST path is a fallback. The
         * pre-sizing lives there. Non-expansion constructors fall through to
         * the original path below. */
        wb_lv_table *t = wb_lv_table_new(L, e->nlist, e->nlist);
        /* Positional (array-part) items are numbered 1,2,3,... in the order
         * they appear, INDEPENDENTLY of keyed fields: in Lua,
         * {spacing=6,'a','b','c'} and {'a','b','c',spacing=6} are the same
         * table. Numbering them by their index in the field list instead
         * would let each keyed field shift every later item up one slot. */
        int64_t pos = 0;
        for (int i = 0; i < e->nlist; i++) {
            if (e->keys[i]) {
                wb_lv_value k = eval(L, e->keys[i], en);
                wb_lv_value v = eval(L, e->list[i], en);
                if (L->has_err) return wb_lv_nil();
                wb_lv_table_set(L, t, k, v);
            } else if (i == e->nlist - 1 && (e->list[i]->t == N_CALL || e->list[i]->t == N_METHOD || e->list[i]->t == N_VARARG)) {
                /* the last field, if it is a call or vararg, expands to all
                 * of its values (Lua's table-constructor rule) */
                wb_lv_value *out = NULL; int n = 0;
                wb_lv_eval_multi(L, e->list[i], en, &out, &n);
                for (int j = 0; j < n; j++) {
                    wb_lv_value k; k.t = WB_LV_INT; k.as.i = ++pos;
                    wb_lv_table_set(L, t, k, out[j]);
                }
            } else {
                wb_lv_value v = eval(L, e->list[i], en);
                if (L->has_err) return wb_lv_nil();
                wb_lv_value k; k.t = WB_LV_INT; k.as.i = ++pos;
                wb_lv_table_set(L, t, k, v);
            }
        }
        wb_lv_value r; r.t = WB_LV_TABLE; r.as.tab = t;
        return r;
    }
    case N_FUNC: {
        wb_lv_func *fn = WB_LV_ALLOC(wb_lv_func, L);
        if (!fn) { wb_lv_error(L, "out of memory"); return wb_lv_nil(); }
        fn->defline = e->line;
        fn->endline = e->endline;
        fn->isvararg = e->op;            /* the parser's "has ..." flag */
        fn->activelines = e->activelines; fn->nactivelines = e->nactivelines;
        if (!e->activelines) { fn->activelines = NULL; fn->nactivelines = 0; }

        fn->src = L->chunkname;
        /* A closure created inside a scope whose tables are refilled per
         * iteration must capture THIS iteration's values: snapshot the chain
         * (closure.lua:189 `a[i] = function () i = x+1; return x end` inside a
         * repeat). Only the scopes up to the reused one are copied. */
        env *def = en;
        {
            env *snap = NULL;
            for (env *c = en; c; c = c->parent) {
                if (c->reused) { snap = c; break; }
            }
            if (snap) {
                env *tail = snap->parent;          /* shared above the loop body */
                env *build = tail;
                env *chain[64]; int nch = 0;
                for (env *c = en; c && nch < 64; c = c->parent) {
                    chain[nch++] = c;
                    if (c == snap) break;
                }
                for (int i = nch - 1; i >= 0; i--) {
                    env *cp = new_env(L, build);
                    if (!cp) break;
                    cp->consts = chain[i]->consts;
                    cp->custom_env = chain[i]->custom_env;
                    cp->envtbl = chain[i]->envtbl;
                    /* A snapshot neither aliases the owner's box ARRAY (the owner
                     * reallocs it as boxes are added, so the alias dangled and
                     * corrupted unrelated locals) nor keeps the presence marker:
                     * each boxed name is MATERIALISED at its value. The closure's
                     * own accesses go through its positional upbox anyway. */
                    wb_lv_table *src = chain[i]->t;
                    for (size_t k = 0; k < src->cap; k++) {
                        if (!src->e[k].used || src->e[k].dead) continue;
                        wb_lv_value v = src->e[k].v;
                        if (v.t == WB_LV_TABLE && v.as.tab == L->nil_local &&
                            src->e[k].k.t == WB_LV_STR && src->e[k].k.as.s) {
                            int bi = env_boxidx(L, chain[i], src->e[k].k.as.s);
                            if (bi >= 0 && bi < chain[i]->nbox) v = *chain[i]->boxv[bi];
                        }
                        wb_lv_table_set(L, cp->t, src->e[k].k, v);
                    }
                    env_pop(L);                    /* it only lives in the chain */
                    build = cp;
                }
                if (build) def = build;
            }
        }
        fn->body = e->e1; fn->name = e->name; fn->defining = def;
        if (getenv("WUA_CODBG")) fprintf(stderr, "FUNC node=%p fn=%p def=%p\n", (void *)e, (void *)fn, (void *)def);
        fn->upname = e->upname; fn->nup = e->nup; fn->updecl = e->updecl;
        fn->chunkroot = L->pool;   /* one identity space per chunk */
        fn->nparams = e->nlist;
        fn->parammask = (unsigned)e->pmask;
        fn->pdecl = e->pdecl;
        if (fn->nup > 0 && e->upname) {
            fn->upboxenv = (env **)WB_LV_ALLOCN(env *, (size_t)fn->nup, L);
            fn->upboxidx = (int *)WB_LV_ALLOCN(int, (size_t)fn->nup, L);
            fn->upbox = (wb_lv_value **)WB_LV_ALLOCN(wb_lv_value *, (size_t)fn->nup, L);
            fn->nupbox = fn->upbox ? fn->nup : 0;
            for (int ui = 0; fn->upbox && ui < fn->nup; ui++) {
                const char *un = e->upname[ui];
                if (!un || !strcmp(un, "_ENV")) continue;
                int decl = e->updecl ? e->updecl[ui] : -1;
                for (env *c2 = en; c2; c2 = c2->parent) {
                    int hit = 0;
                    if (decl >= 0 && c2->decls) {
                        wb_lv_value d2 = wb_lv_table_get(L, c2->decls, wb_lv_str(un));
                        hit = (d2.t == WB_LV_INT && (int)d2.as.i == decl);
                    } else if (decl < 0) {
                        int bi2 = env_boxidx(L, c2, un);
                        wb_lv_value v2 = wb_lv_table_get(L, c2->t, wb_lv_str(un));
                        hit = (bi2 >= 0) || v2.t != WB_LV_NIL;
                    }
                    /* decl >= 0 and no decls entry: NOT this scope. The old
                     * fallback tested the presence marker and matched almost any
                     * nil-valued table, so the pin landed on the wrong ev. */
                    int bidx2 = env_boxidx(L, c2, un);
                    if (wb_lv_env_cached("WUA_PINDBG")) {
                        wb_lv_value d3 = c2->decls ? wb_lv_table_get(L, c2->decls, wb_lv_str(un)) : wb_lv_nil();
                        fprintf(stderr, "PIN up=%s decl=%d env=%p declsGot=%d hit=%d bidx=%d cm=%p\n",
                                un, decl, (void*)c2, (d3.t==WB_LV_INT)?(int)d3.as.i:-99, hit, bidx2, (void*)c2->cellmap);
                    }
                    if (!hit) continue;
                    wb_lv_value *bx2 = (bidx2 >= 0) ? c2->boxv[bidx2] : env_box_get(L, c2, un, &bidx2);
                    if (bx2) { fn->upboxenv[ui] = c2; fn->upboxidx[ui] = bidx2; fn->upbox[ui] = bx2; }
                    break;
                }
            }
        }
        fn->params = e->names;
        fn->varargs = NULL; fn->nvarargs = 0;
        fn->bc = NULL;
        fn->upvals = NULL; fn->nupvals = 0;
        /* Hybrid execution: a function whose body compiles runs on the register
         * VM even when the CHUNK around it does not. Chunks are all-or-nothing,
         * which is why the official suite files never used the VM; a leaf
         * function that captures nothing and has no varargs can always be
         * compiled, and the AST keeps everything else. Anything the compiler
         * refuses leaves fn->bc NULL and the AST runs it. */
        /* WUA_VM_FUNCS, not WUA_VM: measured 1.98x on sort.lua but constructs.lua
         * went from 122 s to >280 s, so per-function compilation is opt-in until
         * that regression is explained (docs/official-suite-gaps.md item 230). */
        if (wb_lv_env_cached("WUA_VM_FUNCS") && e->nup == 0 && !e->op) {
            /* Compile ONCE per function body, not once per closure: constructs.lua
             * creates closures in loops, and compiling on every creation turned a
             * 122 s file into one that did not finish in 290 s. */
            if (e->bcstate == 0) {
                bc_proto *p = NULL;
                e->bcstate = wb_lv_bc_compile(L, e->e1, e->names, e->nlist,
                                              e->name ? e->name : "?", e->op & 1, &p) && p ? 1 : 2;
                e->bcp = (e->bcstate == 1) ? p : NULL;
            }
            if (e->bcstate == 1) fn->bc = e->bcp;
        }
        wb_lv_value r; r.t = WB_LV_FUNCTION; r.as.fn = fn;
        return r;
    }
    case N_VARARG:
        /* `...` in a position that wants ONE value takes its first argument:
         * t[...] as an index, f(..., 1), `local x = ...`. Without this case the
         * default branch called exec() -> eval() again and the depth guard fired
         * with "expression nested too deeply" for `t[...]` (vararg.lua:48). */
        if (L->nva <= 0) return wb_lv_nil();
        return L->va[0];
    default:
        /* statements and calls reach here only when used as expressions */
        return exec(L, e, en, &(int){0});
    }
}

/* ------------------------------------------------------- function calls */

/* Run a Lua function body. Results are PUSHED onto the value stack (the
 * caller reads L->stk[base..sp) and rewinds); returns the result count.
 *
 * Proper tail calls: a single-value `return f(...)` in this frame records a
 * pending tail call (L->tail) instead of recursing, and the loop below runs
 * the callee IN THE SAME frame -- same depth, same C frame -- so deep tail
 * recursion never grows the stack. Non-tail calls still recurse normally. */
static int call_lua_results_impl(wb_lv *L, wb_lv_func *fn, wb_lv_value *args, int nargs);

/* While a LUA function's body runs, no C function is "current": cur_cf names the C
 * function whose body is executing, and it tells a traceback that a call came from
 * C (where there is no call-site name). A stale value made every Lua-to-Lua call
 * look like a call from C. */
static int call_lua_results_inner(wb_lv *L, wb_lv_func *fn, wb_lv_value *args, int nargs) {
    /* a closure compiled to bytecode runs on the register VM; everything else
     * runs on the AST, which is the oracle (docs/perf-research.md) */
    if (fn->nat) {              /* a native closure reached without wb_lv_call_value */
        wb_lv_value save_cf = L->cur_cf;
        wb_lv_value r = fn->nat(L, args, nargs, fn->nat_ud);
        L->cur_cf = save_cf;
        if (L->has_err) return 0;
        if (r.t == WB_LV_MULTI && r.as.multi) {
            int n = r.as.multi->n;
            for (int i = 0; i < n; i++) stk_push(L, r.as.multi->v[i]);
            return n;
        }
        stk_push(L, r);
        return 1;
    }
    if (fn->bc) {
        /* the VM needs to know WHICH closure is running: upvalues live on it */
        wb_lv_func *save_self = L->cur_fn;
        L->cur_fn = fn;
        wb_lv_value r = wb_lv_bc_run(L, fn->bc, args, nargs);
        L->cur_fn = save_self;
        if (L->has_err) return 0;
        /* `return ...` and `return a, b` hand back several values: the VM
         * represent them as one MULTI, and the caller must see them expanded
         * (print(...) used to receive the MULTI object itself). */
        if (r.t == WB_LV_MULTI && r.as.multi) {
            int n = r.as.multi->n;
            for (int i = 0; i < n; i++) stk_push(L, r.as.multi->v[i]);
            return n;
        }
        stk_push(L, r);
        return 1;
    }
    wb_lv_value save = L->cur_cf;
    L->cur_cf = wb_lv_nil();
    /* call_lua_results_impl names a CHUNK's frames with the chunk's own source
     * (`load(src, "")` gives the empty name) and does not put it back, so every
     * error AFTER a call through here lost its file. The AST entry point
     * (wb_lv_call_lua_results) already saves and restores; this path is the VM's. */
    const char *save_chunk = L->chunkname;
    int save_line = L->curline;
    int r = call_lua_results_impl(L, fn, args, nargs);
    L->chunkname = save_chunk;
    L->curline = save_line;
    L->cur_cf = save;
    return r;
}

int wb_lv_call_lua_results(wb_lv *L, wb_lv_func *fn, wb_lv_value *args, int nargs) {
    wb_lv_func *save = L->cur_fn;
    /* A chunk runs with its OWN name and a fresh line counter: without this an
     * error inside `load(s)` is reported against the caller's chunk and line
     * (locals.lua's embedded chunks were reported at the outer file's line
     * numbers). Every statement re-sets curline, so the restore only matters
     * for the return path. */
    const char *save_chunk = L->chunkname;
    int save_line = L->curline;
    L->call_line = L->curline;          /* the call site, before the defline reset */
    if (fn->src) { L->chunkname = fn->src; L->curline = fn->defline; }
    int save_ll = L->hook_lastline;
    /* a new function starts un-traced -- but NOT while a hook is running: the
     * hook is itself a Lua function, and resetting on its entry/exit made the
     * next traced line fire twice (db.lua's trace comparisons) */
    if (!L->in_hook) L->hook_lastline = -1;
    int save_br = L->body_returned;
    int r = call_lua_results_inner(L, fn, args, nargs);
    int body_ret = L->body_returned;
    L->body_returned = save_br;
    /* the implicit return is attributed to the function's last line (PUC's
     * RETURN instruction); the line hook sees it before the call returns.
     * ONLY for an implicit return: a body ending in `return 20` already reported
     * that line, and the extra event made a 6-event trace 7 long (coroutine.lua). */
    /* NOT for a CHUNK: the reference's main chunk never reports its end line, and
     * firing it added a phantom event whenever the source ended with a newline
     * (measured: `local b={10}\na=b[1]+b[1]\nb=4\n` traced 4,1,3,4,3,4,5,6 against the
     * reference's 4,1,3,4,3,4,5 -- db.lua's "large gaps" chunk ends with a blank line). */
    /* A function, not a chunk: `chunkroot` is set for EVERY closure parsed from a
     * chunk (it is how upvalues are resolved), so it cannot tell them apart -- but a
     * real function always has a `linedefined` >= 1 while a chunk's is 0/-1. */
    if (!L->has_err && !body_ret && fn->endline > 0 && (L->hook_mask & 4) && fn->defline > 0) {
        const char *kc = L->chunkname;
        if (fn->src) L->chunkname = fn->src;
        fire_line_hook(L, fn->endline);
        L->chunkname = kc;
    }
    L->cur_fn = save;
    L->chunkname = save_chunk;
    L->hook_lastline = save_ll;
    /* The caller's line comes back with the caller's frame: a C function called
     * right after a Lua call must report the CALLER's line, and leaving the
     * callee's defline in place is what made `assert(testerr(...))` report the
     * line where testerr is DEFINED instead of the assert line (files.lua's
     * failures were attributed to line 15, testerr's own `local function`). */
    L->curline = save_line;
    /* curline is NOT restored: the line hook compares against it, and putting
     * the caller's line back makes its next statement fire a duplicate event */
    (void)save_line;
    return r;
}

static int call_lua_results_impl(wb_lv *L, wb_lv_func *fn, wb_lv_value *args, int nargs) { if (L->prof_on) L->prof.call++;
    if (L->depth >= WB_LV_MAX_CALL) {
        wb_lv_raise_stacker(L);
        return 0;
    }
    L->depth++;

    wb_lv_value *save_va = L->va; int save_nva = L->nva;
    int base = L->sp;
    int n = 0;
    wb_lv_value *pending = NULL;       /* malloc'd tail args, freed once bound */

    int frame_base = L->nframes;
    int call_line = L->curline;      /* the CALL SITE's line: PUC tracks the last
                                      * reported line per frame, so returning here
                                      * is not a line change */
    for (;;) {
        L->cur_fn = fn;            /* debug.getinfo / traceback see the real frame */
        /* also covers the TAIL-CALL path, which enters here directly: a chunk
         * runs with its own name and line counter */
        if (fn->src && fn->name && strcmp(fn->name, "=chunk") == 0)
            L->chunkname = fn->src;
        /* Frame stack for debug.getinfo(level): a tail call reuses the frame, so
         * drop the previous entry before pushing this one. */
        int was_tail = L->tail_push;                 /* the elided row stays */
        if (wb_lv_env_cached("WUA_P2")) fprintf(stderr, "LOOPTOP fn=%s was_tail=%d nf=%d base=%d curline=%d\n", fn->name?fn->name:"?", was_tail, L->nframes, frame_base, L->curline);
        L->tail_push = 0;
        if (!was_tail && L->nframes > frame_base) L->nframes--;
        if (L->nframes < 512) {
            L->cframes[L->nframes] = 0;
            L->frames[L->nframes] = fn;
            /* A call made FROM C (xpcall's protected call, a coroutine body, a
             * metamethod run by the VM) has no call-site name: PUC then says
             * "in function <where it was defined>", not the stale name of
             * whatever expression called the C function. */
            /* the CALLER's frame tells us whether this call came from C */
            int from_c = (L->nframes > 0 && L->cframes[L->nframes - 1]);
            const char *pn = from_c ? NULL : L->pending_name;
            /* the traceback vocabulary is precise even where the message one is
             * not: a name in the running function's own frame is a local, one
             * declared above it is an upvalue */
            const char *pk = from_c ? NULL : L->pending_what;
            if (pk && pn && (!strcmp(pk, "local") || !strcmp(pk, "global")))
                pk = wb_lv_name_kind(L, (env *)L->cur_env, pn);
            /* A tail callee has NO call-site name in PUC (getinfo's namewhat is
             * empty): its row prints the definition form, not a name. */
            if (was_tail) { pn = NULL; pk = NULL; }
            /* the caller's row must show the line it is CALLING from */
            if (wb_lv_env_cached("WUA_P2")) fprintf(stderr, "  push fn=%s nf-1=%d curline=%d fl_prev=%d was_tail=%d\n", fn->name?fn->name:"?", L->nframes-1, L->curline, L->nframes>0?(int)L->flines[L->nframes-1]:-1, was_tail);
            /* an elided (tail-call) row keeps its 0: the marker depends on it */
            /* The caller's row shows the line it is CALLING from (coroutine.lua:361:
             * `debug.getinfo(2).currentline == debug.getinfo(goo).linedefined`).
             * The old guard also required the slot to be non-zero, so a caller whose
             * line had been cleared kept 0 and getinfo fell back to the CALLEE's
             * current line -- measured 2 where the reference says 7. Elision is
             * already covered by was_tail. */
            if (L->nframes > 0 && !was_tail && L->flines[L->nframes - 1] != 0)
                L->flines[L->nframes - 1] = (unsigned short)(L->call_line > 0 ? L->call_line : 0);
            L->fnamed[L->nframes] = pn ? 1 : 0;
            L->fnames[L->nframes] = pn ? pn : fn->name;
            L->fwhats[L->nframes] = pn ? L->pending_what : NULL;
            L->fnamek[L->nframes] = pn ? pk : NULL;
            L->fchunks[L->nframes] = L->chunkname;
            L->flines[L->nframes] = (unsigned short)(L->call_line > 0 ? L->call_line : L->curline);
            if (L->nframes < 512) L->ftops[L->nframes] = 0;   /* AST frames have no register callee */
            L->nframes++;
            /* a NEW frame's first instruction is always a line event: PUC's
             * traceexec is per frame, while one global last-line could swallow
             * the first line of a chunk that happens to start on the line the
             * previous frame ended on (db.lua's harness calls test() in a loop). */
            if ((L->hook_mask & 4) && !L->in_hook) L->hook_lastline = -1;   /* not while the hook itself runs */
        }
        env *e = new_env(L, fn->defining);
        if (L->nframes > 0 && L->nframes <= 512) L->fenvs[L->nframes - 1] = e;
        if (e) e->fnid = fn;              /* this frame's scopes belong to `fn` */
        if (!e) {
            free(pending);
            L->va = save_va; L->nva = save_nva; L->depth--; L->nframes = frame_base;
            wb_lv_error(L, "out of memory"); return 0;
        }
        /* Lua 5.4 gives every function an _ENV upvalue, captured at creation.
         * Modelling it as a scope entry makes `_ENV = nil` at the top of a module
         * detach only that module's chunk (as a plain global it deleted _ENV for
         * the whole program -- tracegc.lua). The entry must mirror the CLOSURE's
         * captured _ENV, not the real globals: a function defined inside
         * `do local _ENV = mt` writes its unresolved names to mt (locals.lua:166). */
        { wb_lv_value gv; gv.t = WB_LV_TABLE; gv.as.tab = L->globals;
          /* load(s, nil, nil, env): the chunk's _ENV IS that table, so
           * `_ENV == env` holds and writes land in env */
          if (fn->defining && fn->defining->custom_env) {
              /* load(s, nil, nil, 123) wraps a non-table _ENV in a scope that
               * carries it as the _ENV entry; a table env carries nothing and
               * IS the table (calls.lua:359) */
              wb_lv_value r = wb_lv_table_get(L, fn->defining->t, wb_lv_str("_ENV"));
              if (r.t == WB_LV_TABLE && r.as.tab == L->nil_local) gv = wb_lv_nil();  /* explicit nil env */
              else if (r.t != WB_LV_NIL) gv = r;
              else gv.as.tab = fn->defining->t;                                      /* a table env IS the table */
          }
          else for (env *c = fn->defining; c; c = c->parent) {
              wb_lv_value r = wb_lv_table_get(L, c->t, wb_lv_str("_ENV"));
              /* _ENV may be ANY value (calls.lua:359 loads a chunk with 123):
               * keep it as-is and only treat a table as the lookup table */
              if (r.t != WB_LV_NIL && r.as.tab != L->nil_local) { gv = r; break; }
          }
          wb_lv_table_set(L, e->t, wb_lv_str("_ENV"), gv);
          e->envtbl = (gv.t == WB_LV_TABLE) ? gv.as.tab : NULL; }
        /* a captured PARAMETER needs a box too, created at install time so the
         * closure and the frame share it (closure.lua's f(x)) */
        for (int i = 0; i < fn->nparams; i++) {
            if (fn->pdecl) note_decl(L, e, fn->params[i], fn->pdecl[i]);
            if (i < 32 && (fn->parammask & (1u << i))) env_box_new(L, e, fn->params[i]);
            env_ord_add(L, e, fn->params[i]);
            env_set(L, e, fn->params[i], (i < nargs) ? args[i] : wb_lv_nil());
        }

        /* varargs: everything past the named parameters */
        int nva = (nargs > fn->nparams) ? nargs - fn->nparams : 0;   /* see getlocal: a
                                         * NON-vararg frame's extras are not varargs,
                                         * but the count itself is load-bearing for
                                         * calls/vararg/files -- gate the VIEW, not this */
        wb_lv_value *va = NULL;
        if (nva > 0) {
            va = WB_LV_ALLOCN(wb_lv_value, nva, L);
            memcpy(va, args + fn->nparams, (size_t)nva * sizeof(*va));
        }
        free(pending); pending = NULL;       /* this frame copied what it needed */
        L->va = va; L->nva = nva;
        if (L->nframes > 0) {            /* this frame's list, for debug.get[set]local */
            L->fvas[L->nframes - 1] = fn->isvararg ? va : NULL;
            L->fvan[L->nframes - 1] = fn->isvararg ? nva : 0;
        }

        int wr = 0;
        if (fn->body && fn->body->t == N_BLOCK) exec(L, fn->body, e, &wr);
        L->body_returned = wr;   /* an explicit `return` already reported its line */

        if (L->has_err) {
            env_pop(L);
            L->tail = 0; free(L->tail_args); L->tail_args = NULL;
            L->va = save_va; L->nva = save_nva; L->depth--; L->nframes = frame_base;
            return 0;
        }

        if (L->tail) {
            wb_lv_value tfn = L->tail_fn;
            wb_lv_value *ta = L->tail_args; int tn = L->tail_n;
            L->tail = 0; L->tail_args = NULL;
            env_pop(L);       /* this frame's scope is done; reuse its depth */
            /* a chain of __call metamethods is resolved HERE, iteratively: going
             * through wb_lv_call_value recursed 100 frames per tail call and
             * blew the stack on calls.lua's 10k-deep chain */
            while (tfn.t != WB_LV_FUNCTION && tfn.t != WB_LV_CFUNCTION) {
                wb_lv_table *m = wb_lv_getmetatable(L, tfn);
                wb_lv_value h = m ? wb_lv_table_get(L, m, wb_lv_str("__call")) : wb_lv_nil();
                if (h.t == WB_LV_NIL) break;
                wb_lv_value *na2 = (wb_lv_value *)malloc((size_t)(tn + 1) * sizeof(*na2));
                if (!na2) { free(ta); wb_lv_error(L, "out of memory"); break; }
                na2[0] = tfn;
                if (tn) memcpy(na2 + 1, ta, (size_t)tn * sizeof(*na2));
                free(ta); ta = na2; tn++;
                tfn = h;
            }
            if (tfn.t == WB_LV_FUNCTION && tfn.as.fn->bc) {
                /* A BYTECODE callee cannot be adopted by this flat AST frame -- it has no
                 * AST body (fn->body is NULL), so `return f()` ran nothing and handed
                 * back NO values. Run it on the VM and return its results like the C
                 * case below (calls.lua's fat, called from a load()ed chunk, went nil). */
                wb_lv_func *save_self = L->cur_fn;
                L->cur_fn = tfn.as.fn;
                wb_lv_value rv = wb_lv_bc_run(L, tfn.as.fn->bc, ta, tn);
                L->cur_fn = save_self;
                free(ta);
                if (L->has_err) {
                    L->va = save_va; L->nva = save_nva; L->depth--; L->nframes = frame_base;
                    return 0;
                }
                if (rv.t == WB_LV_MULTI && rv.as.multi) {
                    int m = rv.as.multi->n;
                    for (int i = 0; i < m; i++) stk_push(L, rv.as.multi->v[i]);
                    n = m;
                } else { stk_push(L, rv); n = 1; }
                L->va = save_va; L->nva = save_nva; L->depth--; L->nframes = frame_base;
                                L->ret_base = L->sp - n;   /* results pushed by stk_push sit at [sp-n, sp) */
                                return n;
                            }
                            if (tfn.t == WB_LV_FUNCTION) {
                /* PUC's tail call: the frame that made it keeps its position but
                 * loses its current line (currentline == -1), and luaL_traceback
                 * prints "(...tail calls...)" for it. The callee gets its own row. */
                if (L->nframes > 0) L->flines[L->nframes - 1] = 0;
                L->tail_push = 1;
                fn = tfn.as.fn; args = ta; nargs = tn;
                pending = ta;
                continue;     /* run the callee in this same flat frame */
            }
            /* C function / __call tail: an ordinary nested call */
            {
                wb_lv_value *out = NULL; int r = wb_lv_call_value(L, tfn, ta, tn, &out);
                free(ta);
                if (L->has_err) {
                    L->va = save_va; L->nva = save_nva; L->depth--; L->nframes = frame_base;
                    return 0;
                }
                for (int i = 0; i < r; i++) stk_push(L, out[i]);
                                n = r;
                                L->va = save_va; L->nva = save_nva; L->depth--; L->nframes = frame_base;
                                L->ret_base = L->sp - n;   /* C/__call tail results pushed by stk_push */
                                return n;
            }
        }

        n = L->sp - base;
        env_pop(L);                     /* the call frame's scope is done   */
        L->va = save_va; L->nva = save_nva; L->depth--; L->nframes = frame_base;
        /* PUC tracks the last line PER FRAME: returning to the caller does not
         * count as a line change, so the caller's own line is not reported again.
         * One global last-line made db.lua's harness see an extra event for the
         * line the chunk was loaded from (:25 wrong trace, while all 266 of its
         * chunk traces matched exactly). */
        if ((L->hook_mask & 4) && call_line > 0) L->hook_lastline = call_line;
        /* A __close that raised while this frame was being torn down turns a
         * successful return into an error (locals.lua:419: pcall(foo) must see
         * the error raised by foo's last <close>). */
        if (L->has_err) return 0;
                L->ret_base = base;   /* normal AST-Lua return: results at [base, sp) */
                return n;
            }
        }

        /* single-value contract used by the public wb_lv_call */
wb_lv_value wb_lv_call_lua(wb_lv *L, wb_lv_func *fn, wb_lv_value *args, int nargs) {
    int base = L->sp;
    int n = wb_lv_call_lua_results(L, fn, args, nargs);
    wb_lv_value r = wb_lv_nil();
    if (n > 0) { r = L->stk[base]; L->sp = base; }
    return r;
}

/* ------------------------------------------------------------- executor */

static int block_has_label(ex *b, const char *label) {
    if (!b) return 0;
    for (int i = 0; i < b->nlist; i++)
        if (b->list[i] && b->list[i]->t == N_LABEL && !strcmp(b->list[i]->label, label)) return 1;
    return 0;
}

/* ---- to-be-closed variables ------------------------------------------- */
/* Lua 5.4: a `local x <close>` whose value is a table with __close is closed
 * when its scope ends -- normally, on return, on goto, or while unwinding an
 * error (with the error object as the second argument). nil and false are not
 * closed; any other non-closable value is an error at declaration time. */
static int closable(wb_lv *L, wb_lv_value v) {
    if (v.t != WB_LV_TABLE) return 0;
    wb_lv_table *m = v.as.tab->meta;
    if (!m) return 0;
    return wb_lv_table_get(L, m, wb_lv_str("__close")).t != WB_LV_NIL;
}

void wb_lv_close_push(wb_lv *L, env *e, wb_lv_value v) {
    if (v.t == WB_LV_NIL || (v.t == WB_LV_BOOL && !v.as.b)) return;
    if (e->nclose >= e->ccap) {
        int nc = e->ccap ? e->ccap * 2 : 4;
        wb_lv_value *nv = (wb_lv_value *)realloc(e->closev, (size_t)nc * sizeof(*nv));
        if (!nv) return;
        e->closev = nv; e->ccap = nc;
    }
    e->closev[e->nclose++] = v;
    L->nclose_active++;
}

void wb_lv_close_run(wb_lv *L, env *e, int has_err, wb_lv_value errv) {
    /* A close-unwind is not an error: the handler is told nil, not the marker
     * that is unwinding the fiber (coroutine.lua:191 asserts err == nil). Done
     * here, not in the caller: the handler is reached through more than one
     * unwind path and only this one sees them all. */
    int close_unwind = (has_err && wb_lv_is_close_marker(errv));
    if (close_unwind) { has_err = 0; errv = wb_lv_nil(); }
    
    while (e && e->nclose > 0) {
        wb_lv_value v = e->closev[--e->nclose];
        /* Do NOT re-check closable() here: the metamethod may have been removed
         * or replaced after the declaration, and that must be an error at close
         * time, not a silent skip (locals.lua:511). */
        wb_lv_table *m = (v.t == WB_LV_TABLE) ? v.as.tab->meta : wb_lv_getmetatable(L, v);
        wb_lv_value h = m ? wb_lv_table_get(L, m, wb_lv_str("__close")) : wb_lv_nil();
        if (h.t != WB_LV_FUNCTION && h.t != WB_LV_CFUNCTION) {
            /* The metamethod was removed or replaced after the declaration: the
             * close itself fails, and that failure replaces the error being
             * unwound (locals.lua:511 "metamethod 'close'"). */
            const char *tn = (h.t == WB_LV_NIL) ? "nil"
                           : (h.t == WB_LV_INT || h.t == WB_LV_NUM) ? "number"
                           : (h.t == WB_LV_STR) ? "string"
                           : (h.t == WB_LV_BOOL) ? "boolean" : "table";
            char b[160];
            snprintf(b, sizeof b, "attempt to call a %s value (metamethod 'close')", tn);
            errv = wb_lv_str(wb_lv_intern(L, b, strlen(b)));
            has_err = 1;
            continue;
        }
        wb_lv_value args[2]; args[0] = v; args[1] = has_err ? errv : wb_lv_nil();
        wb_lv_value *out = NULL;
        /* __close may raise, and an error longjmps straight to the enclosing
         * pcall -- which would skip the remaining __close handlers. Catch it
         * here, keep it as the error being unwound, and carry on
         * (locals.lua:395-419 z -> y -> x1 -> x). */
        int sd = L->depth, sed = L->eval_depth, se = L->envtop, sfr = L->nframes;
        jmp_buf *jb = wb_lv_push_catch(L);
        if (!jb) break;
        if (setjmp(*jb) == 0) {
            L->has_err = 0; L->has_err_obj = 0;
            const char *save_pending = L->pending_name;
        L->pending_name = "close";     /* tracebacks say: in metamethod 'close' */
        wb_lv_call_value(L, h, args, 2, &out);
        L->pending_name = save_pending;
            wb_lv_pop_catch(L);
        } else {
            wb_lv_pop_catch(L);
            L->depth = sd; L->eval_depth = sed; L->nframes = sfr; L->pending_name = NULL;
            L->nvmroots = 0;        /* a longjmp skipped the VM's root unlink */
            if (L->envtop > se) wb_lv_close_scopes(L, se, 1, L->has_err_obj ? L->err_obj : wb_lv_str(wb_lv_intern(L, L->err, strlen(L->err))));
        }
        if (L->has_err) {
            L->close_err = 1; L->close_err_line = L->curline;
            /* ... and it is what close() must report (coroutine.lua:173 expects
             * the outer close to come back with the handler's error). */
            if (close_unwind) {
                L->has_close_err = 1;
                L->close_errv = L->has_err_obj ? L->err_obj
                               : wb_lv_str(wb_lv_intern(L, L->err, strlen(L->err)));
            }
            /* the new error replaces the old one and is what the next __close
             * sees; copy it out of the reused message buffer */
            errv = L->has_err_obj ? L->err_obj : wb_lv_str(wb_lv_intern(L, L->err, strlen(L->err)));
            has_err = 1;
            L->has_err = 0; L->has_err_obj = 0;
        }
    }
    L->nclose_active -= e->nclose; if (L->nclose_active < 0) L->nclose_active = 0;
    free(e->closev); e->closev = NULL; e->nclose = e->ccap = 0;
    if (has_err) {
        L->has_err = 1;
        const char *srcs;
        if (errv.t != WB_LV_STR) {
            L->err_obj = errv; L->has_err_obj = 1;
            srcs = wb_lv_tostring_intern(L, errv);
        } else {
            L->has_err_obj = 0;
            srcs = errv.as.s ? errv.as.s : "";
        }
        /* A deep cascade already holds a multi-KB "file:line: ..." chain; copying it
         * with snprintf kept the HEAD and threw away the cause at the end, so the
         * outer close reported a run of bare prefixes. Keep the TAIL instead. */
        {
            size_t sl = strlen(srcs);
            if (sl >= sizeof L->err) {
                memcpy(L->err, srcs + sl - (sizeof L->err - 1), sizeof L->err - 1);
                L->err[sizeof L->err - 1] = 0;
            } else memcpy(L->err, srcs, sl + 1);
        }
    }
}

/* Close (and pop) every scope opened since envbase, innermost first. */
static void env_close_to(wb_lv *L, env *top, int envbase, int has_err, wb_lv_value errv) {
    (void)top; (void)has_err; (void)errv;   /* env_pop closes as it unwinds */
    while (L->envtop > envbase) env_pop(L);
}

/* Close every scope still open above `envbase`, innermost first. Called while
 * unwinding a caught error: the longjmp skipped the block executors that would
 * normally have run their __close handlers. */
void wb_lv_close_scopes(wb_lv *L, int envbase, int has_err, wb_lv_value errv) {
    while (L->envtop > envbase) {
        env *e = L->envst[L->envtop - 1];
        L->envtop--;                  /* pop first: __close may call functions */
        L->envst[L->envtop] = NULL;
        /* A close-unwind is not an error: the handler sees nil, not the marker
         * that is unwinding the fiber (coroutine.lua:191 asserts err == nil). */
        int hseen = has_err;
        wb_lv_value seen = errv;
        if (hseen && wb_lv_is_close_marker(seen)) {
            hseen = 0; seen = wb_lv_nil();
        }
        env_run_close(L, e, hseen, seen);
        /* Thread the error forward: a __close that raised replaces the value the
         * next handler sees, instead of each one being told the original. */
        if (L->has_err) {
            has_err = 1;
            errv = L->has_err_obj ? L->err_obj : wb_lv_str(wb_lv_intern(L, L->err, strlen(L->err)));
        }
    }
}

/* A tail call drops the caller's frame, which would close its to-be-closed
 * variables BEFORE the callee runs. Lua therefore does not tail-call out of a
 * scope that still holds one (locals.lua:333 "not a tail call!"). */
static int any_close_pending(wb_lv *L) {
    return L->nclose_active > 0;
}

wb_lv_value wb_lv_exec(wb_lv *L, ex *e, env *en, int *was_return) {
    if (L->prof_on) L->prof.exec++;
    *was_return = 0;
    if (!e) return wb_lv_nil();
    int save = L->curline;
    L->curline = e->line;
    /* PUC fires a line event whenever the VM moves to a new line, expressions
     * included (db.lua's expected traces are per source line, not per
     * statement); fire_line_hook ignores repeats. */
    if (L->hook_mask & 4) {
        /* a block reports its OWN entry line (the 'then'/'else' the VM jumps to),
         * not the line of its first statement; the chunk root has neither */
        switch (e->t) {
        case N_BLOCK: if (e->op == 1) fire_line_hook(L, e->line); break;   /* jump target */
        case N_FORNUM: case N_FORIN: case N_WHILE: case N_REPEAT: break;  /* per iteration */
        /* a function DEFINITION reports the function's last line, which is where
         * PUC's CLOSURE instruction sits (probe: "
local function f()
end" -> 3) */
        case N_LOCALFUNC: if (e->e1) fire_line_hook(L, e->e1->endline); break;
        /* `function g() ... end` (a GLOBAL function statement): PUC emits the
         * function's `end` line, then the statement's own line (the SETTABUP that
         * stores it), then the call -- measured against the reference:
         * 2,1,3,2 for a two-line definition. A LOCAL function fires no statement
         * line (its CLOSURE result IS the local), which is why db.lua:134's chunk
         * is {2,3,2,...} and this one is {2,1,3,...}. */
        case N_FUNCSTAT:  if (e->e2) { fire_line_hook(L, e->e2->endline); fire_line_hook(L, e->line); } break;
        case N_FUNC: break;                                              /* its statement owns it */
        case N_DO: break;   /* a do-block's own line is its inner statements' */
        /* An assignment whose value is a binary/logical operator does NOT report
         * the statement's line: in the reference the store carries the expression's
         * last token and the operand's load carries the operator's line, so a
         * statement split across lines never shows its first line (item 369). */
        case N_ASSIGN: {
            ex *first = (e->nlist > 0 && e->keys) ? ((ex **)e->keys)[0] : NULL;
            if (!(first && (first->t == N_BINOP || first->t == N_AND || first->t == N_OR)))
                fire_line_hook(L, e->line);
            break;
        }
        default: fire_line_hook(L, e->line);
        }
    }

    switch (e->t) {
    case N_BLOCK: {
        /* the base must be taken BEFORE the block's own scope is pushed, or the
         * block's env is left on the stack for the rest of the run: `block`
         * leaked one env every time it ran, which is why envtop climbed past
         * 780 during files.lua and every leaked scope stayed a GC root */
        int envbase = L->envtop;
        env *be = new_env(L, en);           /* every block gets its own scope */
        env *cur = be;
        int n = e->nlist;
        for (int i = 0; i < n; i++) {
            int wr = 0;
            /* Statement boundary: the block's scope is on the env stack and no
             * evaluator temporary is live, so an automatic collection here sees
             * a complete root set. This is what lets a weak table lose its
             * entries without an explicit collectgarbage(). */
            wb_lv_gc_maybe(L);
            int sp0 = L->sp;          /* the value stack is the return channel:
                * a statement's own temporaries are dead once it finishes, but
                * a `return` must keep what it pushed -- so the reset below runs
                * only after the return check. */
            wb_lv_value r = exec(L, e->list[i], cur, &wr);
            if (L->shadow_env) { cur = L->shadow_env; L->shadow_env = NULL; }
            if (wr) { env_close_to(L, cur, envbase, 0, wb_lv_nil()); *was_return = 1; L->curline = save; return r; }
            L->sp = sp0;
            if (L->has_err) {
                /* Unwinding: leave the error in place while the scopes pop, so
                 * every <close> sees the ORIGINAL error object (error(4) must
                 * reach the handler as the integer 4, locals.lua:454). */
                env_close_to(L, cur, envbase, 1, wb_lv_nil());
                L->curline = save; return wb_lv_nil();
            }
            if (L->has_goto) {
                /* A goto whose label is in THIS block jumps; anything else
                 * (a break, or a goto to an outer block) propagates. */
                if (L->goto_label && block_has_label(e, L->goto_label)) {
                    int j = 0;                        /* backward jumps included */
                    for (; j < n; j++)
                        if (e->list[j] && e->list[j]->t == N_LABEL &&
                            !strcmp(e->list[j]->label, L->goto_label)) break;
                    L->has_goto = 0; L->goto_label = NULL;
                    if (j < n) { i = j; continue; }   /* resume after the label */
                }
                env_close_to(L, cur, envbase, 0, wb_lv_nil());
                L->curline = save;
                return wb_lv_nil();
            }
        }
        env_close_to(L, cur, envbase, 0, wb_lv_nil());
        L->curline = save;
        return wb_lv_nil();
    }
    case N_LOCAL: {
        int nvals = (int)(intptr_t)e->e4;
        ex **vals = (ex **)e->keys;
        int nn = e->nlist;
        if (nvals == 0) {
            for (int i = 0; i < nn; i++) {
                if (e->op & 2) env_box_new(L, en, e->names[i]);
                env_set(L, en, e->names[i], wb_lv_nil());
                if (e->updecl) note_decl(L, en, e->names[i], e->updecl[i]);
                env_ord_add(L, en, e->names[i]);
            }
            L->curline = save;
            return wb_lv_nil();
        }
        /* all but the last value expression contribute exactly one value; the
         * last expands to fill whatever names remain (multiple returns). */
        /* a declaration may name up to 200 locals: grow past the inline buffer */
        wb_lv_value sbuf[32]; int ncap2 = 32;
        wb_lv_value *tmp = sbuf;
        if (nvals > 31) {
            wb_lv_value *hb = (wb_lv_value *)WB_LV_ALLOCN(wb_lv_value, (size_t)nvals + 8, L);
            if (hb) { tmp = hb; ncap2 = nvals + 8; }
        }
        int nt = 0;
        for (int i = 0; i < nvals - 1 && nt < ncap2; i++) {
            tmp[nt++] = eval(L, vals[i], en);
            if (L->has_err) { L->curline = save; return wb_lv_nil(); }
        }
        wb_lv_value *out = NULL; int no = 0;
        wb_lv_eval_multi(L, vals[nvals - 1], en, &out, &no);
        if (L->has_err) { L->curline = save; return wb_lv_nil(); }
        for (int i = 0; i < no && nt < ncap2; i++) tmp[nt++] = out[i];
        int *attrs = (int *)(intptr_t)e->e3;
        /* Redeclaring a name that already lives in this scope must shadow it:
         * create a child scope for the whole statement and let the block adopt
         * it (a closure made before the redeclaration keeps the old variable). */
        int clash = 0;
        for (int i = 0; i < nn && !clash; i++)
            if (en && wb_lv_table_get(L, en->t, wb_lv_str(e->names[i])).t != WB_LV_NIL) clash = 1;
        if (clash) {
            env *ns = new_env(L, en);
            if (ns) { ns->consts = en->consts; ns->envtbl = en->envtbl; en = ns; L->shadow_env = ns; }
        }
        /* `local _ENV = t` redirects every later unresolved name in this scope */
        for (int i = 0; i < nn; i++)
            if (!strcmp(e->names[i], "_ENV")) {
                wb_lv_value ev2 = (i < nt) ? tmp[i] : wb_lv_nil();
                if (ev2.t == WB_LV_TABLE) en->envtbl = ev2.as.tab;
            }
        for (int i = 0; i < nn; i++) {
            wb_lv_value lv = (i < nt) ? tmp[i] : wb_lv_nil();
            /* box FIRST: env_set has to land in the NEW box, or the previous
             * iteration's box (already captured by a closure) is overwritten. */
            if (e->op & 2) env_box_new(L, en, e->names[i]);
            env_set(L, en, e->names[i], lv);
            if (e->updecl) note_decl(L, en, e->names[i], e->updecl[i]);
            env_ord_add(L, en, e->names[i]);
            if (attrs && (attrs[i] & 1) && en->consts)
                wb_lv_table_set(L, en->consts, wb_lv_str(e->names[i]), wb_lv_bool(1));
            if (attrs && (attrs[i] & 2)) {
                /* <close>: nil/false are ignored, anything else must be closable */
                if (lv.t != WB_LV_NIL && !(lv.t == WB_LV_BOOL && !lv.as.b) && !closable(L, lv)) {
                    wb_lv_error(L, "variable '%s' got a non-closable value", e->names[i]);
                    L->curline = save;
                    return wb_lv_nil();
                }
                env_push_close(L, en, lv);
            }
        }
        L->curline = save;
        return wb_lv_nil();
    }
    case N_ASSIGN: {
        int nt = e->nlist, nv = (int)(intptr_t)e->e4;
        ex **vals = (ex **)e->keys;
        /* Where the STORE sits, in the reference, is the line of the expression's
         * last token -- for `a = x OP y` split across lines that is the RIGHT
         * operand's line, one event the trace otherwise lacks (item 369). */
        int store_line = 0;
        if (L->hook_mask & 4 && nv > 0 && vals && vals[0] &&
            (vals[0]->t == N_BINOP || vals[0]->t == N_AND || vals[0]->t == N_OR) &&
            vals[0]->e2 && vals[0]->e2->line > 0)
            store_line = vals[0]->e2->line;
        /* Evaluate every target's table+key FIRST: in `i, t[i] = 2, 99` the
         * key t[i] must use the OLD i. */
        int is_idx[32];
        wb_lv_value objs[32], keys[32];
        int bounded = (nt < 32) ? nt : 32;
        for (int i = 0; i < bounded; i++) {
            ex *t = e->list[i];
            if (t->t == N_NAME) {
                is_idx[i] = 0;
            } else if (t->t == N_INDEX) {
                is_idx[i] = 1;
                objs[i] = eval(L, t->e1, en);
                keys[i] = eval(L, t->e2, en);
                if (L->has_err) { L->curline = save; return wb_lv_nil(); }
            } else {
                wb_lv_error(L, "invalid assignment target (line %d)", e->line);
                L->curline = save; return wb_lv_nil();
            }
        }
        wb_lv_value rhs[32]; int nr = 0;
        for (int i = 0; i < nv - 1 && nr < 32; i++) {
            rhs[nr++] = eval(L, vals[i], en);
            if (L->has_err) { L->curline = save; return wb_lv_nil(); }
        }
        wb_lv_value *out = NULL; int no = 0;
        if (nv > 0) wb_lv_eval_multi(L, vals[nv - 1], en, &out, &no);
        if (L->has_err) { L->curline = save; return wb_lv_nil(); }
        for (int i = 0; i < no && nr < 32; i++) rhs[nr++] = out[i];
        for (int i = 0; i < bounded; i++) {
            wb_lv_value v = (i < nr) ? rhs[i] : wb_lv_nil();
            if (is_idx[i]) {
                /* Name the TARGET for an "attempt to index a nil value" here: the
                 * pending name was whatever the previous call left behind, so
                 * `a.x = 1` with a nil `a` reported some other variable entirely
                 * (errors.lua's messages). */
                const char *sn = L->pending_name, *sw = L->pending_what;
                ex *tgt = e->list[i];
                if (tgt && tgt->t == N_INDEX && tgt->e1 && tgt->e1->t == N_NAME) {
                    L->pending_name = tgt->e1->name;
                    L->pending_what = wb_lv_name_kind(L, en, tgt->e1->name);
                } else if (tgt && tgt->t == N_INDEX && tgt->e1 && tgt->e1->t == N_INDEX &&
                           tgt->e1->e2 && tgt->e1->e2->t == N_STR) {
                    L->pending_name = tgt->e1->e2->str; L->pending_what = "field";
                }
                wb_lv_setindex(L, objs[i], keys[i], v);
                L->pending_name = sn; L->pending_what = sw;
            }
            else {
                /* POSITIONAL write: a closure's upvalue is its pinned box, not
                 * whatever the scope chain happens to resolve the name to. */
                wb_lv_func *cf = L->cur_fn;
                int ui = (cf && cf->upbox && e->list[i] && e->list[i]->i >= 0)
                             ? fn_upval_index(cf, (int)e->list[i]->i) : -1;
                if (ui >= 0 && cf->upbox[ui]) *cf->upbox[ui] = v;
                else env_assign(L, en, e->list[i]->name, v);
            }
            if (L->has_err) break;
        }
        L->curline = save;
        return wb_lv_nil();

        if (store_line && (L->hook_mask & 4) && !L->in_hook) fire_line_hook(L, store_line);
    }
    case N_CALL: case N_METHOD: {
        wb_lv_value *out = NULL; int no = 0;
        wb_lv_eval_multi(L, e, en, &out, &no);
        L->curline = save;
        return wb_lv_nil();
    }
    case N_FUNCSTAT: {
        wb_lv_value f = eval(L, e->e2, en);        /* the closure */
        if (L->has_err) { L->curline = save; return wb_lv_nil(); }
        if (e->nlist == 0) {
            env_assign(L, en, e->name, f);
        } else {
            /* function t.f() / function t:f() -- set the field on t */
            wb_lv_value obj = env_get(L, en, e->e1->name);
            for (int i = 0; i < e->nlist - 1; i++) {
                obj = wb_lv_index(L, obj, wb_lv_str(e->names[i]));
                if (L->has_err) break;
            }
            if (!L->has_err)
                wb_lv_setindex(L, obj, wb_lv_str(e->names[e->nlist - 1]), f);
        }
        L->curline = save;
        return wb_lv_nil();
    }
    case N_LOCALFUNC: {
        wb_lv_value f = eval(L, e->e1, en);
        env_set(L, en, e->name, f);
        env_ord_add(L, en, e->name);
        L->curline = save;
        return wb_lv_nil();
    }
    case N_IF: {
        wb_lv_value c = eval(L, e->e1, en);
        if (L->has_err) { L->curline = save; return wb_lv_nil(); }
        if (wb_lv_truthy(c)) {
            wb_lv_value r = exec(L, e->e2, en, was_return);
            /* NOT when a `break`/goto diverted control: PUC jumps straight out and has no
             * instruction at the closing `end`, so `while ... if ... then break end end`
             * traces {1,2,3,6} -- we reported the if's `end` line too. */
            if ((L->hook_mask & 4) && e->endline && !*was_return && !L->has_goto) fire_line_hook(L, e->endline);
            L->curline = save; return r;
        }
        for (int i = 0; i < e->nlist; i++) {
            wb_lv_value cc = eval(L, e->list[i * 2], en);
            if (L->has_err) { L->curline = save; return wb_lv_nil(); }
            if (wb_lv_truthy(cc)) {
                wb_lv_value r = exec(L, e->list[i * 2 + 1], en, was_return);
                /* NOT when a `break`/goto diverted control: PUC jumps straight out and has no
             * instruction at the closing `end`, so `while ... if ... then break end end`
             * traces {1,2,3,6} -- we reported the if's `end` line too. */
            if ((L->hook_mask & 4) && e->endline && !*was_return && !L->has_goto) fire_line_hook(L, e->endline);
                L->curline = save; return r;
            }
        }
        if (e->e3) {
            wb_lv_value r = exec(L, e->e3, en, was_return);
            /* the ELSE branch reports the `end` line too -- the then-branch above always
             * did, and db.lua:145's `if nil then a=1 else a=2 end` expects {2,5,6}. */
            /* NOT when a `break`/goto diverted control: PUC jumps straight out and has no
             * instruction at the closing `end`, so `while ... if ... then break end end`
             * traces {1,2,3,6} -- we reported the if's `end` line too. */
            if ((L->hook_mask & 4) && e->endline && !*was_return && !L->has_goto) fire_line_hook(L, e->endline);
            L->curline = save; return r;
        }
        /* the instruction after an if is at the closing 'end', and PUC's line
         * hook reports it (db.lua's {2,3,4,7}) */
        if ((L->hook_mask & 4) && e->endline && !*was_return && !L->has_goto) fire_line_hook(L, e->endline);
        L->curline = save;
        return wb_lv_nil();
    }
    case N_WHILE: {
        int broke = 0;
        for (;;) {
            /* the condition line is reported on every test, and again when the
             * test fails (lua54ref: 1,2,3,4,3,4,3,5) */
            if (L->hook_mask & 4) fire_line_hook(L, e->line);
            wb_lv_value c = eval(L, e->e1, en);
            if (L->has_err) break;
            if (!wb_lv_truthy(c)) break;
            int wr = 0;
                        /* a loop back to the same line is a new line event in PUC */
            if (L->hook_mask & 4) L->hook_lastline = -1;
wb_lv_value r = exec(L, e->e2, en, &wr);
            if (wr) { *was_return = 1; L->curline = save; return r; }
            if (L->has_err) break;
            if (L->has_goto) {
                if (L->goto_label == NULL) { L->has_goto = 0; broke = 1; }   /* break */
                break;
            }
        }
        /* the `end` line is reported when the loop runs to its natural exit
         * (lua54ref: 1,2,3,4,3,4,3,5) but NOT when a `break` left it (the same
         * loop with `if ... then break end` traces 1,2,3,6 and has no end event) */
        if (!broke && (L->hook_mask & 4) && e->endline) fire_line_hook(L, e->endline);
        L->curline = save;
        return wb_lv_nil();
    }
    case N_REPEAT: {
        /* Lua scopes repeat's `until` condition INSIDE the body: `repeat local x
         * = 1; n = n + 1 until x + n > 2` reads the body's x every iteration.
         * Evaluating the condition in the enclosing env made x nil
         * (locals.lua:64).
         *
         * The body scope is allocated ONCE and its tables are refreshed per
         * iteration, so body locals start nil again each time (a `local`
         * re-declaration overwrites its own key) without allocating an env per
         * iteration: doing that kept the live-set estimate climbing and made
         * gc.lua's "pace" loop -- which waits for count to fall -- run forever. */
        int nst = (e->e2 && e->e2->t == N_BLOCK) ? e->e2->nlist : 0;
        /* One body scope, refreshed per iteration. A fresh env per iteration is
         * what Lua semantics want for closures created in the body (closure.lua
         * reaches 253 instead of 193), but with it gc.lua HANGS: its "pace" loop
         * waits for collectgarbage("count") to fall and never sees it. Both
         * configurations leak no memory now (see N_FORNUM), so this is a
         * collector-progress question, not a retention one; the shared scope is
         * the safe side of that trade until it is understood. */
        env *be = new_env(L, en);
        if (be) be->reused = 1;   /* tables are refreshed per iteration */
        for (;;) {
            be->t = wb_lv_table_new(L, 0, 8);
            be->consts = wb_lv_table_new(L, 0, 4);
            int wr = 0, broke = 0;
            wb_lv_value r = wb_lv_nil();
            for (int k = 0; k < nst; k++) {
                wb_lv_gc_maybe(L);
                r = exec(L, e->e2->list[k], be, &wr);
                if (wr) { env_pop(L); *was_return = 1; L->curline = save; return r; }
                if (L->has_err) { env_pop(L); L->curline = save; return wb_lv_nil(); }
                if (L->has_goto) {
                    if (L->goto_label && block_has_label(e->e2, L->goto_label)) {
                        int m = 0;
                        for (; m < nst; m++)
                            if (e->e2->list[m] && e->e2->list[m]->t == N_LABEL &&
                                !strcmp(e->e2->list[m]->label, L->goto_label)) break;
                        L->has_goto = 0; L->goto_label = NULL;
                        if (m < nst) { k = m; continue; }
                    }
                    /* A plain `break` ends this loop; a goto to an outer label
                     * propagates. */
                    if (L->goto_label == NULL) L->has_goto = 0;
                    broke = 1;
                    break;
                }
            }
            if (broke) break;
            /* the loop back to `until` is a new line event (lua54ref: 1,3,4,3,4) */
            if ((L->hook_mask & 4) && e->e1) fire_line_hook(L, e->e1->line);
            wb_lv_value c = eval(L, e->e1, be);
            int failed = L->has_err;
            if (failed) { env_pop(L); L->curline = save; return wb_lv_nil(); }
            if (wb_lv_truthy(c)) break;
        }
        env_pop(L);
        if ((L->hook_mask & 4) && e->endline) fire_line_hook(L, e->endline);
        L->curline = save;
        return wb_lv_nil();
    }

    case N_FORNUM: {
        wb_lv_value v1 = eval(L, e->e1, en);
        wb_lv_value v2 = eval(L, e->e2, en);
        wb_lv_value v3 = e->e3 ? eval(L, e->e3, en) : wb_lv_integer(1);
        if (L->has_err) { L->curline = save; return wb_lv_nil(); }
        /* Lua coerces numeric strings in a numeric for: `for i="10","1","-2"`
         * runs five times. Wua raised "'for' initial value must be a number". */
        { wb_lv_value cv;      /* only strings: coerce_num turns anything into a
                                * float, which would demote an integer loop */
          if (v1.t == WB_LV_STR && coerce_num(v1, &cv)) v1 = cv;
          if (v2.t == WB_LV_STR && coerce_num(v2, &cv)) v2 = cv;
          if (e->e3 && v3.t == WB_LV_STR && coerce_num(v3, &cv)) v3 = cv; }
        /* Lua 5.4: integer bounds (and step) give an integer control variable */
        /* Lua 5.4: the loop is an INTEGER loop when the control variable starts
         * as an integer and the step is an integer -- a float LIMIT does not
         * demote it. The limit is floored (positive step) or ceiled (negative
         * step) and clamped to the int64 range, so `for i = 1, 10.9` yields
         * integers 1..10 (nextvar.lua:643). */
        int allint = (v1.t == WB_LV_INT) && (!e->e3 || v3.t == WB_LV_INT);
        int empty_loop = 0;      /* a limit outside int64 can make the loop empty */
        if (allint && v2.t == WB_LV_NUM) {
            double lim = v2.as.n;
            int64_t stepv = e->e3 ? v3.as.i : 1;
            if (isnan(lim)) allint = 0;
            else if (stepv > 0) {
                if (lim < -9223372036854775808.0) empty_loop = 1;   /* every int64 is above it */
                else if (lim >= 9223372036854775808.0) v2 = wb_lv_integer(INT64_MAX);
                else v2 = wb_lv_integer((int64_t)floor(lim));
            } else {
                if (lim >= 9223372036854775808.0) empty_loop = 1;   /* every int64 is below it */
                else if (lim <= -9223372036854775808.0) v2 = wb_lv_integer(INT64_MIN);
                else v2 = wb_lv_integer((int64_t)ceil(lim));
            }
        } else if (allint && v2.t != WB_LV_INT) allint = 0;
        if (allint) {
            int64_t i1 = v1.as.i, i2 = v2.as.i;
            int64_t i3 = e->e3 ? v3.as.i : 1;
            if (i3 == 0) { wb_lv_error(L, "'for' step is zero (line %d)", e->line); L->curline = save; return wb_lv_nil(); }
            /* Count the iterations first (luaV_forprep) and derive each value
             * with unsigned arithmetic. Comparing `i <= limit` and stepping with
             * `i += step` overflows near the int64 ends, where Lua still stops:
             * for i = math.mininteger, math.maxinteger, math.maxinteger must run
             * exactly three times -- mininteger, -1, maxinteger-1
             * (nextvar.lua:689). */
            uint64_t niter = 0;
            if (!empty_loop) {
                if (i3 > 0) {
                    if (i1 <= i2) niter = ((uint64_t)i2 - (uint64_t)i1) / (uint64_t)i3 + 1;
                } else {
                    uint64_t neg = ~(uint64_t)i3 + 1;
                    if (i1 >= i2) niter = ((uint64_t)i1 - (uint64_t)i2) / neg + 1;
                }
            }
            for (uint64_t k = 0; k < niter; k++) {
                int64_t i = (int64_t)((uint64_t)i1 + k * (uint64_t)i3);
                env *fe = new_env(L, en);
                if (!fe) break;
                env_set(L, fe, e->names[0], wb_lv_integer(i));
                int wr = 0;
                /* the FOR instruction fires on every iteration, before the body */
                /* the FOR instruction fires at the head of every iteration; the
                 * line memory is cleared AFTER the body so a loop back to the
                 * same line is a new event (PUC's FORLOOP) */
                if (L->hook_mask & 4) fire_line_hook(L, e->line);
                wb_lv_value r = exec(L, e->e4, fe, &wr);
                if (L->hook_mask & 4 && k + 1 < niter) L->hook_lastline = -1;
                /* Pop INSIDE the loop. The scope used to be pushed per iteration
                 * and popped once after the loop, so every iteration's scope
                 * stayed on the env stack -- rooted for the collector -- and a
                 * loop that allocated locals leaked its whole history
                 * (13.9 MB over 10k iterations before this). */
                env_pop(L);
                if (wr) { *was_return = 1; L->curline = save; return r; }
                if (L->has_err) break;
                if (L->has_goto) { if (L->goto_label == NULL) L->has_goto = 0; break; }
            if (L->hook_mask & 4) fire_line_hook(L, e->line);   /* the FORLOOP that ends the loop; deduped by line */
            }
        } else {
            int ok1, ok2, ok3;
            double start = wb_lv_tonumber(v1, &ok1);
            double stop  = wb_lv_tonumber(v2, &ok2);
            double step  = wb_lv_tonumber(v3, &ok3);
            if (!ok1 || !ok2 || !ok3) {
                /* PUC names the part and the value's type:
                 * "bad 'for' limit (number expected, got table)" */
                const char *part = !ok1 ? "initial" : (!ok2 ? "limit" : "step");
                wb_lv_value bad = !ok1 ? v1 : (!ok2 ? v2 : v3);
                /* PUC words it: "bad 'for' initial value" but "bad 'for' limit"
                 * and "bad 'for' step" -- only the first carries "value". */
                wb_lv_error(L, "bad 'for' %s%s (number expected, got %s) (line %d)",
                            part, !ok1 ? " value" : "", wb_lv_type_name_of(bad), e->line);
                L->curline = save; return wb_lv_nil();
            }
            if (step == 0) { wb_lv_error(L, "'for' step is zero (line %d)", e->line); L->curline = save; return wb_lv_nil(); }
            for (double i = start; (step > 0) ? (i <= stop) : (i >= stop); i += step) {
                env *fe = new_env(L, en);
                if (!fe) break;
                env_set(L, fe, e->names[0], wb_lv_number(i));
                int wr = 0;
                wb_lv_value r = exec(L, e->e4, fe, &wr);
                env_pop(L);                      /* per iteration -- see above */
                if (wr) { *was_return = 1; L->curline = save; return r; }
                if (L->has_err) break;
                if (L->has_goto) { if (L->goto_label == NULL) L->has_goto = 0; break; }
            }
        }
        /* each iteration popped its own scope: no trailing pop, or the
         * ENCLOSING scope is removed and every local of the enclosing block
         * silently stops being a GC root (weak tables then stop being swept). */
        /* the `end` line at the loop's natural exit (db.lua:178 expects
         * {1,2,1,2,1,2,1,3}); a `break` reports none, as in WHILE */
        if ((L->hook_mask & 4) && e->endline && !L->has_goto && !L->has_err) fire_line_hook(L, e->endline);
        L->curline = save;
        return wb_lv_nil();
    }
    case N_FORIN: {
        /* evaluate the iterator triple */
        int nv = (int)(intptr_t)e->e4;
        wb_lv_value f, s, ctrl;
        wb_lv_value *out = NULL; int no = 0;
        /* `for k,v in f, s, ctl, close do`: every expression before the last
         * contributes exactly one value; only the last one expands. Evaluating
         * just the last made `for k in next, {}, nil, o1` pass the TABLE as the
         * iterator (locals.lua:374). */
        for (int i = 0; i < nv - 1; i++) {
            wb_lv_value v1 = eval(L, e->list[i], en);
            if (L->has_err) { L->curline = save; return wb_lv_nil(); }
            if (no < 4) out = out ? out : (wb_lv_value *)WB_LV_ALLOCN(wb_lv_value, 4, L);
            if (out && no < 4) out[no++] = v1;
        }
        {
            wb_lv_value *o2 = NULL; int n2 = 0;
            wb_lv_eval_multi(L, e->list[nv - 1], en, &o2, &n2);
            if (L->has_err) { L->curline = save; return wb_lv_nil(); }
            for (int k = 0; k < n2 && no < 4; k++) {
                if (!out) out = (wb_lv_value *)WB_LV_ALLOCN(wb_lv_value, 4, L);
                if (out) out[no++] = o2[k];
            }
        }
        f = (no > 0) ? out[0] : wb_lv_nil();
        s = (no > 1) ? out[1] : wb_lv_nil();
        ctrl = (no > 2) ? out[2] : wb_lv_nil();
        /* Lua 5.4: the FOURTH value of a generic-for's explist is a to-be-closed
         * variable, closed when the loop ends (locals.lua:315). */
        env *ls = new_env(L, en);
        /* The iterator triple lives in C locals, which the collector cannot see:
         * at the first statement boundary inside the body a cycle collected the
         * ITERATOR (io.lines' table), its __gc closed the file and the loop
         * ended early -- measured: 235 of 266 lines by for-in, 266 when the
         * iterator is called by hand. Keep them in the loop's scope table, which
         * is a root for as long as the loop runs. */
        if (ls) {
            wb_lv_table_set(L, ls->t, wb_lv_str("(for f)"), f);
            wb_lv_table_set(L, ls->t, wb_lv_str("(for state)"), s);
            wb_lv_table_set(L, ls->t, wb_lv_str("(for control)"), ctrl);
            /* also in DECLARATION ORDER, so debug.getlocal enumerates them: PUC
             * shows the loop's hidden control slots as "(for state)" (files.lua:428
             * finds the to-be-closed file as the 4th of them) */
            env_ord_add(L, ls, "(for f)");
            env_ord_add(L, ls, "(for state)");
            env_ord_add(L, ls, "(for control)");
        }
        if (ls && no > 3) {
            if (out[3].t != WB_LV_NIL && !(out[3].t == WB_LV_BOOL && !out[3].as.b) &&
                !closable(L, out[3])) {
                env_pop(L);
                wb_lv_error(L, "variable '(for state)' got a non-closable value");
                L->curline = save;
                return wb_lv_nil();
            }
            env_push_close(L, ls, out[3]);
        }
        /* PUC attributes a bad iterator to the line of the EXPLIST, not the `for`
         * keyword, and names it: "attempt to call a number value (for iterator
         * 'for iterator')" (errors.lua:404 loads `for k,v in \n 3 \n do ...`). */
        const char *sav_pn = L->pending_name, *sav_pw = L->pending_what;
        int itline = (nv > 0 && e->list[nv - 1]) ? e->list[nv - 1]->line : e->line;
        while (!L->has_err) {
            wb_lv_value args[2]; args[0] = s; args[1] = ctrl;
            wb_lv_value *res = NULL;
            L->curline = itline;
            L->pending_name = "for iterator"; L->pending_what = "for iterator";
            int nr = wb_lv_call_value(L, f, args, 2, &res);
            L->pending_name = sav_pn; L->pending_what = sav_pw;
            if (L->has_err) break;
            if (nr == 0 || res[0].t == WB_LV_NIL) break;
            ctrl = res[0];
            if (ls) wb_lv_table_set(L, ls->t, wb_lv_str("(for control)"), ctrl);
            /* parent the body scope to the loop's hidden-slot scope, so
             * debug.getlocal sees "(for state)" between the function's locals and the
             * loop variable -- the order the reference reports (files.lua:428) */
            env *fe = new_env(L, ls ? ls : en);
            if (!fe) break;
            /* EVERY loop variable is declared in the body's scope, including the ones
             * the iterator did not return: binding only i < nr left those names
             * RESOLVING TO AN OUTER LOCAL of the same name instead of being nil.
             * Measured: `local a,b,c = 7,8,9` + `for a,b,c in it,...` where the
             * iterator returns 2 values printed c = 9 (reference: nil), and that is
             * files.lua:476's `c` holding the previous loop's format constant. */
            for (int i = 0; i < e->nlist; i++) {
                env_set(L, fe, e->names[i], (i < nr) ? res[i] : wb_lv_nil());
                env_ord_add(L, fe, e->names[i]);      /* visible to debug.getlocal */
            }
            /* PUC gives the 4th slot of a generic-for to the to-be-closed value and
             * numbers it AFTER the loop variables (files.lua:428 returns it) */
            if (ls && no > 3 && out[3].t != WB_LV_NIL && !(out[3].t == WB_LV_BOOL && !out[3].as.b)) {
                wb_lv_table_set(L, ls->t, wb_lv_str("(for close)"), out[3]);
                env_ord_add(L, ls, "(for close)");   /* the 4th "(for state)" slot */
            }
            int wr = 0;
            /* the iterator head fires every iteration, before the body */
            if (L->hook_mask & 4) fire_line_hook(L, e->line);
            wb_lv_value r = exec(L, e->e1, fe, &wr);
            if (L->hook_mask & 4) L->hook_lastline = -1;
            env_pop(L);                          /* per iteration -- see N_FORNUM */
            if (wr) { *was_return = 1; L->curline = save; return r; }
            if (L->has_err) break;
            if (L->has_goto) {
                if (L->goto_label == NULL) L->has_goto = 0;   /* break */
                break;
            }
            if (L->hook_mask & 4) { fire_line_hook(L, e->line); L->hook_lastline = e->line; }   /* the loop-back that ends it */
        }
        if (ls) env_run_close(L, ls, L->has_err != 0, L->has_err_obj ? L->err_obj : wb_lv_str(wb_lv_intern(L, L->err, strlen(L->err))));
        if (ls) env_pop(L);
        /* the `end` line at the loop's natural exit (db.lua:183 expects
         * {1,2,1,2,1,3} -- the last 3 is the `end`) */
        if ((L->hook_mask & 4) && e->endline) fire_line_hook(L, e->endline);
        L->curline = save;
        return wb_lv_nil();
    }
    case N_DO: {
        env *de = new_env(L, en);
        wb_lv_value r = exec(L, e->e1, de ? de : en, was_return);
        env_pop(L);
        L->curline = save;
        return r;
    }
    case N_RETURN: {
        int n = e->nlist;
        ex **vals = e->list;
        if (n == 0) { *was_return = 1; L->curline = save; return wb_lv_nil(); }
        /* proper tail call: a single-value return of a call in tail position,
         * inside a function frame, becomes a pending tail call so the frame
         * reuses its depth instead of recursing. (depth>0 means we are inside
         * wb_lv_call_lua_results, which consumes the signal.) */
        if (n == 1 && L->depth > 0 && !any_close_pending(L) &&
            (vals[0]->t == N_CALL || vals[0]->t == N_METHOD)) {
            L->curline = save;
            if (wb_lv_eval_multi_tail(L, vals[0], en)) {
                *was_return = 1;
                return wb_lv_nil();
            }
            if (L->has_err) { *was_return = 1; return wb_lv_nil(); }
            L->curline = save;
            /* not a tail candidate after all: continue below */
        }
        /* push results onto the value stack */
        for (int i = 0; i < n - 1; i++) stk_push(L, eval(L, vals[i], en));
        wb_lv_value *out = NULL; int no = 0;
        wb_lv_eval_multi(L, vals[n - 1], en, &out, &no);
        for (int i = 0; i < no; i++) stk_push(L, out[i]);
        *was_return = 1;
        L->curline = save;
        return wb_lv_nil();
    }
    case N_BREAK:
        /* break is signalled by a sentinel: reuse has_goto with a NULL label */
        L->goto_label = NULL; L->has_goto = 1;
        L->curline = save;
        return wb_lv_nil();
    case N_GOTO:
        L->goto_label = e->label; L->has_goto = 1;
        L->curline = save;
        return wb_lv_nil();
    case N_LABEL:
        /* labels are no-ops at run time */
        L->curline = save;
        return wb_lv_nil();
    default: {
        wb_lv_value r = eval(L, e, en);
        L->curline = save;
        return r;
    }
    }
}

/* A function loaded with an explicit environment (load(chunk, name, mode, env))
 * runs with `env` as its _ENV. Wua models _ENV as the function's defining scope,
 * so build one whose table IS that env and root it for the collector. */
/* load(chunk, name, mode, env): _ENV may be ANY value ("any value is valid for
 * _ENV", calls.lua:359). A table becomes the scope's table; anything else is a
 * `_ENV` local, so `return _ENV` yields it and a global access errors. */
env *wb_lv_env_for_value(wb_lv *L, wb_lv_value v) {
    if (v.t == WB_LV_TABLE) return wb_lv_env_for_table(L, v.as.tab);
    env *e = new_env(L, NULL);
    if (!e) return NULL;
    /* An explicitly-nil environment must stay DISTINGUISHABLE from a table env
     * (which carries no "_ENV" entry at all): `load(s, nil, nil, nil)` gives the
     * chunk _ENV = nil, and without the marker the container table was passed as
     * the value instead (files.lua:596-597 expects `f() == nil`). */
    wb_lv_table_set(L, e->t, wb_lv_str("_ENV"), (v.t == WB_LV_NIL) ? env_nil_marker(L) : v);
    e->consts = wb_lv_table_new(L, 0, 4);
    e->custom_env = 1;
    return e;
}

env *wb_lv_env_for_table(wb_lv *L, wb_lv_table *t) {
    env *e = new_env(L, NULL);
    if (!e) return NULL;
    e->t = t;
    e->consts = wb_lv_table_new(L, 0, 4);
    e->custom_env = 1;             /* unresolved names land HERE, not in _G */
    return e;                      /* stays on the env stack: the function owns it */
}

wb_lv_value wb_lv_exec_root(wb_lv *L, ex *root) {
    /* The bytecode path runs first when asked for and when the whole chunk
     * compiles; anything it refuses falls through to the AST evaluator, which
     * stays the oracle (docs/perf-research.md). */
    if (wb_lv_bc_enabled()) {
        bc_proto *p = NULL;
        /* the main chunk is always a vararg function: `...` is the script's arguments */
        int okc = wb_lv_bc_compile(L, root, NULL, 0, "main", 1, &p);
        if (wb_lv_env_cached("WUA_BCDBG")) fprintf(stderr, "BC: compile=%d ncode=%d\n", okc, p ? p->ncode : -1);
        if (okc && p) {
            L->bc_root_noframe = 1;      /* the chunk frame already exists */
            wb_lv_value r = wb_lv_bc_run(L, p, L->va, L->nva);
            if (wb_lv_env_cached("WUA_BCDBG")) fprintf(stderr, "BC: ran, unsupported=%d\n", L->bc_unsupported);
            if (!L->bc_unsupported) return r;
            L->bc_unsupported = 0;      /* the VM bailed: redo it on the AST */
        }
    }
    env *top = new_env(L, NULL);
    if (!top) { wb_lv_error(L, "out of memory"); return wb_lv_nil(); }
    /* the chunk IS a frame (wb_lv_run pushed it): record its scope so
     * debug.getlocal can enumerate a main-chunk frame and its open blocks */
    if (L->nframes > 0 && L->nframes <= 512) {
        top->fnid = (void *)L->frames[0];
        L->fenvs[0] = top;
    }
    /* The main chunk has an _ENV upvalue too: without the entry, `_ENV = t`
     * at top level wrote into _G instead of redirecting the chunk
     * (events.lua:10-15). */
    { wb_lv_value gv; gv.t = WB_LV_TABLE; gv.as.tab = L->globals;
      wb_lv_table_set(L, top->t, wb_lv_str("_ENV"), gv);
      top->envtbl = L->globals; }
    int wr = 0;
    exec(L, root, top, &wr);
    return wb_lv_nil();
}

/* --------------------------------------------------------------- garbage */
/*
 * Finalizers, conservatively. Tables live in a non-reclaiming arena, so the
 * mark/sweep here only decides liveness to run __gc; it frees nothing. Roots
 * are the globals, every currently-active execution scope (env stack), the
 * value stack and the active varargs. Propagate through table entries,
 * metatables and function environments. A table that carries a __gc in its
 * metatable and is unreachable has its __gc called exactly once. Over-marking
 * is safe (a false live keeps it alive); under-marking would call a finalizer
 * on a live object, so the root set must be complete.
 */

typedef struct {
    wb_lv *L; wb_lv_table **wk; int wn, wcap;
    /* Long strings the mark reached, as an open-addressed pointer set: the sweep
     * keeps the REST of the registry. A linear list here made every collection
     * O(registry x mark) and constructs.lua went from seconds to 244 s -- the
     * registry is large in any program that builds strings. */
    char **strs; size_t nstr, capstr;
} gctx;

static size_t strset_hash(const char *p, size_t cap) {
    size_t h = (size_t)(uintptr_t)p;
    return (h >> 3) & (cap - 1);
}
static int strset_has(const gctx *g, const char *p) {
    if (!g->capstr) return 0;
    size_t i = strset_hash(p, g->capstr);
    while (g->strs[i]) { if (g->strs[i] == p) return 1; i = (i + 1) & (g->capstr - 1); }
    return 0;
}
static void strset_add(gctx *g, char *p) {
    if (strset_has(g, p)) return;
    if (g->nstr * 2 >= g->capstr) {           /* keep the load factor under 1/2 */
        size_t nc = g->capstr ? g->capstr * 2 : 256;
        char **ns = (char **)wb_lv_arena_alloc(g->L, nc * sizeof(char *));
        if (!ns) return;
        for (size_t k = 0; k < nc; k++) ns[k] = NULL;
        for (size_t k = 0; k < g->capstr; k++) {
            if (!g->strs[k]) continue;
            size_t j = strset_hash(g->strs[k], nc);
            while (ns[j]) j = (j + 1) & (nc - 1);
            ns[j] = g->strs[k];
        }
        g->strs = ns; g->capstr = nc;
    }
    size_t i = strset_hash(p, g->capstr);
    while (g->strs[i]) i = (i + 1) & (g->capstr - 1);
    g->strs[i] = p;
    g->nstr++;
}

static void gcadd(gctx *g, wb_lv_table *t) {
    /* A register or stack slot can hold a value whose type tag says TABLE while
     * the pointer is an integer (the VM's opt-in per-function path writes such a
     * slot before it is initialised). Dereferencing it killed math.lua and
     * bitwise.lua inside the collector; skip implausible pointers instead. */
    if (!t || (uintptr_t)t < 0x10000) return;
    if (t->gcgen == g->L->gc_epoch) return;
    t->gcgen = g->L->gc_epoch;
    if (g->wn >= g->wcap) {
        int nc = g->wcap * 2 + 16;
        wb_lv_table **nn = (wb_lv_table **)realloc(g->wk, (size_t)nc * sizeof(*nn));
        if (!nn) return;                 /* over-mark kept live: safe */
        g->wk = nn; g->wcap = nc;
    }
    if (g->wn < g->wcap) g->wk[g->wn++] = t;
}

static void gcmark(gctx *g, wb_lv_value v) {
    if (v.t == WB_LV_TABLE) gcadd(g, v.as.tab);
    else if (v.t == WB_LV_STR && v.as.s && v.slen > WB_LV_MAXSHORTLEN) {
        /* A long string is a heap object, so it must be marked -- but NOT by
         * writing through the pointer: not every long string value was made by
         * the interning path (a chunk name, a host-supplied buffer), so a header
         * there is not ours to write. Record it in the mark set instead and let
         * the sweep compare. */
        strset_add(g, (char *)v.as.s);
    }
    else if (v.t == WB_LV_FUNCTION) {
        if (v.as.fn) v.as.fn->gcgen = g->L->gc_epoch;
        /* a native closure keeps its payload alive (a wrap's handle table) */
        if (v.as.fn && v.as.fn->nat) gcmark(g, v.as.fn->nat_keep);   /* closures are not
                            * freed (arena), but a weak table must still be able
                            * to drop one that nothing else holds */
        if (v.as.fn && v.as.fn->defining) {
            gcadd(g, v.as.fn->defining->t);
            gcadd(g, v.as.fn->defining->consts);
        }
        /* A closure's captured boxes are reached through the OPEN SCOPES that own them
         * (the root scan above), which is where a box is created. Walking the closure's
         * own upbox/upvals arrays here was measured to blow the C stack in pm.lua under
         * WUA_VM=1: a bytecode closure's cell array is not the same object as an AST
         * closure's box array, and treating them alike read past the end. */
        (void)0;
    } else if (v.t == WB_LV_MULTI) {
        for (int i = 0; v.as.multi && i < v.as.multi->n; i++) gcmark(g, v.as.multi->v[i]);
    }
}

/* debug.getlocal / debug.setlocal backend.
 *
 * PUC numbers a frame's active bindings as stack slots: parameters first, then the
 * locals of the body (and of whatever block scopes are open) in declaration order.
 * Wua keeps bindings in env tables, so each env records its declaration order
 * (`ord`) and each frame records the scope its call created (`fenvs`).
 */
static wb_lv_value env_local_read(wb_lv *L, env *e, const char *name) {
    int bi = env_boxidx(L, e, name);
    if (bi >= 0) return *e->boxv[bi];
    wb_lv_value v = wb_lv_table_get(L, e->t, wb_lv_str(name));
    if (v.t == WB_LV_TABLE && v.as.tab == L->nil_local) v = wb_lv_nil();
    return v;
}

int wb_lv_debug_local(wb_lv *L, int frameno, int idx, const char **name,
                      wb_lv_value *val, int write, wb_lv_value newval) {
    if (frameno < 0 || frameno >= L->nframes || frameno >= 512) return 0;
    /* A BYTECODE frame keeps its locals in REGISTERS, not in an env, so the env
     * walk below found nothing and `debug.getlocal(1, i)` inside VM code answered
     * nil for every index -- including its own parameters. The proto's rname[]
     * maps a slot to its declared name and fregs[] is the live register window. */
    if (L->fregs[frameno]) {
        wb_lv_func *fn = L->frames[frameno];
        bc_proto *bp = (fn && fn->bc) ? fn->bc : NULL;
        wb_lv_value *regs = L->fregs[frameno];
        if (!bp || idx < 1 || idx > 256) return 0;
        /* Slots are NOT the same as the index: rname[] is register-addressed and a
         * finished block leaves a hole (`do local a,b,c end` then `local feijao`), while
         * PUC numbers the locals that are ACTIVE at this pc, contiguously. Indexing
         * rname[idx-1] directly answered nil at slot 2 and shifted every name by one
         * (db.lua:356 sets slot 3 and expects "AAAA"). */
        int slot = -1, seen = 0;
        if (bp->rname)
            for (int i = 0; i < bp->nrname; i++) {
                if (!bp->rname[i]) continue;
                if (++seen == idx) { slot = i; break; }
            }
        if (slot < 0) return 0;                 /* past the declared locals */
        const char *nm = bp->rname[slot];
        if (write) { regs[slot] = newval; if (name) *name = nm; return 1; }
        if (val) *val = regs[slot];
        if (name) *name = nm;
        return 1;
    }
    env *fe = L->fenvs[frameno];
    /* the top-level chunk does not go through the call path that records fenvs;
     * fall back to the innermost open scope, which IS that frame's (db.lua and
     * files.lua both call getlocal from a main-chunk loop) */
    int chunkframe = 0;
    if (!fe) {
        /* the top-level chunk keeps no fenvs row: its scopes are the OLDEST on the
         * chain, so take the outermost env and no fnid filter (every env above it
         * belongs to a callee, which has its own frame) */
        env *r = (L->envtop > 0) ? L->envst[L->envtop - 1] : NULL;
        while (r && r->parent) r = r->parent;
        fe = r;
        chunkframe = 1;
    }
    if (!fe) return 0;
    env *chain[64]; int nc = 0;
    env *top = (L->envtop > 0) ? L->envst[L->envtop - 1] : fe;
    void *owner = (void *)L->frames[frameno];
    for (env *c = top; c && nc < 64; c = c->parent) {
        /* only scopes that belong to THIS frame: the callee's scopes are on the
         * same chain, and PUC would not report them for a caller's level */
        if (chunkframe || c->fnid == owner) chain[nc++] = c;
        if (c == fe) break;
    }
    /* A closure's `parent` links lead to the scopes it was DEFINED in, so a query about a
     * CALLER's frame from inside a callee cannot reach the caller's ACTIVE loop scopes:
     * `debug.getlocal(2, i)` from a function called inside `for l in io.lines(f)` listed
     * no "(for state)" slot, and files.lua:428-438 needs the 4th. Open scopes belonging
     * to the same function are therefore added at the FRONT of the chain, which the
     * reverse loop below emits LAST -- after the frame's own scopes, PUC's order. */
    if (L->envst && L->envtop > 0) {
        for (int i = 0; i < L->envtop && nc < 64; i++) {
            env *c = L->envst[i];
            if (!c || c->nord <= 0) continue;
            if (!(chunkframe || c->fnid == owner)) continue;
            int dup = 0;
            for (int k = 0; k < nc; k++) if (chain[k] == c) { dup = 1; break; }
            if (dup) continue;
            memmove(&chain[1], &chain[0], (size_t)nc * sizeof(chain[0]));
            chain[0] = c; nc++;
        }
    }
    if (nc == 0) { chain[0] = fe; nc = 1; }
    else {
        /* `fe` is the scope the frame's CALL created; the walk may not have reached it
         * from the callee's defining chain (a loop scope the caller is inside is not an
         * ancestor of the callee). Insert it at the FRONT so the reverse loop below
         * still emits the outermost scope first and the loop's slots after it -- PUC's
         * order. Collapsing the chain to `fe` alone (what this did) threw away the
         * caller's own locals, so a callee asking about level 2 saw only the loop. */
        int has = 0;
        for (int k = 0; k < nc; k++) if (chain[k] == fe) { has = 1; break; }
        if (!has && nc < 64) {
            memmove(&chain[1], &chain[0], (size_t)nc * sizeof(chain[0]));
            chain[0] = fe; nc++;
        }
    }
    int seen = 0;
    for (int k = nc - 1; k >= 0; k--) {              /* outermost (params) first */
        env *c = chain[k];
        for (int j = 0; j < c->nord; j++) {
            const char *nm = c->ord[j];
            if (!nm) continue;
            if (++seen != idx) continue;
            if (write) {
                env_set(L, c, nm, newval);
                /* the write path must still REPORT the name: d_setlocal returns
                 * it, and leaving *name NULL made strlen(NULL) crash the process
                 * (any real debug.setlocal did -- found via db.lua's f/g block,
                 * which is exactly what the multi-value gethook work hit). */
                if (name) *name = (strncmp(nm, "(for ", 5) == 0) ? "(for state)" : nm;
                if (val) *val = newval;
                return 1;
            }
            if (name) *name = (strncmp(nm, "(for ", 5) == 0) ? "(for state)" : nm;
            if (val) *val = env_local_read(L, c, nm);
            return 1;
        }
    }
    return 0;
}

/* The quantity the collector paces on: the same estimate count reports, i.e.
 * reachable bytes plus everything allocated since the last collection. */
size_t wb_lv_gc_pace_bytes(wb_lv *L) {
    if (!L) return 0;
    size_t since = L->gc_alloc_since;
    return L->gc_live_bytes + since;
}

size_t wb_lv_gc_count(wb_lv *L) {
    if (!L) return 0;
    if (!L->gc_live_valid) return L->arena_bytes / 1024;   /* nothing swept yet */
    /* Live set from the last sweep plus everything allocated since: it rises as
     * a program allocates and falls when a cycle reclaims, which is what Lua's
     * 'count' does and what gc.lua's dosteps() asserts. */
    size_t since = (L->arena_bytes > L->gc_arena_at_collect)
                 ? L->arena_bytes - L->gc_arena_at_collect : 0;
    if (getenv("WUA_GB"))
        fprintf(stderr, "GB live=%zu str=%zu since=%zu arena=%zu used=%zu\n",
                L->gc_live_bytes, L->str_bytes, since, L->arena_bytes, L->arena_used);
    /* lstr_bytes, not str_bytes: short strings are interned forever (protos and the
     * AST hold identifier pointers), so counting them made "count" grow without
     * bound and never fall -- gc.lua's `count <= m + 1` at :477 saw a 4 KB residue
     * that was dead short strings. Long strings ARE swept, so they can be counted. */
    return (L->gc_live_bytes + since) / 1024;
}

/* Weak-table support for the collector. "Dead this cycle" means a collectable
 * value that the mark phase did not reach -- a string is interned and never
 * collected here, so only tables and closures can qualify. */
#define GC_WEAK_K 1
#define GC_WEAK_V 2

static int gc_weakness(wb_lv *L, wb_lv_table *t) {
    if (!t || !t->meta) return 0;
    wb_lv_value m = wb_lv_table_get(L, t->meta, wb_lv_str("__mode"));
    if (m.t != WB_LV_STR || !m.as.s) return 0;
    int w = 0;
    for (const char *p = m.as.s; *p; p++) {
        if (*p == 'k') w |= GC_WEAK_K;
        else if (*p == 'v') w |= GC_WEAK_V;
    }
    return w;
}

static int gc_dead_this_cycle(wb_lv *L, wb_lv_value v) {
    if (v.t == WB_LV_TABLE) return !v.as.tab || v.as.tab->gcgen != L->gc_epoch;
    if (v.t == WB_LV_FUNCTION)
        return !v.as.fn || v.as.fn->gcgen != L->gc_epoch;
    return 0;
}

void wb_lv_gc_collect(wb_lv *L) {
    if (!L || L->gc_running) return;      /* a finalizer must not re-enter */
    L->gc_running = 1;
    L->gc_epoch++;
    if (L->gc_epoch == 0) L->gc_epoch = 1;

    gctx g; g.L = L; g.wk = NULL; g.wn = 0; g.wcap = 0;
    g.strs = NULL; g.nstr = 0; g.capstr = 0;   /* the mark set starts empty */

    if (getenv("WUA_GCDBG")) {
        fprintf(stderr, "GCEPOCH %u envtop=%d shadow=%p\n", L->gc_epoch, L->envtop, (void*)L->shadow_env);
        for (int i = 0; i < L->envtop && L->envst; i++) {
            if (!L->envst[i]) { fprintf(stderr, "  env[%d] NULL\n", i); continue; }
            wb_lv_value h = wb_lv_table_get(L, L->envst[i]->t, wb_lv_str("f"));
            fprintf(stderr, "  env[%d]=%p has_f=%d type=%d\n", i, (void*)L->envst[i],
                    h.t != WB_LV_NIL, (int)h.t);
        }
    }
    /* roots: globals, active scopes, value stack, varargs */
    gcadd(&g, L->globals);
    gcadd(&g, L->string_meta);
    for (int i = 0; i < L->envtop && L->envst; i++) {
        if (L->envst[i]) {
            gcadd(&g, L->envst[i]->t); gcadd(&g, L->envst[i]->consts);
            /* a <close> value of an OPEN scope is a root: the scope will call its
             * __close when it exits, so collecting it first ran the finalizer
             * mid-statement (files.lua:220's handle, finalized inside the loop
             * that still used it). */
            for (int k = 0; k < L->envst[i]->nclose; k++) gcmark(&g, L->envst[i]->closev[k]);
            /* BOXES ARE ROOTS. A captured local keeps its value in a box that only the
             * env and the closures pointing at it reference -- neither of which the
             * collector walked, so a boxed local's value could be swept while it was
             * still in scope. Measured: `local C = setmetatable({}, {__mode="kv"})` plus
             * one closure capturing C left C's weak entries permanently uncleared
             * (`C[1] == nil` false where the reference says true), because the table had
             * been collected out from under the box. */
            for (int k = 0; L->envst[i]->boxv && k < L->envst[i]->nbox; k++)
                if (L->envst[i]->boxv[k]) gcmark(&g, *L->envst[i]->boxv[k]);
        }
    }
    for (int i = 0; i < L->sp && i < L->scap; i++) gcmark(&g, L->stk[i]);
    /* Bytecode registers and closure boxes: values live there across
     * instruction boundaries, and a call can collect. Without this the VM could
     * hold a freed table in a register. */
    for (int vri = 0; vri < L->nvmroots && vri < 64; vri++) {
        wb_lv_vmroot *vr = &L->vmroots[vri];
        if (vr->n < 0 || vr->n > 256 || vr->ncells < 0 || vr->ncells > 256) continue;
        for (int i = 0; i < vr->n && vr->r; i++) gcmark(&g, vr->r[i]);
        for (int i = 0; i < vr->ncells && vr->cells; i++) if (vr->cells[i]) gcmark(&g, *vr->cells[i]);
    }
    for (int i = 0; i < L->nva && L->va; i++) gcmark(&g, L->va[i]);
    /* The RUNNING function, the frame stack and the installed hook are roots.
     * They are reachable only through L, so a collection during a call could
     * reclaim the closure that is executing -- or the hook -- and the frame
     * stack then reported a name read out of reused memory (a return event
     * named "stderr" in a script that never mentions it). */
    if (L->hook_fn.t != WB_LV_NIL) gcmark(&g, L->hook_fn);
    if (L->cur_cf.t != WB_LV_NIL) gcmark(&g, L->cur_cf);
    if (L->cur_fn) {
        wb_lv_value fv; fv.t = WB_LV_FUNCTION; fv.as.fn = L->cur_fn; gcmark(&g, fv);
    }
    for (int i = 0; i < L->nframes && i < 512; i++)
        if (L->frames[i]) {
            wb_lv_value fv; fv.t = WB_LV_FUNCTION; fv.as.fn = L->frames[i]; gcmark(&g, fv);
        }

    /* propagate through entries, metatables and function environments.
     * A table whose metatable carries __mode = "k"/"v"/"kv" is WEAK on that
     * side: those references do not keep their targets alive, which is what
     * makes a weak table a cache rather than a leak. Without this the entries
     * never disappeared, so `while x[1] do ... end` (closure.lua) could never
     * end -- it waits for the collector to clear a weak value. */
    /* Weak-key tables are EPHEMERONS: an entry's value keeps anything alive
     * only when its key is itself reachable, and that value can reach another
     * key of the same table -- so propagate until nothing new is found.
     * Marking weak-key values unconditionally (what this did before) makes
     * every entry in such a chain immortal: gc.lua:337 `next(a) == nil` never
     * holds after `x` dies. */
    /* Two passes: the first marks everything reachable from the roots, the
     * second separates finalizable objects. It MUST come after the first: gcadd
     * only queues a table and the propagation loop is what stamps gcgen, so
     * asking "is this reachable?" before that loop has run says no to objects
     * that are plainly alive -- io.output's handle is a global and was finalized
     * mid-loop, closing the file and sending the rest of the writes to stdout. */
    int changed = 1;
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1) {
            /* Objects that carry a __gc are separated for finalization BEFORE
             * weak entries are cleared, and their metatable is kept: a __gc
             * stored in a weak table reachable only through such a metatable is
             * swept and its finalizer never runs (gc.lua:438-443). Only the
             * metatable is marked, not the object's contents -- a value the
             * dying object merely held must stay dead (gc.lua:305-313). */
            for (int i = 0; i < L->mtab_n; i++) {
                wb_lv_table *t = L->mtab[i];
                if (!t || t->gc_done) continue;
                if (t->gcgen == L->gc_epoch) continue;
                if (t->meta) gcadd(&g, t->meta);
                t->gc_fin = 1;
            }
        }
        changed = 1;
      while (changed) {
        changed = 0;
        for (int i = 0; i < g.wn; i++) {
            wb_lv_table *t = g.wk[i];
            int before = g.wn;
            if (t->meta) gcadd(&g, t->meta);
            int weak = gc_weakness(L, t);
            /* The array part holds values, not hash entries: without tracing it a sequence
             * element is unreachable to the collector, which cleared live weak values in it
             * (wb_lv_script_test's weak probes) and reported a footprint that ignored the
             * whole array. Strings are never weak-collectable, so they are pinned here. */
            for (size_t j = 0; j < t->alen; j++) {
                wb_lv_value av = t->aidx[j];
                if (av.t == WB_LV_NIL) continue;
                if ((weak & GC_WEAK_V) && av.t != WB_LV_STR) continue;
                if (av.t == WB_LV_STR && av.as.s) strset_add(&g, (char *)av.as.s);
                gcmark(&g, av);
            }
            if (t->e) for (size_t j = 0; j < t->cap; j++) {
                wb_lv_kv *kv = &t->e[j];
                if (!kv->used || kv->tomb) continue;
                if (kv->dead) continue;          /* a released key is not a root */
                /* STRINGS ARE NOT WEAK-COLLECTABLE: an entry whose key or value is a
                 * string survives the cycle no matter what __mode says, so the string
                 * must stay alive and keep counting. Without this the sweep freed the
                 * 2^22-byte string that gc.lua:460-468 keeps as a key with a number
                 * value, and collectgarbage("count") dropped 4 MB too much. */
                {
                    /* An entry survives unless the cycle is about to drop it, and a
                     * surviving entry keeps its string key/value alive (strings are
                     * never weak-collectable). When it DOES die, both sides go -- that
                     * is how `a[bigstring] = {}` releases its 4 MB key in gc.lua:461. */
                    int dies =
                        ((weak & GC_WEAK_V) && kv->v.t != WB_LV_STR && gc_dead_this_cycle(L, kv->v)) ||
                        ((weak & GC_WEAK_K) && kv->k.t != WB_LV_STR && gc_dead_this_cycle(L, kv->k));
                    if (!dies) {
                        if (kv->k.t == WB_LV_STR && kv->k.as.s) strset_add(&g, (char *)kv->k.as.s);
                        if (kv->v.t == WB_LV_STR && kv->v.as.s) strset_add(&g, (char *)kv->v.as.s);
                    }
                }
                if (weak & GC_WEAK_K) {
                    /* the value counts only once the key is alive */
                    if (!(weak & GC_WEAK_V) && kv->k.t != WB_LV_NIL &&
                        !gc_dead_this_cycle(L, kv->k))
                        gcmark(&g, kv->v);
                } else {
                    gcmark(&g, kv->k);
                    if (!(weak & GC_WEAK_V)) gcmark(&g, kv->v);
                }
            }
            if (g.wn != before) changed = 1;
        }
      }
    }

    /* Live-set estimate for collectgarbage("count"): every table the mark phase
     * reached, with its entry array. Tables are the only heap objects the arena
     * holds besides strings, so this tracks a script's real footprint closely
     * enough for the "count drops after a cycle" contract. */
    {
        size_t live = 0;
        for (int i = 0; i < g.wn; i++) {
            wb_lv_table *t = g.wk[i];
            /* COUNT, not cap: a table slots `cap` entries but holds `count`, and the
             * slack made a one-entry table weigh 3.5 KB -- gc.lua:477's `count <= m+1`
             * saw a 4 KB residue from the weak table the block creates and the
             * reference (whose figure is allocator usage) saw 0.6 KB. */
            live += sizeof(wb_lv_table) + t->count * sizeof(wb_lv_kv) + t->acap * sizeof(wb_lv_value);
        }
        L->gc_live_bytes = live;
        L->gc_arena_at_collect = L->arena_bytes;
        L->gc_alloc_since = 0;
        L->gc_live_valid = 1;
    }

    /* Sweep the long strings: an unmarked one is unreachable, so its bytes stop
     * counting as live (gc.lua:465: a 2^22-byte weak key must release 4 MB). The
     * arena cannot return the memory, so the accounting is what changes and the
     * slot is reused by the next long string. */
    {
        int keep = 0;
        /* Long strings ARE arena bytes, so the LIVE figure has to include the ones that
         * survive -- otherwise `count` right after a collection reported 1 KB while the
         * reference reported the 4 MB string still reachable through a weak table
         * (gc.lua:465). */
        size_t keep_bytes = 0;
        for (int i = 0; i < L->nlstr; i++) {
            char *p = L->lstr[i];
            if (!p) continue;
            lstrhdr *hd = WB_LV_LSTRHDR(p);
            /* "Born during this cycle" protects a string from the collection that its own
             * ALLOCATION triggered -- but an explicit collectgarbage() must reclaim what
             * the script already dropped (gc.lua:464 frees a 2^22-byte key with ONE call;
             * with the epoch rule applied there too it took a second one and the count
             * window at :465 failed). */
            if (!L->gc_explicit && hd->gen == L->gc_birth_epoch) { keep_bytes += sizeof(*hd) + hd->len + 1; L->lstr[keep++] = p; continue; }
            if (strset_has(&g, p)) { keep_bytes += sizeof(*hd) + hd->len + 1; L->lstr[keep++] = p; }
            else {
                if (L->str_bytes >= hd->len + 1) L->str_bytes -= hd->len + 1;
                else L->str_bytes = 0;
                if (L->lstr_bytes >= hd->len + 1) L->lstr_bytes -= hd->len + 1;
                else L->lstr_bytes = 0;
                if (L->nlstr_dead >= L->clstr_dead) {
                    int nc = L->clstr_dead ? L->clstr_dead * 2 : 32;
                    char **nd = (char **)wb_lv_arena_alloc(L, (size_t)nc * sizeof(char *));
                    if (nd) {
                        if (L->nlstr_dead) memcpy(nd, L->lstr_dead, (size_t)L->nlstr_dead * sizeof(char *));
                        L->lstr_dead = nd; L->clstr_dead = nc;
                    }
                }
                if (L->nlstr_dead < L->clstr_dead) L->lstr_dead[L->nlstr_dead++] = NULL;
            }
        }
        L->nlstr = keep;
        L->gc_live_bytes += keep_bytes;
        L->gc_birth_epoch++;      /* from here on, everything in the registry predates a cycle */
    }

    /* Weak VALUES are cleared before the finalizers, weak KEYS after them.
     * Measured against lua54ref on gc.lua:312-315: for the SAME object it
     * reports __mode='v' key == nil (that entry is gone) while the __mode='k'
     * table still holds it. One pass in either order gets one of the two
     * wrong. */
    for (int i = 0; i < g.wn; i++) {
        wb_lv_table *t = g.wk[i];
        int weak = gc_weakness(L, t);
        if (!weak) continue;
        /* Weak VALUES in the array part: an integer key is never collectable, so only the
         * value can die, and leaving it in place made a __mode='v' table keep reporting a
         * garbage element until something else touched the hash. */
        if (weak & GC_WEAK_V) for (size_t j = 0; j < t->alen; j++) {
            if (t->aidx[j].t == WB_LV_NIL) continue;
            if (gc_dead_this_cycle(L, t->aidx[j])) { t->aidx[j] = wb_lv_nil(); t->seq_dirty = 1; }
        }
        if (!t->e) continue;
        for (size_t j = 0; j < t->cap; j++) {
            wb_lv_kv *kv = &t->e[j];
            if (!kv->used || kv->tomb) continue;
            /* A table that is weak on BOTH sides drops an entry when EITHER
             * side is garbage (lua's atomic step), and it does so here, before
             * the finalizers: gc.lua:449 asserts next(x) == nil from inside a
             * __gc for a __mode='kv' table whose two entries each have one dead
             * side. A pure weak-KEY table is different -- its key survives into
             * the finalizer (gc.lua:314) -- so that side stays late. */
            if (((weak & GC_WEAK_V) && gc_dead_this_cycle(L, kv->v)) ||
                ((weak & GC_WEAK_V) && (weak & GC_WEAK_K) && gc_dead_this_cycle(L, kv->k))) {
                /* Leave a TOMBSTONE, not an empty slot: lookups walk the probe
                 * chain and clearing `used` made iteration stop early -- a weak
                 * table with 20 live keys reported 2 entries. */
                kv->used = 1; kv->tomb = 1;
                kv->k = wb_lv_nil(); kv->v = wb_lv_nil();
                t->count--; t->seq_dirty = 1;
            }
        }
    }

    /* finalize unreachable tables that carry __gc */
    for (int i = L->mtab_n - 1; i >= 0; i--) {        /* newest first, like Lua */
        wb_lv_table *t = L->mtab[i];
        if (!t || t->gc_done || !t->meta || !t->gc_fin) continue;
        wb_lv_value f = wb_lv_table_get(L, t->meta, wb_lv_str("__gc"));
        t->gc_fin = 0;
        if (f.t == WB_LV_FUNCTION || f.t == WB_LV_CFUNCTION) {
            wb_lv_value self; self.t = WB_LV_TABLE; self.as.tab = t;
            int save_fin = L->in_finalizer;
            L->in_finalizer = 1;
            wb_lv_call(L, f, &self, 1);
            L->in_finalizer = save_fin;
            t->gc_done = 1;
        }
    }

    /* now the weak KEYS */
    for (int i = 0; i < g.wn; i++) {
        wb_lv_table *t = g.wk[i];
        int weak = gc_weakness(L, t);
        if (!weak || !t->e) continue;
        for (size_t j = 0; j < t->cap; j++) {
            wb_lv_kv *kv = &t->e[j];
            if (!kv->used || kv->tomb) continue;
            if ((weak & GC_WEAK_K) && gc_dead_this_cycle(L, kv->k)) {
                kv->used = 1; kv->tomb = 1;
                kv->k = wb_lv_nil(); kv->v = wb_lv_nil();
                t->count--; t->seq_dirty = 1;
            }
        }
    }

    free(g.wk);
    L->gc_running = 0;
}
/* Called at a statement boundary: no evaluator temporaries are live here, so
 * the root set (globals + env stack + value stack + varargs) is complete. */
void wb_lv_gc_maybe(wb_lv *L) {
    if (!L || L->gc_disabled || L->gc_running) return;
    /* Pacing off the reported estimate (PUC's "collect when it doubles") was
     * tried and REJECTED: it is right for gc.lua:465's scheduling but costs
     * constructs.lua 228.6 s, because a program holding tens of thousands of
     * live tables then allocates 'live' bytes between collections instead of a
     * fixed amount -- the quadratic behaviour the comment below explains. The
     * growth-based pacing stays and the scheduling divergence is recorded as
     * divergent (item 217) rather than paid for with a 200x slowdown. */
    if (L->gc_threshold == 0) L->gc_threshold = 512 * 1024;
    if (L->arena_bytes < L->gc_threshold) return;
    wb_lv_gc_collect(L);
    /* The arena is bump-only: arena_bytes counts everything ever allocated, so
     * doubling it as a threshold made collections exponentially rare (gc.lua's
     * "pace" loop, which waits for count to fall, then ran until killed). The
     * next collection is now scheduled a fixed 512 KB of allocation away, plus
     * half the live set so a big program is not collected on every statement. */
    /* Proportional to the live set, NOT capped. A fixed 2 MB pacing means a
     * program holding 200k live tables (constructs.lua's createcases) pays a
     * full mark-and-sweep every 2 MB of allocation, which is quadratic in the
     * number of live objects: 32k entries took 1.1 s against the reference's
     * 8 ms, and 200k entries never finished. Collecting once per 'live' bytes
     * of allocation keeps the collector's share of the time roughly constant. */
    size_t live = L->gc_live_valid ? L->gc_live_bytes : 0;
    L->gc_threshold = L->arena_bytes + 512 * 1024 + live;
}

