/*
 * wb_lv_internal.h -- private interface of slerm-Lua.
 *
 * Included only by the wb_lv*.c translation units. The public header keeps
 * wb_lv / wb_lv_value / wb_lv_func / wb_lv_table opaque; this is where the
 * state, the AST, the lexer and the parser live, so no caller can reach in.
 */
#ifndef WB_LV_INTERNAL_H
#define WB_LV_INTERNAL_H

#include "wb_lv.h"

#include <setjmp.h>
#include <stddef.h>
#include <stdio.h>

/* ---------------------------------------------------------------- arena */
/*
 * NON-intrusive arena: an 8-byte header precedes each block, so it works on
 * any struct. (An intrusive arena that writes `next` into the block's first
 * field silently corrupts interners and tables.)
 */
typedef struct anode { struct anode *next; size_t used, cap; } anode;

void *wb_lv_arena_alloc(wb_lv *L, size_t n);
void  wb_lv_arena_budget_init(wb_lv *L);   /* WUA_MEMLIMIT_MB; a no-op without it */
#define WB_LV_ALLOC(T, L)     ((T *)wb_lv_arena_alloc((L), sizeof(T)))
#define WB_LV_ALLOCN(T, n, L) ((T *)wb_lv_arena_alloc((L), (n) * sizeof(T)))

/* ------------------------------------------------------------------ AST */

typedef enum {
    N_NIL, N_TRUE, N_FALSE, N_INT, N_NUM, N_STR, N_VARARG, N_NAME,
    N_INDEX, N_CALL, N_METHOD, N_FUNC, N_TABLE,
    N_BINOP, N_UNARY, N_AND, N_OR, N_PAREN,
    N_LOCAL, N_ASSIGN, N_LOCALFUNC, N_FUNCSTAT,
    N_IF, N_WHILE, N_REPEAT, N_FORNUM, N_FORIN, N_DO,
    N_RETURN, N_BREAK, N_GOTO, N_LABEL, N_BLOCK,
} ntype;

typedef struct ex {
    ntype t; int line;
    int64_t i; double num; const char *str; const char *name;
    size_t slen;                     /* byte length when t == N_STR          */
    int op;                          /* operator token for N_BINOP/N_UNARY  */
    int64_t pmask;                   /* which parameters a nested function
                                      * captures (bit per parameter)          */
    struct bc_proto *bcp;            /* cached bytecode for this function body
                                      * (or NULL); bcstate says whether it was
                                      * tried, so a refusal is not retried      */
    int bcstate;
    int *pdecl;                      /* N_FUNC: declaration id per parameter;
                                      * N_FORNUM/N_FORIN: per control variable
                                      * (docs/plan-variable-cells.md step 2b) */
    struct ex *e1, *e2, *e3, *e4;    /* operands / cond / body / else / step */
    struct ex **list; int nlist;     /* stmts / args / params / fields       */
    struct ex **keys;                /* table: {list=values, keys=key-expr}  */
    const char **names;              /* param names / loop variables         */
    const char *label;               /* goto / label name                    */
    int is_method;
    int endline;                     /* N_FUNC: line of the closing 'end'     */
    const char **upname; int nup;    /* N_FUNC: upvalues, in first-use order  */
    int *updecl;                     /* the declaration each upvalue names    */
    int *activelines; int nactivelines;   /* N_FUNC: lines that hold code      */
} ex;

#define WB_LV_MAX_EX 65536
/* Lua's own limits. All three are independent: the parser can recurse
 * iteratively (a postfix chain) while eval recurses per node. */
#define WB_LV_MAX_DEPTH 200
/* Depth limits are a stack budget, not a language constant. The defaults are
 * sized for the 1 MB stack an embedding host gets by default (600 levels there
 * die with 0xC00000FD instead of a clean error); a host that gives the
 * interpreter a large stack can raise them at build time:
 *   -DWB_LV_MAX_EVAL_DEPTH=2000 -DWB_LV_MAX_CALL=2000
 * tests/official_suite.py does exactly that, because Lua copes with thousands
 * of nested calls when it has the stack for it. */
#ifndef WB_LV_MAX_EVAL_DEPTH
#define WB_LV_MAX_EVAL_DEPTH 200
#endif
#ifndef WB_LV_MAX_CALL
#define WB_LV_MAX_CALL 190
#endif

typedef struct pool { ex n[WB_LV_MAX_EX]; int cnt; struct pool *next; wb_lv *owner; } pool;

/* A pool holds WB_LV_MAX_EX nodes. L->pool is reused while it has room, then a
 * fresh block is allocated and chained: without that, the ~65kth load() in a
 * process failed with "out of AST pool" (constructs.lua compiles 200k chunks). */
pool *wb_lv_pool_get(wb_lv *L);

/* ---------------------------------------------------------------- state */

struct wb_lv_multi { int n; wb_lv_value v[]; };

