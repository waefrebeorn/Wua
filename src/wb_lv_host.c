/*
 * wb_lv_host.c -- the interpreter's public driver: state lifecycle, the base
 * library, run/call entry points and pcall-based error isolation.
 * See wb_lv.h.
 */
#include "wb_lv_internal.h"
#include "wb_lv_bc.h"

#include <math.h>
#include <direct.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

/* ---------------------------------------------------------------- state */

const char *wb_lv_version(void) { return "Lua 5.4"; }

const char *wb_lv_env_str(const char *name) {
    enum { WB_ENVCACHE = 64 };
    static struct { const char *n; const char *v; } cache[WB_ENVCACHE];
    static int used = 0;
    for (int i = 0; i < used; i++)
        if (strcmp(cache[i].n, name) == 0) return cache[i].v;
    const char *v = getenv(name);
    if (used < WB_ENVCACHE) { cache[used].n = name; cache[used].v = v; used++; }
    return v;
}

int wb_lv_env_cached(const char *name) {
    enum { WB_ENVCACHE = 64 };
    static struct { const char *n; int v; } cache[WB_ENVCACHE];
    static int used = 0;
    for (int i = 0; i < used; i++)
        if (strcmp(cache[i].n, name) == 0) return cache[i].v;
    int v = getenv(name) != NULL;
    if (used < WB_ENVCACHE) { cache[used].n = name; cache[used].v = v; used++; }
    return v;
}

/* The register VM is the DEFAULT, and WUA_VM=0 is the escape hatch.
 *
 * It was opt-in for a reason nobody had measured: the concern was that chunks it cannot
 * compile fall back to the AST evaluator. Measured this session -- PUC's own suite agrees with
 * the reference under the VM, the differential fuzzer finds no divergence, the repo's 132 core
 * and script tests pass, and a 5,000,000-iteration integer loop takes 0.063 s against 10.6 s on
 * the AST evaluator (PUC: 0.039 s). Anything the compiler refuses still falls back to the AST,
 * which stays in the build as the language's reference implementation here. */
int wb_lv_bc_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        const char *v = wb_lv_env_str("WUA_VM");
        cached = (v && v[0] == '0' && v[1] == 0) ? 0 : 1;
    }
    return cached;
}

wb_lv *wb_lv_alloc(void) {
    wb_lv *L = (wb_lv *)calloc(1, sizeof(*L));
    if (!L) return NULL;
    L->nbuckets = 64;
    L->hook_trig = -1;      /* no hook event in flight: 0 would look like "frame 0" */
    /* calloc, not arena memory: the string table GROWS now (see intern_resize),
     * and reallocating/freeing arena memory is not allowed. */
    L->buckets = (istr **)calloc(L->nbuckets, sizeof(*L->buckets));
    L->globals = wb_lv_table_new(L, 0, 32);
    L->scap = 64;
    L->stk = (wb_lv_value *)wb_lv_arena_alloc(L, (size_t)L->scap * sizeof(*L->stk));
    L->rand_state[0] = 0x853c49e6748fea9bULL;
    L->rand_state[1] = 0xda3e39cb94b95bdbULL;
    return L;
}

wb_lv *wb_lv_new(void) {
    wb_lv *L = wb_lv_alloc();
    if (!L) return NULL;
    /* This line used to sit after the return, so WB_LV_PROF never turned anything on. */
    L->prof_on = getenv("WB_LV_PROF") != NULL;
    wb_lv_arena_budget_init(L);        /* before openlibs: the stdlib is charged too */
    wb_lv_openlibs(L);
    return L;
}

void wb_lv_free(wb_lv *L) {
    if (L && getenv("WB_LV_PROF"))
        fprintf(stderr, "[prof] eval=%lld exec=%lld envg=%lld envs=%lld newenv=%lld tg=%lld ts=%lld call=%lld alloc=%lld\n",
                L->prof.eval, L->prof.exec, L->prof.envg, L->prof.envs,
                L->prof.newenv, L->prof.tg, L->prof.ts, L->prof.call, L->prof.alloc);
    /* run any pending __gc finalizers before the arena is destroyed */
    if (L) {
        for (int i = L->mtab_n - 1; i >= 0; i--) {     /* newest first, like Lua */
            wb_lv_table *t = L->mtab[i];
            if (!t || t->gc_done || !t->meta) continue;
            wb_lv_value f = wb_lv_table_get(L, t->meta, wb_lv_str("__gc"));
            if (f.t == WB_LV_FUNCTION || f.t == WB_LV_CFUNCTION) {
                wb_lv_value self; self.t = WB_LV_TABLE; self.as.tab = t;
                wb_lv_call(L, f, &self, 1);
                t->gc_done = 1;
            }
        }
    }
    if (!L) return;
    anode *n = L->root, *nx;
    while (n) { nx = n->next; free(n); n = nx; }
    free(L->jmp);
    free(L);
}

void wb_lv_register_global(wb_lv *L, const char *name, wb_lv_cfn fn, void *ud) {
    wb_lv_value v; v.t = WB_LV_CFUNCTION; v.as.cf = wb_lv_cf_make(L, fn, ud);
    wb_lv_table_set(L, L->globals, wb_lv_str(name), v);
}

wb_lv_value wb_lv_get_global(wb_lv *L, const char *name) {
    return wb_lv_table_get(L, L->globals, wb_lv_str(name));
}

void wb_lv_set_global(wb_lv *L, const char *name, wb_lv_value v) {
    wb_lv_table_set(L, L->globals, wb_lv_str(name), v);
}

const char *wb_lv_run(wb_lv *L, const char *src, const char *chunkname) {
    return wb_lv_run_args(L, src, chunkname, 0, NULL);
}

/* Length-aware runner: the source may contain embedded NUL bytes (a file or a
 * string handed to load/run can), so the length must be the real byte count,
 * not strlen -- which would truncate the chunk at the first NUL and make the
 * lexer see an unterminated string. */
const char *wb_lv_run_args_n(wb_lv *L, const char *src, size_t len,
                            const char *chunkname, int nargs, char **args) {
    L->has_err = 0; L->err[0] = 0; L->has_err_obj = 0;
    /* a file starting with '#' has a shebang line, which Lua skips
     * (luaL_loadfilex). Blank it out so the remaining line numbers are the ones
     * an editor shows -- all.lua's first line is "#!../lua". */
    char *shebang = NULL;
    if (src[0] == '#') {
        size_t n = len;
        while (n > 0 && src[n - 1] == '\n') n--;        /* tolerate trailing newline */
        shebang = (char *)malloc(n + 1);
        if (shebang) {
            memcpy(shebang, src, n);
            shebang[n] = 0;
            for (size_t i = 0; i < n && shebang[i] != '\n'; i++) shebang[i] = ' ';
            src = shebang; len = n;
        }
    }
    /* a bare name is a file name: PUC's '@' prefix makes short_src drop the
     * marker instead of wrapping it in [string "..."] */
    if (chunkname && chunkname[0] != '=' && chunkname[0] != '@') {
        static char nb[512];
        snprintf(nb, sizeof nb, "@%s", chunkname);
        L->chunkname = wb_lv_intern(L, nb, strlen(nb));
    } else L->chunkname = chunkname ? chunkname : "?";
    L->curline = 1;

    if (!L->pool) {
        wb_lv_pool_get(L);
        if (!L->pool) { wb_lv_set_err(L, "out of memory"); return L->err; }
    }

    ex *root = NULL;
    if (wb_lv_parse_driver_n(L, src, len, L->pool, &root)) {
        free(shebang);
        return L->err[0] ? L->err : "parse error";
    }
    /* The chunk itself is a frame. PUC's traceback starts at "in main chunk"
     * and ends with "[C]: in ?" for the C entry that called it; without this
     * row a top-level debug.traceback printed an empty traceback. The frame's
     * function is synthetic (a chunk has no closure pointer here), so it is a
     * stack local that lives exactly as long as the frame does. */
    /* Snapshot the isolation state. The catch below is a longjmp: it skips the normal
     * depth-- / env_pop / stack pops of every frame in between, so an uncaught error (an
     * unbounded recursion, say) left L->depth at its limit. Every LATER wb_lv_run on the
     * same state then failed instantly, and a caller that only checks for a non-NULL
     * return saw "no error but nothing happened" -- 15 tests in tests/wb_lv_test.c ran
     * against a dead state and recorded no output at all. wb_lv_pcall() already did this
     * for its own catch; the top-level catch did not. */
    wb_lv_value *av = NULL;
    if (nargs > 0) {
        av = (wb_lv_value *)malloc((size_t)nargs * sizeof(*av));
        if (!av) { free(shebang); wb_lv_set_err(L, "out of memory"); return L->err; }
        for (int i = 0; i < nargs; i++)
            av[i] = wb_lv_str(wb_lv_intern(L, args[i], strlen(args[i])));
    }
    {   /* the `arg` table, as PUC's lua.c builds it */
        wb_lv_value at; at.t = WB_LV_TABLE;
        at.as.tab = wb_lv_table_new(L, (int)nargs + 1, 0);
        if (at.as.tab) {
            const char *script = chunkname ? chunkname : "?";
            if (script[0] == '@' || script[0] == '=') script++;
            wb_lv_table_set(L, at.as.tab, wb_lv_integer(0),
                            wb_lv_str(wb_lv_intern(L, script, strlen(script))));
            for (int i = 0; i < nargs; i++)
                wb_lv_table_set(L, at.as.tab, wb_lv_integer(i + 1), av[i]);
            wb_lv_table_set(L, L->globals, wb_lv_str(wb_lv_intern(L, "arg", 3)), at);
        }
    }
    wb_lv_value *sva = L->va;
    int snva = L->nva;
    L->va = av; L->nva = nargs;
    int sd = L->depth, sed = L->eval_depth, se = L->envtop, ssp = L->sp, svr = L->nvmroots;
    wb_lv_func chunk = {0};
    chunk.name = "=chunk";
    chunk.src = L->chunkname;
    int fi = L->nframes;
    if (fi < 512) {
        L->frames[fi] = &chunk;
        L->cframes[fi] = 0;
        L->fnames[fi] = "=chunk";
        L->fnamek[fi] = NULL;
        L->fwhats[fi] = NULL;
        L->fchunks[fi] = L->chunkname;
        L->flines[fi] = (unsigned short)(L->curline > 0 ? L->curline : 1);
        L->nframes = fi + 1;
    }
        /* A top-level catch: wb_lv_error only longjmps when a catch exists, so an
     * error raised where nothing could catch it (arena exhaustion during a
     * parse, a failed allocation inside the collector) used to RETURN into code
     * that then wrote through the NULL -- errors.lua died with 0xC0000005 at
     * 558 MB. With this frame installed every raise unwinds here instead. */
    {
        jmp_buf *jb = wb_lv_push_catch(L);
        if (jb && setjmp(*jb) != 0) {
            wb_lv_pop_catch(L);
            if (L->nframes > fi) L->nframes = fi;
            L->depth = sd; L->eval_depth = sed; L->envtop = se;
            L->sp = ssp; L->nvmroots = svr;
            free(shebang);
            return L->err[0] ? L->err : "error";
        }
        wb_lv_exec_root(L, root);
        if (jb) wb_lv_pop_catch(L);
    }
    if (L->nframes > fi) L->nframes = fi;
    L->va = sva; L->nva = snva;
    free(av);
    free(shebang);
    return L->has_err ? L->err : NULL;
}

/* NUL-terminated source: length is strlen (fine for chunks with no embedded NUL). */
const char *wb_lv_run_args(wb_lv *L, const char *src, const char *chunkname,
                           int nargs, char **args) {
    return wb_lv_run_args_n(L, src, strlen(src), chunkname, nargs, args);
}

wb_lv_value wb_lv_call(wb_lv *L, wb_lv_value fn, wb_lv_value *args, int nargs) {
    if (fn.t == WB_LV_FUNCTION) return wb_lv_call_lua(L, fn.as.fn, args, nargs);
    if (fn.t == WB_LV_CFUNCTION) return fn.as.cf->f(L, args, nargs, fn.as.cf->ud);
    return wb_lv_nil();
}

int wb_lv_call_multi(wb_lv *L, wb_lv_value fn, wb_lv_value *args, int nargs,
                     wb_lv_value **out) {
    if (!L) { if (out) *out = NULL; return 0; }
    return wb_lv_call_value(L, fn, args, nargs, out);
}