typedef struct wb_lv_vmroot {
    wb_lv_value *r; int n;                 /* register file              */
    wb_lv_value **cells; int ncells;       /* boxes captured by closures */
    struct wb_lv_vmroot *prev;
} wb_lv_vmroot;

struct wb_lv {
    struct anode *root;
    struct istr **buckets; size_t nbuckets;
    size_t nstr;   /* short strings interned: the load factor that drives growth */
    wb_lv_table *globals;
    /* set for the ONE bc_run that implements the chunk body: the chunk's frame was
     * already pushed by wb_lv_run, so pushing another gave tracebacks a duplicate
     * outermost row that PUC does not print (errors.lua:528 counts rows). */
    int bc_root_noframe;
    wb_lv_table *string_meta;        /* metatable for the string type        */
    wb_lv_table *type_meta[8];
    /* identity cells for debug.upvalueid: one table per (scope, name), so two
     * closures sharing a variable report the same id, as Lua's cells do */
    struct wb_lv_upid { const char *key; wb_lv_table *t; } *upids;
    int nupids, cupids;       /* per-TYPE metatables (debug.setmetatable) */
    wb_lv_table *nil_local;          /* sentinel standing for a local whose value is nil */
    /* Error text. Lua messages have no fixed limit -- a close cascade re-prefixes
     * the message once per level and easily passes 5 KB, and `error(string.rep(...))`
     * must keep every byte (probe: PUC keeps 5022 chars, Wua clipped at 511). */
    char err[8192]; int has_err;
    int has_err_obj;                /* error() raised a value, not a string */
    wb_lv_value err_obj;
    /* A __close handler that raises while coroutine.close is unwinding must
     * become the value close() reports. It is recorded here because the unwind
     * marker itself keeps propagating through the same error slot. */
    int has_close_err; wb_lv_value close_errv;
    int curline;                     /* line of the node being executed      */
    wb_lv_value cur_cf;              /* the C function currently running  */
    const char *chunkname;
    wb_lv_func *cur_fn;
    /* Lightweight call stack for debug.getinfo(level) / __close's "name of the
     * enclosing function". Filled by the Lua-call loop, cleared on frame exit;
     * C functions (getinfo, pcall, ...) do not push. */
    wb_lv_func *frames[512];
    /* the REGISTER WINDOW of each frame, for debug.getlocal/setlocal on a
     * bytecode frame: PUC exposes a frame's temporaries by stack index
     * (db.lua:411 reads index 3 of the caller and :413 writes it) */
    wb_lv_value *fregs[512];
    /* The register index the frame is CURRENTLY calling at (0 = none). PUC's
     * luaG_findlocal limits "(temporary)" slots to `ci->next->func.p`, i.e. values
     * below the callee's slot; without this the slot above the last named local was
     * published with whatever stale value sat there (db.lua:411, zz_slot2). */
    unsigned short ftops[512];
    const char *fnames[512];
    const char *fwhats[512];
    const char *fnamek[512];    /* how the callee was named at the call site:
                                 * "local"/"upvalue"/"global"/"field"/"method" */
    unsigned char fnamed[512]; /* 1 = the name is the CALL SITE's; 0 = it came from
                                * the function itself, so PUC prints the
                                * definition "<chunk:line>" instead of a name */
    const char *fchunks[512];   /* the chunk each frame is running, for tracebacks */
                                /* (flines below is the per-frame current line) */
    unsigned char cframes[512];     /* 1 = this level is a C function */
    unsigned short flines[512];     /* last line executed in that frame */
    /* Each frame's VARARGS, so debug.getlocal/setlocal can reach an OUTER frame's
     * (db.lua:292 `debug.setlocal(2, -1, x)`). Only a vararg function records a
     * list: a normal function called with extras has nva > 0 but no varargs. */
    wb_lv_value *fvas[512]; int fvan[512];
    wb_lv_table *registry;         /* debug.getregistry(): created on first call */
    /* A CALL hook fires BEFORE the callee's frame is pushed, so getinfo(2) inside
     * it must describe the CALLEE from here (db.lua:398 tracks functions by
     * getinfo(2,"f").func). */
    wb_lv_value hooking_fn; int hooking_call;
    /* Nested resume() depth. Each coroutine gets its own 512 KB fiber, so a
     * body that creates and resumes a coroutine unconditionally (errors.lua's
     * "errors in coroutines" test) exhausts memory unless the chain is capped;
     * PUC reports "C stack overflow" at LUAI_MAXCCALLS, so this uses the same
     * wording and a comparable limit. */
    int co_depth;
    /* >0 while a C function that PUC cannot yield across is running (table.sort's
     * comparator). A yield there must raise "attempt to yield across a C-call
     * boundary" instead of leaking the yield to the coroutine's caller. Reset by
     * the catch restore, because after an unwind past it no such frame is live. */
    int unyieldable;
    /* the scope each frame's locals live in: debug.getlocal(level) walks this */
    struct env *fenvs[512];
    /* the tail call in flight keeps its call-site name: the continuation runs in
     * this frame, but the traceback row for it is named like any other call */
    const char *tail_name;
    const char *tail_what;
    int call_line;                   /* the CALL's line, before a callee's defline
                                      * reset it (traceback caller rows use it) */
    int tail_push;                   /* the next frame push is a tail callee: keep
                                      * the elided row above it (traceback marker) */
    int nframes;
    const char *pending_name;
    const char *pending_what;      /* "local" / "global" / "field" / "method" */        /* callee name of the call in flight */
    /* A `local x` that redeclares a name already living in the current scope
     * table must SHADOW it: a closure made before the redeclaration keeps the
     * old variable (locals.lua:301 vs 309). N_LOCAL creates the child scope and
     * leaves it here; the block executor adopts it for the following
     * statements. */
    struct env *shadow_env;
    int nclose_active;              /* <close> variables live in some scope */
    /* A __close handler raised: tracebacks synthesize the
     * "in metamethod 'close'" frame from this (the real frame is gone by the
     * time the message handler runs). */
    int close_err; int close_err_line;
    /* debug.sethook: bit 1 = call, 2 = return, 4 = line. Only "return" is
     * implemented; the hook sees a synthetic frame named after the function that
     * returned, so debug.getinfo(2).name works inside it. */
    wb_lv_value hook_fn; int hook_mask; int in_hook; int hook_lastline;
    int hook_trig; int hook_line;   /* frame/line a LINE hook event is for; -1 otherwise */
    int    hook_suppress;               /* >0 while PUC would attribute the child's
                                          * lines to its parent (binop left operand) */
    int body_returned;              /* the body just executed `return` explicitly:
                                     * then no implicit-return line event */              /* function whose frame is executing     */
    /* operands of the expression being evaluated, for luaG's varinfo suffix
     * ("number has no integer representation (field 'huge')") */
    ex *cur_left, *cur_right; void *cur_env; int err_which;   /* env* */
    unsigned long long rnd[4];       /* math.random: xoshiro256** state */
    int in_errhandler;   /* a message handler is running: a nested stack overflow is ERRERR */
    int depth;                       /* Lua call nesting (recursion guard)   */
    int eval_depth;
    pool *pool;
    /* debug.sethook call/return transfer info: args+count on the call/return
     * path, and the previous value for nested hooks (PUC per-frame backup) */
    int hook_active;              /* >0 while a hook runs: nested fires update the global but not the bak the outer hook reads */
    int hook_tr_ftr;              /* ftransfer: call=1; return=nparams+1(Lua)/nargs+1(C)/0 if n==0 */
    int hook_tr_n, hook_tr_nparams, hook_tr_nargs, hook_tr_is_call, hook_tr_is_c;
    const wb_lv_value *hook_tr_args;
    const wb_lv_value *hook_tr_bak_args; int hook_tr_bak_n, hook_tr_bak_is_call, hook_tr_bak_ftr;
    int ret_fired;                /* bc L_RETURN_DONE fired this call's RETURN; eval sites skip (no duplicate) */
    int ret_base;                  /* stack base of the result array for the current AST-Lua return (set by call_lua_results_impl) */
    int hook_count;               /* debug.sethook: event count seen (debug.sethook return) */
    int hook_ins;                 /* debug.sethook: hook instructions count (debug.sethook return) */

    /* error isolation: a stack of catch points for pcall/xpcall */
    int in_finalizer;                      /* the collector is running a __gc
                                            * right now: that call is not a Lua one
                                            * and must not type-check its receiver */
    jmp_buf *jmp; int njmp; int jmpcap;   /* catch records; per-coroutine, because a
                                           * longjmp must land on a frame that still
                                           * exists on THIS stack (shared records made
                                           * a catch inside a coroutine jump to a dead
                                           * frame: 0xC00000FF) */
    /* value stack, used for multiple returns and call frames */
    wb_lv_value *stk; int sp, scap;

    /* non-local control: goto */
    const char *goto_label; int has_goto;

    /* varargs of the currently executing Lua frame (saved/restored) */
    wb_lv_value *va; int nva;

    uint64_t rand_state[2];

    /* finalizers: every table that ever received a metatable is tracked; at
     * collectgarbage('collect') the unreachable ones with a __gc run once. */
    wb_lv_table **mtab; int mtab_n, mtab_cap;
    unsigned gc_epoch;                     /* mark/release generation        */
    struct env **envst; int envtop, envcap; /* active env scopes for the GC   */
    /* proper-tail-call state: the loop in wb_lv_call_lua_results consumes a
     * pending `return f(...)` instead of recursing, keeping the frame flat. */
    int tail;                /* a tail call is pending                         */
    wb_lv_value tail_fn;     /* the callee for that pending tail call         */
    wb_lv_value *tail_args;  /* its malloc'd argument vector (freed by loop)   */
    int tail_n;
    anode *arena_slab;                     /* current active slab (bump target) */
    size_t arena_bytes;                    /* bytes paid to the allocator          */
    /* Byte budget from the vendored hive substrate (thirdparty/wubuhive). Opaque here on
     * purpose: wb_lv_arena.c is the only file that may include a wb_ header, so the
     * substrate stays replaceable. NULL unless WUA_MEMLIMIT_MB is set, and then every
     * allocation is charged and the first charge past the limit raises "not enough
     * memory" instead of letting the process die in the allocator. */
    void *mem_budget;                      /* wb_budget_set* */
    void *budget_arena;                    /* the "arena" wb_budget* inside it */
    /* Long strings are heap objects a script can drop: they carry a mark byte
     * and are registered so the sweep can account them as gone (gc.lua:465 --
     * a 2^22-byte weak key must release its 4 MB). The bytes are not returned
     * to the OS (the arena is bump-only); the live-set accounting is what the
     * collector's contract needs. */
    /* Bumped when a collection COMPLETES: a long string born since then is not
     * reclaimed by the cycle that is running (PUC protects objects created while
     * it is marking; without this a 4 MB weak-key string was freed by the very
     * next allocation and gc.lua's "count after the assignment" read 4 MB short). */
    size_t gc_birth_epoch;
    int    gc_explicit;
                   /* 1 = this cycle came from collectgarbage(),
                                           * so nothing is "toonew" to reclaim          */
    /* The register VM's live frames: a register file holds Lua values across
     * instruction boundaries and across calls, so the collector must see them or
     * it will free a table that is still in a register. Linked list on the C
     * stack, one node per active VM invocation. */
    wb_lv_vmroot vmroots[64];   /* VM frame roots, indexed by L->nvmroots: kept in L
                                 * itself so a longjmp cannot leave a dangling link */
    int nvmroots;
    int    bc_unsupported;                 /* the bytecode VM hit something the
                                            * first-cut compiler does not handle:
                                            * the caller falls back to the AST    */
    char **lstr; int nlstr, clstr;
    char **lstr_dead; int nlstr_dead, clstr_dead;
    size_t str_bytes;   /* ALL interned bytes (short + long): grows monotonically */
    size_t lstr_bytes;  /* only the LONG strings: these are swept, so this is the part
                         * that collectgarbage("count") may treat as live memory */                      /* bytes held by interned strings: they
                                            * are never reclaimed, so this belongs in
                                            * the live set a count reports. Without
                                            * it 8 MB of strings showed as 2 KB
                                            * (gc6.lua, item 215). */
    size_t arena_used;                     /* bytes handed out (bumped)            */
    /* Exact bytes handed out by the arena since the last sweep. PUC's 'count' is the
     * allocator's totalbytes; a difference of arena_used/arena_bytes is NOT the same
     * number -- slab rounding made it read 8094 KB for two 4 MB strings (gc.lua:463
     * wants >2^13 KB) while counting strings separately read them twice (16513 KB). */
    size_t gc_alloc_since;
    /* Automatic collection. Lua's collector runs by itself; Wua's used to run
     * only when a script called collectgarbage(), so a program waiting for a
     * weak entry to be reclaimed (closure.lua's `while x[1] do ... end`) could
     * never finish. wb_lv_gc_maybe() is called at statement boundaries, where
     * no evaluator temporary is live. */
    size_t gc_threshold;                   /* arena_bytes at which to collect      */
    int64_t gc_pause, gc_stepmul;          /* reported back by setpause/setstepmul;
                                            * Wua's cycle has nothing to tune, but
                                            * the save/restore idiom must work */
    int    gc_disabled;                    /* collectgarbage("stop")               */
    int    gc_running;                     /* a collection is in progress          */
    int    gc_mode;                        /* 0 = incremental, 1 = generational    */
    /* Live-set accounting for collectgarbage("count"). The arena is freed
     * wholesale at state teardown, so "bytes ever paid to the allocator" only
     * ever grew -- gc.lua asserts count DROPS after a collection cycle. */
    size_t gc_live_bytes;                  /* live set measured by the last sweep  */
    size_t gc_arena_at_collect;            /* arena_bytes when that sweep ran      */
    int    gc_live_valid;
    /* Incremental-step accounting for collectgarbage("step", n). Wua's collector
     * is a full mark/sweep, so a "step" queues the work and completes the cycle
     * when the requested amount covers it -- enough for scripts that measure how
     * many steps a cycle takes (gc.lua's dosteps). */
    size_t gc_step_pending;
    int    gc_step_active;