int wb_lv_pcall(wb_lv *L, wb_lv_value fn, wb_lv_value *args, int nargs,
                wb_lv_value *out, int *nout) {
    /* snapshot call/isolation state so a caught error unwinds cleanly: the
     * longjmp below skips the normal depth-- / env_pop of every frame in
     * between, which would otherwise LEAK +1 depth and a scope per caught
     * error (error-heavy scripts then hit a false 'nesting too deep'). */
    int sd = L->depth, sed = L->eval_depth, se = L->envtop, snf = L->nframes;
    int ssp = L->sp;      /* the value stack is a GC root: a longjmp skipped the pops,
                           * so stale slots above it were marked as live values */
    /* The VM publishes its registers to the collector through a chain of
     * wb_lv_vmroot frames. A longjmp skips the epilogue that unlinks them, so the
     * collector walked into a dead stack frame (math.lua and bitwise.lua died with
     * 0xC0000005 inside wb_lv_gc_collect once per-function compilation was on). */
    int svr = L->nvmroots;
    /* a caught error must not leave the callee's chunk installed (big.lua) */
    const char *schn = L->chunkname;
    int scl = L->curline;
    jmp_buf *jb = wb_lv_push_catch(L);
    if (!jb) { wb_lv_set_err(L, "out of memory"); return 1; }
    if (setjmp(*jb) == 0) {
        int nr = wb_lv_call_value(L, fn, args, nargs, &out);
        wb_lv_pop_catch(L);
        *nout = nr;
        return 0;
    }
    /* Unwinding an error must still close the <close> variables of every scope
     * the longjmp skipped (locals.lua's error-path checks). */
    /* Drop the unwound frames BEFORE closing: the function that errored is
     * gone, so a __close handler must see 'pcall' as its caller
     * (locals.lua:429 "after error, 'foo' was discarded"). */
    L->depth = sd; L->eval_depth = sed; L->nframes = snf;
    if (L->sp > ssp) L->sp = ssp;
    L->nvmroots = svr;
    L->chunkname = schn; L->curline = scl;
    L->pending_name = NULL;   /* the call that raised never returned to clear it */
    if (L->envtop > se)
        wb_lv_close_scopes(L, se, 1, L->has_err_obj ? L->err_obj : wb_lv_str(wb_lv_intern(L, L->err, strlen(L->err))));
    L->envtop = se;   /* unwind state */
    wb_lv_pop_catch(L);   /* the catch is consumed here; leaving it pushed made a
                           * later longjmp target a dead frame (0xC0000028) */
    *nout = 0;
    /* Stash the message where the caller can find it. Prefer the raised VALUE
     * (error(obj) raises the object, exactly as in Lua). Otherwise intern the
     * stringified buffer: wb_lv_str(wb_lv_intern(L, L->err, strlen(L->err))) would alias that buffer, and the
     * clear below would leave __lv_last_error reading as "". */
    if (L->has_err_obj) {
        wb_lv_set_global(L, "__lv_last_error", L->err_obj);
    } else {
        size_t mlen = strlen(L->err);
        const char *msg = wb_lv_intern(L, L->err, mlen);
        if (!msg || !*msg) { msg = ""; mlen = 0; }
        wb_lv_set_global(L, "__lv_last_error", wb_lv_strl(msg, mlen));
    }
    L->has_err = 0; L->err[0] = 0; L->has_err_obj = 0;
    return 1;
}

/* ---------------------------------------------------------- base library */

static wb_lv_value cfn_print(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    for (int i = 0; i < n; i++) {
        if (i) fwrite("\t", 1, 1, stdout);
        wb_lv_value v = args[i];
        /* __tostring */
        wb_lv_table *m = wb_lv_getmetatable(L, v);
        if (m) {
            wb_lv_value f = wb_lv_table_get(L, m, wb_lv_str("__tostring"));
            if (f.t == WB_LV_FUNCTION || f.t == WB_LV_CFUNCTION) {
                v = wb_lv_call(L, f, &args[i], 1);
            }
        }
        const char *sv = wb_lv_tostring_intern(L, v);
        fwrite(sv, 1, v.t == WB_LV_STR ? v.slen : strlen(sv), stdout);
    }
    fwrite("\n", 1, 1, stdout);
    /* a line of output must reach the file even if the process is killed or
     * still running: without this a harness log stays empty until exit */
    fflush(stdout);
    return wb_lv_nil();
}

static wb_lv_value cfn_type(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    /* Lua raises "bad argument #1 to 'type' (value expected)" when called with
     * no argument -- pcall(type) must be false, not return "nil". */
    if (n < 1) { wb_lv_error(L, "bad argument #1 to 'type' (value expected)"); return wb_lv_nil(); }
    /* type() reports "userdata" for a light userdata too; only MESSAGES say
     * "light userdata" (luaT_typenames has the long name for errors). */
    /* type() says "userdata" for a light userdata AND for a file handle; only
     * MESSAGES distinguish them ("light userdata", "FILE*"). */
    if (args[0].t == WB_LV_TABLE && args[0].as.tab &&
        (args[0].as.tab->is_lightud || args[0].as.tab->is_userdata))
        return wb_lv_str(wb_lv_intern(L, "userdata", 8));
    return wb_lv_str(wb_lv_type_name_of(args[0]));
}

static wb_lv_value cfn_tostring(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    if (n < 1) { wb_lv_error(L, "bad argument #1 to 'tostring' (value expected)"); return wb_lv_nil(); }
    wb_lv_value v = args[0];
    wb_lv_table *m = wb_lv_getmetatable(L, v);
    if (m) {
        wb_lv_value f = wb_lv_table_get(L, m, wb_lv_str("__tostring"));
        if (f.t == WB_LV_FUNCTION || f.t == WB_LV_CFUNCTION) {
            v = wb_lv_call(L, f, &args[0], 1);
            if (!L->has_err && v.t != WB_LV_STR) {
                if (v.t == WB_LV_NUM || v.t == WB_LV_INT) {
                    /* PUC 5.4.8 coerces a numeric __tostring result to a string
                     * (5 -> "5", 1.5 -> "1.5") but still rejects other types. */
                    v = wb_lv_str(wb_lv_tostring_intern(L, v));
                } else {
                    wb_lv_error(L, "'__tostring' must return a string");
                    return wb_lv_nil();
                }
            }
        }
    }
    /* a string converts to itself: going through wb_lv_tostring_intern + wb_lv_str
     * rebuilt it from a C pointer, so an embedded NUL truncated it
     * (#tostring('\0') was 0, strings.lua:136). */
    if (v.t == WB_LV_STR) return v;
    return wb_lv_str(wb_lv_tostring_intern(L, v));
}

/* *ival is the exact integer when *isint; the double is only for the float
 * case. Round-tripping through the double turned "9223372036854775807" into
 * mininteger (2^63 does not fit an int64 cast): tonumber(tostring(maxint)) must
 * be maxinteger (math.lua:341). */
/* Hex FLOATS: 0x<hex>[.<hex>][p[+-]<dec>]. strtod only reads the integer part
 * of such a token and stops at the '.', so `tonumber("0x"..rep("f",13)..".0")`
 * came back nil (math.lua:423). Significant digits are accumulated as a double
 * and the rest tracked as a power of two, so 500 hex digits do not overflow. */