    /* optional counters; enabled when WB_LV_PROF is set (printed at free) */
    int prof_on;                              /* 1 when WB_LV_PROF set      */
    struct { long long eval, exec, envg, envs, newenv;
             long long tg, ts, call, alloc; } prof;
};

/* --------------------------------------------------------- string pool */

typedef struct istr { char *s; size_t len; unsigned hash; struct istr *next; } istr;

/* --------------------------------------------------------------- tables */

typedef struct wb_lv_kv {
    wb_lv_value k, v;
    /* flags packed into one byte: four ints made the slot 80 bytes, and a table
     * holds cap(x2 load) x generations of them -- measured 410 bytes per entry in
     * `t[i]=i` x200k, which is what killed spectralnorm-1000. */
    unsigned used:1, tomb:1, dead:1, cm:4;
} wb_lv_kv;
struct wb_lv_table {
    wb_lv_kv *e; size_t cap, count;
    /* THE ARRAY PART. Keys 1..acap live HERE, as values in a contiguous block, and
     * never in the hash. This started as a mirror of pointers into e[] and that was the
     * wrong shape twice over: a dense sequence paid a hash probe per write AND kept a
     * 16-byte hash entry per element, so an element cost ~40 bytes and every access was a
     * random 32-byte slot touch. Measured at n=2,000,000 (no growth, overwrites only):
     * set 143 ns/op and get 167 ns/op against PUC's 4-5 ns, and the cost GREW with n --
     * cache misses, not algorithm. Contiguous 16-byte values fix both: sequential
     * accesses prefetch, and the footprint halves. A key is in the array part when
     * 1 <= i <= acap; acap only ever grows, by doubling, and a growth migrates any hash
     * entries that fall inside the new range. */
    wb_lv_value *aidx; size_t acap;
    /* The VISIBLE extent of the array part: keys 1..alen are the array part, and nothing
     * else is. acap is only the allocated block. The distinction is observable: `next` on
     * an integer key inside the array part continues without checking that the key exists
     * (PUC does the same), so a table that reports a capacity of 8 while holding two
     * elements would silently accept `next(t, 3)` where PUC raises "invalid key to
     * 'next'" -- nextvar.lua asserts exactly that. Only an append extends alen. */
    size_t alen;
    struct wb_lv_table *meta;
    unsigned ver;                    /* bumped on every write and on a metatable
                                      * change: inline caches validate against it */
    size_t seq;                      /* cached array-part length for `#`     */
    unsigned seq_dirty:1;            /* one 4-byte word for the flags, not six: a table
                                      * header is 112 bytes against PUC's 56, and those
                                      * six ints were 24 of them. Bitfields keep every use
                                      * site (`t->is_thread = 1`) reading the same. */
    unsigned gc_done:1;              /* __gc already ran                     */
    unsigned gc_fin:1;               /* unreachable but revived this cycle for
                                      * its finalizer, so weak entries it holds
                                      * are cleared before __gc runs          */
    unsigned is_thread:1;
    unsigned is_userdata:1;          /* a file handle: type(v) == "userdata" */
    unsigned is_lightud:1;           /* a light userdata (debug.upvalueid)   */
    unsigned gcgen;                  /* last mark generation (0 = none)     */
    /* A coroutine handle. Los Wua represents a coroutine as a table with a
     * hidden `_co` pointer, so `type(co)` said "table" while Lua says
     * "thread" -- coroutine.lua asserts on that in its first lines. The flag
     * keeps the internal representation and fixes what Lua sees. */
    void *ud_ptr;                    /* the identity a light userdata stands for */
};
/* the integer-key mirror (wb_lv_value.c): a fast `a[i]` path for the VM */
/* The array part. 1 when integer key i is inside it (and *out holds the value, which
 * may be nil for a hole); 0 when i is not in the array part and the caller must fall
 * back to the hash. */