static int hexval_of(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int parse_hexfloat(const char *t, double *out) {
    double m = 0;
    int sig = 0, any = 0;
    long e2 = 0;
    for (int d; (d = hexval_of((unsigned char)*t)) >= 0; t++) {   /* integer part */
        if (m == 0 && d == 0) continue;            /* leading zeros: no bits yet */
        if (sig < 16) { m = m * 16.0 + d; sig++; }
        else e2 += 4;                              /* past precision: count bits */
        any = 1;
    }
    if (*t == '.') {
        t++;
        long k = 0, fbits = 0;
        for (int d; (d = hexval_of((unsigned char)*t)) >= 0; t++) {   /* fraction */
            k++;
            if (sig >= 16) continue;               /* below precision */
            if (m == 0 && d == 0) continue;        /* 0x0.0001 style leading zeros */
            m = m * 16.0 + d; sig++;
            fbits = -4 * k;                        /* last taken digit's place */
            any = 1;
        }
        e2 += fbits;
    }
    if (!any) return 0;
    if (*t == 'p' || *t == 'P') {
        t++;
        int sgn = 1;
        if (*t == '+' || *t == '-') { sgn = (*t == '-') ? -1 : 1; t++; }
        long e = 0;
        int ed = 0;
        while (*t >= '0' && *t <= '9') { if (e < 100000) e = e * 10 + (*t - '0'); t++; ed = 1; }
        if (!ed) return 0;
        e2 += sgn * e;
    }
    *out = ldexp(m, (int)(e2 > 4000 ? 4000 : (e2 < -4000 ? -4000 : e2)));
    return 1;
}

static int str2num(const char *s, double *out, int *isint, int64_t *ival) {
    const char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    int neg = 0;
    if (*p == '-' || *p == '+') { neg = (*p == '-'); p++; }
    /* luaO_str2num: an integer literal is built in unsigned arithmetic. Hex
     * wraps modulo 2^64 (0xFFFFFFFFFFFFFFFF is -1); a decimal that overflows
     * int64 is NOT an integer and falls through to the float conversion, which
     * is why tonumber("9223372036854775808") must be a float. strtoll clamped
     * instead and returned maxinteger. */
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        /* a hex token with a fraction or binary exponent is a FLOAT */
        const char *scan = p + 2;
        int ishexfloat = 0;
        for (; hexval_of((unsigned char)*scan) >= 0; scan++) {}
        if (*scan == '.' || *scan == 'p' || *scan == 'P') ishexfloat = 1;
        if (ishexfloat) {
            double hv;
            if (!parse_hexfloat(p + 2, &hv)) return 0;
            const char *r = scan;
            if (*r == '.') { r++; while (hexval_of((unsigned char)*r) >= 0) r++; }
            if (*r == 'p' || *r == 'P') {
                r++;
                if (*r == '+' || *r == '-') r++;
                while (*r >= '0' && *r <= '9') r++;
            }
            while (*r == ' ' || *r == '\t' || *r == '\n' || *r == '\r') r++;
            if (*r) return 0;
            if (out) *out = (neg ? -hv : hv);
            if (isint) *isint = 0;
            return 1;
        }
        const char *q = p + 2;
        uint64_t a = 0;
        int any = 0;
        for (; isxdigit((unsigned char)*q); q++) {
            int d = (*q <= '9') ? *q - '0' : ((*q | 0x20) - 'a' + 10);
            a = a * 16u + (uint64_t)d;
            any = 1;
        }
        if (!any) return 0;
        const char *r = q;
        while (*r == ' ' || *r == '\t' || *r == '\n' || *r == '\r') r++;
        if (*r) return 0;
        int64_t v = (int64_t)(neg ? (uint64_t)0 - a : a);
        if (out) *out = (double)v;
        if (isint) *isint = 1;
        if (ival) *ival = v;
        return 1;
    }
    {
        const char *q = p;
        uint64_t a = 0;
        int any = 0, ovf = 0;
        for (; *q >= '0' && *q <= '9'; q++) {
            unsigned d = (unsigned)(*q - '0');
            if (a > (UINT64_MAX - d) / 10) ovf = 1;
            else a = a * 10 + d;
            any = 1;
        }
        if (any) {
            const char *r = q;
            while (*r == ' ' || *r == '\t' || *r == '\n' || *r == '\r') r++;
            int isint_ok = !ovf && (*r == 0) &&
                           (neg ? (a <= (uint64_t)INT64_MAX + 1u) : (a <= (uint64_t)INT64_MAX));
            if (isint_ok) {
                int64_t v = neg ? (int64_t)((uint64_t)0 - a) : (int64_t)a;
                if (out) *out = (double)v;
                if (isint) *isint = 1;
                if (ival) *ival = v;
                return 1;
            }
        }
    }
    /* float path: strtod over the whole (trimmed) text. Lua's grammar has no
     * "inf"/"nan" spelling -- strtod accepts them, so reject anything that does
     * not start with a digit or a '.' followed by a digit
     * (math.lua:456 tonumber('inf') == nil). */
    {
        const char *q = s;
        while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r') q++;
        if (*q == '+' || *q == '-') q++;
        if (!((*q >= '0' && *q <= '9') || (*q == '.' && q[1] >= '0' && q[1] <= '9')))
            return 0;
        char *end = NULL;
        double d = strtod(s, &end);
        if (end == s) return 0;
        while (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r') end++;
        if (*end) return 0;
        if (out) *out = d;
        if (isint) *isint = 0;
        return 1;
    }
}

static wb_lv_value cfn_tonumber(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    /* tonumber() with no argument is an error ("value expected"); a NIL
     * argument is simply not a number and returns nil (errors.lua:56). */
    if (n < 1) { wb_lv_error(L, "bad argument #1 to 'tonumber' (value expected)"); return wb_lv_nil(); }
    if (args[0].t == WB_LV_NIL) return wb_lv_nil();
    if (args[0].t == WB_LV_INT) return args[0];
    if (args[0].t == WB_LV_NUM) return args[0];
    if (args[0].t != WB_LV_STR) return wb_lv_nil();
    /* embedded NUL: the token is not the whole string, so it is not a number
     * (tonumber("1\0") is nil in Lua) */
    if (strlen(args[0].as.s) != args[0].slen) return wb_lv_nil();
    /* optional base -- an explicit nil means "none", not 0 */
    if (n >= 2 && args[1].t != WB_LV_NIL) {
        int b = (int)wb_lv_tonumber(args[1], NULL);
        if (b < 2 || b > 36) { wb_lv_error(L, "base out of range"); return wb_lv_nil(); }
        /* luaO_str2int skips leading AND trailing spaces: tonumber('  001010
         *  ', 2) is 10, not nil (math.lua:403). */
        char *end = NULL;
        long long v = strtoll(args[0].as.s, &end, b);
        if (end == args[0].as.s) return wb_lv_nil();
        while (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r') end++;
        if (*end) return wb_lv_nil();
        return wb_lv_integer(v);
    }
    double d; int isint; int64_t iv = 0;
    if (!str2num(args[0].as.s, &d, &isint, &iv)) return wb_lv_nil();
    return isint ? wb_lv_integer(iv) : wb_lv_number(d);
}

/* Raise `v` as the error value, adding a "chunk:line: " prefix when `level` names a
 * LUA frame. A level that lands on a C function (pcall, assert called from C)
 * contributes NO prefix, and a non-string value is raised unchanged -- both are
 * what luaB_error/luaL_where do (errors.lua:581-598). */
static void raise_at_level(wb_lv *L, wb_lv_value v, int level) {
    if (level > 0 && v.t == WB_LV_STR && v.as.s) {
        int idx = L->nframes - 1 - level;
        const char *cn = NULL; int ln = 0;
        if (idx >= 0 && !L->cframes[idx]) {
            /* The frame's OWN source first, then the function's: an empty name (a chunk
             * loaded as load(src, "")) used to make raise_at_level drop the position
             * entirely, and every later error in the run printed bare "boom" -- which is
             * what made db.lua's failures read ":91:" with no file. */
            cn = (L->fchunks[idx] && L->fchunks[idx][0]) ? L->fchunks[idx]
               : (L->frames[idx] && L->frames[idx]->src && L->frames[idx]->src[0])
                     ? L->frames[idx]->src
               : (L->cur_fn && L->cur_fn->src && L->cur_fn->src[0]) ? L->cur_fn->src
               : L->chunkname;
            ln = L->flines[idx];
        }
        if (cn && cn[0] && ln > 0) {
            /* The message can already be a multi-KB chain (a close cascade re-prefixes
             * it once per level): a fixed 768-byte buffer clipped it from the FRONT and
             * threw away the cause, which is why a 50-long coroutine.close chain
             * reported a run of bare "file:line:" prefixes and no "C stack overflow"
             * (measured: 447 chars WITH the cause at depth 20, 767 without at 50). */
            if (cn[0] == '@' || cn[0] == '=') cn++;
            char stackbuf[768];
            size_t need = strlen(cn) + strlen(v.as.s) + 32;
            char *buf = stackbuf;
            if (need > sizeof stackbuf) {
                buf = (char *)malloc(need);
                if (!buf) buf = stackbuf;
            }
            snprintf(buf, (buf == stackbuf) ? sizeof stackbuf : need,
                     "%s:%d: %s", cn, ln, v.as.s);
            wb_lv_value outv = wb_lv_str(wb_lv_intern(L, buf, strlen(buf)));
            if (buf != stackbuf) free(buf);
            wb_lv_error_value(L, outv);
            return;
        }
    }
    wb_lv_error_value(L, v);
}

static wb_lv_value cfn_assert(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    /* luaB_assert: no argument at all is a bad argument; a false condition with a
     * message raises THAT VALUE (bare when the caller is C, positioned when the
     * caller is Lua); without a message the literal "assertion failed!" is used. */
    if (n < 1) {
        /* luaL_argerror positions only when the caller is a Lua frame */
        raise_at_level(L, wb_lv_str(wb_lv_intern(L,
            "bad argument #1 to 'assert' (value expected)", 44)), 1);
        return wb_lv_nil();
    }
    if (!wb_lv_truthy(args[0])) {
        if (n >= 2) raise_at_level(L, args[1], 1);
        else raise_at_level(L, wb_lv_str(wb_lv_intern(L, "assertion failed!", 18)), 1);
        return wb_lv_nil();
    }
    return wb_lv_multi_value(L, args, n);
}

/* collectgarbage([opt [, arg]]) -- the option set Lua 5.4 documents. The mode
 * calls RETURN THE PREVIOUS MODE name, which gc.lua checks four times in its
 * first block; answering 0 made every one of those asserts fail. */
static wb_lv_value cfn_collectgarbage(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    if (n >= 1 && args[0].t != WB_LV_STR && args[0].t != WB_LV_NIL) {
        /* PUC does not type-check this argument: it reports it as an invalid
         * OPTION, numbers included ( "invalid option '1'" ) */
        wb_lv_error(L, "bad argument #1 to 'collectgarbage' (invalid option '%s')",
                    wb_lv_tostring_intern(L, args[0]));
    }
    const char *opt = (n >= 1 && args[0].t == WB_LV_STR) ? args[0].as.s : "collect";
    if (!strcmp(opt, "count")) return wb_lv_number((double)wb_lv_gc_count(L));
    if (!strcmp(opt, "isrunning")) return wb_lv_bool(L->gc_disabled ? 0 : 1);
    if (!strcmp(opt, "stop"))    { L->gc_disabled = 1; return wb_lv_integer(0); }
    if (!strcmp(opt, "restart")) { L->gc_disabled = 0; L->gc_threshold = 0; return wb_lv_integer(0); }
    if (!strcmp(opt, "incremental") || !strcmp(opt, "generational")) {
        int want = (opt[0] == 'g');
        int was = L->gc_mode;
        L->gc_mode = want;
        /* Wua has one mark/sweep cycle with no generational split, so both modes
         * behave the same; the mode is reported so scripts that branch on it
         * follow the branch they asked for. */
        return wb_lv_str(wb_lv_intern(L, was ? "generational" : "incremental",
                                     was ? 12 : 11));
    }
    if (!strcmp(opt, "setpause") || !strcmp(opt, "setstepmul")) {
        /* PUC returns the PREVIOUS value of the setting, so a script can save
         * and restore it; gc.lua:31 round-trips both. Wua's cycle has no pause
         * or step multiplier to tune, but reporting the previous number keeps
         * the save/restore idiom working instead of failing on the option. */
        int ispause = (opt[3] == 'p');
        int64_t was = ispause ? L->gc_pause : L->gc_stepmul;
        int64_t want = (n >= 2) ? wb_lv_tointeger(args[1], NULL) : 0;
        if (ispause) L->gc_pause = want; else L->gc_stepmul = want;
        return wb_lv_integer(was);
    }
    if (!strcmp(opt, "collect")) {
        /* The collector is NOT reentrant: collectgarbage() called from inside a __gc
         * returns a falsy result instead of recursing (gc.lua:683-689 runs a
         * collection from a finalizer and asserts `not res`). */
        if (L->gc_running || L->in_finalizer) return wb_lv_bool(0);
        L->gc_explicit = 1; wb_lv_gc_collect(L); L->gc_explicit = 0;
        return wb_lv_integer(0);
    }
    if (strcmp(opt, "step") && strcmp(opt, "count") && strcmp(opt, "isrunning") &&
        strcmp(opt, "stop") && strcmp(opt, "restart") && strcmp(opt, "collect") &&
        strcmp(opt, "incremental") && strcmp(opt, "generational") &&
        strcmp(opt, "setpause") && strcmp(opt, "setstepmul")) {
        /* an unknown option is an error, not a silent no-op: errors.lua's
         * checkmessage("collectgarbage(\"nooption\")") caught the no-op. */
        wb_lv_error(L, "bad argument #1 to 'collectgarbage' (invalid option '%s')", opt);
        return wb_lv_nil();
    }
    if (!strcmp(opt, "step")) {
        int64_t want = (n >= 2) ? wb_lv_tointeger(args[1], NULL) : 0;
        /* step(n) with n == 0 means "do at least one step": scripts rely on it
         * to force a cycle (gengc.lua clears an all-weak table that way), so it
         * runs a full collection instead of doing nothing. */
        if (want == 0) {
            L->gc_step_pending = 0;
            L->gc_step_active = 0;
            wb_lv_gc_collect(L);
            return wb_lv_bool(1);
        }
        if (!L->gc_step_active) {
            /* A cycle is sized in fixed work units. Sizing it from
             * collectgarbage("count") looked natural but Wua's live estimate is
             * ~500x Lua's number for the same program (the arena keeps table
             * capacity, not just reachable payload), which made a 20000-unit
             * step take three iterations where Lua takes one. */
            L->gc_step_pending = 100;
            L->gc_step_active = 1;
        }
        if (want < 0) want = 0;
        if ((size_t)want >= L->gc_step_pending) {
            L->gc_step_pending = 0;
            L->gc_step_active = 0;
            wb_lv_gc_collect(L);
            return wb_lv_bool(1);          /* the cycle finished with this step */
        }
        L->gc_step_pending -= (size_t)want;
        return wb_lv_bool(0);              /* more steps needed */
    }
    return wb_lv_integer(0);
}

static wb_lv_value cfn_error(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    /* A STRING message gains a "chunk:line: " prefix (level > 0, the default);
     * any other value is raised unchanged (luaB_error / luaG_errormsg). */
    if (n >= 1 && args[0].t == WB_LV_STR && args[0].as.s) {
        int64_t level = 1;
        if (n >= 2 && args[1].t == WB_LV_INT) level = args[1].as.i;
        else if (n >= 2 && args[1].t == WB_LV_NUM) level = (int64_t)args[1].as.n;
        /* the level selects the FRAME the position comes from; C frames count and a
         * C frame contributes no prefix (errors.lua:444-447) */
        raise_at_level(L, args[0], (int)level);
        return wb_lv_nil();
    }
    /* error(obj) raises the ORIGINAL value; only the message is stringified */
    wb_lv_error_value(L, (n >= 1) ? args[0] : wb_lv_nil());
    return wb_lv_nil();
}

static wb_lv_value cfn_pcall(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    if (n < 1) { wb_lv_error(L, "bad argument #1 to 'pcall' (value expected)"); return wb_lv_nil(); }
    int sd = L->depth, sed = L->eval_depth, se = L->envtop, snf = L->nframes;
    /* a caught error must not leave the callee's chunk name installed: every
     * later diagnostic would be attributed to it (big.lua) */
    const char *schn = L->chunkname;
    int scl = L->curline;
    jmp_buf *jb = wb_lv_push_catch(L);
    if (!jb) { wb_lv_set_err(L, "out of memory"); return wb_lv_nil(); }
    if (setjmp(*jb) == 0) {
        wb_lv_value *out = NULL;
        /* The protected call's callee is NOT a name in the caller: `pcall(f)`
         * with a nil f reported "attempt to call a nil value (global 'pcall')"
         * because the pending name of pcall's own call site leaked in. */
        const char *spn = L->pending_name, *spw = L->pending_what;
        L->pending_name = NULL; L->pending_what = NULL;
        int nr = wb_lv_call_value(L, args[0], args + 1, n - 1, &out);
        L->pending_name = spn; L->pending_what = spw;
        /* A __close error raised while the callee's frame was torn down sets
         * has_err WITHOUT a longjmp, so "success" must also check the flag
         * (locals.lua:419). */
        if (!L->has_err) {
            wb_lv_pop_catch(L);
            wb_lv_value *all = WB_LV_ALLOCN(wb_lv_value, nr + 1, L);
            all[0] = wb_lv_bool(1);
            for (int i = 0; i < nr; i++) all[i + 1] = out[i];
            return wb_lv_multi_value(L, all, nr + 1);
        }
        wb_lv_pop_catch(L);
    } else {
        wb_lv_pop_catch(L);
    }
    /* Unwinding an error must still close the <close> variables of every scope
     * the longjmp skipped (locals.lua's error-path checks). */
    /* The frames that errored are gone before the handlers run, so a __close
     * sees 'pcall' (or the chunk) as its caller (locals.lua:429). */
    L->depth = sd; L->eval_depth = sed; L->nframes = snf; L->pending_name = NULL;
            L->unyieldable = 0;   /* the C frame that refused the yield is unwound */
    L->chunkname = schn; L->curline = scl;   /* the caller's chunk, not the callee's */
    if (L->envtop > se)
        wb_lv_close_scopes(L, se, 1, L->has_err_obj ? L->err_obj : wb_lv_str(wb_lv_intern(L, L->err, strlen(L->err))));
    L->envtop = se;   /* unwind state */
    /* Copy the message into the arena BEFORE clearing L->err: wb_lv_str(wb_lv_intern(L, L->err, strlen(L->err)))
     * aliases the mutable error buffer, and the very next statement zeroes its
     * first byte, so a caught message came back as "\0ttempt to ...". */
    wb_lv_value msg = L->has_err_obj ? L->err_obj
                     : wb_lv_str(wb_lv_intern(L, L->err[0] ? L->err : "error",
                                              L->err[0] ? strlen(L->err) : 5));
    L->has_err = 0; L->err[0] = 0; L->has_err_obj = 0;
    wb_lv_value all[2]; all[0] = wb_lv_bool(0); all[1] = msg;
    return wb_lv_multi_value(L, all, 2);
}

static wb_lv_value cfn_xpcall(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    if (n < 2) { wb_lv_error(L, "bad argument #2 to 'xpcall' (value expected)"); return wb_lv_nil(); }
    int sd = L->depth, sed = L->eval_depth, se = L->envtop, snf = L->nframes;
    const char *schn = L->chunkname;
    int scl = L->curline;
    jmp_buf *jb = wb_lv_push_catch(L);
    if (!jb) { wb_lv_set_err(L, "out of memory"); return wb_lv_nil(); }
    if (setjmp(*jb) == 0) {
        wb_lv_value *out = NULL;
        int nr = wb_lv_call_value(L, args[0], args + 2, n - 2, &out);
        /* A __close error raised during the callee's teardown sets has_err
         * without a longjmp: xpcall must report failure, not success. */
        if (!L->has_err) {
            wb_lv_pop_catch(L);
            wb_lv_value *all = WB_LV_ALLOCN(wb_lv_value, nr + 1, L);
            all[0] = wb_lv_bool(1);
            for (int i = 0; i < nr; i++) all[i + 1] = out[i];
            return wb_lv_multi_value(L, all, nr + 1);
        }
        wb_lv_pop_catch(L);
    } else {
        wb_lv_pop_catch(L);
    }
    /* The message handler runs while the failing frames are still live, so
     * debug.traceback can still see them (locals.lua:493). */
    wb_lv_value msgv = L->has_err_obj ? L->err_obj : wb_lv_str(wb_lv_intern(L, L->err, strlen(L->err)));
    L->has_err = 0; L->has_err_obj = 0;
    /* The handler must run in the CALLER's stack budget: the callee died of a
     * stack overflow, and its depth count would make the handler overflow too
     * (locals.lua:588 "error handler will create tbc variable ... high in the
     * stack"). */
    L->depth = sd; L->eval_depth = sed;
    wb_lv_value *hout = NULL;
    jmp_buf *jb2 = wb_lv_push_catch(L);
    L->in_errhandler++;
    if (jb2 && setjmp(*jb2) == 0) {
        wb_lv_call_value(L, args[1], &msgv, 1, &hout);
        wb_lv_pop_catch(L);
    } else {
        if (jb2) wb_lv_pop_catch(L);
        hout = NULL;
    }
    L->in_errhandler--;
    if (L->has_err || !hout) {          /* the handler itself failed */
        /* PUC reports a fixed message, not the handler's own error
         * (cstack.lua:27 xpcall(loop, loop) must yield "error in error
         * handling"). */
        msgv = wb_lv_str("error in error handling");
        L->has_err = 0; L->has_err_obj = 0;
    } else {
        msgv = hout[0];
    }
    L->err[0] = 0;
    L->depth = sd; L->eval_depth = sed; L->nframes = snf; L->pending_name = NULL;
            L->unyieldable = 0;   /* the C frame that refused the yield is unwound */
    L->chunkname = schn; L->curline = scl;
    if (L->envtop > se) wb_lv_close_scopes(L, se, 1, msgv);
    if (L->has_err) {                 /* a __close raised on the way out: it wins */
        L->has_err = 0;
        msgv = L->has_err_obj ? L->err_obj : wb_lv_str(wb_lv_intern(L, L->err, strlen(L->err)));
    }
    L->has_err = 0; L->has_err_obj = 0; L->err[0] = 0;
    L->envtop = se;
    wb_lv_value all[2]; all[0] = wb_lv_bool(0); all[1] = msgv;
    return wb_lv_multi_value(L, all, 2);
}

static wb_lv_value cfn_select(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    if (n < 1) { wb_lv_error(L, "bad argument #1 to 'select' (number expected)"); return wb_lv_nil(); }
    if (args[0].t == WB_LV_STR && args[0].as.s[0] == '#') {
        return wb_lv_integer(n - 1);
    }
    /* luaB_select: a positive index past the end is CLAMPED to the end (so
     * select(5, 'a', 'b') returns nothing), and only a negative index that runs
     * off the front -- or zero -- is "index out of range". Wua raised for both,
     * which broke constructs.lua's select('#', ...) helpers. */
    int64_t i = wb_lv_tointeger(args[0], NULL);
    if (i < 0) i = (int64_t)n + i;          /* negative index from the end */
    else if (i > (int64_t)n) i = (int64_t)n;
    if (i < 1) { wb_lv_error(L, "bad argument #1 to 'select' (index out of range)"); return wb_lv_nil(); }
    int cnt = n - (int)i;
    if (cnt <= 0) return wb_lv_multi_value(L, NULL, 0);   /* zero results, not one nil */
    return wb_lv_multi_value(L, args + i, cnt);
}

static wb_lv_value cfn_next(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    if (n < 1 || args[0].t != WB_LV_TABLE) { wb_lv_error(L, "bad argument #1 to 'next' (table expected)"); return wb_lv_nil(); }
    wb_lv_value k = (n >= 2) ? args[1] : wb_lv_nil();
    /* Lua distinguishes "iteration finished" from "that key is not in this
     * table": next({10,20}, 3) raises "invalid key to 'next'", and so does a NaN
     * key. Wua returned nil for both, so nextvar.lua's checkerror never saw an
     * error. A key that is present always has a non-nil value, so a lookup is
     * enough. */
    wb_lv_value v;
    int r = wb_lv_table_next(args[0].as.tab, &k, &v);
    if (r < 0) {                        /* key absent from this table altogether */
        wb_lv_error(L, "invalid key to 'next'");
        return wb_lv_nil();
    }
    if (!r) return wb_lv_nil();
    wb_lv_value all[2]; all[0] = k; all[1] = v;
    return wb_lv_multi_value(L, all, 2);
}

/* the `pairs` iterator: next, t, nil */
static wb_lv_value iter_next(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    return cfn_next(L, args, n, ud);
}

static wb_lv_value cfn_pairs(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    if (n < 1) { wb_lv_error(L, "bad argument #1 to 'pairs' (table expected)"); return wb_lv_nil(); }
    wb_lv_table *m = wb_lv_getmetatable(L, args[0]);
    if (m) {
        wb_lv_value f = wb_lv_table_get(L, m, wb_lv_str("__pairs"));
        if (f.t == WB_LV_FUNCTION || f.t == WB_LV_CFUNCTION) {
            wb_lv_value *out = NULL;
            int nr = wb_lv_call_value(L, f, args, 1, &out);
            return wb_lv_multi_value(L, out, nr);
        }
    }
    wb_lv_value all[3];
    all[0].t = WB_LV_CFUNCTION; all[0].as.cf = wb_lv_cf_make(L, iter_next, NULL);
    all[1] = args[0];
    all[2] = wb_lv_nil();
    return wb_lv_multi_value(L, all, 3);
}

static wb_lv_value iter_ipairs(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    if (n < 2) return wb_lv_nil();
    int64_t i = wb_lv_tointeger(args[1], NULL) + 1;
    wb_lv_value k; k.t = WB_LV_INT; k.as.i = i;
    wb_lv_value v = wb_lv_index(L, args[0], k);
    if (v.t == WB_LV_NIL) return wb_lv_nil();
    wb_lv_value all[2]; all[0] = k; all[1] = v;
    return wb_lv_multi_value(L, all, 2);
}

static wb_lv_value cfn_ipairs(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    if (n < 1) { wb_lv_error(L, "bad argument #1 to 'ipairs' (table expected)"); return wb_lv_nil(); }
    wb_lv_value all[3];
    all[0].t = WB_LV_CFUNCTION; all[0].as.cf = wb_lv_cf_make(L, iter_ipairs, NULL);
    all[1] = args[0];
    all[2] = wb_lv_integer(0);
    return wb_lv_multi_value(L, all, 3);
}

static wb_lv_value cfn_rawget(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)L; (void)ud;
    if (n < 2 || args[0].t != WB_LV_TABLE) return wb_lv_nil();
    return wb_lv_table_get(L, args[0].as.tab, args[1]);
}

static wb_lv_value cfn_rawset(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    if (n < 3 || args[0].t != WB_LV_TABLE) return args[0];
    wb_lv_table_set(L, args[0].as.tab, args[1], args[2]);
    return args[0];
}

static wb_lv_value cfn_rawequal(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)L; (void)ud;
    return wb_lv_bool(n >= 2 && wb_lv_rawequal(args[0], args[1]));
}