int wb_lv_table_aget(wb_lv_table *t, int64_t i, wb_lv_value *out);


/* --------------------------------------------------------------- parser */

/* char tokens are (unsigned char)c, always < 256; the rest are >= 256. */
typedef enum {
    T_EOF = 0,
    T_INT = 256, T_NUM, T_STR, T_NAME,
    /* keywords */
    T_AND, T_BREAK, T_DO, T_ELSE, T_ELSEIF, T_END, T_FALSE, T_FOR,
    T_FUNCTION, T_GOTO, T_IF, T_IN, T_LOCAL, T_NIL, T_NOT, T_OR, T_REPEAT,
    T_RETURN, T_THEN, T_TRUE, T_UNTIL, T_WHILE,
    /* compound */
    T_CONCAT, T_DOTS, T_EQ, T_NE, T_LE, T_GE, T_IDIV, T_SHL, T_SHR, T_DBCOLON,
} tktype;

typedef struct { int type; int64_t i; double num; const char *str; size_t slen; int line;
                 size_t start, end; } tok;   /* raw source span: PUC quotes it in errors */

#define WB_LV_TKCHAR(c) ((int)(unsigned char)(c))

typedef struct {
    const char *src; size_t len, p; int line;   /* len: source may hold NULs */
    tok cur;
    int bindepth;                    /* right-assoc recursion (concat/power) depth */
    int endline;                     /* line of the last consumed 'end'      */
    const char **upname; int nup;    /* a function node's upvalues, first-use */
    int blkid;                       /* monotonic block identity (labels)    */
    int *blkstk; int nblkstk, cblkstk;   /* active block ids (visibility)     */
    int *gidx;                       /* locals declared when a goto saw it   */
    int *vblk;                       /* block identity of each local         */
    const char **allname; int *allblk; int *allfn; int nall, call;  /* every local, ever */
    int fnid;                        /* which function we are parsing        */
    struct uplist { const char **names; int *decl; int n, cap; } *ups; int nups, cups;
    int *ufline; int cufline;       /* each function's declaration line, for limit errors */
    const char **scname; int *scblk; int *scfn; int *scdecl; int nsc, csc;  /* scoped locals */
    int ndecl;                       /* unique id per local declaration      */
    ex **declnode; int cdeclnode;     /* id -> declaring node (item 122)      */
    int *gseq;                       /* locals declared when a goto ran      */
    wb_lv *L; pool *pl; int err;
    int depth;
    int loop_depth;                /* enclosing loop count (break validity)  */
    /* parse-time label/goto validation (Lua requires break/goto targets to
     * exist at compile time; scoped per function via nfunc nesting) */
    const char **label; int *ldep; int *lblk; int *lline; int nlabel, clabel;
    const char **gotol; int *gdep; int *gres; int *gline; int ngoto, cgoto;
    int *bstack; int nbstack, cbstack;           /* open block ids           */
    int nfunc;                                   /* function-body nesting     */
    /* <const>/<close> tracking, so `local x <const> = 1; x = 2` is a COMPILE
     * error (constructs.lua) instead of a runtime miss. Newest declaration wins,
     * which gives shadowing for free. */
    const char **cname; int *cdep; int *cflag;
    int nconst, cconst; int blk;
    /* Long string literals (> LUAI_MAXSHORTLEN) are not interned, but equal
     * literals inside ONE chunk must still be the same object, as Lua's
     * constant table makes them (literals.lua:216-228). */
    const char **lit; size_t *litlen; int nlit, clit;
} parser;