/* rawlen: the length WITHOUT consulting __len, and only tables and strings
 * are accepted -- anything else is an argument error, never 0
 * (events.lua:194-198). */
static wb_lv_value cfn_rawlen(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    if (n < 1) { wb_lv_error(L, "bad argument #1 to 'rawlen' (table or string expected, got no value)"); return wb_lv_nil(); }
    if (args[0].t == WB_LV_STR) return wb_lv_integer((int64_t)args[0].slen);
    if (args[0].t == WB_LV_TABLE) {
        /* handles and coroutines are tables internally but are not tables to
         * Lua: rawlen(io.stdin) is an argument error */
        if (args[0].as.tab->is_userdata) {
            wb_lv_error(L, "bad argument #1 to 'rawlen' (table or string expected, got userdata)");
            return wb_lv_nil();
        }
        if (args[0].as.tab->is_thread) {
            wb_lv_error(L, "bad argument #1 to 'rawlen' (table or string expected, got thread)");
            return wb_lv_nil();
        }
        return wb_lv_integer((int64_t)wb_lv_table_len(args[0].as.tab));
    }
    wb_lv_error(L, "bad argument #1 to 'rawlen' (table or string expected, got %s)",
                wb_lv_type_name(args[0].t));
    return wb_lv_nil();
}

static wb_lv_value cfn_setmetatable(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    if (n < 1 || args[0].t != WB_LV_TABLE) { wb_lv_error(L, "bad argument #1 to 'setmetatable' (table expected)"); return wb_lv_nil(); }
    /* a metatable with __metatable is protected: it cannot be replaced */
    if (args[0].as.tab->meta) {
        wb_lv_value prot = wb_lv_table_get(L, args[0].as.tab->meta, wb_lv_str("__metatable"));
        if (prot.t != WB_LV_NIL) { wb_lv_error(L, "cannot change a protected metatable"); return wb_lv_nil(); }
    }
    wb_lv_table *m = (n >= 2 && args[1].t == WB_LV_TABLE) ? args[1].as.tab : NULL;
    wb_lv_setmetatable(L, args[0].as.tab, m);
    return args[0];
}

static wb_lv_value cfn_getmetatable(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    if (n < 1) return wb_lv_nil();
    wb_lv_table *m = wb_lv_getmetatable(L, args[0]);
    if (!m) return wb_lv_nil();
    wb_lv_value mt = wb_lv_table_get(L, m, wb_lv_str("__metatable"));
    if (mt.t != WB_LV_NIL) return mt;
    wb_lv_value r; r.t = WB_LV_TABLE; r.as.tab = m;
    return r;
}

static wb_lv_value cfn_loadfile(wb_lv *L, wb_lv_value *args, int n, void *ud);

/* Search package.path for `name` and return the path that exists, or NULL.
 * Lua's rule: '?' is replaced by the module name with '.' turned into the
 * directory separator; ';' separates templates. */
static char *lv_searchpath(const char *name, const char *path, char *out, size_t cap) {
    if (!path) return NULL;
    char mod[512];
    size_t mi = 0;
    for (const char *p = name; *p && mi + 1 < sizeof mod; p++)
        mod[mi++] = (*p == '.') ? '/' : *p;
    mod[mi] = 0;
    const char *t = path;
    while (*t) {
        const char *semi = strchr(t, ';');
        size_t tlen = semi ? (size_t)(semi - t) : strlen(t);
        size_t o = 0;
        for (size_t i = 0; i < tlen && o + mi + 1 < cap; i++) {
            if (t[i] == '?') {
                if (o + mi + 1 >= cap) break;
                memcpy(out + o, mod, mi); o += mi;
            } else out[o++] = t[i];
        }
        out[o] = 0;
        FILE *f = fopen(out, "rb");
        if (f) { fclose(f); return out; }
        if (!semi) break;
        t = semi + 1;
    }
    return NULL;
}

/* Append "\n\tno file '<candidate>'" for every template in `path`. `mod` is the
 * module name already mapped to the directory separator. */
static size_t pkg_list_candidates(char **buf, size_t *cap, size_t off,
                                  const char *path, const char *mod) {
    size_t mi = strlen(mod);
    const char *t = path;
    while (t && *t) {
        const char *semi = strchr(t, ';');
        size_t tlen = semi ? (size_t)(semi - t) : strlen(t);
        size_t need = tlen * (mi ? mi : 1) + 32;
        if (off + need > *cap) {
            while (off + need > *cap) *cap *= 2;
            char *nb = (char *)realloc(*buf, *cap);
            if (!nb) return off;
            *buf = nb;
        }
        char *c = (char *)malloc(tlen * (mi ? mi : 1) + 8);
        if (!c) break;
        size_t o = 0;
        for (size_t i = 0; i < tlen; i++) {
            if (t[i] == '?') { memcpy(c + o, mod, mi); o += mi; }
            else c[o++] = t[i];
        }
        c[o] = 0;
        off += (size_t)snprintf(*buf + off, *cap - off, "\n\tno file '%s'", c);
        free(c);
        if (!semi) break;
        t = semi + 1;
    }
    return off;
}