void wb_lv_set_err(wb_lv *L, const char *fmt, ...);
void wb_lv_raise_stacker(wb_lv *L);
/* PUC's luaO_chunkid: a source name cut to LUA_IDSIZE for messages and short_src. */
void wb_lv_chunk_id(const char *source, char *out, size_t outsz);
void wb_lv_error(wb_lv *L, const char *fmt, ...);
const char *wb_lv_varinfo(wb_lv *L, int which);
void wb_lv_format_err(char *out, size_t cap, const char *chunk, int line, const char *msg);   /* raises: longjmps or sets */
void wb_lv_error_value(wb_lv *L, wb_lv_value v); /* raises a value, as error(obj) does */
const char *wb_lv_type_name(wb_lv_type t);
void wb_lv_next_tok(parser *P);
void wb_lv_perr(parser *P, const char *msg);

ex *wb_lv_parse_expr(parser *P);
void wb_lv_perr_near(parser *P, const char *msg, const char *text, size_t len);
void wb_lv_perr_plain(parser *P, const char *msg);
/* The value error() raises inside a fiber to unwind it for coroutine.close.
 * An integer, not a table: it compares by value and cannot be collected. A
 * __close handler must NOT see it as "the error that closed me" -- Lua's close
 * is not an error (coroutine.lua:191 asserts err == nil). */
/* A string, not an integer: the value has to survive being handed through
 * frames and interned without changing type. Numbers were converted to WB_LV_NUM
 * and lost their exact value, so the marker check missed and __close handlers
 * received it as "the error". */
#define WB_LV_CLOSE_MARK_STR "\1wua-close"
#define WB_LV_CLOSE_MARK_LEN 11
static inline int wb_lv_is_close_marker(wb_lv_value v) {
    if (v.t != WB_LV_STR || !v.as.s) return 0;
    /* the interned copy may carry its terminator in the length: accept both */
    if (v.slen != WB_LV_CLOSE_MARK_LEN && v.slen != WB_LV_CLOSE_MARK_LEN + 1) return 0;
    return memcmp(v.as.s, WB_LV_CLOSE_MARK_STR, WB_LV_CLOSE_MARK_LEN) == 0;
}

void wb_lv_close_scopes(wb_lv *L, int envbase, int has_err, wb_lv_value errv);
const char *wb_lv_parse_driver_n(wb_lv *L, const char *src, size_t len, pool *pl, ex **out);
ex *wb_lv_parse_stmt(parser *P);
ex *wb_lv_parse_block(parser *P, int *matched);
const char *wb_lv_parse_driver(wb_lv *L, const char *src, pool *pl, ex **out);

/* -------------------------------------------------------------- runtime */

typedef struct env { struct env *parent; wb_lv_table *t; wb_lv_table *consts;
                     int custom_env;   /* this scope IS the chunk's _ENV table */
                     /* <close> locals of this scope, in declaration order: the
                      * scope's exit calls their __close in reverse order */
                     wb_lv_value *closev; int nclose, ccap;
                     /* resolved _ENV table for this scope: O(1) name resolution
                      * instead of walking the chain on every global access */
                     wb_lv_table *envtbl; int reused;
                     /* name -> declaration id, so a closure can tell WHICH
                      * declaration of a shadowed name it captured (item 122) */
                     wb_lv_table *decls;
                     /* CELLS (item 122): a captured local or parameter lives in
                      * a box created where the binding is installed, so a loop
                      * body gets a fresh box per iteration. `t` keeps a presence
                      * marker only. */
                     wb_lv_table *cellmap;
                     wb_lv_value **boxv; int nbox, boxcap;
                     /* the function whose CALL FRAME owns this scope, or NULL for
                      * scopes made outside a call. A name found in a scope with
                      * fnid == the running function is a local; found above it, an
                      * upvalue -- which is what the error messages must say. */
                     void *fnid;
                     /* declaration order of the bindings in THIS scope, so
                      * debug.getlocal(i) can number them like PUC numbers stack
                      * slots (params first, then locals as declared) */
                     const char **ord; int nord, cord; } env;   /* reused: repeat body scope re-filled per iteration */

struct wb_lv_func {
    int strip;                 /* dumped without debug info: errors read "?:-1:"
                                * and name no variables (errors.lua:282) */
    unsigned parammask;        /* parameters that must be boxes (captured) */
    int *pdecl;                /* declaration id per parameter (box ownership) */
    env **upboxenv; int *upboxidx; wb_lv_value **upbox; int nupbox;
    unsigned gcgen;            /* the epoch this closure was last found live:
                                * weak tables must be able to release a
                                * function (gc.lua:438-443 stores __gc in a
                                * __mode='v' table and expects it collected) */
    ex *body;                  /* N_BLOCK                                    */
    struct bc_proto *bc;       /* non-NULL: this closure is bytecode, run it on
                                * the register VM instead of the AST           */
    wb_lv_value **upvals;      /* cells captured by a bytecode closure        */
    int nupvals;
    const char *name;
    int defline, endline;      /* debug.getinfo linedefined/lastlinedefined  */
    int *activelines; int nactivelines;   /* lines of code inside the function */
    const char *src;           /* chunk name where this function was defined */
    const char *rawname;       /* getinfo().source: the name exactly as given */
    struct wb_lv_table *envt;  /* this closure's _ENV: NULL means the globals table.
                                * PUC makes _ENV an ordinary upvalue of every function
                                * that touches a global; we keep the pointer on the
                                * closure so getupvalue/setupvalue can expose it and a
                                * global lookup can honour it. */
    const char **upname; int nup;   /* upvalues in first-use order (PUC's order) */
    int *updecl;               /* declaration id of each upvalue (upvalueid) */
    const void *chunkroot;     /* the AST pool of the chunk: cell identity    */
    env *defining;
    int isvararg;              /* the proto has `...` (N_FUNC op)            */
    int nparams;               /* number of param names                      */
    const char **params;
    wb_lv_value *varargs; int nvarargs;
    /* A NATIVE closure: `coroutine.wrap` returns one, so the collector can release
     * it. A C function is an immediate value with no heap identity, and a weak
     * table could never drop it (item 317); a closure has a gcgen, so it dies
     * like any other function. `nat_keep` is what the closure must keep alive --
     * for a wrap, the coroutine's handle table. */
    wb_lv_cfn nat; void *nat_ud; wb_lv_value nat_keep;
};

wb_lv_value wb_lv_eval(wb_lv *L, ex *e, env *en);
wb_lv_value wb_lv_eval_multi(wb_lv *L, ex *e, env *en, wb_lv_value **out, int *nout);
wb_lv_value wb_lv_exec(wb_lv *L, ex *e, env *en, int *was_return);
wb_lv_value wb_lv_call_lua(wb_lv *L, wb_lv_func *fn, wb_lv_value *args, int nargs);
int         wb_lv_call_lua_results(wb_lv *L, wb_lv_func *fn, wb_lv_value *args, int nargs);
int         wb_lv_call_value(wb_lv *L, wb_lv_value fn, wb_lv_value *args, int nargs, wb_lv_value **out);
wb_lv_value wb_lv_multi_value(wb_lv *L, wb_lv_value *v, int n);

/* Binary chunks: a REAL serialisation of the proto tree (item 442 -- `string.dump`
 * used to write the live pointer). `wb_lv_bc_serialize` mallocs and returns the
 * bytes; `wb_lv_bc_deserialize` rebuilds protos from them and advances *off. */