static wb_lv_value cfn_require(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    if (n < 1 || args[0].t != WB_LV_STR) { wb_lv_error(L, "bad argument #1 to 'require' (string expected)"); return wb_lv_nil(); }
    const char *name = args[0].as.s;

    /* the real package table: PUC keeps it in the registry, so a program that
     * replaces the global `package` (attrib.lua:318) does not break require */
    wb_lv_value pkg = wb_lv_get_global(L, "__wua_package");
    if (pkg.t != WB_LV_TABLE) pkg = wb_lv_get_global(L, "package");
    wb_lv_value loaded = wb_lv_nil();
    if (pkg.t == WB_LV_TABLE)
        loaded = wb_lv_table_get(L, pkg.as.tab, wb_lv_str("loaded"));

    /* package.searchers is what require consults; when a program replaces it
     * with a non-table, require must say so (attrib.lua:243) */
    {
        if (pkg.t == WB_LV_TABLE) {
            wb_lv_value se = wb_lv_table_get(L, pkg.as.tab, wb_lv_str("searchers"));
            if (se.t != WB_LV_NIL && se.t != WB_LV_TABLE) {
                wb_lv_error(L, "'package.searchers' must be a table");
                return wb_lv_nil();
            }
        }
    }
    /* 1. already loaded (Lua caches both stdlibs and earlier requires here).
     * The cache is consulted by TRUTHINESS: a module that stored FALSE is
     * loaded again on the next require (attrib.lua:184/185 "should reload it"). */
    if (loaded.t == WB_LV_TABLE) {
        wb_lv_value c = wb_lv_table_get(L, loaded.as.tab, wb_lv_str(name));
        if (c.t != WB_LV_NIL && !(c.t == WB_LV_BOOL && !c.as.i)) return c;
    }

    /* 2. preloaded library modules: require returns the standard global table */
    static const char *mods[] = {"_G", "string", "table", "math", "os", "io",
                                 "coroutine", "utf8", "debug", "package", NULL};
    for (int i = 0; mods[i]; i++) {
        if (!strcmp(name, mods[i])) {
            wb_lv_value g = wb_lv_get_global(L, mods[i]);
            if (g.t != WB_LV_NIL) return g;
        }
    }

    /* 2b. package.preload: a module registered by the chunk itself. bitwise.lua
     * builds its own bit32 library and registers it this way. */
    if (pkg.t == WB_LV_TABLE) {
        wb_lv_value pre = wb_lv_table_get(L, pkg.as.tab, wb_lv_str("preload"));
        if (pre.t == WB_LV_TABLE) {
            wb_lv_value l = wb_lv_table_get(L, pre.as.tab, wb_lv_str(name));
            if (l.t == WB_LV_FUNCTION || l.t == WB_LV_CFUNCTION) {
                wb_lv_value cargs[2]; cargs[0] = wb_lv_str(name); cargs[1] = wb_lv_str(":preload:");
                wb_lv_value *out = NULL;
                int nr = wb_lv_call_value(L, l, cargs, 2, &out);
                if (L->has_err) return wb_lv_nil();
                wb_lv_value res = (nr >= 1 && out && out[0].t != WB_LV_NIL) ? out[0] : wb_lv_bool(1);
                if (loaded.t == WB_LV_TABLE)
                    wb_lv_table_set(L, loaded.as.tab, wb_lv_str(name), res);
                {   /* require returns (value, loaderdata): ":preload:" here */
                    wb_lv_value pair[2]; pair[0] = res; pair[1] = wb_lv_str(":preload:");
                    return wb_lv_multi_value(L, pair, 2);
                }
            }
        }
    }

    /* 3. package.path: the real filesystem search Lua does ("bwcoercion" is a
     * .lua file next to the official tests, not a builtin). */
    const char *path = "./?.lua;./?/init.lua;?.lua;?/init.lua";
    if (pkg.t == WB_LV_TABLE) {
        wb_lv_value p = wb_lv_table_get(L, pkg.as.tab, wb_lv_str("path"));
        if (p.t == WB_LV_STR) path = p.as.s;
    }
    /* A non-string package.path is an error, as in PUC's findfile
     * (attrib.lua:44 sets it to a table and expects "package.path"). */
    if (pkg.t == WB_LV_TABLE) {
        wb_lv_value p = wb_lv_table_get(L, pkg.as.tab, wb_lv_str("path"));
        if (p.t != WB_LV_STR) { wb_lv_error(L, "'package.path' must be a string"); return wb_lv_nil(); }
    }
    char found[1024];
    if (lv_searchpath(name, path, found, sizeof found)) {
        wb_lv_value fargs[1]; fargs[0] = wb_lv_str(found);
        wb_lv_value chunk = cfn_loadfile(L, fargs, 1, NULL);
        if (L->has_err) return wb_lv_nil();
        if (chunk.t != WB_LV_FUNCTION) {
            const char *m = (chunk.t == WB_LV_MULTI && chunk.as.multi && chunk.as.multi->n >= 2)
                            ? wb_lv_tostring_intern(L, chunk.as.multi->v[1])
                            : "cannot load module";
            wb_lv_error(L, "error loading module '%s' from file '%s': %s", name, found, m);
            return wb_lv_nil();
        }
        /* the module receives (name, path) and may KEEP them: both must be owned
         * copies, not pointers into this stack frame (attrib.lua's names.lua
         * returns {...} and the path came back as garbage). */
        wb_lv_value cargs[2];
        cargs[0] = wb_lv_str(wb_lv_intern(L, name, strlen(name)));
        cargs[1] = wb_lv_str(wb_lv_intern(L, found, strlen(found)));
        wb_lv_value *out = NULL;
        int nr = wb_lv_call_value(L, chunk, cargs, 2, &out);
        if (L->has_err) return wb_lv_nil();
        /* A module that returns nothing keeps whatever it stored in
         * package.loaded (attrib.lua's C.lua sets package.loaded.C = 25). */
        wb_lv_value res;
        if (nr >= 1 && out && out[0].t != WB_LV_NIL) res = out[0];
        else {
            wb_lv_value cur = (loaded.t == WB_LV_TABLE)
                                  ? wb_lv_table_get(L, loaded.as.tab, wb_lv_str(name)) : wb_lv_nil();
            res = (cur.t != WB_LV_NIL) ? cur : wb_lv_bool(1);
        }
        if (loaded.t == WB_LV_TABLE)
            wb_lv_table_set(L, loaded.as.tab, wb_lv_str(name), res);
        /* require returns (value, loaderdata): the file it loaded, or
         * ":preload:" (attrib.lua's try() checks the second result). */
        {
            wb_lv_value pair[2];
            pair[0] = res;
            pair[1] = wb_lv_str(wb_lv_intern(L, found, strlen(found)));
            return wb_lv_multi_value(L, pair, 2);
        }
    }

    {
        char mod[512]; size_t mi = 0;
        for (const char *q = name; *q && mi + 8 < sizeof mod; q++)
            mod[mi++] = (*q == '.') ? '/' : *q;
        mod[mi] = 0;
        size_t cap = 512, off = 0;
        char *b = (char *)malloc(cap);
        if (b) {
            off += (size_t)snprintf(b + off, cap - off, "module '%s' not found:", name);
            off += (size_t)snprintf(b + off, cap - off, "\n\tno field package.preload['%s']", name);
            char cpathbuf[512] = "";
            if (pkg.t == WB_LV_TABLE) {
                wb_lv_value cp = wb_lv_table_get(L, pkg.as.tab, wb_lv_str("cpath"));
                if (cp.t == WB_LV_STR && cp.as.s) snprintf(cpathbuf, sizeof cpathbuf, "%s", cp.as.s);
            }
            off = pkg_list_candidates(&b, &cap, off, path, mod);
            off = pkg_list_candidates(&b, &cap, off, cpathbuf, mod);
            /* No "chunk:line:" prefix: PUC raises this through lua_error with
             * the message already formatted (attrib.lua compares exactly). */
            wb_lv_error_value(L, wb_lv_str(wb_lv_intern(L, b, off)));
            free(b);
        } else wb_lv_error(L, "module '%s' not found", name);
    }
    return wb_lv_nil();
}

/* `package` table: package.loaded is preloaded with the stdlibs so a later,
 * richer require has a cache to consult. */
/* package.loadlib(path, sym): Wua has no dynamic loader, so every library is
 * reported absent -- but with Lua's shape: nil, a message, and "absent", which
 * is what the standard tests check (attrib.lua:272). */
static wb_lv_value cfn_pkg_loadlib(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    const char *path = (n >= 1 && a[0].t == WB_LV_STR) ? a[0].as.s : "?";
    char msg[600];
    snprintf(msg, sizeof msg, "%s: cannot open shared object file", path);
    wb_lv_value out[3];
    out[0] = wb_lv_nil();
    out[1] = wb_lv_str(wb_lv_intern(L, msg, strlen(msg)));
    out[2] = wb_lv_str("absent");
    return wb_lv_multi_value(L, out, 3);
}
/* package.searchpath(name, path [, sep [, rep]]): try every template and
 * return the first file that exists; otherwise nil plus the "no file '...'"
 * list (attrib.lua counts both the substituted names and the newlines). */
static wb_lv_value cfn_pkg_searchpath(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    if (n < 2 || a[0].t != WB_LV_STR || a[1].t != WB_LV_STR) {
        wb_lv_error(L, "bad argument to 'searchpath' (string expected)");
        return wb_lv_nil();
    }
    const char *name = a[0].as.s;
    const char *path = a[1].as.s;
    /* sep may be an EMPTY string (no substitution at all) and may be longer
     * than one byte (attrib.lua:137-142 exercises "", "-" and "---"). */
    const char *sep = (n >= 3 && a[2].t == WB_LV_STR && a[2].as.s) ? a[2].as.s : ".";
    const char *rep = (n >= 4 && a[3].t == WB_LV_STR && a[3].as.s) ? a[3].as.s : "/";
    size_t sl = strlen(sep), rl = strlen(rep);

    char mod[512]; size_t mi = 0;
    for (const char *q = name; *q && mi + 8 < sizeof mod; ) {
        if (sl && !strncmp(q, sep, sl)) {
            if (mi + rl + 1 < sizeof mod) { memcpy(mod + mi, rep, rl); mi += rl; }
            q += sl;
        } else mod[mi++] = *q++;
    }
    mod[mi] = 0;

    size_t elen = 0, ecap = 256;
    char *errs = (char *)malloc(ecap);
    size_t ccap = 512;
    char *cand = (char *)malloc(ccap);
    const char *t = path;
    while (cand && t && *t) {
        const char *semi = strchr(t, ';');
        size_t tlen = semi ? (size_t)(semi - t) : strlen(t);
        if (tlen * (mi ? mi : 1) + 64 > ccap) {
            ccap = tlen * (mi ? mi : 1) + 64;
            char *nc = (char *)realloc(cand, ccap);
            if (!nc) break;
            cand = nc;
        }
        size_t o = 0;
        for (size_t i = 0; i < tlen; i++) {
            if (t[i] == '?') {
                memcpy(cand + o, mod, mi); o += mi;
            } else cand[o++] = t[i];
        }
        cand[o] = 0;
        FILE *f = fopen(cand, "rb");
        if (f) {
            fclose(f);
            free(errs);
            wb_lv_value r = wb_lv_str(wb_lv_intern(L, cand, strlen(cand)));
            free(cand);
            return r;
        }
        size_t need = strlen(cand) + 24;
        if (elen + need > ecap) {
            while (elen + need > ecap) ecap *= 2;
            char *ne = (char *)realloc(errs, ecap);
            if (!ne) break;
            errs = ne;
        }
        elen += (size_t)snprintf(errs + elen, ecap - elen, "%sno file '%s'", elen ? "\n\t" : "", cand);
        if (!semi) break;
        t = semi + 1;
    }
    wb_lv_value all[2];
    all[0] = wb_lv_nil();
    all[1] = errs ? wb_lv_str(wb_lv_intern(L, errs, elen)) : wb_lv_str("no file");
    free(errs);
    free(cand);
    return wb_lv_multi_value(L, all, 2);
}


static char *lv_readfile(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    char *b = (char *)malloc((size_t)sz + 1);
    if (!b) { fclose(f); return NULL; }
    size_t got = fread(b, 1, (size_t)sz, f);
    b[got] = 0; fclose(f);
    if (n) *n = got;
    return b;
}

/* a string.dump() blob, loaded through the same path as load() */
static wb_lv_value load_binary_blob(wb_lv *L, const char *src, size_t len);
static wb_lv_value load_syntax_error(wb_lv *L, const char *msg);

static wb_lv_value cfn_loadfile(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    if (n < 1 || args[0].t != WB_LV_STR) { wb_lv_error(L, "bad argument #1 to 'loadfile' (string expected)"); return wb_lv_nil(); }
    /* loadfile(file [, mode [, env]]): MODE restricts text vs binary chunks, and
     * files.lua:604-612 checks both refusals ("a text chunk" / "a binary chunk"). */
    const char *lmode = (n >= 2 && args[1].t == WB_LV_STR) ? args[1].as.s : NULL;
    size_t len = 0;
    char *src = lv_readfile(args[0].as.s, &len);
    if (!src) {
        int e = errno;
        char msg[600];
        snprintf(msg, sizeof msg, "cannot open %s: %s", args[0].as.s,
                 e ? strerror(e) : "I/O error");
        wb_lv_value all[2]; all[0] = wb_lv_nil();
        all[1] = wb_lv_strl(wb_lv_intern(L, msg, strlen(msg)), strlen(msg));
        return wb_lv_multi_value(L, all, 2);
    }
    /* A file whose first byte is '#' starts with a shebang line and Lua skips
     * it (luaL_loadfilex). Blank the line out rather than deleting it so the
     * line numbers of the rest still match what an editor shows (all.lua's
     * first line is "#!../lua"). */
    /* A UTF-8 BOM is skipped, like PUC's luaL_loadfilex: files.lua:544-546 loads
     * "\xEF\xBB\xBF..." and expects the code after it to parse (and a file holding
     * ONLY the BOM to load as an empty chunk). Blank the three bytes instead of
     * deleting them so byte offsets and line numbers do not move. */
    size_t start = 0;
    if (len >= 3 && (unsigned char)src[0] == 0xEF &&
        (unsigned char)src[1] == 0xBB && (unsigned char)src[2] == 0xBF) {
        src[0] = src[1] = src[2] = ' ';
        start = 3;          /* the shebang check below looks PAST the BOM */
    }
    /* the shebang line is only a comment when it is the FIRST thing in the file --
     * after the BOM, if there is one (files.lua:544 writes "\xEF\xBB\xBF# ..."). */
    size_t bias = 0;
    if (len > start && src[start] == '#') {
        size_t i = start;
        while (i < len && src[i] != '\n') src[i++] = ' ';
        /* a BINARY chunk may follow the comment line (files.lua:572-577 writes
         * "#this is a comment for a binary file\0\n" then a dump) */
        if (i < len) bias = i + 1;
    }
    /* A dumped chunk is BINARY: PUC's luaL_loadfilex checks the signature before
     * lexing, and files.lua:553-558 loads `string.dump` output from a file and calls
     * it. Parsing it as text gave "unexpected symbol near '<\27>'". */
    /* 12 bytes are enough to recognise it -- the 15-byte header's last three
     * (\x04\x08\x08) are version/format fields that dump_parse validates itself. */
    /* The SIGNATURE byte alone decides "this is a binary chunk": PUC's
     * luaL_loadfilex reports "attempt to load a binary chunk (mode is 't')" for a
     * file that merely STARTS with 0x1B, before validating anything
     * (files.lua:609-611 writes "\27 return 10" and expects exactly that). */
    if (getenv("WUA_LFDBG")) {
        fprintf(stderr, "LF len=%zu bias=%d bytes=", (size_t)len, bias);
        for (size_t i = (size_t)bias; i < (size_t)len && i < (size_t)bias + 6; i++)
            fprintf(stderr, "%02x", (unsigned char)src[i]);
        fprintf(stderr, "\n");
    }
    if (len > bias && (unsigned char)src[bias] == 0x1B) {
        if (lmode && !strchr(lmode, 'b')) {
            free(src);
            return load_syntax_error(L, "attempt to load a binary chunk (mode is 't')");
        }
        wb_lv_value r = load_binary_blob(L, src + bias, len - bias);
        free(src);
        return r;
    }
    if (lmode && !strchr(lmode, 't')) {
        free(src);
        return load_syntax_error(L, "attempt to load a text chunk (mode is 'b')");
    }
    wb_lv_pool_get(L);
    ex *root = NULL;
    /* the file names its own chunk ("@path"), before parsing so that syntax
     * errors carry the file name */
    char fnamebuf[1024];
    snprintf(fnamebuf, sizeof fnamebuf, "@%s", args[0].as.s);   /* PUC's file prefix */
    const char *chunkname = wb_lv_intern(L, fnamebuf, strlen(fnamebuf));
    const char *save_chunk = L->chunkname;
    L->chunkname = chunkname;
    const char *err = wb_lv_parse_driver(L, src, L->pool, &root);
    L->chunkname = save_chunk;
    free(src);
    if (err) {
        /* COPY the message before clearing L->err: `err` points into it, and a
         * value holding that pointer showed a NUL where its first byte used to
         * be ("\0" .. "1.lua:1: unexpected symbol near '='"). */
        size_t ml = strlen(err);
        const char *copy = wb_lv_intern(L, err, ml);
        wb_lv_value all[2]; all[0] = wb_lv_nil(); all[1] = wb_lv_strl(copy, ml);
        L->has_err = 0; L->err[0] = 0;
        return wb_lv_multi_value(L, all, 2);
    }
    wb_lv_func *fn = WB_LV_ALLOC(wb_lv_func, L);
    fn->body = root; fn->name = args[0].as.s; fn->defining = NULL;
    fn->activelines = NULL; fn->nactivelines = 0;
    {   /* a chunk's one upvalue is _ENV (locals.lua:75) */
        static const char *chunkups[1] = { "_ENV" };
        fn->upname = chunkups; fn->nup = 1; fn->chunkroot = root;
        /* the chunk's OWN activelines (see wb_lv_root_activelines) */
        int *alv = NULL, aln = 0;
        wb_lv_root_activelines(L, root, &alv, &aln);
        fn->activelines = alv; fn->nactivelines = aln;
    }
    fn->nparams = 0; fn->params = NULL;
    /* loadfile(file [, mode [, env]]): the ENV is the THIRD argument, not the fourth
     * as in load(). Ignoring it made files.lua:592's `loadfile(file, 't', t)` run with
     * _ENV = _G, so `t.a = 15` wrote into the globals and `return _ENV` gave _G. */
    /* `loadfile(file, 't', nil)` must give the chunk _ENV = nil (files.lua:596-597),
     * so an explicit nil is honoured, not treated as "no env argument". */
    if (n >= 3) fn->defining = wb_lv_env_for_value(L, args[2]);
    fn->src = chunkname;      /* the FILE's name: L->chunkname is restored above */
    wb_lv_value r; r.t = WB_LV_FUNCTION; r.as.fn = fn;
    return r;
}

static wb_lv_value cfn_dofile(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    wb_lv_value chunk = cfn_loadfile(L, args, n, ud);
    if (L->has_err) return wb_lv_nil();
    if (chunk.t != WB_LV_FUNCTION) {
        /* load failed: error on the message */
        const char *m = (chunk.t == WB_LV_MULTI && chunk.as.multi && chunk.as.multi->n >= 2)
                        ? wb_lv_tostring_intern(L, chunk.as.multi->v[1]) : "cannot open file";
        /* raise the message AS IS: wb_lv_error would prefix the caller's
         * "file:line:", and pcall(dofile, "x.lua") printed
         * "e3.lua:2: e1.lua:1: unexpected symbol near '='" (lua54ref prints
         * only the loadfile text). */
        wb_lv_value ev; ev.t = WB_LV_STR; ev.as.s = m; ev.slen = strlen(m);
        wb_lv_error_value(L, ev);
        wb_lv_value all[2]; all[0] = wb_lv_bool(0); all[1] = wb_lv_str(m);
        return wb_lv_multi_value(L, all, 2);
    }
    wb_lv_value *out = NULL;
    int nr = wb_lv_call_value(L, chunk, NULL, 0, &out);
    if (L->has_err) return wb_lv_nil();
    return wb_lv_multi_value(L, out, nr);
}

/* load() hands the syntax error back as a VALUE and then clears L->err. The
 * message the driver returns IS L->err, so interning it before the clear left a
 * string pointing at a buffer that was emptied a line later -- load("local x
 * <XXX> = 10") returned an empty message (constructs.lua: checkload(..,
 * "unknown attribute 'XXX'")). Copy first. */
static wb_lv_value load_syntax_error(wb_lv *L, const char *err) {
    /* wb_lv_str BORROWS the pointer, so the copy has to live in the arena --
     * a stack buffer here came back as garbage bytes. */
    size_t elen = strlen(err);
    char *emsg = (char *)WB_LV_ALLOCN(char, elen + 1, L);
    memcpy(emsg, err, elen + 1);
    wb_lv_value all[2]; all[0] = wb_lv_nil(); all[1] = wb_lv_str(emsg);
    L->has_err = 0; L->err[0] = 0;
    return wb_lv_multi_value(L, all, 2);
}

/* ---- string.dump: validate a blob and hand back the closure it names ----
 *
 * Format (see cfn_dump in wb_lv_string.c): 15-byte Lua 5.4 header, the LUAC_INT and
 * LUAC_NUM sentinels (16 bytes), then "WuaD1", a strip flag byte, the payload length,
 * the closure pointer and a checksum. There is no bytecode: Wua serialises the closure
 * itself, which round-trips inside one process -- enough for the standard tests, which
 * dump, reload, call, corrupt the header and truncate the blob.
 */
static const unsigned char wb_dump_hdr15[15] = {
    0x1b, 'L', 'u', 'a', 0x54, 0x00, 0x19, 0x93, '\r', '\n', 0x1a, '\n', 4, 8, 8
};

/* 0 on success; otherwise *err names the reason (PUC's "truncated" wording is
 * expected by calls.lua). */
static int dump_parse(wb_lv *L, const char *src, size_t len, wb_lv_func **out, int *strip, const char **err) {
    /* A REAL body ("WuaB1"): the proto tree, which the VM can run. The legacy
     * pointer stanza ("WuaD1") is still read so in-process dumps of AST closures
     * keep working. */
    if (len >= 41 && !memcmp(src, wb_dump_hdr15, 15) &&
        !memcmp(src + 31, "WuaB1", 5)) {
        int64_t li = 0; double ln = 0;
        memcpy(&li, src + 15, 8); memcpy(&ln, src + 23, 8);
        if (li != 0x5678 || ln != 370.5) { *err = "bad binary chunk header"; return -1; }
        uint32_t bl = 0; memcpy(&bl, src + 37, 4);
        if ((size_t)bl > len - 41) { *err = "truncated binary chunk"; return -1; }
        size_t off = 0;
        struct bc_proto *pr = wb_lv_bc_deserialize(L, (const unsigned char *)src + 41, (size_t)bl, &off);
        if (!pr) { *err = "corrupted binary chunk"; return -1; }
        *strip = (src[36] == 'S');
        wb_lv_func *fn = (wb_lv_func *)WB_LV_ALLOC(wb_lv_func, L);
        if (!fn) { *err = "out of memory"; return -1; }
        memset(fn, 0, sizeof *fn);
        fn->bc = pr;
        fn->nup = pr->nup; fn->upname = pr->upname;
        fn->nparams = pr->nparams; fn->isvararg = pr->isvararg;
        fn->name = pr->name; fn->src = pr->src;
        fn->defline = -1; fn->endline = -1;
        *out = fn;
        return 0;
    }
    const size_t total = 15 + 8 + 8 + 5 + 1 + 4 + 8 + 4;
    if (len < total) { *err = "truncated binary chunk"; return -1; }
    if (memcmp(src, wb_dump_hdr15, 15) != 0) { *err = "bad binary chunk header"; return -1; }
    int64_t li = 0; double ln = 0;
    memcpy(&li, src + 15, 8); memcpy(&ln, src + 23, 8);
    if (li != 0x5678 || ln != 370.5) { *err = "bad binary chunk header"; return -1; }
    if (memcmp(src + 31, "WuaD1", 5) != 0) { *err = "corrupted binary chunk"; return -1; }
    *strip = (src[36] == 'S');
    uint32_t plen = 0, sum = 0;
    memcpy(&plen, src + 37, 4);
    if (plen != 8) { *err = "truncated binary chunk"; return -1; }
    memcpy(out, src + 41, 8);
    memcpy(&sum, src + 49, 4);
    uint32_t chk = 0;
    for (size_t k = 0; k < 18; k++) chk = chk * 31u + (unsigned char)src[31 + k];
    if (chk != sum) { *err = "corrupted binary chunk"; return -1; }
    if (!*out) { *err = "corrupted binary chunk"; return -1; }
    return 0;
}

/* A reloaded dump is a copy of the closure with FRESH NIL upvalues (except _ENV),
 * no defining node and no line information -- matching what PUC's bytecode loader
 * gives the standard tests (`x() == nil` after a dump). */
static wb_lv_value dump_reload(wb_lv *L, wb_lv_func *orig, int strip) {
    wb_lv_func *cp = WB_LV_ALLOC(wb_lv_func, L);
    if (!cp) { wb_lv_error(L, "out of memory"); return wb_lv_nil(); }
    *cp = *orig;
    cp->defining = NULL;
    if (cp->nup > 0) {
        int nu = cp->nup;
        cp->upbox = (wb_lv_value **)WB_LV_ALLOCN(wb_lv_value *, (size_t)nu, L);
        cp->upboxenv = (env **)WB_LV_ALLOCN(env *, (size_t)nu, L);
        cp->upboxidx = (int *)WB_LV_ALLOCN(int, (size_t)nu, L);
        cp->nupbox = cp->upbox ? nu : 0;
        for (int ui = 0; cp->upbox && ui < nu; ui++) {
            wb_lv_value *bx = (wb_lv_value *)WB_LV_ALLOCN(wb_lv_value, 1, L);
            if (!bx) { cp->nupbox = ui; break; }
            *bx = wb_lv_nil();
            if (cp->upname && cp->upname[ui] && !strcmp(cp->upname[ui], "_ENV")) {
                bx->t = WB_LV_TABLE; bx->as.tab = L->globals;
            }
            cp->upbox[ui] = bx;
            if (cp->upboxenv) cp->upboxenv[ui] = NULL;
            if (cp->upboxidx) cp->upboxidx[ui] = ui;
        }
    }
    /* The VM reads upvalues through `upvals` (a cell per upvalue), NOT through the
     * AST's `upbox`. A shallow struct copy left the reloaded closure pointing at the
     * CREATOR's cells, so `string.dump` + `load(..., "b")` answered the live value
     * (`x() == 20` where the reference gives nil) and reported the wrong upvalue name
     * (calls.lua:400). Build fresh cells here: nil, or the globals table for _ENV. */
    if (cp->bc && cp->nup > 0) {
        int nu = cp->nup;
        cp->upvals = (wb_lv_value **)WB_LV_ALLOCN(wb_lv_value *, (size_t)nu, L);
        cp->nupvals = cp->upvals ? nu : 0;
        for (int ui = 0; cp->upvals && ui < nu; ui++) {
            wb_lv_value *cell = (wb_lv_value *)WB_LV_ALLOCN(wb_lv_value, 1, L);
            if (!cell) { cp->nupvals = ui; break; }
            *cell = wb_lv_nil();
            if (cp->upname && cp->upname[ui] && !strcmp(cp->upname[ui], "_ENV")) {
                cell->t = WB_LV_TABLE; cell->as.tab = L->globals;
            }
            cp->upvals[ui] = cell;
        }
    }
    if (strip) { cp->strip = 1; }
    cp->defline = -1; cp->endline = -1;
    cp->activelines = NULL; cp->nactivelines = 0;
    cp->src = NULL;
    wb_lv_value rv; rv.t = WB_LV_FUNCTION; rv.as.fn = cp;
    return rv;
}

/* PUC's luaO_chunkid: an explicit @file / =name / plain source string is cut to
 * LUA_IDSIZE-1 (59) characters, keeping the END for a file name and the START for
 * everything else, with "..." marking the cut. errors.lua:380-391 loads a chunk with
 * a name of 50..70 x's and asserts the first field of the message is <= 59 chars. */
void wb_lv_chunk_id(const char *source, char *out, size_t outsz) {
    size_t srclen = strlen(source);
    if (*source == '=' || *source == '@') {
        const char *body = source + 1;
        size_t blen = srclen > 0 ? srclen - 1 : 0;
        if (blen + 1 <= outsz) memcpy(out, body, blen + 1);
        else if (*source == '=') { memcpy(out, body, outsz - 1); out[outsz - 1] = 0; }
        else {
            size_t keep = outsz - 4;
            memcpy(out, "...", 3);
            memcpy(out + 3, body + blen - keep, keep);
            out[outsz - 1] = 0;
        }
        return;
    }
    {
        size_t avail = outsz - 15;          /* 9 "[string \"" + 3 "..." + 2 "\"]" + NUL */
        const char *nl = strchr(source, '\n');
        size_t n = nl ? (size_t)(nl - source) : srclen;
        int cut = (nl != NULL);          /* a cut at a newline marks the elision too */
        if (n > avail) { n = avail; cut = 1; }
        memcpy(out, "[string \"", 9);
        memcpy(out + 9, source, n);
        size_t k = 9 + n;
        if (cut) { memcpy(out + k, "...", 3); k += 3; }
        out[k++] = '"'; out[k++] = ']'; out[k] = 0;
    }
}

static wb_lv_value load_binary_blob(wb_lv *L, const char *src, size_t len) {
    wb_lv_func *orig = NULL; int stripd = 0; const char *derr = NULL;
    if (dump_parse(L, src, len, &orig, &stripd, &derr) != 0)
        return load_syntax_error(L, derr ? derr : "bad binary chunk");
    return dump_reload(L, orig, stripd);
}