int wb_lv_bc_serialize(wb_lv *L, struct bc_proto *p, unsigned char **out, size_t *outn);
int wb_lv_bc_serialize_strip(wb_lv *L, struct bc_proto *p, int strip, unsigned char **out, size_t *outn);
struct bc_proto *wb_lv_bc_deserialize(wb_lv *L, const unsigned char *buf, size_t len, size_t *off);
wb_lv_value wb_lv_exec_root(wb_lv *L, ex *root);
env        *wb_lv_env_for_table(wb_lv *L, wb_lv_table *t);
env        *wb_lv_env_for_value(wb_lv *L, wb_lv_value v);

/* operators with metamethod dispatch */
/* debug.getlocal/setlocal: number the active bindings of a frame's scopes the way
 * PUC numbers stack slots. frameno is an index into L->frames; returns 0 when out
 * of range. Implemented in wb_lv_eval.c, which owns the env internals. */
void wb_lv_fire_line_hook(wb_lv *L, int line);
void wb_lv_fire_call_hook(wb_lv *L, int bit, wb_lv_value fnv);
int wb_lv_debug_local(wb_lv *L, int frameno, int idx, const char **name,
                      wb_lv_value *val, int write, wb_lv_value newval);
wb_lv_value wb_lv_unary_bnot(wb_lv *L, wb_lv_value v);   /* `~x`, shared by AST and VM */
wb_lv_value wb_lv_arith(wb_lv *L, int op, wb_lv_value a, wb_lv_value b);
/* the registered name of a C function value, or NULL (argument errors name it) */
const char *cfname_lookup(wb_lv *L, wb_lv_value v);
/* PUC numbers a method call's arguments WITHOUT the implicit self, so an error
 * inside a method call reports one less than the raw slot. */
int argnum(wb_lv *L, int n);
void cfname_set2(wb_lv *L, void *f, void *ud, const char *name);
extern const char *cfname_prefix;
wb_lv_value wb_lv_compare(wb_lv *L, int op, wb_lv_value a, wb_lv_value b);
int         wb_lv_len(wb_lv *L, wb_lv_value v, size_t *out);
wb_lv_value wb_lv_len_value(wb_lv *L, wb_lv_value v);
wb_lv_value wb_lv_concat(wb_lv *L, wb_lv_value a, wb_lv_value b);
wb_lv_value wb_lv_index(wb_lv *L, wb_lv_value obj, wb_lv_value key);
void        wb_lv_setindex(wb_lv *L, wb_lv_value obj, wb_lv_value key, wb_lv_value v);
size_t      wb_lv_table_len(const wb_lv_table *t);
int         wb_lv_table_next(wb_lv_table *t, wb_lv_value *k, wb_lv_value *v);

/* catch points for pcall */
jmp_buf *wb_lv_push_catch(wb_lv *L);
void     wb_lv_pop_catch(wb_lv *L);

/* -------------------------------------------------------------- host */

void wb_lv_register_builtins(wb_lv *L);
void wb_lv_register_string(wb_lv *L);
void wb_lv_register_table(wb_lv *L);
void wb_lv_register_math(wb_lv *L);
void wb_lv_register_os(wb_lv *L);
void wb_lv_register_io(wb_lv *L);
void wb_lv_register_debug(wb_lv *L);
void wb_lv_register_utf8(wb_lv *L);
void wb_lv_register_coro(wb_lv *L);
void wb_lv_setmetatable(wb_lv *L, wb_lv_table *t, wb_lv_table *meta);
void wb_lv_gc_collect(wb_lv *L);

/* getenv() for DIAGNOSTIC switches, cached. getenv is a linear scan of the
 * environment block and these are checked per CALL and per INSTRUCTION: measured on
 * this toolchain a single getenv costs ~0.5 us, which is the same order as an entire
 * Lua->Lua call in the VM (1.28 us). The environment does not change during a run. */
int wb_lv_env_cached(const char *name);
/* 1 unless WUA_VM=0: the register VM is the default execution path. */
int wb_lv_bc_enabled(void);
void wb_lv_root_activelines(wb_lv *L, ex *root, int **v, int *n);
const char *wb_lv_env_str(const char *name);   /* cached VALUE, for switches that read it */
void wb_lv_gc_maybe(wb_lv *L);
size_t wb_lv_gc_count(wb_lv *L);
size_t wb_lv_gc_pace_bytes(wb_lv *L);

#endif /* WB_LV_INTERNAL_H */

/* to-be-closed variables, shared with the bytecode VM (wb_lv_bc.c): push one value
 * onto an env's close list, or run everything pending on it. */
void wb_lv_close_push(wb_lv *L, env *e, wb_lv_value v);
void wb_lv_close_run(wb_lv *L, env *e, int has_err, wb_lv_value errv);

/* debug.sethook(thread, fn, mask): install on a suspended coroutine. 0 when the
 * value is not a thread. */
int wb_lv_co_sethook(wb_lv *L, wb_lv_value thread, wb_lv_value fn, int mask);