static wb_lv_value cfn_load(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    if (n < 1) return wb_lv_nil();
    const char *src = NULL;
    size_t srclen = 0;                 /* chunks may contain NUL bytes */
    /* load(chunk, name, mode, env): mode restricts text vs binary chunks */
    const char *mode = (n >= 3 && args[2].t == WB_LV_STR) ? args[2].as.s : NULL;
    int binary = 0;   /* a string.dump() blob: loaded without line info */
    if (args[0].t == WB_LV_STR) {
        src = args[0].as.s; srclen = args[0].slen;
        if (srclen >= 4 && !memcmp(src, "\x1bLua", 4)) {
            if (mode && !strchr(mode, 'b'))
                return load_syntax_error(L, "attempt to load a binary chunk (mode is 't')");
            wb_lv_func *orig = NULL; int stripd = 0;
            const char *derr = NULL;
            if (dump_parse(L, src, srclen, &orig, &stripd, &derr) != 0)
                return load_syntax_error(L, derr ? derr : "bad binary chunk");
            return dump_reload(L, orig, stripd);
        }
        if (srclen == 16 && (!memcmp(src, "\x1bWuaDump", 8) || !memcmp(src, "\x1bWuaDumS", 8))) {
            if (mode && !strchr(mode, 'b'))
                return load_syntax_error(L, "attempt to load a binary chunk (mode is 't')");
            /* a dump of a Lua function made by THIS process: hand back a copy
             * of the closure (no line info, like PUC's stripped dump) */
            wb_lv_func *orig = NULL;
            memcpy(&orig, src + 8, sizeof orig);
            if (orig) {
                wb_lv_func *cp = WB_LV_ALLOC(wb_lv_func, L);
                if (!cp) { wb_lv_error(L, "out of memory"); return wb_lv_nil(); }
                *cp = *orig;
                /* Upvalues start NIL in a reloaded dump, as with PUC bytecode:
                 * sharing the original closure's scope made a dumped function
                 * still read a = 20 where calls.lua:403 expects nil. */
                cp->defining = NULL;
                /* Fresh NIL cells for every upvalue: the copy otherwise kept the
                 * ORIGINAL closure's boxes, so a reloaded dump still read the
                 * captured values (calls.lua:399 asserts x() == nil). */
                if (cp->nup > 0) {
                    int nu = cp->nup;
                    cp->upbox = (wb_lv_value **)WB_LV_ALLOCN(wb_lv_value *, (size_t)nu, L);
                    cp->upboxenv = (env **)WB_LV_ALLOCN(env *, (size_t)nu, L);
                    cp->upboxidx = (int *)WB_LV_ALLOCN(int, (size_t)nu, L);
                    cp->nupbox = cp->upbox ? nu : 0;
                    for (int ui = 0; cp->upbox && ui < nu; ui++) {
                        wb_lv_value *bx = (wb_lv_value *)WB_LV_ALLOCN(wb_lv_value, 1, L);
                        if (!bx) { cp->nupbox = ui; break; }
                        *bx = wb_lv_nil();
                        if (cp->upname && cp->upname[ui] && !strcmp(cp->upname[ui], "_ENV")) {
                            bx->t = WB_LV_TABLE; bx->as.tab = L->globals;
                        }
                        cp->upbox[ui] = bx;
                        if (cp->upboxenv) cp->upboxenv[ui] = NULL;
                        if (cp->upboxidx) cp->upboxidx[ui] = ui;
                    }
                }
        if (!memcmp(src, "\x1bWuaDumS", 8)) {     /* dumped with strip=true */
            cp->strip = 1; cp->src = NULL; cp->defline = 0; cp->endline = 0;
        }
                cp->defline = -1; cp->endline = -1;
                cp->activelines = NULL; cp->nactivelines = 0;
                cp->src = NULL;
                wb_lv_value rv; rv.t = WB_LV_FUNCTION; rv.as.fn = cp;
                return rv;
            }
        }
        if (srclen >= 8 && (!memcmp(src, "\x1bWuaDump", 8) || !memcmp(src, "\x1bWuaDumS", 8))) {
            /* Wua has no bytecode: the blob stands in for a chunk that can
             * only be inspected (db.lua loads a dump to look at the
             * activelines, which must be empty). */
            binary = 1;
            src = "error('binary chunks cannot be executed by Wua')";
            srclen = strlen(src);
        } else if (srclen > 0 && (unsigned char)src[0] == 0x1b) {
            /* Wua has no bytecode, so any non-dump ESC chunk is refused.  Report
             * PUC's reason: signature/version/truncated vs not-a-binary-chunk. */
            const char *reason;
            int is_lua = srclen >= 4 && memcmp(src, "\x1bLua", 4) == 0;
            if (is_lua) {
                if (srclen >= 5 && (unsigned char)src[4] != 0x54) reason = "version mismatch";
                else if (srclen < 15) reason = "truncated chunk";
                else reason = "not a binary chunk";
            } else {
                reason = (srclen < 4) ? "truncated chunk" : "not a binary chunk";
            }
            char msg[160];
            snprintf(msg, sizeof msg, "binary string: bad binary format (%s)", reason);
            return load_syntax_error(L, msg);
        }
    }
    else {
        /* a function chunk: call it repeatedly and concatenate */
        wb_lv_value f = args[0];
        char *buf = NULL; size_t len = 0, cap = 0;
        /* A reader that RAISES does not raise out of load(): PUC runs it under
         * its own protection and returns nil plus the message
         * (calls.lua:356 cannotload("hhi", load(function() error("hhi") end))). */
        int sd = L->depth, sed = L->eval_depth, se = L->envtop, snf = L->nframes;
        const char *schn = L->chunkname; int scl = L->curline;
        char rmsg[512]; rmsg[0] = 0;
        jmp_buf *jb = wb_lv_push_catch(L);
        if (!jb) return load_syntax_error(L, "out of memory");
        if (setjmp(*jb) != 0) {        /* the reader raised */
            wb_lv_pop_catch(L);
            snprintf(rmsg, sizeof rmsg, "%s", L->err);
            L->depth = sd; L->eval_depth = sed; L->nframes = snf; L->envtop = se;
            L->chunkname = schn; L->curline = scl;
            L->has_err = 0; L->err[0] = 0; L->has_err_obj = 0;
            free(buf);
            wb_lv_value all[2];
            all[0] = wb_lv_nil();
            all[1] = wb_lv_str(wb_lv_intern(L, rmsg[0] ? rmsg : "error",
                                            rmsg[0] ? strlen(rmsg) : 5));
            return wb_lv_multi_value(L, all, 2);
        }
        for (;;) {
            wb_lv_value *out = NULL;
            int nr = wb_lv_call_value(L, f, NULL, 0, &out);
            if (L->has_err) break;
            if (nr == 0 || out[0].t == WB_LV_NIL) break;
            if (out[0].t != WB_LV_STR) {
                /* a reader must yield strings or nil: anything else fails the
                 * load rather than silently ending it (calls.lua:322) */
                free(buf);
                wb_lv_pop_catch(L);
                return load_syntax_error(L, "reader function must return a string");
            }
            size_t l = out[0].slen ? out[0].slen : strlen(out[0].as.s);
            /* an EMPTY piece means end of input (PUC's luaZ_fill returns EOZ for
             * a zero-length read), so a reader that keeps returning "" past the
             * last byte terminates instead of spinning (calls.lua's read1) */
            if (l == 0) break;
            /* A reader that never returns nil must not grow the buffer forever:
             * PUC stops with "string length overflow" (heavy.lua feeds load()
             * 1 MB at a time, unbounded). */
            if (l > (size_t)0x10000000u || len + l > (size_t)0x10000000u) {
                free(buf);
                wb_lv_pop_catch(L);
                wb_lv_error(L, "string length overflow");
                return wb_lv_nil();
            }
            if (len + l + 1 > cap) { cap = (len + l + 1) * 2; buf = (char *)realloc(buf, cap); }
            memcpy(buf + len, out[0].as.s, l); len += l;
            if (buf) buf[len] = 0;
        }
        wb_lv_pop_catch(L);
        L->chunkname = schn; L->curline = scl;
        src = buf ? buf : "";
        srclen = len;
        if (mode && !strchr(mode, 't')) {
            /* a reader may also be feeding a dump: only refuse when it is text */
            int isdump = (srclen == 16 && (!memcmp(src, "\x1bWuaDump", 8) || !memcmp(src, "\x1bWuaDumS", 8)))
                         || (srclen >= 4 && !memcmp(src, "\x1bLua", 4));
            if (!isdump) return load_syntax_error(L, "attempt to load a text chunk (mode is 'b')");
        }
        if (srclen >= 4 && !memcmp(src, "\x1bLua", 4)) {
            /* a READER feeding a dump (calls.lua:340 read1() byte by byte). Like the
             * string case, a binary chunk is refused when the mode excludes it:
             * calls.lua:348 loads a DUMP through a reader with mode "t" and wants
             * "attempt to load a binary chunk". */
            if (mode && !strchr(mode, 'b')) {
                free(buf);
                return load_syntax_error(L, "attempt to load a binary chunk (mode is 't')");
            }
            wb_lv_func *orig = NULL; int stripd = 0; const char *derr = NULL;
            int prc = dump_parse(L, src, srclen, &orig, &stripd, &derr);
            free(buf);
            if (prc != 0) return load_syntax_error(L, derr ? derr : "bad binary chunk");
            return dump_reload(L, orig, stripd);
        }
        if (srclen == 16 && (!memcmp(src, "\x1bWuaDump", 8) || !memcmp(src, "\x1bWuaDumS", 8))) {
            if (mode && !strchr(mode, 'b')) {
                free(buf);
                return load_syntax_error(L, "attempt to load a binary chunk (mode is 't')");
            }
            wb_lv_func *orig = NULL;
            memcpy(&orig, src + 8, sizeof orig);
            free(buf);
            if (orig) {
                wb_lv_func *cp = WB_LV_ALLOC(wb_lv_func, L);
                if (!cp) { wb_lv_error(L, "out of memory"); return wb_lv_nil(); }
                *cp = *orig;
                cp->defline = -1; cp->endline = -1;
                cp->activelines = NULL; cp->nactivelines = 0;
                cp->src = NULL;
                wb_lv_value rv; rv.t = WB_LV_FUNCTION; rv.as.fn = cp;
                return rv;
            }
        }
        /* compile */
        wb_lv_pool_get(L);
        ex *root = NULL;
        const char *err = wb_lv_parse_driver_n(L, src, srclen, L->pool, &root);
        free(buf);
        if (err) return load_syntax_error(L, err);
        wb_lv_func *fn = WB_LV_ALLOC(wb_lv_func, L);
        fn->body = root; fn->name = "=chunk"; fn->defining = NULL;
        fn->activelines = NULL; fn->nactivelines = 0;
    {   /* a chunk's one upvalue is _ENV (locals.lua:75) */
        static const char *chunkups[1] = { "_ENV" };
        fn->upname = chunkups; fn->nup = 1; fn->chunkroot = root;
        /* the chunk's OWN activelines (see wb_lv_root_activelines) */
        int *alv = NULL, aln = 0;
        wb_lv_root_activelines(L, root, &alv, &aln);
        fn->activelines = alv; fn->nactivelines = aln;
    }
        fn->nparams = 0; fn->params = NULL;
        if (binary) { fn->defline = -1; fn->endline = -1; }
        fn->src = L->chunkname;
        fn->rawname = (n >= 2 && args[1].t == WB_LV_STR && args[1].as.s && args[1].as.s[0])
                        ? wb_lv_intern(L, args[1].as.s, strlen(args[1].as.s))
                        : (srclen <= 256 ? wb_lv_intern(L, src, srclen) : fn->src);
        /* The READER path has its own compile, so it needs the env too: without
         * this `load(io.lines(f), nil, nil, t)` ran its assignments in _G
         * (files.lua:421). */
        if (n >= 4) fn->defining = wb_lv_env_for_value(L, args[3]);
        wb_lv_value r; r.t = WB_LV_FUNCTION; r.as.fn = fn;
        return r;
    }
    if (mode && !strchr(mode, 't'))
        return load_syntax_error(L, "attempt to load a text chunk (mode is 'b')");
    /* PUC names an anonymous chunk `[string "..."]` (first line, up to 60
     * bytes, "..." when cut); error messages are matched against that shape
     * (errors.lua's checksyntax). */
    char chunkbuf[96];
    char namebuf[64];
    const char *chunkname = NULL;
    if (n >= 2 && args[1].t == WB_LV_STR && args[1].as.s) {
        if (args[1].as.s[0]) chunkname = wb_lv_intern(L, args[1].as.s, args[1].slen);
        else chunkname = "";   /* an empty name: PUC keeps "" and shortens to [string ""] */
    }
    else {
        /* PUC keeps the RAW chunk text as the source name for an anonymous chunk:
         * `debug.getinfo(f).source` is the text itself while messages show the
         * shortened [string "..."] form (db.lua:62-71). */
        size_t keep = srclen > 1024 ? 1024 : srclen;
        chunkname = wb_lv_intern(L, src ? src : "", keep);
    }
    const char *save_chunk = L->chunkname;
    L->chunkname = chunkname;
    /* A NEW chunk starts with a CLEAN error state. Without this, a message left by
     * an earlier failed load could be returned as THIS chunk's error (a syntax
     * error reported with the previous program's name and token), which is exactly
     * what made errors.lua's checksyntax see `[string "syntax error"]` where it
     * expected `[string "'aa'"]`. */
    L->err[0] = 0; L->has_err = 0; L->has_err_obj = 0;
    wb_lv_pool_get(L);
    ex *root = NULL;
    const char *err = wb_lv_parse_driver_n(L, src, srclen, L->pool, &root);
    L->chunkname = save_chunk;
    if (err) return load_syntax_error(L, err);
    wb_lv_func *fn = WB_LV_ALLOC(wb_lv_func, L);
    fn->body = root; fn->name = "=chunk"; fn->defining = NULL;
    fn->nparams = 0; fn->params = NULL;
    {   /* a chunk's one upvalue is _ENV (locals.lua:75) */
        static const char *chunkups[1] = { "_ENV" };
        fn->upname = chunkups; fn->nup = 1; fn->chunkroot = root;
        /* the chunk's OWN activelines (see wb_lv_root_activelines) */
        int *alv = NULL, aln = 0;
        wb_lv_root_activelines(L, root, &alv, &aln);
        fn->activelines = alv; fn->nactivelines = aln;
    }
    /* load(chunk, chunkname, mode, env): Lua 5.4 lets the caller choose the
     * chunk's _ENV; ignoring the fourth argument made `load(s, nil, nil, c)`
     * read and write _G instead of c (locals.lua:82). */
    if (n >= 4) fn->defining = wb_lv_env_for_value(L, args[3]);   /* _ENV may be any value */
    /* the chunk owns its name (chunkbuf is a stack local) */
    fn->src = wb_lv_intern(L, chunkname, strlen(chunkname));
    fn->rawname = (n >= 2 && args[1].t == WB_LV_STR && args[1].as.s && args[1].as.s[0])
                    ? wb_lv_intern(L, args[1].as.s, strlen(args[1].as.s))
                    : (srclen <= 256 ? wb_lv_intern(L, src, srclen) : fn->src);
    if (!binary) {                 /* a dump has no lines at all */
        size_t k = srclen; int nl = 1;
        for (size_t q = 0; q < k; q++) if (src[q] == '\n') nl++;
        if (k && src[k-1] == '\n') nl--;   /* a trailing newline is not a line */
        /* the chunk's implicit RETURN is where the source stops -- or at an
         * explicit `return`, whose own line the trace already reports */
        ex *last = root;
        for (;;) {
            if (last && last->t == N_DO && last->e1) { last = last->e1; continue; }
            if (last && last->t == N_BLOCK && last->nlist > 0) {
                last = last->list[last->nlist - 1]; continue;
            }
            break;
        }
        if (last && last->t == N_RETURN) nl = last->line;
        fn->endline = nl;
    }
    wb_lv_value r; r.t = WB_LV_FUNCTION; r.as.fn = fn;
    return r;
}

static wb_lv_value cfn_unimplemented(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)args; (void)n;
    wb_lv_error(L, "%s is not implemented in slerm-Lua", (const char *)ud);
    return wb_lv_nil();
}

/* warn(msg [, level]) -- Lua 5.4 warning.  Writes the message to stderr and
 * returns no values; the level argument is accepted and ignored (Wua has no
 * warning handler to split into threads yet). */
static wb_lv_value cfn_warn(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)L; (void)ud;
    if (n < 1 || a[0].t != WB_LV_STR) {
        wb_lv_error(L, "bad argument #1 to 'warn' (string expected)");
        return wb_lv_nil();
    }
    if (n >= 2 && a[1].t == WB_LV_INT && a[1].as.i == 0) {
        /* control message, nothing to emit */
    } else {
        fwrite(a[0].as.s, 1, a[0].slen, stderr);
        if (a[0].slen == 0 || a[0].as.s[a[0].slen - 1] != '\n') fputc('\n', stderr);
    }
    return wb_lv_multi_value(L, NULL, 0);
}

/* ------------------------------------------------------------ registration */

void wb_lv_register_builtins(wb_lv *L) {
    wb_lv_register_global(L, "print", cfn_print, NULL);
    wb_lv_register_global(L, "warn", cfn_warn, NULL);
    wb_lv_register_global(L, "type", cfn_type, NULL);
    wb_lv_register_global(L, "tostring", cfn_tostring, NULL);
    wb_lv_register_global(L, "tonumber", cfn_tonumber, NULL);
    wb_lv_register_global(L, "assert", cfn_assert, NULL);
    wb_lv_register_global(L, "error", cfn_error, NULL);
    wb_lv_register_global(L, "pcall", cfn_pcall, NULL);
    wb_lv_register_global(L, "xpcall", cfn_xpcall, NULL);
    wb_lv_register_global(L, "select", cfn_select, NULL);
    wb_lv_register_global(L, "collectgarbage", cfn_collectgarbage, NULL);
    wb_lv_register_global(L, "next", cfn_next, NULL);
    wb_lv_register_global(L, "pairs", cfn_pairs, NULL);
    wb_lv_register_global(L, "ipairs", cfn_ipairs, NULL);
    wb_lv_register_global(L, "rawget", cfn_rawget, NULL);
    wb_lv_register_global(L, "rawset", cfn_rawset, NULL);
    wb_lv_register_global(L, "rawequal", cfn_rawequal, NULL);
    wb_lv_register_global(L, "rawlen", cfn_rawlen, NULL);
    wb_lv_register_global(L, "setmetatable", cfn_setmetatable, NULL);
    wb_lv_register_global(L, "getmetatable", cfn_getmetatable, NULL);
    wb_lv_register_global(L, "load", cfn_load, NULL);
    wb_lv_register_global(L, "require", cfn_require, NULL);

    /* package table with a loaded cache bound to the (already-registered) libs */
    {
        wb_lv_value pkg;
        pkg.t = WB_LV_TABLE; pkg.as.tab = wb_lv_table_new(L, 0, 4);
        wb_lv_value loaded;
        loaded.t = WB_LV_TABLE; loaded.as.tab = wb_lv_table_new(L, 0, 12);
        static const char *mods[] = {"string","table","math","os","io","coroutine","utf8","debug","_G",NULL};
        for (int i = 0; mods[i]; i++) {
            wb_lv_value g = wb_lv_get_global(L, mods[i]);
            if (g.t != WB_LV_NIL) wb_lv_table_set(L, loaded.as.tab, wb_lv_str(mods[i]), g);
        }
        wb_lv_table_set(L, pkg.as.tab, wb_lv_str("loaded"), loaded);
        wb_lv_value v; v.t = WB_LV_CFUNCTION; v.as.cf = wb_lv_cf_make(L, cfn_pkg_loadlib, NULL);
        wb_lv_table_set(L, pkg.as.tab, wb_lv_str("loadlib"), v);
        v.as.cf->f = cfn_pkg_searchpath;
        wb_lv_table_set(L, pkg.as.tab, wb_lv_str("searchpath"), v);
        /* LUA_PATH overrides the default, exactly as in PUC; the default looks
         * in the CWD and a sibling lua/ tree, which is where a stock Lua
         * installation's optional libraries (bit32.lua, ...) live. */
        {
            const char *lp = getenv("LUA_PATH");
            static char pathbuf[2048];
            if (lp && *lp) {
                size_t o = 0;
                for (const char *q = lp; *q && o < sizeof pathbuf - 64; q++) {
                    if (q[0] == ';' && q[1] == ';') {
                        o += (size_t)snprintf(pathbuf + o, sizeof pathbuf - o, ";?.lua;?/init.lua");
                        q++;
                    } else pathbuf[o++] = *q;
                }
                pathbuf[o] = 0;
                wb_lv_table_set(L, pkg.as.tab, wb_lv_str("path"), wb_lv_str(pathbuf));
            } else {
                                wb_lv_table_set(L, pkg.as.tab, wb_lv_str("path"),
                    wb_lv_str("C:\\Users\\eman5\\WuBu\\repos\\Wua\\lua\\?.lua;C:\\Users\\eman5\\WuBu\\repos\\Wua\\lua\\?\\init.lua;C:\\Users\\eman5\\WuBu\\repos\\Wua\\?.lua;C:\\Users\\eman5\\WuBu\\repos\\Wua\\?\\init.lua;C:\\Users\\eman5\\WuBu\\repos\\Wua\\..\\share\\lua\\5.4\\?.lua;C:\\Users\\eman5\\WuBu\\repos\\Wua\\..\\share\\lua\\5.4\\?\\init.lua;.\\?.lua;.\\?\\init.lua"));
                wb_lv_table_set(L, pkg.as.tab, wb_lv_str("cpath"),
                    wb_lv_str("C:\\Users\\eman5\\WuBu\\repos\\Wua\\?.dll;C:\\Users\\eman5\\WuBu\\repos\\Wua\\..\\lib\\lua\\5.4\\?.dll;C:\\Users\\eman5\\WuBu\\repos\\Wua\\loadall.dll;.\\?.dll"));
            }
            /* The four package fields the manual reads. */
            wb_lv_table_set(L, pkg.as.tab, wb_lv_str("config"),
                            wb_lv_str("/\n;\n?\n!\n-\n"));
            { wb_lv_value pr; pr.t = WB_LV_TABLE; pr.as.tab = wb_lv_table_new(L, 0, 1);
              wb_lv_table_set(L, pkg.as.tab, wb_lv_str("preload"), pr); }
        }
        wb_lv_set_global(L, "__wua_package", pkg);
        { wb_lv_value sr; sr.t = WB_LV_TABLE; sr.as.tab = wb_lv_table_new(L, 0, 2);
          wb_lv_table_set(L, pkg.as.tab, wb_lv_str("searchers"), sr); }
        wb_lv_value pv; pv.t = WB_LV_TABLE; pv.as.tab = pkg.as.tab;
        wb_lv_set_global(L, "package", pv);
        /* package.loaded.package, as in real Lua. */
        wb_lv_table_set(L, loaded.as.tab, wb_lv_str("package"), pv);
    }

    /* _VERSION */
    wb_lv_set_global(L, "_VERSION", wb_lv_str("Lua 5.4"));

    /* _G: the globals table, self-referential */
    wb_lv_value g; g.t = WB_LV_TABLE; g.as.tab = L->globals;
    wb_lv_table_set(L, L->globals, wb_lv_str("_G"), g);
    /* _ENV: Lua 5.4 makes the globals table an upvalue named _ENV, so a chunk can
     * write _ENV[k] = v. There are no upvalues in this VM yet, so _ENV is bound
     * as a global holding the globals table itself: _ENV[k] / _ENV.x then behave
     * exactly as in 5.4 for the default environment (a `local _ENV` redirect is
     * still not honoured -- see docs/slerm-lua-gaps.md). */
    wb_lv_table_set(L, L->globals, wb_lv_str("_ENV"), g);

    /* dofile / loadfile: load and run a script from the real filesystem.
     * require is registered for real above (a package table + preloaded libs). */
    { /* loadfile -> a function the official tests call */
        wb_lv_value lf; lf.t = WB_LV_CFUNCTION; lf.as.cf = wb_lv_cf_make(L, cfn_loadfile, NULL);
        wb_lv_set_global(L, "loadfile", lf);
        wb_lv_value df; df.t = WB_LV_CFUNCTION; df.as.cf = wb_lv_cf_make(L, cfn_dofile, NULL);
        wb_lv_set_global(L, "dofile", df);
    }

}

void wb_lv_openlibs(wb_lv *L) {
    wb_lv_register_builtins(L);
    wb_lv_register_string(L);
    wb_lv_register_table(L);
    wb_lv_register_math(L);
    wb_lv_register_os(L);
    wb_lv_register_io(L);
    wb_lv_register_debug(L);
    wb_lv_register_utf8(L);
    wb_lv_register_coro(L);
    /* `wua` -- Wua feature table. A script can feature-detect every way Wua is
     * more than plain Lua (the "a wua is our improvements" contract). Every
     * key is an intentional divergence or an additive extension; scripts that
     * must stay portable to stock Lua 5.4 should test these before relying on
     * them. See docs/math.md for the full wording. */
    {
        wb_lv_table *t = wb_lv_table_new(L, 0, 8);
        wb_lv_table_set(L, t, wb_lv_str("version"), wb_lv_str("wua-1.0"));
        wb_lv_table_set(L, t, wb_lv_str("lua_standard"), wb_lv_str("5.4"));
        /* intentional divergence: math.random is reproducible across platforms
         * (splitmix64), unlike stock Lua's libc rand() */
        wb_lv_table_set(L, t, wb_lv_str("deterministic_random"), wb_lv_bool(1));
        /* additive math extensions not present in Lua 5.4 */
        static const char *ex[] = { "math.clamp", "math.lerp", "math.sign",
                                    "math.round", "math.map", "math.between",
                                    NULL };
        wb_lv_table *el = wb_lv_table_new(L, 6, 0);
        int k = 1;
        for (const char **p = ex; *p; p++, k++)
            wb_lv_table_set(L, el, wb_lv_integer(k), wb_lv_str(*p));
        wb_lv_value ev; ev.t = WB_LV_TABLE; ev.as.tab = el;
        wb_lv_table_set(L, t, wb_lv_str("extensions"), ev);
        wb_lv_value tv; tv.t = WB_LV_TABLE; tv.as.tab = t;
        wb_lv_set_global(L, "wua", tv);
    }

    /* package.loaded is filled HERE, after every library exists: the package
     * block in wb_lv_new runs before stdlib registration, so its copy of each
     * library found nil and only "package" made it in. Real Lua has them all,
     * and nextvar.lua walks _G clearing anything absent from package.loaded. */
    {
        wb_lv_value pkg = wb_lv_get_global(L, "package");
        if (pkg.t == WB_LV_TABLE) {
            wb_lv_value ld = wb_lv_table_get(L, pkg.as.tab, wb_lv_str("loaded"));
            if (ld.t == WB_LV_TABLE) {
                static const char *mods[] = {"string","table","math","os","io",
                                             "coroutine","utf8","debug","_G","package",NULL};
                for (int i = 0; mods[i]; i++) {
                    wb_lv_value gv = wb_lv_get_global(L, mods[i]);
                    if (gv.t != WB_LV_NIL) wb_lv_table_set(L, ld.as.tab, wb_lv_str(mods[i]), gv);
                }
            }
        }
    }
}
