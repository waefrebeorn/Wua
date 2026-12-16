/*
 * wb_lv_bc.c -- AST to
#include <math.h> register bytecode, and the register VM that runs it.
 *
 * Scope of this first cut (docs/perf-research.md step 2): the nodes the profile
 * says matter -- numeric for, locals, arithmetic, comparisons, concatenation,
 * calls, if/while, return -- and NOTHING else. `wb_lv_bc_compile` refuses any
 * node it does not handle (closures, table constructors, upvalues, varargs,
 * <close>, metatable-heavy paths) and the caller falls back to the AST
 * evaluator, which stays the conformance oracle.
 *
 * Why this is the shape it is, from the measured profile:
 *   - a local is a REGISTER (one load), not a hash probe through a scope chain;
 *   - a call does not build an environment: arguments are registers;
 *   - dispatch is computed goto.
 */
#include "wb_lv_bc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ compile */

typedef struct { const char *name; int slot; int is_cell; } bc_local;

typedef struct bcst {
    wb_lv *L;
    bc_proto *p;
    int last_t;                        /* node type being compiled (debug)  */
    int last_line;
    int nextreg;                       /* first free register              */
    int maxreg;
    int dirty;                         /* highest register possibly dirty since
                                        * the last SETTOP: SETTOP only has to
                                        * clear up to here, which is what made an
                                        * empty loop body cost 7 ns/iteration */
    int stmt_garb;                     /* this statement emitted something that can
                                        * leave a COLLECTABLE value above nextreg */
    long garb_n;                       /* collectable-capable emits so far          */
    long garb_seen;                    /* garb_n when the last window clear happened */
    bc_local loc[256];
    int nloc;
    int ncells;                        /* captured locals live in cells     */
    const char **nested;               /* names used inside a nested function
                                        * body: those locals must be cells   */
    int nnested;
    struct bcst *parent;
    int depth;
    /* Pre-seeded upvalues: a body compiled OUT of its enclosing function (the dump
     * path, item 443) still refers to upvalues by name, and there is no parent scope
     * to find them in. These come from the closure's own upname list. */
    const char **preset; int npreset;
    int brk[32];                       /* pending `break` jumps for the loop
                                        * being compiled                    */
    int nbrk;
    int tbc_n;                         /* <close> registrations so far in this
                                        * function: a block that added any must
                                        * emit BC_CLOSE when it ends       */
    /* goto/label: forward gotos are patched when the label is emitted, backward
     * ones are a direct negative jump. */
    struct { const char *name; int at; } gjmp[64]; int ngjmp;
    struct { const char *name; int pc; } glab[64]; int nglab;
    int ups[256][2];                    /* upvalue plan: {instack, index}    */
    const char *upn[256];               /* name of each upvalue, same order */
    int nups;
    void *cn; int ncn, ccn;            /* call-site debug info (note_call)  */
    int ok;
} bcst;

static void bc_err(bcst *s) {
    /* Only the FIRST refusal is the real cause: once ok is 0 every later expr
     * reports itself, so the debug trace named whatever node was touched last
     * (it blamed N_INT and N_TABLE for a failure three levels up). */
    if (s->ok && wb_lv_env_cached("WUA_BCDBG"))
        fprintf(stderr, "BC: FIRST refusal node type %d (line %d) nextreg=%d nloc=%d ncode=%d depth=%d\n",
                s->last_t, s->last_line, s->nextreg, s->nloc, s->p->ncode, s->depth);
    s->ok = 0;
}

typedef struct { int pc; const char *nm; const char *what; } bccall;
static int emit(bcst *s, int op, int a, int b, int c, int bx);
static int find_local(bcst *s, const char *name);
static int find_loce(bcst *s, const char *name);

/* Record the CALLEE's name/kind on the call instruction itself. PUC keeps exactly
 * this in the bytecode's debug info; without it a frame is named by whichever name-load
 * ran last, so `assert(f() == 'x')` named f's frame after an argument helper
 * (db.lua:91 needs `f`/`local`). */
static void note_call(bcst *s, int pc, ex *callee, const char *method_name) {
    const char *nm = NULL, *what = NULL;
    if (method_name) { nm = method_name; what = "method"; }
    else if (callee && callee->t == N_NAME && callee->name) {
        nm = callee->name;
        /* find_loce, not find_local: a CAPTURED local lives in a cell and find_local
         * does not see it, which made every such callee an "upvalue" (measured with
         * WUA_GIDBG: `nw=upvalue` for a plain local `f` -- db.lua:91). */
        if (find_loce(s, callee->name) >= 0) what = "local";
        else if (callee->i < 0) what = "global";
        else what = "upvalue";
    } else if (callee && callee->t == N_INDEX && callee->e2 && callee->e2->t == N_STR) {
        nm = callee->e2->str; what = "field";
    }
    if (!nm || !what) return;
    if (s->ncn >= s->ccn) {
        int nc = s->ccn ? s->ccn * 2 : 16;
        bccall *nl = (bccall *)wb_lv_arena_alloc(s->L, (size_t)nc * sizeof(bccall));
        if (!nl) return;
        if (s->ncn) memcpy(nl, s->cn, (size_t)s->ncn * sizeof(bccall));
        s->cn = nl; s->ccn = nc;
    }
    bccall *lst = (bccall *)s->cn;
    lst[s->ncn].pc = pc; lst[s->ncn].nm = nm; lst[s->ncn].what = what; s->ncn++;
}

static int emit_call(bcst *s, int op, int a, int b, int c, int bx, ex *callee,
                     const char *method_name) {
    int pc = emit(s, op, a, b, c, bx);
    note_call(s, pc, callee, method_name);
    return pc;
}

static int emit(bcst *s, int op, int a, int b, int c, int bx) {
    bc_proto *p = s->p;
    /* One place records that this proto names a global, which is what earns it the
     * `_ENV` upvalue in PUC (there are five GET/SETGLOBAL emit sites). */
    if (op == BC_GETGLOBAL || op == BC_SETGLOBAL) p->has_env = 1;
    if (p->ncode >= p->ccode) {
        int nc = p->ccode ? p->ccode * 2 : 64;
        bc_ins *nn = (bc_ins *)wb_lv_arena_alloc(s->L, (size_t)nc * sizeof(bc_ins));
        if (!nn) { bc_err(s); return -1; }
        if (p->ncode) memcpy(nn, p->code, (size_t)p->ncode * sizeof(bc_ins));
        p->code = nn; p->ccode = nc;
    }
    switch (op) {
    case BC_CALL: case BC_CALLALL: case BC_CALLVAR: case BC_RETVAR: case BC_TAILCALL:
    case BC_NEWTABLE: case BC_CLOSURE: case BC_SETLIST: case BC_VARARGS:
    case BC_CONCAT: case BC_NEWCELL:
        p->may_alloc = 1;
        break;
    default: break;
    }
    /* The same set, plus the stores, is what can leave a COLLECTABLE value above the
     * statement's base register -- which is the only reason stmt() has to clear the
     * window at all. Anything else (arithmetic, a constant, a read of a name that some
     * root still reaches) leaves values the collector can either not free or already
     * reach. */
    switch (op) {
    case BC_CALL: case BC_CALLALL: case BC_CALLVAR: case BC_TAILCALL:
    case BC_NEWTABLE: case BC_CLOSURE: case BC_SETLIST: case BC_VARARGS:
    case BC_CONCAT: case BC_NEWCELL:
    case BC_SETFIELD: case BC_SETFIELDK: case BC_SETUPVAL:
        s->stmt_garb = 1;
        s->garb_n++;
        break;
    default: break;
    }
    if (op == BC_SETTOP) {
        /* A SETTOP must only clear what this frame could have left dirty. Every
         * emission site gets the bound here, so a body that wrote nothing clears
         * nothing (an empty `for` body was 3 instructions/iteration). When nothing
         * is dirty at all the instruction is dropped: it would clear an empty range,
         * and in a loop it was one dispatch per iteration for no work. */
        int hi = s->dirty > a ? s->dirty : a;
        s->garb_seen = s->garb_n;      /* whatever was collectable is gone either way */
        if (hi <= a) { s->dirty = a; return p->ncode; }
        if (b == 0 || b < hi) b = hi;
        s->dirty = a;
    }
    p->code[p->ncode].ins = BC_MK(op, a, b, c);
    p->code[p->ncode].bx = bx;
    if (s->nextreg > s->dirty) s->dirty = s->nextreg;
    p->code[p->ncode].ic = -1;
    p->code[p->ncode].line = s->last_line;
    return p->ncode++;
}

/* Reserve an inline-cache slot for the instruction just emitted. */
static void set_ic(bcst *s, int at) {
    bc_proto *p = s->p;
    if (at < 0 || at >= p->ncode) return;
    if (p->nics >= p->cics) {
        int nc = p->cics ? p->cics * 2 : 16;
        bc_ic *nn = (bc_ic *)wb_lv_arena_alloc(s->L, (size_t)nc * sizeof(bc_ic));
        if (!nn) { bc_err(s); return; }
        if (p->nics) memcpy(nn, p->ics, (size_t)p->nics * sizeof(bc_ic));
        p->ics = nn; p->cics = nc;
    }
    p->code[at].ic = p->nics;
    memset(&p->ics[p->nics], 0, sizeof(bc_ic));
    p->nics++;
}

static int addk(bcst *s, wb_lv_value v) {
    bc_proto *p = s->p;
    for (int i = 0; i < p->nk; i++) if (wb_lv_rawequal(p->k[i], v)) return i;
    if (p->nk >= p->ck) {
        int nc = p->ck ? p->ck * 2 : 16;
        wb_lv_value *nn = (wb_lv_value *)wb_lv_arena_alloc(s->L, (size_t)nc * sizeof(wb_lv_value));
        if (!nn) { bc_err(s); return 0; }
        if (p->nk) memcpy(nn, p->k, (size_t)p->nk * sizeof(wb_lv_value));
        p->k = nn; p->ck = nc;
    }
    p->k[p->nk] = v;
    return p->nk++;
}

static int newreg(bcst *s) {
    int r = s->nextreg++;
    if (s->nextreg > s->maxreg) s->maxreg = s->nextreg;
    if (s->nextreg >= 224) bc_err(s);   /* 224..255 reserved for varargs */
    return r;
}

static int find_loce(bcst *s, const char *nm) {
    for (int i = s->nloc - 1; i >= 0; i--)
        if (s->loc[i].name == nm || !strcmp(s->loc[i].name, nm)) return i;
    return -1;
}

static int find_local(bcst *s, const char *nm) {
    int i = find_loce(s, nm);
    return (i >= 0 && !s->loc[i].is_cell) ? s->loc[i].slot : -1;
}

static int name_is_nested(bcst *s, const char *nm) {
    for (int i = 0; i < s->nnested; i++)
        if (s->nested[i] == nm || !strcmp(s->nested[i], nm)) return 1;
    return 0;
}

/* Declare a local. One whose name is used inside a nested function becomes a
 * CELL: the value is copied into a fresh box and both the parent and the child
 * reach it through that box. Declared inside a loop body, the box is therefore
 * created per iteration -- exactly Lua's per-iteration upvalue. */
static void declare(bcst *s, const char *nm, int slot) {
    if (s->nloc >= 256) { bc_err(s); return; }
    int is_cell = (slot >= 0) && name_is_nested(s, nm);
    if (is_cell) {
        int idx = s->ncells++;
        if (idx > 32767) { bc_err(s); return; }
        emit(s, BC_NEWCELL, slot, 0, 0, idx);
        s->loc[s->nloc].name = nm;
        s->loc[s->nloc].slot = idx;
        s->loc[s->nloc].is_cell = 1;
        s->nloc++;
        return;
    }
    s->loc[s->nloc].name = nm;
    s->loc[s->nloc].slot = slot;
    s->loc[s->nloc].is_cell = 0;
    s->nloc++;
    if (slot >= 0 && slot < 256 && s->p->nrname > slot) s->p->rname[slot] = nm;
}

/* Resolve a name as an upvalue of the current function: the enclosing function
 * must hold it in a cell. Returns the upvalue index, or -1 -- in which case the
 * chunk is refused and runs on the AST, so no closure can get wrong semantics. */
static int resolve_upval(bcst *s, const char *nm) {
    for (int pi = 0; pi < s->npreset; pi++) {
        if (!s->preset[pi] || strcmp(s->preset[pi], nm) != 0) continue;
        for (int i = 0; i < s->nups; i++)
            if (s->ups[i][0] == 1 && s->ups[i][1] == pi) return i;
        if (s->nups >= 256) return -1;
        s->ups[s->nups][0] = 1; s->ups[s->nups][1] = pi;
        s->upn[s->nups] = nm;
        return s->nups++;
    }
    if (!s->parent) return -1;
    int instack = 1, cellidx = -1;
    int e = find_loce(s->parent, nm);
    if (e >= 0) {
        if (!s->parent->loc[e].is_cell) return -1;
        cellidx = s->parent->loc[e].slot;
    } else {
        /* The parent sees this name only as ITS upvalue: chain it, exactly as
         * PUC's singlevaraux does. Without this a closure nested two functions
         * deep could not reach a chunk local at all and the whole chunk was
         * refused (closure.lua:20, the a[i] = function() ... B.g ... end case). */
        int pu = resolve_upval(s->parent, nm);
        if (pu < 0) return -1;
        instack = 0; cellidx = pu;
    }
    for (int i = 0; i < s->nups; i++)
        if (s->ups[i][0] == instack && s->ups[i][1] == cellidx) return i;
    if (s->nups >= 256) return -1;
    s->ups[s->nups][0] = instack;
    s->ups[s->nups][1] = cellidx;
    s->upn[s->nups] = nm;              /* PUC names an upvalue after the variable */
    return s->nups++;
}

static int expr(bcst *s, ex *e, int dest);
static int addkid(bcst *s, ex *fnnode);
static void block(bcst *s, ex *b);
static void expr_multi(bcst *s, ex *e, int base, int nres);
/* ONE RESULT for the instruction just emitted. `expr()` compiles a call with C==0
 * ("all results") because a consumer may want them, so the consumer that wants a
 * SINGLE value rewrites it here -- PUC's luaK_setoneret, applied per use rather than
 * per expression. Without this, `a,b,c,d = ret2(f()), ret2(f())` gave the first call's
 * extra results to the second (calls.lua:277). */
static void single_result(bcst *s) {
    if (!s || !s->ok || !s->p || s->p->ncode <= 0) return;
    bc_ins *in2 = &s->p->code[s->p->ncode - 1];
    unsigned op = in2->ins & 0xffu;
    if (op != (unsigned)BC_CALL) return;              /* CALLALL/VARARGS paths expand by design */
    if (BC_C(in2) != 0) return;
    in2->ins = (in2->ins & 0x00ffffffu) | (1u << 24); /* C = 1 */
}
static void patch_here(bcst *s, int at);

static int const_int(int64_t v, int *out) { *out = (int)v; return (int64_t)*out == v; }

static int compile_args_at(bcst *s, ex *call, int argbase, int *expand);

static int compile_args(bcst *s, ex *call, int base, int *expand) {
    return compile_args_at(s, call, base + 1, expand);
}

/* Compile `call`'s argument list into argbase.. and return the fixed count.
 * A trailing CALL/METHOD EXPANDS: *expand says how the caller must emit its own
 * call -- 1 = BC_CALLVAR(c=1), 2 = BC_VARARGS + BC_CALLVAR(c=7) for `...`.
 * RECURSIVE: `f(g(h(x)))` was refused outright, and that one shape is why three of
 * four benchmarks never entered the VM (docs/perf-research.md). */
static int compile_args_at(bcst *s, ex *call, int argbase, int *expand) {
    *expand = 0;
    s->nextreg = argbase;
    int nargs = 0;
    for (int i = 0; i < call->nlist; i++) {
        ex *a = call->list[i];
        int last = (i == call->nlist - 1);
        if (a && a->t == N_VARARG) {
            if (!s->p->isvararg || !last) { bc_err(s); return -1; }
            *expand = 2;
            continue;
        }
        if (a && last && (a->t == N_CALL || a->t == N_METHOD)) {
            int ar = newreg(s);
            int t1 = s->nextreg;
            s->nextreg = ar + 1;
            int inner = 0, n2;
            if (a->t == N_METHOD) {
                /* MIRROR expr()'s N_METHOD discipline exactly: the receiver lives in
                 * ar+2 while it is computed (its own temps go above), the method goes
                 * in ar, `self` in ar+1, and the arguments start at ar+2 -- putting
                 * the receiver between fn and args fed `self` twice. */
                ex *idx = a->e1;
                if (!idx || idx->t != N_INDEX) { bc_err(s); return -1; }
                s->nextreg = ar + 3;
                int obj = expr(s, idx->e1, ar + 2);
                s->nextreg = ar + 3;
                if (idx->e2 && idx->e2->t == N_STR)
                    set_ic(s, emit(s, BC_GETFIELDK, ar, obj, 0,
                                   addk(s, wb_lv_strl(wb_lv_intern(s->L, idx->e2->str, idx->e2->slen),
                                                      idx->e2->slen))));
                else {
                    int kr = expr(s, idx->e2, -1);
                    emit(s, BC_GETFIELD, ar, obj, kr, 0);
                }
                emit(s, BC_MOVE, ar + 1, obj, 0, 0);
                n2 = compile_args_at(s, a, ar + 2, &inner);
                n2++;                                   /* self */
            } else {
                expr(s, a->e1, ar);
                if (!s->ok) return -1;
                n2 = compile_args_at(s, a, ar + 1, &inner);
            }
            if (n2 < 0 || !s->ok) return -1;
            if (inner == 2) { emit(s, BC_VARARGS, ar + 1 + n2, 0, 0, 0);
                              emit(s, BC_CALLVAR, ar, n2, 7, 0); }
            else if (inner == 1) emit(s, BC_CALLVAR, ar, n2, 2, 0);
            else emit(s, BC_CALLALL, ar, n2, 0, 0);
            s->nextreg = t1;
            *expand = 1;
            return nargs;
        }
        int ar = newreg(s);
        expr(s, a, ar);
        nargs++;
    }
    return nargs;
}

/* True when compiling `e` into an EXISTING register is safe: the value must not
 * place any operand above that register (calls, table constructors, method calls,
 * index writes all do). */
static int le_safe_inplace(ex *e) {
    if (!e) return 0;
    switch (e->t) {
    case N_NIL: case N_TRUE: case N_FALSE: case N_INT: case N_NUM: case N_STR:
    case N_NAME: case N_VARARG: case N_PAREN:
        return 1;
    case N_UNARY:
        return le_safe_inplace(e->e1);
    case N_BINOP:
        return le_safe_inplace(e->e1) && le_safe_inplace(e->e2);
    default:
        return 0;
    }
}

static int uses_name(ex *e, const char *nm);

/* Compiling `e` INTO the register r is only safe while nothing that runs LATER reads
 * the variable living in r: `y = (y * 2) + y` wrote 2*y into y's own register and then
 * added the NEW y, giving 12 where PUC gives 9. Only the RIGHT operand can be affected
 * (the left one is read as it is compiled), so skip in-place whenever it mentions a
 * local stored in r. */
static int dest_alias_risk(bcst *s, int r, ex *rhs) {
    if (!rhs || r < 0) return 0;
    for (int i = 0; i < s->nloc; i++)
        if (s->loc[i].slot == r && s->loc[i].name && uses_name(rhs, s->loc[i].name)) return 1;
    return 0;
}

/* `x = <value>` may compile straight into x's own register only when the value reads x
 * AT MOST as its leftmost operand and never on the right-hand side (`x = x + 1` yes,
 * `x = (x*2) + x` no). */
static int inplace_ok_for_local(bcst *s, ex *v, const char *nm) {
    if (!v || !le_safe_inplace(v)) return 0;
    (void)s;
    if (!uses_name(v, nm)) return 1;                 /* does not read the target at all */
    if (v->t == N_BINOP && v->e1 && v->e1->t == N_NAME && v->e1->name &&
        !strcmp(v->e1->name, nm))
        return !uses_name(v->e2, nm);                /* x = x <op> <rest without x> */
    return 0;
}

/* Compile a value into a fresh (or given) register. */
static int expr(bcst *s, ex *e, int dest) {
    if (!e || !s->ok) { bc_err(s); return 0; }
    s->last_t = (int)e->t;
    /* Only a node WITH a line may move the line: nodes that carry none (synthetic
     * wrappers, some expression nodes) were resetting it to 0, and every following
     * instruction then inherited whatever line was last emitted -- a whole block of
     * bitwise.lua reported line 216, so a failing assert named a line 40 away. */
    if (e->line > 0) s->last_line = e->line;
    int r = (dest >= 0) ? dest : newreg(s);
    switch (e->t) {
    case N_NIL:  emit(s, BC_LOADNIL, r, 0, 0, 0); return r;
    case N_TRUE: emit(s, BC_LOADBOOL, r, 1, 0, 0); return r;
    case N_FALSE:emit(s, BC_LOADBOOL, r, 0, 0, 0); return r;
    case N_INT: {
        /* integer literals are their own node type (N_INT), not N_NUM */
        if (e->i > -32768 && e->i < 32768) { emit(s, BC_LOADINT, r, 0, 0, (int)e->i); return r; }
        emit(s, BC_LOADK, r, 0, 0, addk(s, wb_lv_integer(e->i)));
        return r;
    }
    case N_NUM: {
        /* A FLOAT literal must stay a float: `local x = 2.0` has math.type "float",
         * and `0.0` vs `-0.0` differ in sign (`1/-0.0` is -inf). Compiling an
         * integral-looking literal to an integer immediate changed both
         * (strings.lua:326 and `1/0.0` vs `1/0`). Numbers always go through the
         * constant pool. */
        emit(s, BC_LOADK, r, 0, 0, addk(s, wb_lv_number(e->num)));
        return r;
    }

    case N_STR: emit(s, BC_LOADK, r, 0, 0, addk(s, wb_lv_strl(wb_lv_intern(s->L, e->str, e->slen), e->slen))); return r;
    case N_NAME: {
        int le = find_loce(s, e->name);
        if (le >= 0) {
            if (s->loc[le].is_cell) emit(s, BC_GETCELL, r, 0, 0, s->loc[le].slot);
            else emit(s, BC_GETLOCAL, r, s->loc[le].slot, 0, 0);
            return r;
        }
        if (e->i >= 0) {                          /* a local of an enclosing function */
            int u = resolve_upval(s, e->name);
            if (u < 0) { bc_err(s); return r; }
            emit(s, BC_GETUPVAL, r, 0, 0, u);
            return r;
        }
        {
            s->p->has_env = 1;
            int at = emit(s, BC_GETGLOBAL, r, 0, 0,
                          addk(s, wb_lv_strl(wb_lv_intern(s->L, e->name, strlen(e->name)), strlen(e->name))));
            set_ic(s, at);
        }
        return r;
    }
    case N_PAREN: return expr(s, e->e1, r);
    case N_VARARG: {
        if (!s->p->isvararg) { bc_err(s); return r; }
        emit(s, BC_VARARG, r, 0, 0, 0);     /* single value: the first one */
        return r;
    }
    case N_FUNC: {
        int idx = addkid(s, e);
        if (!s->ok) return r;
        emit(s, BC_CLOSURE, r, 0, 0, idx);
        return r;
    }
    case N_INDEX: {
        int t0i = s->nextreg;
        int tobj = expr(s, e->e1, -1);
        int kk = (e->e2 && e->e2->t == N_STR)
               ? addk(s, wb_lv_strl(wb_lv_intern(s->L, e->e2->str, e->e2->slen), e->e2->slen))
               : -1;
        int k = (kk >= 0) ? 0 : expr(s, e->e2, -1);
        if (kk >= 0) set_ic(s, emit(s, BC_GETFIELDK, r, tobj, 0, kk));
        else         emit(s, BC_GETFIELD, r, tobj, k, 0);
        s->nextreg = t0i + (dest >= 0 ? 0 : 1);
        return r;
    }
    case N_AND: case N_OR: {
        /* short circuit: the value stays in r, the right side overwrites it only
         * when it must be evaluated */
        int a = (dest >= 0) ? dest : r;
        expr(s, e->e1, a);
        int j = emit(s, e->t == N_AND ? BC_JMPIFNOT : BC_JMPIF, a, 0, 0, 0);
        expr(s, e->e2, a);
        patch_here(s, j);
        return a;
    }
    case N_TABLE: {
        /* {v1, v2, k=v, ...}: positional items are numbered 1,2,3,... in the
         * order they appear, keyed fields never shift them (the rule the AST
         * evaluator documents at N_TABLE).  Create the table with that many
         * array slots so holes stay in the array (see L_NEWTABLE). */
        int trailing_expand = 0;
        if (e->nlist > 0 && !e->keys[e->nlist - 1] && s->p->isvararg &&
            (e->list[e->nlist - 1]->t == N_CALL || e->list[e->nlist - 1]->t == N_METHOD ||
             e->list[e->nlist - 1]->t == N_VARARG))
            trailing_expand = 1;
        int arrn = 0;
        for (int i = 0; i < e->nlist; i++) {
            if (e->keys[i]) continue;
            if (trailing_expand && i == e->nlist - 1) continue;
            arrn++;
        }
        emit(s, BC_NEWTABLE, r, arrn, 0, 0);
        int64_t pos = 0;
        int tbl_end = 0;
        for (int i = 0; i < e->nlist; i++) {
            /* `{n = select('#', ...), ...}`: a vararg item inside a constructor is
             * not compiled yet -- refusing keeps it on the AST instead of
             * silently dropping the values (vararg.lua:7). */
            if (e->list[i] && e->list[i]->t == N_VARARG) {
                /* `{...}`: VARARGS copies the varargs into a register block and
                 * publishes the count; SETLIST appends that many from pos+1. */
                if (!e->keys[i] && i == e->nlist - 1 && s->p->isvararg) {
                    int src = newreg(s);
                    int t0c = s->nextreg;
                    s->nextreg = src;
                    emit(s, BC_VARARGS, src, 0, 0, 0);
                    emit(s, BC_SETLIST, r, src, 0, (int)pos + 1);
                    s->nextreg = t0c;
                    tbl_end = 1;
                    break;
                }
                bc_err(s); return r;
            }
            if (!e->keys[i] && i == e->nlist - 1 && e->list[i] &&
                (e->list[i]->t == N_CALL || e->list[i]->t == N_METHOD)) {
                /* the LAST positional item expands (`{unpack(a)}`, `{f()}`):
                 * call with all results, then append them from index pos+1. */
                ex *c2 = e->list[i];
                if (c2->t == N_METHOD) { bc_err(s); return r; }
                int src = newreg(s);
                int t0c = s->nextreg;
                s->nextreg = src + 1;
                expr(s, c2->e1, src);
                int na = 0;
                ex *lastarg_ = (c2->nlist > 0) ? c2->list[c2->nlist - 1] : NULL;
                int expands_ = (lastarg_ && (lastarg_->t == N_CALL || lastarg_->t == N_METHOD || lastarg_->t == N_VARARG));
                if (expands_) {
                    int expand = 0;
                    na = compile_args_at(s, c2, src + 1, &expand);
                    if (na < 0 || !s->ok) return r;
                    if (expand == 2) { emit(s, BC_VARARGS, src + 1 + na, 0, 0, 0);
                                       emit(s, BC_CALLVAR, src, na, 7, 0); }
                    else if (expand == 1) emit(s, BC_CALLVAR, src, na, 2, 0);
                    else emit(s, BC_CALLALL, src, na, 0, 0);
                } else {
                    for (int j = 0; j < c2->nlist; j++) {
                        if (c2->list[j] && c2->list[j]->t == N_VARARG) { bc_err(s); return r; }
                        int ar = newreg(s); expr(s, c2->list[j], ar);
                        single_result(s);   /* a non-final item is ONE value: `{f(), g()}` */
                        na++;
                    }
                    emit(s, BC_CALLALL, src, na, 0, 0);
                }
                emit(s, BC_SETLIST, r, src, 0, (int)pos + 1);
                s->nextreg = t0c;
                tbl_end = 1;
                break;
            }
            if (!e->keys[i]) {
                pos++;
                int vr = expr(s, e->list[i], -1);
                emit(s, BC_SETFIELDK, vr, r, 0, addk(s, wb_lv_integer(pos)));
                s->nextreg = vr;
            } else {
                if (e->keys[i]->t == N_STR) {
                    int vr = expr(s, e->list[i], -1);
                    emit(s, BC_SETFIELDK, vr, r, 0,
                         addk(s, wb_lv_strl(wb_lv_intern(s->L, e->keys[i]->str, e->keys[i]->slen), e->keys[i]->slen)));
                    s->nextreg = vr;
                } else {
                    int kr = expr(s, e->keys[i], -1);
                    int vr = expr(s, e->list[i], -1);
                    emit(s, BC_SETFIELD, vr, r, kr, 0);
                    s->nextreg = (kr < vr) ? kr : vr;
                }
            }
        }
        return r;
    }
    case N_METHOD: {
        /* o:m(args) == o.m(o, args). The parser gives us N_INDEX(obj, "m") as
         * e1 -- not a name -- with the arguments in list[]. The method goes in r,
         * `self` in r+1, and the arguments after it: one contiguous argument
         * vector for BC_CALL. */
        ex *idx = e->e1;
        if (!idx || idx->t != N_INDEX) { bc_err(s); return r; }
        int t0 = s->nextreg;
        int base = r;
        /* the argument vector must be CONTIGUOUS: fn at base, self at base+1,
         * arguments from base+2. The object therefore lives above the argument
         * vector (base+2 is reserved for it while it is computed) -- putting it
         * between fn and the arguments fed `self` twice and made the callee read
         * the table as its first argument. */
        s->nextreg = base + 3;
        int obj = expr(s, idx->e1, base + 2);
        s->nextreg = base + 3;
        if (idx->e2 && idx->e2->t == N_STR)
            emit(s, BC_GETFIELDK, base, obj, 0,
                 addk(s, wb_lv_strl(wb_lv_intern(s->L, idx->e2->str, idx->e2->slen), idx->e2->slen)));
        else {
            int kr = expr(s, idx->e2, -1);
            emit(s, BC_GETFIELD, base, obj, kr, 0);
        }
        emit(s, BC_MOVE, base + 1, obj, 0, 0);
        /* self is captured, so the object's register is free: the arguments
         * start at base+2 and stay contiguous with fn/self */
        s->nextreg = base + 2;
        int nargs = 1;                                  /* self */
        for (int i = 0; i < e->nlist; i++) {
            int ar = newreg(s);
            expr(s, e->list[i], ar);
            nargs++;
        }
        emit_call(s, BC_CALL, base, nargs, 0, 0, e->e1,
                  (e->e2 && e->e2->t == N_STR) ? e->e2->str : NULL);
        s->nextreg = t0;
        return r;
    }
    case N_CALL: {
        /* callee in r, arguments in r+1.. */
        int base = r;
        int t0 = s->nextreg;
        int tail = 0;
        s->nextreg = base + 1;
        expr(s, e->e1, base);
        if (!s->ok) return r;
        int nargs = compile_args(s, e, base, &tail);
        if (!s->ok) return r;
        if (tail == 2) {
            emit(s, BC_VARARGS, base + 1 + nargs, 0, 0, 0);
            emit_call(s, BC_CALLVAR, base, nargs, 0, 0, e->e1, NULL);
        } else if (tail == 1) {
            emit_call(s, BC_CALLVAR, base, nargs, 1, 0, e->e1, NULL);
        } else
            emit_call(s, BC_CALL, base, nargs, 0, 0, e->e1, NULL);
        s->nextreg = t0;
        return r;
    }
    case N_BINOP: {
        /* Operands are read IN PLACE when they are plain locals: a local IS a
         * register, so `s = s + i` becomes one ADD rather than GETLOCAL/GETLOCAL/
         * ADD/SETLOCAL. The opcode histogram showed GETLOCAL at 33% of all
         * executed instructions before this.
         *
         * TEMP DISCIPLINE: the operand registers can be LOCAL slots (small
         * indices), so the register high-water mark must be saved before and
         * restored after -- collapsing it to min(a,b) once recycled a local slot
         * as a temporary and overwrote the loop counter into an infinite loop. */
        int t0 = s->nextreg;
        if (dest >= 0 && dest >= t0) { bc_err(s); return 0; }
        /* LEFT operand into the destination register when that is safe: it is what
         * PUC does, so a temporary lands in the slot a debug.getlocal index names
         * (db.lua:411) and `x = a + b` needs one temp instead of two.
         * CONCAT is EXCLUDED on purpose: BC_CONCAT takes a RANGE of registers (B..C),
         * so its operands must be contiguous and must not include the destination.
         * With this branch it concatenated the wrong registers and `"'"..token.."'"`
         * produced `'''` for every token (errors.lua:40). */
        if (e->op != T_CONCAT && le_safe_inplace(e->e1) &&
            !dest_alias_risk(s, r, e->e2) &&
            !(e->e1 && e->e1->t == N_NAME && find_local(s, e->e1->name) >= 0)) {
            int la = expr(s, e->e1, r);
            int lb = (e->e2 && e->e2->t == N_NAME && find_local(s, e->e2->name) >= 0)
                   ? find_local(s, e->e2->name) : expr(s, e->e2, -1);
            int op2 = 0;
            switch (e->op) {
            case '+': op2 = BC_ADD; break;  case '-': op2 = BC_SUB; break;
            case '*': op2 = BC_MUL; break;  case '/': op2 = BC_DIV; break;
            case '%': op2 = BC_MOD; break;  case '^': op2 = BC_POW; break;
            case T_IDIV: op2 = BC_IDIV; break;
            case '&': op2 = BC_BAND; break; case '|': op2 = BC_BOR; break;
            case '~': op2 = BC_BXOR; break; case T_SHL: op2 = BC_SHL; break;
            case T_SHR: op2 = BC_SHR; break;
            case T_EQ: op2 = BC_EQ; break;   case T_NE: op2 = BC_NE; break;
            case '<': op2 = BC_LT; break;    case '>': op2 = BC_GT; break;
            case T_LE: op2 = BC_LE; break;   case T_GE: op2 = BC_GE; break;
            default: break;
            }
            if (op2) {
                emit(s, op2, r, la, lb, 0);
                s->nextreg = t0 + (dest >= 0 ? 0 : 1);
                return r;
            }
        }
        int a = (e->e1 && e->e1->t == N_NAME && find_local(s, e->e1->name) >= 0)
              ? find_local(s, e->e1->name) : expr(s, e->e1, -1);
        int b = (e->e2 && e->e2->t == N_NAME && find_local(s, e->e2->name) >= 0)
              ? find_local(s, e->e2->name) : expr(s, e->e2, -1);
        int op = 0;
        switch (e->op) {
        case '+': op = BC_ADD; break;
        case '-': op = BC_SUB; break;
        case '*': op = BC_MUL; break;
        case '/': op = BC_DIV; break;
        case '%': op = BC_MOD; break;
        case '^': op = BC_POW; break;
        case T_IDIV: op = BC_IDIV; break;
        case '&': op = BC_BAND; break;
        case '|': op = BC_BOR; break;
        case '~': op = BC_BXOR; break;
        case T_SHL: op = BC_SHL; break;
        case T_SHR: op = BC_SHR; break;
        case T_CONCAT: op = BC_CONCAT; break;
        case T_EQ: op = BC_EQ; break;
        case T_NE: op = BC_NE; break;
        case '<': op = BC_LT; break;
        case '>': op = BC_GT; break;
        case T_LE: op = BC_LE; break;
        case T_GE: op = BC_GE; break;
        default: bc_err(s); return r;
        }
        if ((e->op == '+' || e->op == '-') && e->e2 && e->e2->t == N_INT &&
            e->e2->i >= -128 && e->e2->i <= 127) {
            /* `i = i + 1` is one ADDI instead of LOADINT+ADD: the constant's
             * register, the load and the dispatch all disappear from every loop. */
            emit(s, e->op == '+' ? BC_ADDI : BC_SUBI, r, a, (int)(e->e2->i & 0xFF), 0);
            s->nextreg = t0 + (dest >= 0 ? 0 : 1);
            return r;
        }
        emit(s, op, r, a, b, 0);
        s->nextreg = t0 + (dest >= 0 ? 0 : 1);
        return r;
    }
    case N_UNARY: {
        int a = expr(s, e->e1, -1);
        if (e->op == '-') emit(s, BC_UNM, r, a, 0, 0);
        else if (e->op == T_NOT) emit(s, BC_NOT, r, a, 0, 0);
        else if (e->op == '#') emit(s, BC_LEN, r, a, 0, 0);
        else if (e->op == '~') {
            /* `~x` has no opcode of its own yet; a CONSTANT folds exactly, and
             * anything else is refused rather than compiled as `x ~ -1` (which
             * would call __bxor where Lua calls __bnot). bitwise.lua:10 is `~0`. */
            if (e->e1 && e->e1->t == N_INT) {
                int64_t v = ~e->e1->i;
                if (v > -32768 && v < 32768) emit(s, BC_LOADINT, r, 0, 0, (int)v);
                else emit(s, BC_LOADK, r, 0, 0, addk(s, wb_lv_integer(v)));
                s->nextreg = a;
                return r;
            }
            emit(s, BC_BNOT, r, a, 0, 0);
            s->nextreg = a;
            return r;
        }
        else { bc_err(s); return r; }
        s->nextreg = a;
        return r;
    }
    default: bc_err(s); return r;
    }
}

static void stmt(bcst *s, ex *e);

/* An expression that can produce more than one value. Where extra values matter
 * -- `local a, b = f()` and `return f()` -- the compiler must REFUSE rather than
 * keep the first one: gengc.lua's `local _, f = coroutine.resume(co)` was
 * silently given nil for `f` and failed at the next call. */
static int is_multival(ex *e) {
    return e && (e->t == N_CALL || e->t == N_METHOD || e->t == N_VARARG);
}

/* Collect every N_NAME inside the nested functions of `body` (recursively): a
 * local with one of these names has to live in a cell so a child can capture it.
 * Name-based and therefore conservative -- shadowing may box a local no closure
 * reaches, which costs a copy and is never wrong. Only fields that really are
 * expression pointers are walked: a blind e1/e2/e3 descent segfaulted with
 * 0xC0000005 because N_LOCAL leaves them unset. */
/* Does `e` mention the name `nm` ANYWHERE, including inside nested function bodies
 * (a closure in the body can capture the loop variable)? Used to skip the MOVE that
 * materialises a for-loop's control variable when the body never reads it. */
static int uses_name(ex *e, const char *nm) {
    if (!e || !nm) return 0;
    if (e->t == N_NAME) return e->name && strcmp(e->name, nm) == 0;
    switch (e->t) {
    case N_FUNC: case N_LOCALFUNC: return uses_name(e->e1, nm);
    case N_FUNCSTAT: return uses_name(e->e2, nm);
    case N_BLOCK:
        for (int i = 0; i < e->nlist; i++) if (uses_name(e->list[i], nm)) return 1;
        return 0;
    case N_LOCAL: {
        int nv = (int)(intptr_t)e->e4;
        ex **vals = (ex **)e->keys;
        for (int i = 0; i < nv && vals; i++) if (uses_name(vals[i], nm)) return 1;
        return 0;
    }
    case N_ASSIGN: {
        int nv = (int)(intptr_t)e->e4;
        ex **vals = (ex **)e->keys;
        for (int i = 0; i < e->nlist && e->list; i++) if (uses_name(e->list[i], nm)) return 1;
        for (int i = 0; i < nv && vals; i++) if (uses_name(vals[i], nm)) return 1;
        return 0;
    }
    case N_BINOP: case N_INDEX: case N_AND: case N_OR:
        return uses_name(e->e1, nm) || uses_name(e->e2, nm);
    case N_UNARY: case N_PAREN: case N_DO: return uses_name(e->e1, nm);
    case N_CALL: case N_METHOD:
        if (uses_name(e->e1, nm)) return 1;
        for (int i = 0; i < e->nlist; i++) if (uses_name(e->list[i], nm)) return 1;
        return 0;
    case N_TABLE:
        for (int i = 0; i < e->nlist; i++) {
            if (e->keys && e->keys[i] && uses_name(e->keys[i], nm)) return 1;
            if (uses_name(e->list[i], nm)) return 1;
        }
        return 0;
    case N_IF: return uses_name(e->e1, nm) || uses_name(e->e2, nm) || uses_name(e->e3, nm);
    case N_WHILE: case N_REPEAT: return uses_name(e->e1, nm) || uses_name(e->e2, nm);
    case N_FORNUM:
        return uses_name(e->e1, nm) || uses_name(e->e2, nm) || uses_name(e->e3, nm) ||
               uses_name(e->e4, nm);
    case N_FORIN: return uses_name(e->e1, nm) || uses_name(e->e2, nm);
    case N_RETURN:
        for (int i = 0; i < e->nlist; i++) if (uses_name(e->list[i], nm)) return 1;
        return 0;
    default: return 0;
    }
}

static void collect_nested(ex *e, bcst *s, int inside_fn) {
    if (!e) return;
    if (inside_fn && e->t == N_NAME && e->name) {
        if (s->nnested < 4096) {
            int seen = 0;
            for (int i = 0; i < s->nnested; i++)
                if (s->nested[i] == e->name) { seen = 1; break; }
            if (!seen) s->nested[s->nnested++] = e->name;
        }
        return;
    }
    switch (e->t) {
    case N_FUNC:      collect_nested(e->e1, s, 1); return;
    case N_LOCALFUNC: collect_nested(e->e1, s, 1); return;
    case N_FUNCSTAT:  collect_nested(e->e2, s, 1); return;
    case N_BLOCK:
        for (int i = 0; i < e->nlist; i++) collect_nested(e->list[i], s, inside_fn);
        return;
    case N_LOCAL: {
        /* names are in names[], values in keys[] -- list[] is NOT set for a
         * local, and walking it segfaulted */
        int nv = (int)(intptr_t)e->e4;
        ex **vals = (ex **)e->keys;
        for (int i = 0; i < nv && vals; i++) collect_nested(vals[i], s, inside_fn);
        return;
    }
    case N_ASSIGN: {
        int nv = (int)(intptr_t)e->e4;
        ex **vals = (ex **)e->keys;
        for (int i = 0; i < e->nlist && e->list; i++) collect_nested(e->list[i], s, inside_fn);
        for (int i = 0; i < nv && vals; i++) collect_nested(vals[i], s, inside_fn);
        return;
    }
    case N_BINOP: case N_INDEX: case N_AND: case N_OR:
        collect_nested(e->e1, s, inside_fn); collect_nested(e->e2, s, inside_fn); return;
    case N_UNARY: case N_PAREN: case N_DO:
        collect_nested(e->e1, s, inside_fn); return;
    case N_CALL: case N_METHOD:
        collect_nested(e->e1, s, inside_fn);
        for (int i = 0; i < e->nlist; i++) collect_nested(e->list[i], s, inside_fn);
        return;
    case N_TABLE:
        for (int i = 0; i < e->nlist; i++) {
            if (e->keys && e->keys[i]) collect_nested(e->keys[i], s, inside_fn);
            collect_nested(e->list[i], s, inside_fn);
        }
        return;
    case N_IF:
        collect_nested(e->e1, s, inside_fn);
        collect_nested(e->e2, s, inside_fn);
        collect_nested(e->e3, s, inside_fn);
        return;
    case N_WHILE:
        collect_nested(e->e1, s, inside_fn); collect_nested(e->e2, s, inside_fn); return;
    case N_REPEAT:
        collect_nested(e->e1, s, inside_fn); collect_nested(e->e2, s, inside_fn); return;
    case N_FORNUM:
        collect_nested(e->e1, s, inside_fn); collect_nested(e->e2, s, inside_fn);
        collect_nested(e->e3, s, inside_fn); collect_nested(e->e4, s, inside_fn); return;
    case N_FORIN:
        collect_nested(e->e1, s, inside_fn); collect_nested(e->e2, s, inside_fn); return;
    case N_RETURN:
        for (int i = 0; i < e->nlist; i++) collect_nested(e->list[i], s, inside_fn);
        return;
    default:
        return;                        /* leaves and unknowns: nothing to walk */
    }
}

/* Add a nested proto. The child compiler starts with an EMPTY local scope, so a
 * name that is a local of the enclosing function has a decl id but no slot here
 * -- which is exactly how an upvalue is detected and refused (upvalues need
 * cells, docs/plan-variable-cells.md). */
static int addkid(bcst *s, ex *fnnode) {
    bc_proto *p = s->p;
    if (p->nkids >= p->ckids) {
        int nc = p->ckids ? p->ckids * 2 : 8;
        bc_proto **nn = (bc_proto **)wb_lv_arena_alloc(s->L, (size_t)nc * sizeof(bc_proto *));
        if (!nn) { bc_err(s); return 0; }
        if (p->nkids) memcpy(nn, p->kids, (size_t)p->nkids * sizeof(bc_proto *));
        p->kids = nn; p->ckids = nc;
    }
    bc_proto *kid = (bc_proto *)wb_lv_arena_alloc(s->L, sizeof(*kid));
    if (!kid) { bc_err(s); return 0; }
    memset(kid, 0, sizeof(*kid));
    kid->name = (char *)(fnnode->name ? fnnode->name : "?");
    kid->src = p->src;
    kid->defline = fnnode->line;
    kid->endline = fnnode->endline;
    kid->body = fnnode->e1;
    bcst cs;
    memset(&cs, 0, sizeof cs);
    cs.L = s->L; cs.p = kid; cs.ok = 1;
    cs.parent = s;
    cs.depth = s->depth + 1;
    kid->nrname = 256;
    kid->rname = (const char **)wb_lv_arena_alloc(s->L, 256 * sizeof(char *));
    if (kid->rname) memset(kid->rname, 0, 256 * sizeof(char *));
    cs.nested = (const char **)wb_lv_arena_alloc(s->L, 4096 * sizeof(char *));
    collect_nested(fnnode->e1, &cs, 0);
    kid->nparams = fnnode->nlist;
    kid->isvararg = (fnnode->op & 1) ? 1 : 0;   /* parser marks `...` in op bit 0 */
    for (int i = 0; i < fnnode->nlist; i++) {
        int slot = newreg(&cs);
        declare(&cs, fnnode->names[i], slot);
    }
    block(&cs, fnnode->e1);
    emit(&cs, BC_RETURN, 255, 0, 0, 0);
    kid->maxregs = cs.maxreg + 8;
    kid->ncells = cs.ncells;
    kid->nup = cs.nups;
    if (cs.nups > 0) {
        kid->upname = (const char **)wb_lv_arena_alloc(s->L, (size_t)cs.nups * sizeof(char *));
        if (kid->upname) for (int u = 0; u < cs.nups; u++) kid->upname[u] = cs.upn[u];
        kid->updesc = (int *)wb_lv_arena_alloc(s->L, (size_t)cs.nups * 2 * sizeof(int));
        if (kid->updesc) memcpy(kid->updesc, cs.ups, (size_t)cs.nups * 2 * sizeof(int));
        else kid->nup = 0;
    }
    if (!cs.ok) bc_err(s);
    int idx = p->nkids;
    p->kids[p->nkids++] = kid;
    if (idx > 32767) bc_err(s);
    return idx;
}

/* Loops: `break` jumps are collected and patched at the loop's end, so a break
 * inside an if-block closes correctly. Each nested loop saves the count. */
static void add_brk(bcst *s, int at) {
    if (s->nbrk >= 32) { bc_err(s); return; }
    s->brk[s->nbrk++] = at;
}
static void patch_brks(bcst *s, int from) {
    for (int i = from; i < s->nbrk; i++) patch_here(s, s->brk[i]);
    s->nbrk = from;
}

/* patch a jump's bx to point at the current end of code */
static void patch_here(bcst *s, int at) {
    if (at < 0) return;
    s->p->code[at].bx = s->p->ncode - (at + 1);
}

/* `local x <close>`: the AST keeps the attribute array on the node (e->e3, the
 * same one wb_lv_eval.c reads) and registers the value in its env; a VM frame has
 * no env, so emit a registration and let the frame's slot list do it. */
static void reg_close_at(bcst *s, ex *node, int i, int slot) {
    int *attrs = (int *)(intptr_t)node->e3;
    if (!attrs || !(attrs[i] & 2)) return;
    s->tbc_n++;
    emit(s, BC_REGCLOSE, slot, 0, 0, 0);
}

static void block(bcst *s, ex *b) {
    if (!b || !s->ok) return;
    int save_nloc = s->nloc, save_reg = s->nextreg, save_tbc = s->tbc_n;
    if (b->t == N_BLOCK) {
        for (int i = 0; i < b->nlist; i++) stmt(s, b->list[i]);
    } else stmt(s, b);
    s->nloc = save_nloc;
    s->nextreg = save_reg;
    /* the block's to-be-closed variables end with the block: close every slot at
     * or above the register the block started at */
    if (s->tbc_n > save_tbc) emit(s, BC_CLOSE, save_reg, 0, 0, 0);
    s->tbc_n = save_tbc;
    /* Clear the registers this block used. A VM frame publishes its WHOLE register
     * window to the collector (`L->nvmroots`), so a temporary written in a block
     * stayed marked after the block ended and no weak table could ever drop it:
     * measured with WUA_VM=1, `do local t = {} w[1] = t end; collectgarbage()`
     * left `w[1]` alive while the AST path cleared it. Everything at or above the
     * block's own base register is dead once its statements are done. */
    /* Same test as stmt(): a block whose statements only computed numbers has nothing the
     * collector could free above its base, and this clear sat in the body of every loop. */
    if (save_reg > 0 && s->garb_n != s->garb_seen) emit(s, BC_SETTOP, save_reg, 0, 0, 0);
}

/* Compile `e` into consecutive registers base..base+nres-1, letting a call expand
 * into several values (Lua's "last expression expands" rule). Used by generic
 * for (ipairs(t) supplies f, s, ctl) and by `local a, b = f()`. */
static void expr_multi(bcst *s, ex *e, int base, int nres) {
    if (!e || !s->ok) return;
    if (e->t == N_VARARG) {
        /* `local a, b = ...`: BC_VARARG loads vararg[i] (nil past the end), so nres
         * instructions give Lua's "fill with nil" semantics exactly. */
        if (!s->p->isvararg) { bc_err(s); return; }
        for (int i = 0; i < nres; i++) emit(s, BC_VARARG, base + i, i, 0, 0);
        return;
    }
    if (e->t == N_CALL) {
        int t0 = s->nextreg;
        s->nextreg = base + 1;
        expr(s, e->e1, base);
        int nargs = 0, tail = 0;
        for (int i = 0; i < e->nlist; i++) {
            ex *a = e->list[i];
            if (a && a->t == N_VARARG) {
                if (!s->p->isvararg || i != e->nlist - 1) { bc_err(s); return; }
                tail = 1;
                continue;
            }
            if (a && i == e->nlist - 1 && a->t == N_METHOD) { bc_err(s); return; }
            int ar = newreg(s); expr(s, a, ar); nargs++;
        }
        if (!s->ok) return;
        if (tail == 1) {
            emit(s, BC_VARARGS, base + 1 + nargs, 0, 0, 0);   /* copy the varargs after the fixed args */
            emit(s, BC_CALLVAR, base, nargs, 3, nres);
        }
        else if (e->nlist > 0 && e->list[e->nlist - 1] &&
                 (e->list[e->nlist - 1]->t == N_CALL || e->list[e->nlist - 1]->t == N_METHOD)) {
            /* The LAST argument EXPANDS (`ret2(f())`): c=1 takes the argument list from the
             * previous expansion (last_n) and bx=nres keeps exactly nres results. Without it
             * the callee saw ONE argument -- `local p,q = ret2(f())` gave 1,nil (calls.lua:277). */
            int exp3 = 0;
            nargs = compile_args_at(s, e, base + 1, &exp3);
            if (nargs < 0 || !s->ok) return;
            if (exp3 == 2) { emit(s, BC_VARARGS, base + 1 + nargs, 0, 0, 0);
                             emit(s, BC_CALLVAR, base, nargs, 3, nres); }
            else emit(s, BC_CALLVAR, base, nargs, 1, nres);
        }
        else           emit(s, BC_CALL, base, nargs, nres, 0);
        s->nextreg = t0;
        return;
    }
    if (e->t == N_METHOD) {
        /* `local a, b, c = o:m()` -- a METHOD call in a multi-result position. Falling through
         * to expr() gave ONE result and nils for the rest, so `local x, y = s:find(p)` returned
         * 1, nil while the reference returned 1, 20001. Plain calls were handled above; method
         * calls were simply missing from this list. The layout mirrors N_METHOD in expr():
         * fn at base, self at base+1, arguments from base+2, and the object above them while it
         * is being computed. */
        ex *idx = e->e1;
        if (!idx || idx->t != N_INDEX) { bc_err(s); return; }
        int t0 = s->nextreg;
        s->nextreg = base + 3;
        int obj = expr(s, idx->e1, base + 2);
        s->nextreg = base + 3;
        if (idx->e2 && idx->e2->t == N_STR)
            emit(s, BC_GETFIELDK, base, obj, 0,
                 addk(s, wb_lv_strl(wb_lv_intern(s->L, idx->e2->str, idx->e2->slen), idx->e2->slen)));
        else {
            int kr = expr(s, idx->e2, -1);
            emit(s, BC_GETFIELD, base, obj, kr, 0);
        }
        emit(s, BC_MOVE, base + 1, obj, 0, 0);
        s->nextreg = base + 2;
        int nargs = 1;                                  /* self */
        for (int i = 0; i < e->nlist; i++) {
            ex *a = e->list[i];
            /* An expanding last argument needs the CALLVAR path; leave that to the AST rather
             * than compile it wrongly. */
            if (i == e->nlist - 1 && a && (a->t == N_CALL || a->t == N_METHOD || a->t == N_VARARG)) {
                bc_err(s);
                return;
            }
            int ar = newreg(s);
            expr(s, a, ar);
            nargs++;
        }
        emit_call(s, BC_CALL, base, nargs, nres, 0, e->e1,
                  (e->e2 && e->e2->t == N_STR) ? e->e2->str : NULL);
        s->nextreg = t0;
        return;
    }
    expr(s, e, base);
    for (int i = 1; i < nres; i++) emit(s, BC_LOADNIL, base + i, 0, 0, 0);
}

/* `_ENV = setmetatable({}, {__index=_G})` rebinds the chunk's environment: every later
 * global access must go through the NEW table (events.lua:10 makes `X = X+10` give 30
 * while _G.X stays 20). The VM resolves globals against one table, so a statement that
 * rebinds or declares _ENV refuses the proto, and the chunk runs on the evaluator,
 * which does consult the binding. */
static int stmt_touches_env(ex *e) {
    if (!e) return 0;
    if (e->t == N_ASSIGN && e->list)
        for (int i = 0; i < e->nlist; i++) {
            ex *t = e->list[i];
            if (t && t->t == N_NAME && t->name && !strcmp(t->name, "_ENV")) return 1;
        }
    if ((e->t == N_LOCAL || e->t == N_LOCALFUNC) && e->names)
        for (int i = 0; i < e->nlist; i++)
            if (e->names[i] && !strcmp(e->names[i], "_ENV")) return 1;
    return 0;
}

static void stmt_do(bcst *s, ex *e);

/* Every statement leaves its temporaries in the registers above `nextreg`, and a VM
 * frame publishes its whole register window to the collector, so those temporaries
 * stayed marked: `w[1] = coroutine.wrap(...)` kept the wrap alive forever under
 * WUA_VM=1 and no weak table could drop it. Clearing the window after each
 * statement is exact -- nothing above `nextreg` is live between statements. */
static void stmt(bcst *s, ex *e) {
    if (!e || !s->ok) return;
    s->stmt_garb = 0;
    stmt_do(s, e);
    /* Only a statement that could have PUT a collectable value above nextreg needs the
     * window cleared: a call, a table/closure/string/concat creation, a store into a
     * table, an upvalue write. `x = x + 1` allocates nothing, and its temporary number is
     * not something the collector can free, so the dispatch it used to cost was pure
     * overhead -- SETTOP was 12.9% of every instruction executed on tests/bench_ops.lua
     * (WUA_BCPROF=1). The invariant the clear protects is unchanged: at the start of a
     * statement nothing above nextreg is live. */
    if (s->ok && s->nextreg > 0 && s->stmt_garb && s->dirty > s->nextreg && s->garb_n != s->garb_seen) {
        int hi = s->dirty > s->nextreg ? s->dirty : s->nextreg;
        emit(s, BC_SETTOP, s->nextreg, hi, 0, 0);
        s->dirty = s->nextreg;
    }
}

static void stmt_do(bcst *s, ex *e) {
    if (!e || !s->ok) return;
    if (stmt_touches_env(e)) { bc_err(s); return; }
    s->last_t = (int)e->t;
    if (e->line > 0) s->last_line = e->line;
    switch (e->t) {
    case N_BLOCK: block(s, e); return;
    case N_DO: block(s, e->e1 ? e->e1 : e); return;
    case N_LOCAL: {
        int nvals = (int)(intptr_t)e->e4;
        ex **vals = (ex **)e->keys;
        /* registers are assigned in declaration order; the last initialiser
         * expanding to several values is not supported yet */
        if (nvals > e->nlist) { bc_err(s); return; }
        for (int i = 0; i < e->nlist; i++) {
            int slot = newreg(s);
            if (i < nvals - 1) { expr(s, vals[i], slot); declare(s, e->names[i], slot);
                                 reg_close_at(s, e, i, slot); }
            else if (i == nvals - 1) {
                /* the last initialiser expands into the remaining names */
                int rest = e->nlist - i;
                if (vals[i] && vals[i]->t == N_VARARG && rest > 1) { bc_err(s); return; }
                if (is_multival(vals[i]) && rest > 1) {
                    for (int k = 1; k < rest; k++) newreg(s);   /* reserve */
                    expr_multi(s, vals[i], slot, rest);
                    declare(s, e->names[i], slot);
                    reg_close_at(s, e, i, slot);
                    for (int k = 1; k < rest; k++) { declare(s, e->names[i + k], slot + k);
                                                     reg_close_at(s, e, i + k, slot + k); }
                    return;
                }
                expr(s, vals[i], slot);
                declare(s, e->names[i], slot);
                reg_close_at(s, e, i, slot);
            } else {
                /* `local a` with NO initialiser: the name still has to be
                 * DECLARED, or every later use of it resolves as an upvalue or a
                 * global and the whole chunk is refused (sort.lua:23). */
                emit(s, BC_LOADNIL, slot, 0, 0, 0);
                declare(s, e->names[i], slot);
                reg_close_at(s, e, i, slot);
            }
        }
        return;
    }
    case N_ASSIGN: {
        int nt = e->nlist, nv = (int)(intptr_t)e->e4;
        ex **vals = (ex **)e->keys;
        if ((s->parent || s->npreset > 0) && e->list) for (int t0i = 0; t0i < nt; t0i++) {
            ex *tx = e->list[t0i];
            if (tx && tx->t == N_NAME && tx->name && tx->i >= 0 &&
                strcmp(tx->name, "_ENV") != 0 && find_loce(s, tx->name) < 0)
                (void)resolve_upval(s, tx->name);
        }
        if (nt != nv || nt > 1) {   /* nt>1 also: `x,y = y,x` must read BOTH first */
            /* MULTIPLE ASSIGNMENT (`a, b = 1, 2`, `a, b = unpack(t)`, `a, b = f()`):
             * every value is evaluated into its own register FIRST, then the
             * targets are written -- Lua's order, and the reason `a, b = b, a`
             * swaps instead of duplicating. */
            int base = s->nextreg;
            int i = 0;
            for (; i < nv - 1; i++) { int rr = newreg(s); expr(s, vals[i], rr);
                                      single_result(s);   /* every value but the last is ONE value */ }
            if (nv > 0) {
                ex *last = vals[nv - 1];
                int rest = nt - (nv - 1);
                if (rest < 1) rest = 1;
                if (rest > 1 && is_multival(last)) {
                    for (int k = 1; k < rest; k++) newreg(s);
                    expr_multi(s, last, base + (nv - 1), rest);
                } else {
                    int rr = (nv - 1 < nt) ? newreg(s) : -1;
                    if (rr >= 0) {
                        expr(s, last, rr);
                        for (int k = nv; k < nt; k++) { int ex2 = newreg(s); emit(s, BC_LOADNIL, ex2, 0, 0, 0); }
                    }
                }
            }
            if (!s->ok) return;
            for (int k = 0; k < nt; k++) {
                int vr = base + k;
                ex *t = e->list[k];
                if (t->t == N_INDEX) {
                    int t0 = s->nextreg;
                    /* in-place object read (see the single-target path) */
                int tobj_local = (t->e1 && t->e1->t == N_NAME && find_local(s, t->e1->name) >= 0);
                int tobj = tobj_local ? find_local(s, t->e1->name) : expr(s, t->e1, -1);
                    int kk2 = (t->e2 && t->e2->t == N_STR)
                            ? addk(s, wb_lv_strl(wb_lv_intern(s->L, t->e2->str, t->e2->slen), t->e2->slen))
                            : -1;
                    int kk3 = (kk2 >= 0) ? 0 : expr(s, t->e2, -1);
                    if (kk2 >= 0) emit(s, BC_SETFIELDK, vr, tobj, 0, kk2);
                    else          emit(s, BC_SETFIELD, vr, tobj, kk3, 0);
                    s->nextreg = t0;
                    continue;
                }
                if (t->t != N_NAME) { bc_err(s); return; }
                int le = find_loce(s, t->name);
                if (le >= 0) {
                    if (s->loc[le].is_cell) emit(s, BC_SETCELL, vr, 0, 0, s->loc[le].slot);
                    else emit(s, BC_SETLOCAL, s->loc[le].slot, vr, 0, 0);
                } else if (t->i < 0)
                    emit(s, BC_SETGLOBAL, vr, 0, 0, addk(s, wb_lv_strl(wb_lv_intern(s->L, t->name, strlen(t->name)), strlen(t->name))));
                else {
                    int u = resolve_upval(s, t->name);
                    if (u < 0) { bc_err(s); return; }
                    emit(s, BC_SETUPVAL, vr, 0, 0, u);
                }
            }
            s->nextreg = base;
            return;
        }
        for (int i = 0; i < nt; i++) {
            ex *t = e->list[i];
            if (t->t == N_INDEX) {
                /* read the object IN PLACE when it is a plain local: a copy would
                 * hide its name from error messages (`(local 't')`). The register
                 * high-water mark must NOT collapse to it -- that slot holds a
                 * live local, and resetting nextreg there overwrote it (gengc:36). */
                int t0o = s->nextreg;
                int tobj_local = (t->e1 && t->e1->t == N_NAME && find_local(s, t->e1->name) >= 0);
                int tobj = tobj_local ? find_local(s, t->e1->name) : expr(s, t->e1, -1);
                int kk = (t->e2 && t->e2->t == N_STR)
                       ? addk(s, wb_lv_strl(wb_lv_intern(s->L, t->e2->str, t->e2->slen), t->e2->slen))
                       : -1;
                int k = (kk >= 0) ? 0 : expr(s, t->e2, -1);
                int vr = expr(s, vals[i], -1);
                if (kk >= 0) emit(s, BC_SETFIELDK, vr, tobj, 0, kk);
                else         emit(s, BC_SETFIELD, vr, tobj, k, 0);
                s->nextreg = tobj_local ? t0o : tobj;
                continue;
            }
            if (t->t != N_NAME) { bc_err(s); return; }
            int le = find_loce(s, t->name);
            /* `s = s + i` compiles STRAIGHT INTO the local's register: one ADD instead
             * of MOVE+ADD+SETLOCAL. Only for values that write their destination at the
             * very end (arithmetic, unary, constants, name reads) -- a call or a table
             * constructor needs a temp because its arguments occupy the registers above
             * the destination. */
            if (le >= 0 && !s->loc[le].is_cell && inplace_ok_for_local(s, vals[i], t->name)) {
                int t0i = s->nextreg;
                int slot = s->loc[le].slot;
                if (expr(s, vals[i], slot) >= 0) { s->nextreg = t0i; continue; }
            }
            int rr = expr(s, vals[i], -1);
            if (le >= 0) {
                if (s->loc[le].is_cell) emit(s, BC_SETCELL, rr, 0, 0, s->loc[le].slot);
                else emit(s, BC_SETLOCAL, s->loc[le].slot, rr, 0, 0);
            } else if (t->i < 0)
                emit(s, BC_SETGLOBAL, rr, 0, 0, addk(s, wb_lv_strl(wb_lv_intern(s->L, t->name, strlen(t->name)), strlen(t->name))));
            else {
                int u = resolve_upval(s, t->name);
                if (u < 0) { bc_err(s); return; }
                emit(s, BC_SETUPVAL, rr, 0, 0, u);
            }
            s->nextreg = rr;
        }
        return;
    }
    case N_FORNUM: {
        /* R[A]=init R[A+1]=limit R[A+2]=step ; body ; FORLOOP back */
        int nb0 = s->nbrk;
        int save_nloc = s->nloc, save_reg = s->nextreg;
        int a = newreg(s);
        newreg(s); newreg(s);                        /* limit, step */
        /* The VISIBLE loop variable is a register of its own (a+3): FORLOOP owns
         * a..a+2, so a body assignment to the variable must not disturb the
         * counter -- `for i=1,3 do n=n+i i=i*10 end` adds 1,2,3 and still ends. */
        int var = newreg(s);
        expr(s, e->e1, a);
        expr(s, e->e2, a + 1);
        if (e->e3) expr(s, e->e3, a + 2);
        else emit(s, BC_LOADINT, a + 2, 0, 0, 1);
        int prep = emit(s, BC_FORPREP, a, 0, 0, 0);
        int body_start = s->p->ncode;
        /* Declared INSIDE the body: a captured control variable gets a box per
         * iteration (Lua's per-iteration upvalue), filled from the counter. */
        if (name_is_nested(s, e->names[0])) declare(s, e->names[0], a);
        else if (uses_name(e->e4, e->names[0])) {
            /* FORLOOP writes the VISIBLE variable (a+3 = `var`) on every iteration, the
             * way PUC's OP_FORLOOP does, so the body needs no per-iteration MOVE. That
             * MOVE was a third of the instructions in `for i=1,N do s=s+i end`. */
            declare(s, e->names[0], var);
        } else {
            /* the body never reads the control variable: skip the per-iteration
             * copy. `for i=1,N do end` was MOVE + SETTOP + FORLOOP per iteration. */
            declare(s, e->names[0], var);
        }
        block(s, e->e4);
        /* The back edge carries the `for` statement's line, so a line hook sees the
         * loop line once per iteration again (the body's own line was the last one
         * reported, so without this the VM fired no event on the back edge: a hook
         * trace read 3 4 5 where PUC says 3 4 4 4 5). */
        s->last_line = e->line;
        int loop = emit(s, BC_FORLOOP, a, 0, 0, 0);
        /* FORLOOP jumps BACK to the body while the loop continues */
        s->p->code[loop].bx = body_start - (loop + 1);
        /* FORPREP jumps FORWARD past the body (and the FORLOOP) when the loop
         * cannot run at all; skipping to just after FORLOOP is the continuation
         * point. Getting this wrong made a 10M loop run its body once. */
        s->p->code[prep].bx = (loop + 1) - (prep + 1);
        patch_brks(s, nb0);
        s->nloc = save_nloc; s->nextreg = save_reg;
        return;
    }
    case N_IF: {
        /* if C then A elseif C2 then B ... else E end
         *
         * The else branch is compiled when e->e3 EXISTS, whatever its node type:
         * the first version tested `e->e3->t != N_BLOCK` and therefore silently
         * dropped every block-else, so `if i>0 then i=i-1 else return end`
         * never returned and constructs.lua's f() looped forever. */
        if (e->nlist > 16) { bc_err(s); return; }
        int ends[17]; int ne = 0;
        int t0 = s->nextreg;
        int c = expr(s, e->e1, -1);
        int jf = emit(s, BC_JMPIFNOT, c, 0, 0, 0);
        s->nextreg = t0;
        block(s, e->e2);
        ends[ne++] = emit(s, BC_JMP, 0, 0, 0, 0);
        for (int i = 0; i < e->nlist; i++) {
            patch_here(s, jf);
            t0 = s->nextreg;
            int cc = expr(s, e->list[i * 2], -1);
            jf = emit(s, BC_JMPIFNOT, cc, 0, 0, 0);
            s->nextreg = t0;
            block(s, e->list[i * 2 + 1]);
            ends[ne++] = emit(s, BC_JMP, 0, 0, 0, 0);
        }
        patch_here(s, jf);
        if (e->e3) block(s, e->e3);
        for (int i = 0; i < ne; i++) patch_here(s, ends[i]);
        return;
    }
    case N_WHILE: {
        int nb0 = s->nbrk;
        int top = s->p->ncode;
        int c = expr(s, e->e1, -1);
        int jf = emit(s, BC_JMPIFNOT, c, 0, 0, 0);
        s->nextreg = c;
        block(s, e->e2);
        int back = emit(s, BC_JMP, 0, 0, 0, 0);
        s->p->code[back].bx = top - (back + 1);
        patch_here(s, jf);
        patch_brks(s, nb0);
        return;
    }
    case N_RETURN: {
        if (e->nlist == 0) { emit(s, BC_RETURN, 255, 0, 0, 0); return; }
        /* `return ...` and `return a, b, ...` */
        if (e->nlist == 1 && e->list[0] && e->list[0]->t == N_VARARG) {
            if (!s->p->isvararg) { bc_err(s); return; }
            emit(s, BC_VARARGS, 0, 0, 0, 0);  /* `return ...`: copy them down to R[0..] */
            emit(s, BC_RETVAR, 0, 0, 1, 0);   /* c=1: exactly the frame's varargs */
            return;
        }
        int last_varg = (e->list[e->nlist - 1] && e->list[e->nlist - 1]->t == N_VARARG);
        if (last_varg) {
            if (!s->p->isvararg) { bc_err(s); return; }
            int base = s->nextreg;
            int nf = e->nlist - 1;
            for (int i = 0; i < nf; i++) { int rr = newreg(s); expr(s, e->list[i], rr); }
            emit(s, BC_VARARGS, base + nf, 0, 0, 0);
            emit(s, BC_RETVAR, base, nf, 1, 0);   /* c=1: append the varargs */
            return;
        }
        if (e->nlist == 1 && e->list[0] && e->list[0]->t == N_CALL) {
            /* `return f()` keeps ALL of f's results (it used to compile as one value:
             * `return select('#', ...)` answered 1 for three arguments). */
            int base = s->nextreg;
            int fnr = newreg(s);
            expr(s, e->list[0]->e1, fnr);
            int exp_tail = 0;
            int n2a = compile_args(s, e->list[0], fnr, &exp_tail);
            if (n2a < 0 || !s->ok) return;
            if (exp_tail == 2) { emit(s, BC_VARARGS, fnr + 1 + n2a, 0, 0, 0);
                                 emit(s, BC_CALLVAR, fnr, n2a, 8, 0);
                                 emit(s, BC_RETVAR, base, 0, 2, 0); }
            else if (exp_tail == 1) { emit(s, BC_CALLVAR, fnr, n2a, 9, 0);
                                       emit(s, BC_RETVAR, base, 0, 2, 0); }
            /* A FIXED argument list in tail position: the callee REUSES this frame
             * (PUC's OP_TAILCALL, lvm.c). CALLALL+RETVAR recursed in C instead, which is
             * why `deep(30000)` hit the depth guard (calls.lua:119). */
            else { emit(s, BC_TAILCALL, fnr, n2a, 0, 0); return; }
            return;
        }
        if (e->nlist > 1) {
            /* several values: one contiguous vector, then RETVAR. A TRAILING call
             * expands to all of its results (`return i, range(i+1, j)` -- pm.lua's
             * range() came back with 2 values instead of 128), so it is compiled
             * with CALLALL and RETVAR appends that count (C == 2). */
            int base = s->nextreg;
            int nfx = e->nlist - 1;
            ex *tailcall = e->list[nfx];
            if (tailcall && tailcall->t == N_METHOD) { bc_err(s); return; }
            if (tailcall && tailcall->t == N_CALL) {
                for (int i = 0; i < nfx; i++) { int rr = newreg(s); expr(s, e->list[i], rr); }
                int fnr = newreg(s);
                expr(s, tailcall->e1, fnr);
                int exp_tail = 0;
                int n2a = compile_args(s, tailcall, fnr, &exp_tail);
                if (n2a < 0 || !s->ok) return;
                if (exp_tail == 2) { emit(s, BC_VARARGS, fnr + 1 + n2a, 0, 0, 0);
                                     emit(s, BC_CALLVAR, fnr, n2a, 8, 0); }
                else if (exp_tail == 1) emit(s, BC_CALLVAR, fnr, n2a, 9, 0);
                else emit(s, BC_CALLALL, fnr, n2a, 0, 0);
                emit(s, BC_RETVAR, base, nfx, 2, 0);
                return;
            }
            for (int i = 0; i < e->nlist; i++) { int rr = newreg(s); expr(s, e->list[i], rr); }
            emit(s, BC_RETVAR, base, e->nlist, 0, 0);
            return;
        }
        if (is_multival(e->list[0])) {
            /* `return f()` / `return o:m()`: every result of the call. The call
             * keeps all of them at its base register and RETVAR appends that
             * count (C == 2). */
            if (e->list[0]->t == N_METHOD) {
                /* `return o:m(...)`: self goes in the argument vector right after
                 * the method, so the call sees one contiguous block. */
                ex *m = e->list[0];
                ex *idx = m->e1;
                if (!idx || idx->t != N_INDEX || !idx->e2 || idx->e2->t != N_STR) { bc_err(s); return; }
                /* register layout: fnr = method, fnr+1 = self, fnr+2.. = args.
                 * The object is computed INTO fnr+1 first (it is the only free
                 * slot), then copied over itself as `self`. */
                int fnr = newreg(s);
                int obj = newreg(s);
                expr(s, idx->e1, obj);
                emit(s, BC_GETFIELDK, fnr, obj, 0,
                     addk(s, wb_lv_strl(wb_lv_intern(s->L, idx->e2->str, idx->e2->slen), idx->e2->slen)));
                /* fnr+1 already holds the object == self; nothing to move */
                int n2b = 1;
                for (int i = 0; i < m->nlist; i++) { int ar = newreg(s); expr(s, m->list[i], ar); n2b++; }
                if (!s->ok) return;
                emit(s, BC_TAILCALL, fnr, n2b, 0, 0);   /* frame reuse, see L_TAILCALL */
                return;
            }
            int base = s->nextreg;
            int fnr = newreg(s);
            expr(s, e->list[0]->e1, fnr);
            int n2a = 0;
            for (int i = 0; i < e->list[0]->nlist; i++) { int ar = newreg(s); expr(s, e->list[0]->list[i], ar); n2a++; }
            if (!s->ok) return;
            emit(s, BC_TAILCALL, fnr, n2a, 0, 0);   /* frame reuse, see L_TAILCALL */
            (void)base;
            return;
        }
        int r = expr(s, e->list[0], -1);
        emit(s, BC_RETURN, r, 0, 0, 0);
        return;
    }
    case N_CALL: case N_METHOD: {
        int t0 = s->nextreg;
        expr(s, e, -1);
        s->nextreg = t0;
        return;
    }
    case N_LOCALFUNC: {
        /* Recursive: refuse (see refs_name). Anything else compiles. */
        /* the name is declared BEFORE the body so recursion resolves (Lua's
         * own scoping, and the rule item 213 records for the parser) */
        int slot = newreg(s);
        declare(s, e->name, slot);
        int idx = addkid(s, e->e1);
        if (!s->ok) return;
        emit(s, BC_CLOSURE, slot, 0, 0, idx);
        /* the binding is a CELL when the body mentions it (that is what makes
         * recursion possible): the closure value has to go INTO the cell, or the
         * child reads nil and calls a global. */
        { int le = find_loce(s, e->name);
          if (le >= 0 && s->loc[le].is_cell) emit(s, BC_SETCELL, slot, 0, 0, s->loc[le].slot); }
        return;
    }
    case N_FUNCSTAT: {
        if (e->nlist != 0) {
            /* function t.f / function o:m -- set the field on the table named by
             * e->e1, walking e->names[] for the path */
            int t0 = s->nextreg;
            if (!e->e1 || e->e1->t != N_NAME) { bc_err(s); return; }
            /* A fresh N_NAME carries i == 0, so the old `e->e1->i < 0` test for "is a
             * global" failed on ordinary globals and `function a:f(...)` refused the
             * whole chunk (db.lua:467). Locals keep the old load; a GLOBAL base (the
             * case that was rejected) goes through the normal name resolution. */
            int obj;
            int oslot = find_local(s, e->e1->name);
            if (oslot >= 0) { obj = newreg(s); emit(s, BC_GETLOCAL, obj, oslot, 0, 0); }
            else { obj = expr(s, e->e1, -1); if (!s->ok || obj < 0) return; }
            for (int i = 0; i < e->nlist - 1; i++) {
                int nx = newreg(s);
                emit(s, BC_GETFIELDK, nx, obj, 0,
                     addk(s, wb_lv_strl(wb_lv_intern(s->L, e->names[i], strlen(e->names[i])), strlen(e->names[i]))));
                obj = nx;
            }
            int idx = addkid(s, e->e2);
            if (!s->ok) return;
            int fr = newreg(s);
            emit(s, BC_CLOSURE, fr, 0, 0, idx);
            const char *last = e->names[e->nlist - 1];
            emit(s, BC_SETFIELDK, fr, obj, 0,
                 addk(s, wb_lv_strl(wb_lv_intern(s->L, last, strlen(last)), strlen(last))));
            s->nextreg = t0;
            return;
        }
        int idx = addkid(s, e->e2);
        if (!s->ok) return;
        int r = newreg(s);
        emit(s, BC_CLOSURE, r, 0, 0, idx);
        /* `function f() end` assigns to a VISIBLE LOCAL named f when there is one
         * (Lua's scoping). Always emitting SETGLOBAL left the local untouched, so
         * pm.lua's `local function f(s,p)` + later `function f(a,b)` kept calling the
         * OLD function and string.gsub substituted nothing. */
        { int le = find_loce(s, e->name);
          if (le >= 0 && s->loc[le].is_cell) emit(s, BC_SETCELL, r, 0, 0, s->loc[le].slot);
          else if (le >= 0) emit(s, BC_SETLOCAL, s->loc[le].slot, r, 0, 0);
          else emit(s, BC_SETGLOBAL, r, 0, 0,
                    addk(s, wb_lv_strl(wb_lv_intern(s->L, e->name, strlen(e->name)), strlen(e->name)))); }
        s->nextreg = r;
        return;
    }
    case N_FUNC:
        bc_err(s);
        return;
    case N_FORIN: {
        /* for k,v in explist do body end
         *   f,s,ctl in registers; each iteration: copy the triple to a fresh
         *   call block, CALL it for `nlist` results, break when the first is
         *   nil, rebind the loop variables, run the body, jump back. */
        int nv = (int)(intptr_t)e->e4;
        if (nv < 1 || nv > 3) { bc_err(s); return; }          /* 4th = to-be-closed */
        int nb0 = s->nbrk;
        int save_nloc = s->nloc, save_reg = s->nextreg;
        int cf = newreg(s), cs = newreg(s), cc = newreg(s), cb = newreg(s);
        for (int i = 0; i < e->nlist; i++) newreg(s);          /* the results */
        /* The LAST expression of the explist expands: `for i,v in ipairs(t)` is a
         * single call yielding f, s, ctl, and evaluating it for one value left
         * the state nil ("attempt to index a nil value"). */
        for (int i = 0; i < nv - 1; i++) expr(s, e->list[i], cf + i);
        if (is_multival(e->list[nv - 1])) expr_multi(s, e->list[nv - 1], cf + (nv - 1), 4 - nv);
        else {
            expr(s, e->list[nv - 1], cf + (nv - 1));
            for (int i = nv; i < 3; i++) emit(s, BC_LOADNIL, cf + i, 0, 0, 0);
        }
        int iter = s->p->ncode;
        emit(s, BC_MOVE, cb, cf, 0, 0);
        emit(s, BC_MOVE, cb + 1, cs, 0, 0);
        emit(s, BC_MOVE, cb + 2, cc, 0, 0);
        emit(s, BC_CALL, cb, 2, e->nlist, 0);
        int jout = emit(s, BC_JMPIFNOT, cb, 0, 0, 0);
        /* CONTROL (cc), not state: the first result becomes the next control, and
         * the state must survive every iteration. Writing it into cs destroyed
         * the table and next() got a string: "bad argument #1 to 'next'". */
        emit(s, BC_MOVE, cc, cb, 0, 0);
        for (int i = 0; i < e->nlist; i++) {
            int slot = cb + i;
            if (name_is_nested(s, e->names[i])) declare(s, e->names[i], slot);
            else {
                int vr = newreg(s);
                emit(s, BC_MOVE, vr, slot, 0, 0);
                declare(s, e->names[i], vr);
            }
        }
        block(s, e->e1);
        int back = emit(s, BC_JMP, 0, 0, 0, 0);
        s->p->code[back].bx = iter - (back + 1);
        patch_here(s, jout);
        patch_brks(s, nb0);
        s->nloc = save_nloc; s->nextreg = save_reg;
        return;
    }
    case N_REPEAT: {
        /* repeat body until cond -- the condition is INSIDE the body's scope, so
         * the body statements are compiled inline (block() would drop the scope
         * before the condition could see the body's locals). */
        int nb0 = s->nbrk;
        int save_nloc = s->nloc, save_reg = s->nextreg;
        int top = s->p->ncode;
        /* The PARSER stores repeat as e2 = body, e1 = the `until` condition
         * (wb_lv_parse.c:882-883). This case had them swapped, so every
         * `repeat ... until <cond>` compiled the CONDITION as a statement and was
         * refused -- which is why no `repeat` loop ever entered the VM at all
         * (fannkuchredux is built out of them). */
        ex *rbody = e->e2, *rcond = e->e1;
        if (rbody && rbody->t == N_BLOCK) {
            for (int i = 0; i < rbody->nlist; i++) stmt(s, rbody->list[i]);
        } else if (rbody) stmt(s, rbody);
        int cond = expr(s, rcond, -1);
        int back = emit(s, BC_JMPIFNOT, cond, 0, 0, 0);
        s->p->code[back].bx = top - (back + 1);
        patch_brks(s, nb0);
        s->nloc = save_nloc; s->nextreg = save_reg;
        return;
    }
    case N_BREAK: {
        if (s->nbrk == 0 && s->p->ncode == 0) { bc_err(s); return; }
        int at = emit(s, BC_JMP, 0, 0, 0, 0);
        add_brk(s, at);
        return;
    }
    case N_GOTO: case N_LABEL:
        /* NOT compiled: a first attempt miscompiled goto.lua:48 (`x = x+1` ran on
         * a string), so the AST keeps this construct until the jump/label code is
         * verified against the label-in-middle-of-a-block cases. */
        bc_err(s);
        return;
    default: bc_err(s); return;
    }
}

static void bc_dump(bc_proto *p, int depth);

int wb_lv_bc_compile_up(wb_lv *L, ex *body, const char **params, int nparams,
                        const char **preset, int npreset,
                        const char *name, int isvararg, bc_proto **out) {
    *out = NULL;
    bc_proto *p = (bc_proto *)wb_lv_arena_alloc(L, sizeof(*p));
    if (!p) return 0;
    memset(p, 0, sizeof(*p));
    p->name = (char *)wb_lv_intern(L, name ? name : "?", name ? strlen(name) : 1);
    bcst s;
    memset(&s, 0, sizeof s);
    s.L = L; s.p = p; s.ok = 1;
    s.preset = preset; s.npreset = npreset;
    p->nrname = 256;
    p->rname = (const char **)wb_lv_arena_alloc(L, 256 * sizeof(char *));
    if (p->rname) memset(p->rname, 0, 256 * sizeof(char *));
    s.nested = (const char **)wb_lv_arena_alloc(L, 4096 * sizeof(char *));
    collect_nested(body, &s, 0);
    p->nparams = nparams;
    /* Lua's main chunk is a vararg function (`...` are the script arguments) even though it
     * declares no parameters, and a `function f(...)` body is vararg because it says so. Before
     * this flag was passed in, a chunk that used `...` anywhere was REFUSED by the compiler
     * ("local a = ...": expr_multi's vararg branch) and the whole file fell back to the AST
     * evaluator -- measured at 9x the VM's time on the same loop. */
    p->isvararg = isvararg ? 1 : 0;
    for (int i = 0; i < nparams; i++) {
        int slot = newreg(&s);
        declare(&s, params[i], slot);
    }
    block(&s, body);
    emit(&s, BC_RETURN, 255, 0, 0, 0);
    if (s.ncn > 0) {
        p->cname = (const char **)wb_lv_arena_alloc(L, (size_t)p->ncode * sizeof(char *));
        p->cwhat = (const char **)wb_lv_arena_alloc(L, (size_t)p->ncode * sizeof(char *));
        if (p->cname && p->cwhat) {
            memset(p->cname, 0, (size_t)p->ncode * sizeof(char *));
            memset(p->cwhat, 0, (size_t)p->ncode * sizeof(char *));
            bccall *lst = (bccall *)s.cn;
            for (int k = 0; k < s.ncn; k++)
                if (lst[k].pc >= 0 && lst[k].pc < p->ncode) {
                    p->cname[lst[k].pc] = lst[k].nm; p->cwhat[lst[k].pc] = lst[k].what; }
        }
    }      /* fall-through return */
    p->maxregs = s.maxreg + 8;
    p->ncells = s.ncells;
    p->nup = s.nups;
    /* The TOP-level proto needs its upvalue names and capture plan too. Only the KID
     * path filled these, so a body compiled on its own (the dump path, item 443) had
     * nup > 0 with upname == NULL: `debug.getupvalue` on the reloaded closure answered
     * an EMPTY name and `setupvalue` returned nil (calls.lua:404 on the AST executor). */
    if (s.nups > 0) {
        p->upname = (const char **)wb_lv_arena_alloc(L, (size_t)s.nups * sizeof(char *));
        if (p->upname) for (int u = 0; u < s.nups; u++) p->upname[u] = s.upn[u];
        p->updesc = (int *)wb_lv_arena_alloc(L, (size_t)s.nups * 2 * sizeof(int));
        if (p->updesc) memcpy(p->updesc, s.ups, (size_t)s.nups * 2 * sizeof(int));
        else p->nup = 0;
    }
    if (!s.ok) { wb_lv_bc_free(L, p); return 0; }
    if (wb_lv_env_cached("WUA_BCDUMP")) bc_dump(p, 0);
    *out = p;
    return 1;
}

int wb_lv_bc_compile(wb_lv *L, ex *body, const char **params, int nparams,
                     const char *name, int isvararg, bc_proto **out) {
    return wb_lv_bc_compile_up(L, body, params, nparams, NULL, 0, name, isvararg, out);
}

/* ---------------------------------------------------------------------- VM */

#define BC_ISINT(v) ((v).t == WB_LV_INT)


/* Opcode histogram (WUA_BCPROF=1). Cheap enough to leave in and it is the only
 * honest way to rank the next optimisation: count what actually executes. */
static unsigned long bc_count[64];
static int bc_prof = -1;
static int bc_slow;      /* any instrumentation on: measured per instruction */
/* WUA_VMPROBE=N: every N instructions, report where the VM is. Sampling beats
 * guessing when a script "hangs": the last line printed says which function is
 * spinning. */
static long bc_probe = -1, bc_probe_ctr = 0;
static long bc_ncall, bc_nfast; static int bc_calldbg = -1;
static void bc_call_dump(void) { fprintf(stderr, "CALLS total=%ld vmfast=%ld slow=%ld\n", bc_ncall, bc_nfast, bc_ncall - bc_nfast); }
static const char *bc_probe_proto = "?";
static const char *bc_opname[] = { "NOP","LOADK","LOADINT","LOADNIL","LOADBOOL","MOVE",
    "GETLOCAL","SETLOCAL","GETGLOBAL","SETGLOBAL","ADD","SUB","MUL","DIV","MOD",
    "POW","IDIV","BAND","BOR","BXOR","SHL","SHR","CONCAT","LEN","UNM","NOT","BNOT",
    "EQ","LT","LE","NE","GT","GE","JMP","JMPIF","JMPIFNOT","FORPREP","FORLOOP",
    "CALL","RETURN","CLOSE","SETTOP","NEWTABLE","GETFIELD","GETFIELDK",
    "SETFIELD","SETFIELDK","CLOSURE","NEWCELL","GETCELL","SETCELL","GETUPVAL",
    "SETUPVAL","VARARG","VARARGS","CALLVAR","RETVAR","CALLALL","SETLIST","REGCLOSE","ADDI","SUBI","TAILCALL" };

/* WUA_BCDUMP=1: disassemble every proto after compilation. The first thing worth
 * having when a compiled chunk misbehaves -- reading the register numbers beats
 * guessing at them. */
static void bc_dump(bc_proto *p, int depth) {
    if (!p) return;
    fprintf(stderr, "--- proto %s params=%d maxregs=%d ncells=%d nup=%d ---\n",
            p->name ? p->name : "?", p->nparams, p->maxregs, p->ncells, p->nup);
    for (int i = 0; i < p->ncode; i++) {
        bc_ins *I = &p->code[i];
        int op = BC_OP(I);
        fprintf(stderr, "  %3d [L%-3d] %-11s op=%d a=%d b=%d c=%d bx=%d%s\n",
                i, (int)I->line,
                (op >= 0 && op < (int)(sizeof bc_opname / sizeof bc_opname[0])) ? bc_opname[op] : "?", op,
                BC_A(I), BC_B(I), BC_C(I), BC_BX(I),
                (op == BC_CALL && BC_C(I) > 0) ? "  (multi)" : "");
    }
    for (int k = 0; k < p->nkids; k++) bc_dump(p->kids[k], depth + 1);
}

static void bc_prof_dump(void) {
    if (bc_prof != 1) return;
    unsigned long tot = 0;
    for (int i = 0; i < 64; i++) tot += bc_count[i];
    fprintf(stderr, "BCPROF total=%lu\n", tot);
    for (int i = 0; i < 64 && i < (int)(sizeof bc_opname / sizeof bc_opname[0]); i++)
        if (bc_count[i]) fprintf(stderr, "  %-11s %10lu  %5.1f%%\n", bc_opname[i], bc_count[i], 100.0 * (double)bc_count[i] / (double)(tot ? tot : 1));
}


#define BC_VARBASE 224
#define BC_VARMAX  32

/* A VM callee hands back several values as one MULTI (`return ...`): unpack it
 * into the result registers, or print() receives the MULTI object itself. */
static void vm_unpack(wb_lv_value r, wb_lv_value *dst, int nres) {
    if (nres < 1) nres = 1;
    if (r.t == WB_LV_MULTI && r.as.multi) {
        for (int i = 0; i < nres; i++)
            dst[i] = (i < r.as.multi->n) ? r.as.multi->v[i] : wb_lv_nil();
        return;
    }
    dst[0] = r;
    for (int i = 1; i < nres; i++) dst[i] = wb_lv_nil();
}

/* Expand a call's result into dst[0..]: a VM callee returns ONE MULTI value,
 * anything else is a single value. `limit` is the room before the vararg area. */
static int vm_expand(wb_lv_value r, wb_lv_value *dst, int limit) {
    int n = (r.t == WB_LV_MULTI && r.as.multi) ? (int)r.as.multi->n : 1;
    if (n > limit) n = limit;
    if (r.t == WB_LV_MULTI && r.as.multi) { for (int i = 0; i < n; i++) dst[i] = r.as.multi->v[i]; }
    else dst[0] = r;
    return n;
}

/* Run the __close handlers whose slot is >= base, newest registration first.
 * The frame's list is filtered in place; the chosen values are pushed onto a
 * throwaway env so the single close loop in wb_lv_eval.c does the calling (the
 * metamethod lookup, the error threading and the "metamethod removed" failure
 * are all semantics this VM must not re-implement). */
static void vm_close_slots(wb_lv *L, wb_lv_value *R, int *slot, int *n, int base) {
    if (*n <= 0) return;
    env ce; memset(&ce, 0, sizeof ce);
    int keep = 0, np = 0, picked[8];
    for (int i = 0; i < *n; i++) {
        if (slot[i] >= base) picked[np++] = slot[i];
        else slot[keep++] = slot[i];
    }
    *n = keep;
    for (int i = 0; i < np; i++) wb_lv_close_push(L, &ce, R[picked[i]]);
    if (np)
        wb_lv_close_run(L, &ce, L->has_err,
                        L->has_err_obj ? L->err_obj
                                       : wb_lv_str(wb_lv_intern(L, L->err, strlen(L->err))));
}

static wb_lv_value bc_run_body(wb_lv *L, bc_proto *p, wb_lv_value *args, int nargs) {
    wb_lv_value R[256];
    /* Lua 5.4 <close> for this frame: the SLOT of each pending variable, in
     * registration order. Only slots are kept -- the values stay in R, which the
     * collector already scans for this frame, so nothing new needs rooting.
     * Eight concurrent to-be-closed variables are supported; a function that
     * declares more bails to the AST path instead of guessing. */
    int tbc_slot[8]; int ntbc = 0;
    int va_n = 0;                   /* how many varargs this frame has */
    /* WHERE they live. A small count is copied into the reserved top registers
     * (R[BC_VARBASE..]). A call with more than BC_VARMAX arguments (`f(table.unpack(t))`
     * with 1000) used to BAIL here, which re-ran the WHOLE CHUNK on the AST and repeated
     * every side effect. Above the limit they stay in an arena copy, which is rooted. */
    wb_lv_value *vas = R + BC_VARBASE;
    int varrootd = -1;
    int last_n = 0;                 /* result count of the last CALLALL */
    int var_in_regs = 1;            /* the last VARARGS copied `...` into R */
    int last_multi = 0;             /* last CALLALL kept its results as ONE MULTI */
    wb_lv_value *cells[256];        /* captured locals: one box per declaration */
    wb_lv_vmroot root;              /* published to the collector for this frame */
    int rootd = -1;
    int nregs_live = p->maxregs > 256 ? 256 : (p->maxregs > 0 ? p->maxregs : 8);
    int ncells_live = p->ncells > 256 ? 256 : (p->ncells > 0 ? p->ncells : 0);
    root.r = R; root.n = nregs_live;
    root.cells = cells; root.ncells = ncells_live;
    /* The root lives in L, not on this stack frame: a longjmp (pcall) skips the
     * epilogue, and a stack-resident root then left the collector walking a dead
     * frame (math.lua / bitwise.lua 0xC0000005). */
    if (L->nvmroots < 64) { rootd = L->nvmroots; L->vmroots[rootd] = root; L->nvmroots = rootd + 1; }
    /* PUSH A CALL FRAME. The VM never did, so every traceback under WUA_VM=1 was
     * "--- frames (0) ---" and xpcall error handlers saw no stack at all
     * (errors.lua:528 scores that; docs/perf-research.md). The AST path pushes the
     * same set of slots at its call site; the VM has the callee in L->cur_fn. */
    int vslot = -1;
    /* The function THIS frame runs. `cur_fn` is ambient state that a return hook, a C
     * callback or a caught error can leave pointing elsewhere; upvalues and _ENV belong
     * to the frame, exactly as PUC's ci_func(ci) does (db.lua:473 read upvalue 1 of a
     * load()ed chunk from inside a hook). */
    wb_lv_func *self_fn = L->cur_fn;
    {
        wb_lv_func *vfn = L->cur_fn;
        int rootrun = L->bc_root_noframe;   /* the chunk's frame already exists */
        L->bc_root_noframe = 0;
        if (rootrun) {
            /* The chunk's frame ALREADY exists (bc_root_noframe), so vslot used to stay
             * -1 and the dispatch never refreshed its line: getinfo(2,"l") from a
             * function the chunk called reported the chunk's FIRST line forever, and a
             * failing assert named a line 40 lines away. Point vslot at the frame
             * that is already there. */
            vslot = (L->nframes > 0) ? L->nframes - 1 : -1;
        } else if (L->nframes < 512 && L->nframes >= 0) {
            vslot = L->nframes;
            /* FOUR stores, not ten: the metadata arrays are separate cache lines and
             * writing all of them cost 27% of every call. Only the frame pointer, the
             * C flag, the line and the count are recorded; the name/where/chunk are
             * derived from `frames[]` on demand (a VM frame is always a Lua frame). */
            L->cframes[vslot] = 0;
            L->frames[vslot] = vfn;
            /* the CALL SITE names the frame (PUC's name/namewhat), the closure's own
             * name is only the fallback */
            /* the NAME only needs a name; requiring pending_what as well left every
             * plain `f(a,b)` frame unnamed, so a RETURN hook could not report
             * getinfo(2).name == "f" (locals.lua:788, db.lua:513). `fnamed` records
             * whether the name came from the CALL SITE, which is PUC's namewhat. */
            L->fnames[vslot] = L->pending_name ? L->pending_name
                              : ((vfn && vfn->name) ? vfn->name : "=chunk");
            L->fnamed[vslot] = L->pending_name ? 1 : 0;
            L->fwhats[vslot] = (L->pending_name && L->pending_what) ? L->pending_what : NULL;
            L->flines[vslot] = (unsigned short)(L->curline > 0 ? L->curline : (vfn ? vfn->defline : 0));
            L->fregs[vslot] = R;        /* debug.getlocal(level, i) reads R[i-1] */
            L->ftops[vslot] = 0;        /* no call in flight yet */
            L->nframes = vslot + 1;
        }
    }
    /* Clear only what this proto can address. memset over the whole 256-register
     * frame is 4 KB + 2 KB of stores on EVERY call -- on a 1M-call benchmark that
     * is 6 GB of stores, and it showed up as most of the remaining gap. */
    /* NOTE: there used to be a shortcut here for frames that cannot allocate -- "no collection
     * can run inside it, so the window needs no clearing". That is wrong in one direction: a
     * collection CAN still run *under* this frame (any callee that allocates triggers one) and
     * this frame's root entry is still registered, so the collector walked slots this frame
     * never wrote. Reusing a C stack frame left them holding whatever the previous call at that
     * depth had, and one of those stale values was read as a function whose `defining` pointer
     * was garbage: an access violation in gcmark, reproducible on cstack.lua at -O2 and not at
     * -O0. Clearing the addressed window is the invariant the collector relies on, so it is
     * unconditional again; the 6% the shortcut bought was not a valid saving. */
    if (p->isvararg) {
        /* varargs live in the reserved top registers, so they must be cleared
         * AND rooted (the GC walks R[0..root.n)). More than BC_VARMAX values is
         * refused rather than truncated. */
        nregs_live = 256;
        memset(R, 0, sizeof R);
        int nva = (nargs > p->nparams) ? nargs - p->nparams : 0;
        if (nva > BC_VARMAX) {
            wb_lv_value *buf = (wb_lv_value *)wb_lv_arena_alloc(L, (size_t)nva * sizeof(wb_lv_value));
            if (!buf) { L->bc_unsupported = 1; return wb_lv_nil(); }
            memcpy(buf, args + p->nparams, (size_t)nva * sizeof(wb_lv_value));
            vas = buf;
            if (L->nvmroots < 64) {          /* the copy must be a GC root */
                wb_lv_vmroot vr2;
                vr2.r = vas; vr2.n = nva; vr2.cells = NULL; vr2.ncells = 0; vr2.prev = NULL;
                varrootd = L->nvmroots;
                L->vmroots[varrootd] = vr2;
                L->nvmroots = varrootd + 1;
            }
        } else {
            for (int i = 0; i < nva; i++) R[BC_VARBASE + i] = args[p->nparams + i];
        }
        va_n = nva;
        /* debug.getlocal(level, -1) reads the frame's VARARG list. The AST path sets
         * fvas to its own buffer; in the VM the live copy is the reserved register
         * slice, so point the frame at R[BC_VARBASE]. Without this a negative index
         * found a stale list and answered nil (db.lua:286 checks name "(vararg)" and
         * the value for every extra argument). */
        if (L->nframes > 0) {
            int fi_ = L->nframes - 1;
            L->fvas[fi_] = vas;
            L->fvan[fi_] = nva;
        }
    } else
    memset(R, 0, (size_t)nregs_live * sizeof(wb_lv_value));
    if (ncells_live > 0) memset(cells, 0, (size_t)ncells_live * sizeof(wb_lv_value *));
    for (int i = 0; i < p->nparams; i++) R[i] = (i < nargs) ? args[i] : wb_lv_nil();
    if (p->nparams > 0) {
        /* The env lookup is CACHED: it used to run on EVERY call, before the
         * `nparams > 0` test could short-circuit, and it is a getenv-shaped
         * lookup in the middle of a 70 ns operation. */
        static int bc_dbgen = -1;
        if (bc_dbgen < 0) bc_dbgen = wb_lv_env_cached("WUA_BCDBG") ? 1 : 0;
        if (bc_dbgen)
            fprintf(stderr, "ENTER %s nargs=%d p0.i=%lld p0.t=%d\n", p->name ? p->name : "?",
                    nargs, (long long)R[0].as.i, (int)R[0].t);
    }
BODY:
    bc_ins *code = p->code;
    bc_ins *I = NULL;
    int pc = 0;
    int lastline = -1;               /* local mirror of L->curline: keeps the
                                      * dispatch from touching L's cache line on
                                      * every instruction */
    if (bc_prof < 0) {
        const char *e = wb_lv_env_str("WUA_BCPROF");
        bc_prof = (e && *e && *e != '0') ? 1 : 0;
        if (bc_prof) atexit(bc_prof_dump);
        const char *pr = wb_lv_env_str("WUA_VMPROBE");
        bc_probe = pr ? (long)atol(pr) : 0;
        bc_slow = (bc_prof || bc_probe > 0) ? 1 : 0;
        bc_calldbg = wb_lv_env_cached("WUA_CALLDBG") ? 1 : 0;
        if (bc_calldbg) atexit(bc_call_dump);
    }
    if (bc_probe > 0) bc_probe_proto = p->name ? p->name : "?";
    wb_lv_value ret = wb_lv_nil();

#define VM_DISPATCH
#if defined(__GNUC__)
    static const void *tbl[] = {
        &&L_NOP, &&L_LOADK, &&L_LOADINT, &&L_LOADNIL, &&L_LOADBOOL, &&L_MOVE,
        &&L_GETLOCAL, &&L_SETLOCAL, &&L_GETGLOBAL, &&L_SETGLOBAL,
        &&L_ADD, &&L_SUB, &&L_MUL, &&L_DIV, &&L_MOD, &&L_POW, &&L_IDIV,
        &&L_BAND, &&L_BOR, &&L_BXOR, &&L_SHL, &&L_SHR, &&L_CONCAT, &&L_LEN,
        &&L_UNM, &&L_NOT, &&L_BNOT,
        &&L_EQ, &&L_LT, &&L_LE, &&L_NE, &&L_GT, &&L_GE,
        &&L_JMP, &&L_JMPIF, &&L_JMPIFNOT, &&L_FORPREP, &&L_FORLOOP,
        &&L_CALL, &&L_RETURN, &&L_CLOSE, &&L_SETTOP,
        &&L_NEWTABLE, &&L_GETFIELD, &&L_GETFIELDK, &&L_SETFIELD, &&L_SETFIELDK,
        &&L_CLOSURE, &&L_NEWCELL, &&L_GETCELL, &&L_SETCELL, &&L_GETUPVAL,
        &&L_SETUPVAL,
        &&L_VARARG, &&L_VARARGS, &&L_CALLVAR, &&L_RETVAR, &&L_CALLALL, &&L_SETLIST,
        &&L_REGCLOSE, &&L_ADDI, &&L_SUBI, &&L_TAILCALL
    };
/* The dispatch fast path touches ONE volatile-ish global (`bc_slow`) instead of
 * two counters plus a `wb_lv_env_cached` lookup. Measured cost of the old form:
 * a tight 5M-iteration int loop ran 0.094 s against PUC's 0.015 s. Instrumentation
 * (WUA_BCPROF / WUA_VMPROBE / bcdbg) sets bc_slow and takes the slow path. */
#define NEXT() do { \
        if (__builtin_expect(pc >= (int)p->ncode, 0)) { \
            /* Ran off the end of the code: reading past it made the dispatch read \
             * tbl[garbage opcode] and jump into nothing (heavy.lua 0xC0000005 at \
             * L_SETLOCAL with op=96). Bail to the AST instead of dying. */ \
            if (wb_lv_env_cached("WUA_BCDBG")) fprintf(stderr, "BC: pc runaway at %d/%d (line %d)\n", pc, p->ncode, L->curline); \
            L->bc_unsupported = 1; goto L_ERR; } \
        I = &code[pc++]; \
        if (I->line != lastline) { \
            lastline = I->line; \
            if (lastline > 0) { \
                L->curline = lastline; \
                if (vslot >= 0) L->flines[vslot] = (unsigned short)lastline; \
                if (__builtin_expect((L->hook_mask & 4) != 0, 0)) { \
                    wb_lv_fire_line_hook(L, lastline); \
                    if (L->has_err) goto L_ERR; } } } \
        if (__builtin_expect(bc_slow != 0, 0)) { \
            if (bc_prof) bc_count[BC_OP(I) & 63]++; \
            if (bc_probe > 0 && ++bc_probe_ctr >= bc_probe) { bc_probe_ctr = 0; \
                fprintf(stderr, "VMPROBE %s:%d\n", bc_probe_proto, (int)I->line); } } \
        goto *tbl[BC_OP(I)]; } while (0)
#else
#define NEXT() do { I = &code[pc++]; switch (BC_OP(I)) { default: goto L_RETURN_DONE;
#endif

    NEXT();
L_NOP: NEXT();
L_LOADK:   R[BC_A(I)] = p->k[BC_BX(I)]; NEXT();
L_LOADINT: R[BC_A(I)] = wb_lv_integer(BC_BX(I)); NEXT();
L_LOADNIL: R[BC_A(I)] = wb_lv_nil(); NEXT();
L_LOADBOOL:R[BC_A(I)] = wb_lv_bool(BC_B(I) != 0); NEXT();
L_MOVE:    R[BC_A(I)] = R[BC_B(I)]; NEXT();
L_GETLOCAL: {
    int lb = BC_B(I);
    /* Name the local the way the AST does: the CALL that follows uses this for the
     * callee frame's name/namewhat, so getinfo(2) inside a function called as a local
     * reports it (db.lua:91 `a.name == 'f' and a.namewhat == 'local'`). */
    if (lb >= 0 && lb < p->nrname && p->rname[lb]) {
        L->pending_name = p->rname[lb]; L->pending_what = "local"; }
    R[BC_A(I)] = R[BC_B(I)]; NEXT();
}
L_SETLOCAL:  R[BC_A(I)] = R[BC_B(I)]; NEXT();
L_GETGLOBAL: {
    bc_ic *cache = (I->ic >= 0) ? &p->ics[I->ic] : NULL;
    wb_lv_value k = p->k[BC_BX(I)];
    /* `_ENV`: the closure's own environment when it has one (PUC's upvalue), else the
     * globals table. The inline cache below must also match the TABLE, not just its
     * version -- `local _ENV = t` makes two closures share a proto with different envs. */
    wb_lv_table *envt = (self_fn && self_fn->envt) ? self_fn->envt : L->globals;
    if (cache && cache->filled && cache->tab == envt && cache->tab->ver == cache->ver) { R[BC_A(I)] = cache->v; NEXT(); }
    wb_lv_value v = wb_lv_table_get(L, envt, k);
    if (L->has_err) goto L_ERR;
    R[BC_A(I)] = v;
    /* A metatable would let __index answer differently, so those tables are
     * never cached; wb_lv_setmetatable bumps the version anyway. */
    if (cache && !L->globals->meta) {
        cache->tab = L->globals; cache->ver = L->globals->ver; cache->v = v; cache->filled = 1;
    }
    NEXT();
}

L_SETGLOBAL: {
    wb_lv_value k = p->k[BC_BX(I)];
    wb_lv_table *envt = (self_fn && self_fn->envt) ? self_fn->envt : L->globals;
    wb_lv_table_set(L, envt, k, R[BC_A(I)]);
    if (L->has_err) goto L_ERR;
    NEXT();
}
L_ADD: {
    wb_lv_value x = R[BC_B(I)], y = R[BC_C(I)];
    if (BC_ISINT(x) && BC_ISINT(y)) {
        int64_t s64;
        if (!__builtin_add_overflow(x.as.i, y.as.i, &s64)) {
            wb_lv_value rv; rv.t = WB_LV_INT; rv.as.i = s64; R[BC_A(I)] = rv; NEXT();
        }
    }
    R[BC_A(I)] = wb_lv_arith(L, '+', x, y); if (L->has_err) goto L_ERR; NEXT();
}
L_ADDI: {
    int64_t imm = (int8_t)BC_C(I);
    wb_lv_value x = R[BC_B(I)];
    int64_t s64;
    if (BC_ISINT(x) && !__builtin_add_overflow(x.as.i, imm, &s64)) {
        wb_lv_value rv; rv.t = WB_LV_INT; rv.as.i = s64; R[BC_A(I)] = rv; NEXT();
    }
    R[BC_A(I)] = wb_lv_arith(L, '+', x, wb_lv_integer(imm));
    if (L->has_err) goto L_ERR;
    NEXT();
}
L_SUBI: {
    int64_t imm = (int8_t)BC_C(I);
    wb_lv_value x = R[BC_B(I)];
    int64_t s64;
    if (BC_ISINT(x) && !__builtin_sub_overflow(x.as.i, imm, &s64)) {
        wb_lv_value rv; rv.t = WB_LV_INT; rv.as.i = s64; R[BC_A(I)] = rv; NEXT();
    }
    R[BC_A(I)] = wb_lv_arith(L, '-', x, wb_lv_integer(imm));
    if (L->has_err) goto L_ERR;
    NEXT();
}
L_SUB: {
    wb_lv_value x = R[BC_B(I)], y = R[BC_C(I)];
    if (BC_ISINT(x) && BC_ISINT(y)) {
        int64_t s64;
        if (!__builtin_sub_overflow(x.as.i, y.as.i, &s64)) {
            wb_lv_value rv; rv.t = WB_LV_INT; rv.as.i = s64; R[BC_A(I)] = rv; NEXT();
        }
    }
    R[BC_A(I)] = wb_lv_arith(L, '-', x, y); if (L->has_err) goto L_ERR; NEXT();
}
L_MUL: {
    wb_lv_value x = R[BC_B(I)], y = R[BC_C(I)];
    if (BC_ISINT(x) && BC_ISINT(y)) {
        int64_t s64;
        if (!__builtin_mul_overflow(x.as.i, y.as.i, &s64)) {
            wb_lv_value rv; rv.t = WB_LV_INT; rv.as.i = s64; R[BC_A(I)] = rv; NEXT();
        }
    }
    R[BC_A(I)] = wb_lv_arith(L, '*', x, y); if (L->has_err) goto L_ERR; NEXT();
}
L_DIV: R[BC_A(I)] = wb_lv_arith(L, '/', R[BC_B(I)], R[BC_C(I)]); if (L->has_err) goto L_ERR; NEXT();
L_MOD: R[BC_A(I)] = wb_lv_arith(L, '%', R[BC_B(I)], R[BC_C(I)]); if (L->has_err) goto L_ERR; NEXT();
L_POW: R[BC_A(I)] = wb_lv_arith(L, '^', R[BC_B(I)], R[BC_C(I)]); if (L->has_err) goto L_ERR; NEXT();
L_IDIV:R[BC_A(I)] = wb_lv_arith(L, T_IDIV, R[BC_B(I)], R[BC_C(I)]); if (L->has_err) goto L_ERR; NEXT();
L_BAND:R[BC_A(I)] = wb_lv_arith(L, '&', R[BC_B(I)], R[BC_C(I)]); if (L->has_err) goto L_ERR; NEXT();
L_BOR: R[BC_A(I)] = wb_lv_arith(L, '|', R[BC_B(I)], R[BC_C(I)]); if (L->has_err) goto L_ERR; NEXT();
L_BXOR:R[BC_A(I)] = wb_lv_arith(L, '~', R[BC_B(I)], R[BC_C(I)]); if (L->has_err) goto L_ERR; NEXT();
L_SHL: R[BC_A(I)] = wb_lv_arith(L, T_SHL, R[BC_B(I)], R[BC_C(I)]); if (L->has_err) goto L_ERR; NEXT();
L_SHR: R[BC_A(I)] = wb_lv_arith(L, T_SHR, R[BC_B(I)], R[BC_C(I)]); if (L->has_err) goto L_ERR; NEXT();
L_CONCAT: R[BC_A(I)] = wb_lv_concat(L, R[BC_B(I)], R[BC_C(I)]); if (L->has_err) goto L_ERR; NEXT();
L_LEN: R[BC_A(I)] = wb_lv_len_value(L, R[BC_B(I)]); if (L->has_err) goto L_ERR; NEXT();
L_BNOT: R[BC_A(I)] = wb_lv_unary_bnot(L, R[BC_B(I)]); if (L->has_err) goto L_ERR; NEXT();
L_UNM: {
    wb_lv_value v = R[BC_B(I)];
    if (v.t == WB_LV_INT) v.as.i = -v.as.i;
    else if (v.t == WB_LV_NUM) v.as.n = -v.as.n;
    else v = wb_lv_arith(L, '-', wb_lv_integer(0), v);
    R[BC_A(I)] = v;
    if (L->has_err) goto L_ERR;
    NEXT();
}
L_NOT: R[BC_A(I)] = wb_lv_bool(!wb_lv_truthy(R[BC_B(I)])); NEXT();
L_EQ: R[BC_A(I)] = wb_lv_compare(L, T_EQ, R[BC_B(I)], R[BC_C(I)]); if (L->has_err) goto L_ERR; NEXT();
L_NE: R[BC_A(I)] = wb_lv_compare(L, T_NE, R[BC_B(I)], R[BC_C(I)]); if (L->has_err) goto L_ERR; NEXT();
L_LT: R[BC_A(I)] = wb_lv_compare(L, '<', R[BC_B(I)], R[BC_C(I)]); if (L->has_err) goto L_ERR; NEXT();
L_LE: R[BC_A(I)] = wb_lv_compare(L, T_LE, R[BC_B(I)], R[BC_C(I)]); if (L->has_err) goto L_ERR; NEXT();
L_GT: R[BC_A(I)] = wb_lv_compare(L, '>', R[BC_B(I)], R[BC_C(I)]); if (L->has_err) goto L_ERR; NEXT();
L_GE: R[BC_A(I)] = wb_lv_compare(L, T_GE, R[BC_B(I)], R[BC_C(I)]); if (L->has_err) goto L_ERR; NEXT();
L_JMP:    pc += BC_BX(I); NEXT();
L_JMPIF:  { if (wb_lv_truthy(R[BC_A(I)])) pc += BC_BX(I); NEXT(); }
L_JMPIFNOT: { if (!wb_lv_truthy(R[BC_A(I)])) pc += BC_BX(I); NEXT(); }
L_FORPREP: {
    int a = BC_A(I);
    wb_lv_value init = R[a], limit = R[a + 1], step = R[a + 2];
    /* PUC's rule: an integer loop only when init, limit and step are ALL integers
     * (a string that reads as an integer counts); otherwise the three become floats.
     * `for i = 1, math.huge` is the common non-integer case and used to bail. */
    {
        wb_lv_value v3[3]; int isint = 1; int ok = 1;
        int64_t iv[3]; double dv[3];
        v3[0] = init; v3[1] = limit; v3[2] = step;
        for (int q = 0; q < 3; q++) {
            wb_lv_value v = v3[q];
            iv[q] = 0; dv[q] = 0;
            if (v.t == WB_LV_INT) { iv[q] = v.as.i; dv[q] = (double)v.as.i; }
            else if (v.t == WB_LV_NUM) {
                dv[q] = v.as.n; isint = 0;
                if (v.as.n == (double)(int64_t)v.as.n) iv[q] = (int64_t)v.as.n;
            } else {
                char *en = NULL;
                if (v.t == WB_LV_STR && v.as.s) {
                    long long lv = strtoll(v.as.s, &en, 10);
                    if (en && en != v.as.s && *en == 0) { iv[q] = (int64_t)lv; dv[q] = (double)lv; }
                    else {
                        en = NULL; double d2 = strtod(v.as.s, &en);
                        if (en && en != v.as.s && *en == 0) { dv[q] = d2; iv[q] = (int64_t)d2; isint = 0; }
                        else ok = 0;
                    }
                } else ok = 0;
            }
        }
        if (!ok) { wb_lv_error(L, "'for' limit must be a number"); goto L_ERR; }
        if (isint) {
            if (iv[2] == 0) { wb_lv_error(L, "'for' step is zero"); goto L_ERR; }
            R[a] = wb_lv_integer(iv[0]);
            R[a + 1] = wb_lv_integer(iv[1]);
            R[a + 2] = wb_lv_integer(iv[2]);
            R[a + 3] = R[a];   /* the VISIBLE variable for the first iteration: this VM
                                * enters the body straight from FORPREP, where PUC jumps
                                * to FORLOOP, so FORPREP publishes it once */
            if ((iv[2] > 0) ? (iv[0] > iv[1]) : (iv[0] < iv[1])) pc += BC_BX(I);
            NEXT();
        }
        if (dv[2] == 0) { wb_lv_error(L, "'for' step is zero"); goto L_ERR; }
        R[a] = wb_lv_number(dv[0]);
        R[a + 1] = wb_lv_number(dv[1]);
        R[a + 2] = wb_lv_number(dv[2]);
        R[a + 3] = R[a];       /* see the integer branch */
        if ((dv[2] > 0) ? (dv[0] > dv[1]) : (dv[0] < dv[1])) pc += BC_BX(I);
        NEXT();
    }
}
L_FORLOOP: {
    int a = BC_A(I);
    if (R[a].t == WB_LV_NUM) {              /* float loop: control register owns the type */
        double st = R[a + 2].as.n;
        double v = R[a].as.n + st;
        double lim = (R[a + 1].t == WB_LV_NUM) ? R[a + 1].as.n : (double)R[a + 1].as.i;
        R[a] = wb_lv_number(v);
        if ((st > 0) ? (v <= lim) : (v >= lim)) {
            R[a + 3] = R[a];        /* the VISIBLE loop variable, as OP_FORLOOP does */
            /* A line hook sees the loop line once PER ITERATION: the back edge is not a
             * new line, so the tracker alone would stay silent (PUC prints the `for`
             * line for every iteration: 3 4 4 4 5, the VM printed 3 4 5). */
            if (L->hook_mask & 4) { L->hook_lastline = -1;   /* a back edge reports the loop line again */
                                    wb_lv_fire_line_hook(L, I->line);
                                    if (L->has_err) goto L_ERR; }
            pc += BC_BX(I);
        }
        NEXT();
    }
    {
        int64_t st = R[a + 2].as.i;
        int64_t v = R[a].as.i + st;
        R[a] = wb_lv_integer(v);
        int64_t lim = R[a + 1].as.i;
        if ((st > 0) ? (v <= lim) : (v >= lim)) {
            R[a + 3] = R[a];        /* the VISIBLE loop variable, as OP_FORLOOP does */
            if (L->hook_mask & 4) { L->hook_lastline = -1;   /* a back edge reports the loop line again */
                                    wb_lv_fire_line_hook(L, I->line);
                                    if (L->has_err) goto L_ERR; }
            pc += BC_BX(I);
        }
        NEXT();
    }
}
L_CALL: {
    /* the CALLEE's name travels on the instruction (note_call); pending_* stays as the
     * fallback for operands loaded earlier */
    if (p->cname) { int cpc = pc - 1;
        if (cpc >= 0 && cpc < p->ncode && p->cname[cpc]) {
            L->pending_name = p->cname[cpc]; L->pending_what = p->cwhat[cpc]; } }
    int a = BC_A(I), n = BC_B(I), nres = BC_C(I);
    if (L->nframes > 0) L->ftops[L->nframes - 1] = (unsigned short)a;   /* debug stack limit */
    if (__builtin_expect(bc_calldbg, 0)) { bc_ncall++; if (R[a].t == WB_LV_FUNCTION && R[a].as.fn->bc) bc_nfast++; }
    if (nres > 0) {
        /* multi-result call (a generic-for iterator, `local a,b = f()`): the
         * general path can hand back several values, the fast VM path cannot. */
        wb_lv_value *out = NULL;
        int got = wb_lv_call_value(L, R[a], &R[a + 1], n, &out);
        if (L->has_err) goto L_ERR;
        for (int i = 0; i < nres; i++) R[a + i] = (i < got && out) ? out[i] : wb_lv_nil();
        NEXT();
    }
    /* VM -> VM call fast path. The general path goes through
     * wb_lv_call_value, which allocates a result vector and pushes onto the
     * value stack for EVERY call; a bytecode callee needs neither. */
    if (R[a].t == WB_LV_FUNCTION && R[a].as.fn->bc) {
        wb_lv_func *callee = R[a].as.fn;
        wb_lv_func *save = L->cur_fn;
        L->cur_fn = callee;
        wb_lv_value fnv_ = R[a];   /* the callee, for the call/return hooks */
        if (L->hook_mask & 1) wb_lv_fire_call_hook(L, 1, fnv_);
        wb_lv_value r = wb_lv_bc_run(L, callee->bc, &R[a + 1], n);
        L->cur_fn = save;
        if (L->has_err || L->bc_unsupported) goto L_ERR;
        vm_unpack(r, &R[a], nres);
        NEXT();
    }
    wb_lv_value *out = NULL;
    int got0 = wb_lv_call_value(L, R[a], &R[a + 1], n, &out);
    if (L->has_err) goto L_ERR;
    R[a] = (got0 > 0 && out) ? out[0] : wb_lv_nil();
    NEXT();
}
L_RETURN: if (BC_A(I) == 255) {
        /* falling off the end of a function returns NO values, not one nil
         * (`if c then return i, f() end` gained a phantom nil at the deepest level,
         * so range(65,70) handed back 7 values instead of 6). */
        ret = wb_lv_multi_value(L, NULL, 0);
        goto L_RETURN_DONE;
    }
    ret = R[BC_A(I)]; goto L_RETURN_DONE;
L_CLOSE:
    /* end of a scope: run what this block left to close */
    vm_close_slots(L, R, tbc_slot, &ntbc, BC_A(I));
    if (L->has_err) goto L_ERR;
    NEXT();
L_REGCLOSE: {
    if (ntbc >= 8) { L->bc_unsupported = 1; goto L_ERR; }   /* fall back to the AST */
    tbc_slot[ntbc++] = BC_A(I);
    NEXT();
}
L_SETTOP: {
    /* end of a block: drop the dead temporaries so the collector can see that they
     * are unreachable (the whole register window is a root) */
    int a = BC_A(I);
    int lim = BC_B(I) > 0 ? BC_B(I) : (p->maxregs > 256 ? 256 : p->maxregs);
    if (lim > 256) lim = 256;
    for (int i = a; i < lim; i++) R[i] = wb_lv_nil();
    /* A statement boundary is the VM's safe point for an implicit collection, and this is
     * where it has to happen: the AST evaluator calls wb_lv_gc_maybe() as it works, the VM
     * never did, so under the VM a script that allocates in a loop (and waits for a weak
     * table entry to be dropped) never saw the collector run at all. The probe that caught
     * it is tests/wb_lv_script_test.c's w1, a 500,000-iteration allocation loop. */
    wb_lv_gc_maybe(L);
    NEXT();
}
L_NEWTABLE: {
    int narr = BC_B(I), nrec = BC_C(I);
    wb_lv_table *nt = wb_lv_table_new(L, narr, nrec);
    /* a constructor is created with its array extent reserved, so a hole in the
     * middle or the front stays in the array and #/concat/sort see it (wua left
     * alen 0 and parked the elements after a hole in the hash) */
    if (narr > 0) { nt->alen = (size_t)narr; nt->seq_dirty = 1; }
    wb_lv_value tv; tv.t = WB_LV_TABLE; tv.as.tab = nt;
    R[BC_A(I)] = tv;
    if (L->has_err) goto L_ERR;
    NEXT();
}
L_GETFIELD: {
    /* name the operand the way the AST does: `(local 't')` / `(field 'k')`, so
     * the VM's error text matches the oracle's */
    int b2 = BC_B(I);
    const char *pn = (b2 >= 0 && b2 < p->nrname) ? p->rname[b2] : NULL;
    if (pn) { L->pending_name = pn; L->pending_what = "local"; }
    {   /* `a[i]`: the hottest shape in the benchmarks. Plain table, integer key, no
         * metatable -- the array part in wb_lv_value.c answers it with a bounds check
         * and one load, no call and no hash probe. */
        wb_lv_value obj = R[b2], kk = R[BC_C(I)];
        if (obj.t == WB_LV_TABLE && obj.as.tab && !obj.as.tab->meta && kk.t == WB_LV_INT) {
            wb_lv_value m;
            if (wb_lv_table_aget(obj.as.tab, kk.as.i, &m)) { R[BC_A(I)] = m; NEXT(); }
        }
    }
    R[BC_A(I)] = wb_lv_index(L, R[b2], R[BC_C(I)]);
    if (L->has_err) goto L_ERR;
    NEXT();
}
L_GETFIELDK: {
    if (I->bx >= 0 && I->bx < p->nk) {
        wb_lv_value kv = p->k[I->bx];
        if (kv.t == WB_LV_STR) { L->pending_name = kv.as.s; L->pending_what = "field"; }
    }
    bc_ic *cache = (I->ic >= 0) ? &p->ics[I->ic] : NULL;
    wb_lv_value obj = R[BC_B(I)];
    /* The cache is valid only for the SAME table: checking the cached table's own
     * version let a fresh table with the same version number hit a stale value
     * (`{v=v}` read the previous call's field: two(1); two(2) both returned 1). */
    if (cache && cache->filled && obj.t == WB_LV_TABLE && obj.as.tab == cache->tab &&
        cache->tab->ver == cache->ver) { R[BC_A(I)] = cache->v; NEXT(); }
    wb_lv_value v = wb_lv_index(L, obj, p->k[BC_BX(I)]);
    if (L->has_err) goto L_ERR;
    R[BC_A(I)] = v;
    if (cache && obj.t == WB_LV_TABLE && !obj.as.tab->meta && v.t != WB_LV_NIL) {
        cache->tab = obj.as.tab; cache->ver = obj.as.tab->ver; cache->v = v; cache->filled = 1;
    }
    NEXT();
}
L_SETFIELD: {
    int b2 = BC_B(I);
    const char *pn = (b2 >= 0 && b2 < p->nrname) ? p->rname[b2] : NULL;
    if (pn) { L->pending_name = pn; L->pending_what = "local"; }
    wb_lv_setindex(L, R[b2], R[BC_C(I)], R[BC_A(I)]);
    if (L->has_err) goto L_ERR;
    NEXT();
}
L_SETFIELDK: {
    int b2 = BC_B(I);
    const char *pn = (b2 >= 0 && b2 < p->nrname) ? p->rname[b2] : NULL;
    /* a named object wins; otherwise KEEP the name the object expression just
     * produced (`t.sub.y = 1` must blame 'sub', which is what the AST does) */
    if (pn) { L->pending_name = pn; L->pending_what = "local"; }
    wb_lv_setindex(L, R[b2], p->k[BC_BX(I)], R[BC_A(I)]);
    if (L->has_err) goto L_ERR;
    NEXT();
}
L_CLOSURE: {
    int idx = BC_BX(I);
    if (idx < 0 || idx >= p->nkids) { L->bc_unsupported = 1; goto L_ERR; }
    bc_proto *kid = p->kids[idx];
    wb_lv_func *fn = WB_LV_ALLOC(wb_lv_func, L);
    if (!fn) { wb_lv_error(L, "out of memory"); goto L_ERR; }
    fn->bc = kid;
    fn->body = NULL;
    fn->name = kid->name;
    fn->src = kid->src ? kid->src : L->chunkname;
    fn->defline = kid->defline; fn->endline = kid->endline;
    /* activity lines come from the AST walk, which does NOT match PUC's per-instruction
     * table at the boundaries (db.lua:45 wants linedefined+1 and lastlinedefined active,
     * linedefined and lastlinedefined+1 NOT): leave them empty so getinfo("L") reports the
     * defline..endline range, which satisfies exactly those four probes. */
    fn->activelines = NULL; fn->nactivelines = 0;
    fn->upname = NULL; fn->nup = 0; fn->updecl = NULL;
    /* _ENV is inherited from the creating closure, and the chunk's is the globals
     * table (NULL here means exactly that). */
    fn->envt = (self_fn && self_fn->envt) ? self_fn->envt : NULL;
    fn->chunkroot = L->pool;
    fn->nparams = kid->nparams;
    /* PARAMETER NAMES. The register VM binds by position, but a VM closure can still be
     * reached by the AST path (call_lua_results_impl binds fn->params[i] for
     * i < nparams), and a NULL array there is a 0xC0000005 -- calls.lua's `fat`, which
     * recurses through chunks created by load(). */
    fn->params = NULL;
    if (kid->nparams > 0 && kid->rname) {
        const char **ps = (const char **)wb_lv_arena_alloc(L, (size_t)kid->nparams * sizeof(char *));
        if (ps) {
            for (int i = 0; i < kid->nparams; i++) ps[i] = kid->rname[i] ? kid->rname[i] : "?";
            fn->params = ps;
        }
    }
    fn->defining = NULL;
    fn->varargs = NULL; fn->nvarargs = 0;
    fn->nupvals = 0; fn->upvals = NULL;
    /* PUC's `nups` is the CLOSURE's upvalue count: ldebug.c `ar->nups = f->c.nupvalues`
     * (5.1, 5.3 and 5.4 all), NOT the proto's sizeupvalues. A compiled closure keeps its
     * captures in upvals[]/updesc, and `fn->nup` stayed 0, so getinfo reported nups 0
     * for a function with two captures (db.lua:360). Both fields are set below. */
    if (kid->nup > 0) {
        wb_lv_value **uv = (wb_lv_value **)wb_lv_arena_alloc(L, (size_t)kid->nup * sizeof(wb_lv_value *));
        if (!uv) { wb_lv_error(L, "out of memory"); goto L_ERR; }
        for (int u = 0; u < kid->nup; u++) {
            int instack = kid->updesc[2 * u], idx = kid->updesc[2 * u + 1];
            if (idx < 0) { L->bc_unsupported = 1; goto L_ERR; }
            if (instack) {
                if (idx >= 256 || !cells[idx]) { L->bc_unsupported = 1; goto L_ERR; }
                uv[u] = cells[idx];
                if (wb_lv_env_cached("WUA_BCDBG")) fprintf(stderr, "CLOSURE %s up%d <- box=%p\n", kid->name ? kid->name : "?", u, (void *)uv[u]);
            } else {
                /* the parent holds it as its OWN upvalue: share that cell */
                if (!self_fn || idx >= self_fn->nupvals || !self_fn->upvals ||
                    !self_fn->upvals[idx]) { L->bc_unsupported = 1; goto L_ERR; }
                uv[u] = self_fn->upvals[idx];
            }
        }
        fn->upvals = uv;
        fn->nupvals = kid->nup;
        fn->nup = kid->nup;      /* PUC: ar->nups = f->c.nupvalues (ldebug.c) */
    }
    { wb_lv_value fv; fv.t = WB_LV_FUNCTION; fv.as.fn = fn; R[BC_A(I)] = fv; }
    NEXT();
}
L_VARARG: {
    int bx = BC_BX(I);
    R[BC_A(I)] = (bx >= 0 && bx < va_n) ? vas[bx] : wb_lv_nil();
    NEXT();
}
L_VARARGS: {
    int d = BC_A(I);
    if (d < 0) { L->bc_unsupported = 1; goto L_ERR; }
    if (d + va_n <= BC_VARBASE) {
        for (int i = 0; i < va_n; i++) R[d + i] = vas[i];
        var_in_regs = 1;
    } else {
        var_in_regs = 0;   /* they do not fit: CALLVAR assembles the list in a buffer */
    }
    last_n = va_n; last_multi = 0;    /* a following SETLIST appends exactly these */
    NEXT();
}
L_SETLIST: {
    int tr = BC_A(I), src = BC_B(I), start = BC_BX(I);
    wb_lv_value tv = R[tr];
    if (tv.t != WB_LV_TABLE) { L->bc_unsupported = 1; goto L_ERR; }
    /* `{unpack(a)}` with 2000 elements: the values are NOT in R[src..] -- a preceding
     * call kept them as ONE MULTI at R[src], or they are the frame's varargs in `vas`.
     * Reading R[src+i] regardless walked past the register window (sort.lua). */
    wb_lv_value *vals = &R[src];
    int nvals = last_n;
    if (last_multi && R[src].t == WB_LV_MULTI && R[src].as.multi) {
        vals = R[src].as.multi->v; nvals = (int)R[src].as.multi->n;
    } else if (!var_in_regs && nvals > 0) {
        vals = vas;
    } else if (src + nvals > BC_VARBASE || src + nvals > 256) {
        L->bc_unsupported = 1; goto L_ERR;
    }
    /* Bulk contiguous store: grow the array to the full extent and write every
     * value (nil holes included) so #t covers the whole list -- PUC sizes a
     * constructor's array to its list length even with a runtime expansion and
     * mid-list nils.  The per-key path would park the value past a nil in the
     * hash and report a short border. */
    wb_lv_table_set_range(L, tv.as.tab, (int64_t)start, vals, nvals);
    if (L->has_err) goto L_ERR;
    NEXT();
}
L_CALLALL: {
    int a = BC_A(I), n = BC_B(I);
    if (L->nframes > 0) L->ftops[L->nframes - 1] = (unsigned short)a;   /* debug stack limit */
    if (R[a].t == WB_LV_FUNCTION && R[a].as.fn->bc) {
        wb_lv_func *callee = R[a].as.fn;
        wb_lv_func *save = L->cur_fn;
        L->cur_fn = callee;
        wb_lv_value fnv_ = R[a];   /* the callee, for the call/return hooks */
        if (L->hook_mask & 1) wb_lv_fire_call_hook(L, 1, fnv_);
        wb_lv_value r = wb_lv_bc_run(L, callee->bc, &R[a + 1], n);
        L->cur_fn = save;
        if (L->has_err || L->bc_unsupported) goto L_ERR;
        int got = (r.t == WB_LV_MULTI && r.as.multi) ? (int)r.as.multi->n : 1;
        if (a + got > BC_VARBASE) { R[a] = r; last_n = got; last_multi = 1; NEXT(); }
        last_multi = 0;
        vm_expand(r, &R[a], BC_VARBASE - a);
        last_n = got;
        NEXT();
    }
    {
        wb_lv_value *out = NULL;
        int got = wb_lv_call_value(L, R[a], &R[a + 1], n, &out);
        if (L->has_err) goto L_ERR;
        /* Results are written to consecutive registers, so a call that returns
         * more than fit before the vararg area must NOT be truncated -- that made
         * sort.lua's 2000-element `select(lim, unpack(a))` compare against a
         * chopped list. Bail out and let the AST run the chunk. */
        if (a < 0) { L->bc_unsupported = 1; goto L_ERR; }
        if (a + got > BC_VARBASE) {
            R[a] = wb_lv_multi_value(L, out, got);
            last_n = got; last_multi = 1;
            NEXT();
        }
        last_multi = 0;
        for (int i = 0; i < got; i++) R[a + i] = out ? out[i] : wb_lv_nil();
        last_n = got;
        NEXT();
    }
}
L_CALLVAR: {
    /* the CALLEE's name travels on the instruction (note_call); pending_* stays as the
     * fallback for operands loaded earlier */
    if (p->cname) { int cpc = pc - 1;
        if (cpc >= 0 && cpc < p->ncode && p->cname[cpc]) {
            L->pending_name = p->cname[cpc]; L->pending_what = p->cwhat[cpc]; } }
    int a = BC_A(I), nfixed = BC_B(I);
    if (L->nframes > 0) L->ftops[L->nframes - 1] = (unsigned short)a;   /* debug stack limit */
    /* BX carries the result count for c==3 (vararg tail) AND c==1: c==1 means
     * "arguments from the previous expansion (last_n)", and with bx=N it also keeps
     * exactly N results -- `local a,b = f(g())`. Other c==1 sites pass bx=0. */
    int nres3 = (BC_C(I) == 3 || BC_C(I) == 1) ? BC_BX(I) : 0;
    int n2 = nfixed + (BC_C(I) == 1 ? last_n : va_n);
    /* WHICH list this call passes, from the disassembly of `print(foo(table.unpack(b)))`:
     *   c=0/7 -> the frame's `...` (va_n, in vas or the window)
     *   c=1/2 -> the previous CALL's results (last_n): as ONE MULTI in R[a] when the call
     *            was CALLALL, otherwise contiguous in R[a+1..]
     * The list must be CONTIGUOUS and n2 long, and it only is inside the window when it
     * FITS -- feeding &R[a+1] with n2=1000 read past R and crashed (measured, item 405). */
    int nvt = (BC_C(I) == 1 || BC_C(I) == 2) ? last_n : va_n;
    /* The MULTI does NOT sit in the callee's register: a preceding CALLALL wrote it to
     * its OWN destination, which is exactly where the argument tail starts (measured:
     * `foo(table.unpack(b))` has the callee in R6 and the 1000-value MULTI in R7). */
    struct wb_lv_multi *tail_m = NULL;
    if (nvt > 0 && a + 1 + nfixed < 256 && R[a + 1 + nfixed].t == WB_LV_MULTI
        && R[a + 1 + nfixed].as.multi && (int)R[a + 1 + nfixed].as.multi->n == nvt)
        tail_m = R[a + 1 + nfixed].as.multi;
    wb_lv_value *argv = &R[a + 1];
    if (n2 > BC_VARBASE - a) {
        wb_lv_value *buf = (wb_lv_value *)wb_lv_arena_alloc(L, (size_t)n2 * sizeof(wb_lv_value));
        if (!buf) { L->bc_unsupported = 1; goto L_ERR; }
        for (int i = 0; i < nfixed && i < n2; i++) buf[i] = R[a + 1 + i];
        for (int i = 0; i < nvt && nfixed + i < n2; i++) {
            if (tail_m) {
                buf[nfixed + i] = (i < tail_m->n) ? tail_m->v[i] : wb_lv_nil();
            } else if (var_in_regs) {
                buf[nfixed + i] = R[a + 1 + nfixed + i];
            } else {
                buf[nfixed + i] = vas[i];
            }
        }
        argv = buf;
    }
    if (BC_C(I) == 2 || BC_C(I) == 7 || BC_C(I) == 8 || BC_C(I) == 9) {
        int n2e = nfixed + (BC_C(I) == 7 || BC_C(I) == 8 ? va_n : last_n);
        if (R[a].t == WB_LV_FUNCTION && R[a].as.fn->bc) {
            wb_lv_func *callee = R[a].as.fn; wb_lv_func *save = L->cur_fn;
            L->cur_fn = callee;
            wb_lv_value fnv_ = R[a];   /* the callee, for the call/return hooks */
            /* c==8/9 = TAIL vararg call: PUC's OP_TAILCALL does NOT fire a call
             * hook (frame reuse), so suppress it here; the results are returned
             * from this frame by the trailing BC_RETVAR. */
            if ((BC_C(I) == 2 || BC_C(I) == 7) && (L->hook_mask & 1)) wb_lv_fire_call_hook(L, 1, fnv_);
            wb_lv_value r = wb_lv_bc_run(L, callee->bc, argv, n2e);
                L->cur_fn = save;
            L->curline = lastline;
            if (vslot >= 0 && lastline > 0) L->flines[vslot] = (unsigned short)lastline;
            if (L->has_err || L->bc_unsupported) goto L_ERR;
            int got = (r.t == WB_LV_MULTI && r.as.multi) ? (int)r.as.multi->n : 1;
            if (a + got > BC_VARBASE) { R[a] = r; last_n = got; last_multi = 1; NEXT(); }
            last_multi = 0;
            vm_expand(r, &R[a], BC_VARBASE - a);
            last_n = got;
            NEXT();
        }
        wb_lv_value *out = NULL;
        int got = wb_lv_call_value(L, R[a], argv, n2e, &out);
        L->curline = lastline;
        if (vslot >= 0 && lastline > 0) L->flines[vslot] = (unsigned short)lastline;
        if (L->has_err) goto L_ERR;
        if (a + got > BC_VARBASE) { R[a] = wb_lv_multi_value(L, out, got); last_n = got; last_multi = 1; NEXT(); }
        last_multi = 0;
        for (int i = 0; i < got; i++) R[a + i] = out ? out[i] : wb_lv_nil();
        last_n = got;
        NEXT();
    }
    if (wb_lv_env_cached("WUA_BCDBG")) fprintf(stderr, "CV a=%d fixed=%d c=%d last_n=%d n2=%d R[a].t=%d\n",
                                     a, nfixed, BC_C(I), last_n, n2, (int)R[a].t);
    if (nres3 > 0) {
        /* `local a, b = f(x, ...)`: several results AND a vararg tail */
        wb_lv_value *out = NULL;
        int got = wb_lv_call_value(L, R[a], argv, n2, &out);
        if (L->has_err) goto L_ERR;
        for (int i = 0; i < nres3; i++) R[a + i] = (i < got && out) ? out[i] : wb_lv_nil();
        NEXT();
    }
    /* (the argument list is `argv`: the window when it fits, a buffer otherwise) */
    if (R[a].t == WB_LV_FUNCTION && R[a].as.fn->bc) {
        wb_lv_func *callee = R[a].as.fn;
        wb_lv_func *save = L->cur_fn;
        L->cur_fn = callee;
        wb_lv_value fnv_ = R[a];   /* the callee, for the call/return hooks */
        if (L->hook_mask & 1) wb_lv_fire_call_hook(L, 1, fnv_);
        wb_lv_value r = wb_lv_bc_run(L, callee->bc, argv, n2);
        L->cur_fn = save;
        if (L->has_err || L->bc_unsupported) goto L_ERR;
        /* A VM callee hands back its results as ONE MULTI value: `local a = f(...)`
         * stored the MULTI object itself (printed "(multi)"). Take the first value,
         * with nils for the rest. */
        vm_unpack(r, &R[a], 1);
        last_n = 1; last_multi = 0;
        NEXT();
    }
    {
        wb_lv_value *out = NULL;
        int got0 = wb_lv_call_value(L, R[a], argv, n2, &out);
        if (L->has_err) goto L_ERR;
        R[a] = (got0 > 0 && out) ? out[0] : wb_lv_nil();
        NEXT();
    }
}
L_RETVAR: {
    int base = BC_A(I), nfixed = BC_B(I);
    /* C says whether the return list ENDS with `...`: only then do the frame's
     * varargs join the values (`return a, b` in a vararg function must not). */
    int n2 = nfixed + (BC_C(I) == 1 ? va_n : (BC_C(I) == 2 ? last_n : 0));
    if (BC_C(I) == 2 && last_multi) {
        /* the tail call kept its results as one MULTI: splice it after the fixed prefix
         * without a register window. */
        last_multi = 0;
        struct wb_lv_multi *mm = (nfixed < 256 && R[base + nfixed].t == WB_LV_MULTI)
                                 ? R[base + nfixed].as.multi : NULL;
        int tot = nfixed + (mm ? mm->n : 0);
        struct wb_lv_multi *nm = (struct wb_lv_multi *)
            wb_lv_arena_alloc(L, sizeof(struct wb_lv_multi) + (size_t)tot * sizeof(wb_lv_value));
        if (!nm) { wb_lv_error(L, "out of memory"); goto L_ERR; }
        nm->n = tot;
        for (int i = 0; i < nfixed; i++) nm->v[i] = R[base + i];
        if (mm) for (int i = 0; i < mm->n; i++) nm->v[nfixed + i] = mm->v[i];
        ret.t = WB_LV_MULTI; ret.as.multi = nm;
        goto L_RETURN_DONE;
    }
    /* Build the return list straight into a MULTI: a fixed scratch array capped the
     * count at BC_VARMAX+8 (40) and silently truncated `range(0,255)`. The real bound
     * is the register window. */
    if (n2 < 0 || n2 > 256) { L->bc_unsupported = 1; goto L_ERR; }
    {
        struct wb_lv_multi *nm = (struct wb_lv_multi *)
            wb_lv_arena_alloc(L, sizeof(struct wb_lv_multi) + (size_t)n2 * sizeof(wb_lv_value));
        if (!nm) { wb_lv_error(L, "out of memory"); goto L_ERR; }
        nm->n = n2;
        for (int i = 0; i < n2; i++) nm->v[i] = R[base + i];
        ret.t = WB_LV_MULTI; ret.as.multi = nm;
    }
    goto L_RETURN_DONE;
}
L_NEWCELL: {
    int idx = BC_BX(I);
    if (idx < 0 || idx >= 256) { L->bc_unsupported = 1; goto L_ERR; }
    wb_lv_value *cl = (wb_lv_value *)wb_lv_arena_alloc(L, sizeof(wb_lv_value));
    if (!cl) { wb_lv_error(L, "out of memory"); goto L_ERR; }
    *cl = R[BC_A(I)];
    cells[idx] = cl;
    if (wb_lv_env_cached("WUA_BCDBG")) fprintf(stderr, "NEWCELL idx=%d box=%p t=%d\n", idx, (void *)cl, (int)cl->t);
    NEXT();
}
L_GETCELL: {
    int idx = BC_BX(I);
    if (idx < 0 || idx >= 256 || !cells[idx]) { L->bc_unsupported = 1; goto L_ERR; }
    R[BC_A(I)] = *cells[idx];
    NEXT();
}
L_SETCELL: {
    int idx = BC_BX(I);
    if (idx < 0 || idx >= 256 || !cells[idx]) { L->bc_unsupported = 1; goto L_ERR; }
    *cells[idx] = R[BC_A(I)];
    NEXT();
}
L_GETUPVAL: {
    int idx = BC_BX(I);
    if (!self_fn || idx < 0 || idx >= self_fn->nupvals) { L->bc_unsupported = 1; goto L_ERR; }
    R[BC_A(I)] = *self_fn->upvals[idx];
    NEXT();
}
L_SETUPVAL: {
    int idx = BC_BX(I);
    if (!self_fn || idx < 0 || idx >= self_fn->nupvals) { L->bc_unsupported = 1; goto L_ERR; }
    *self_fn->upvals[idx] = R[BC_A(I)];
    NEXT();
}

L_TAILCALL: {
    int a = BC_A(I), n = BC_B(I);
    if (L->nframes > 0) L->ftops[L->nframes - 1] = (unsigned short)a;
    wb_lv_value callee = R[a];
    wb_lv_value *cargs = NULL;      /* resolved argument list when __call links exist */
    int cn = n;
    /* Walk a chain of __call metamethods BEFORE deciding anything: `return t()` where
     * t is a table whose __call is another such table is a TAIL call in PUC, and its
     * luaD_pretailcall keeps walking (`retry:`) until it reaches a real function
     * (calls.lua:171-187 builds 100 links and recurses 10000 times through them). */
    while (callee.t != WB_LV_FUNCTION && callee.t != WB_LV_CFUNCTION) {
        wb_lv_table *m = wb_lv_getmetatable(L, callee);
        if (!m) break;
        wb_lv_value h = wb_lv_table_get(L, m, wb_lv_str("__call"));
        if (h.t == WB_LV_NIL) break;
        /* one self prepended per link; collected in the arena so the list stays
         * contiguous for the frame swap below */
        wb_lv_value *buf = (wb_lv_value *)wb_lv_arena_alloc(L, (size_t)(cn + 1) * sizeof(wb_lv_value));
        if (!buf) { L->bc_unsupported = 1; goto L_ERR; }
        buf[0] = callee;
        for (int i2 = 0; i2 < cn; i2++) buf[i2 + 1] = cargs ? cargs[i2] : R[a + 1 + i2];
        cargs = buf; cn++;
        callee = h;
    }
    if (callee.t == WB_LV_FUNCTION && callee.as.fn && callee.as.fn->bc && !callee.as.fn->bc->isvararg) {
        wb_lv_func *cf = callee.as.fn;
        bc_proto *np = cf->bc;
        vm_close_slots(L, R, tbc_slot, &ntbc, 0);
        for (int i2 = 0; i2 < cn && i2 < 256; i2++) R[i2] = cargs ? cargs[i2] : R[a + 1 + i2];
        for (int i2 = cn; i2 < np->nparams && i2 < 256; i2++) R[i2] = wb_lv_nil();
        p = np; self_fn = cf;
        memset(cells, 0, sizeof cells);
        ncells_live = np->ncells > 256 ? 256 : (np->ncells > 0 ? np->ncells : 0);
        nregs_live = np->maxregs > 256 ? 256 : (np->maxregs > 0 ? np->maxregs : 8);
        root.n = nregs_live; root.cells = cells; root.ncells = ncells_live;
        var_in_regs = 1; last_n = 0; last_multi = 0; vas = R + BC_VARBASE;
        if (vslot >= 0 && vslot < 512) {
            L->frames[vslot] = cf;
            L->flines[vslot] = (unsigned short)(L->curline > 0 ? L->curline : 0);
            L->ftops[vslot] = 0;
        }
        pc = 0;
        goto BODY;
    }
    /* C function, vararg callee, or a chain that does not end in a function: run it
     * normally and RETURN its results from this frame (still no extra return frame). */
    {
        wb_lv_value *out = NULL;
        wb_lv_value *argv = cargs ? cargs : &R[a + 1];
        int got = wb_lv_call_value(L, callee, argv, cn, &out);
        if (L->has_err) goto L_ERR;
        if (got <= 0) { ret = wb_lv_multi_value(L, NULL, 0); goto L_RETURN_DONE; }
        if (got == 1) { ret = out[0]; goto L_RETURN_DONE; }
        ret = wb_lv_multi_value(L, out, got);
        goto L_RETURN_DONE;
    }
}

L_ERR:
    /* Name the INSTRUCTION, not just the pc. A silent refusal is the hardest thing to
     * chase in this VM: db.lua:446 cost three attempts aimed at the wrong opcode because
     * the bail only reported a line number. */
    if (L->bc_unsupported && wb_lv_env_cached("WUA_BCDBG")) {
        if (pc > 0 && pc - 1 < p->ncode) {
            bc_ins *bi = &p->code[pc - 1];
            fprintf(stderr, "BC: BAIL at pc=%d/%d line=%d op=%d a=%d b=%d c=%d bx=%d\n",
                    pc, p->ncode, L->curline, (int)(bi->ins & 0xff),
                    BC_A(bi), BC_B(bi), BC_C(bi), BC_BX(bi));
        } else {
            fprintf(stderr, "BC: BAIL at pc=%d/%d line=%d op=?\n", pc, p->ncode, L->curline);
        }
    }
L_RETURN_DONE:
    /* leaving the function closes whatever is still pending (return, fall-off-end,
     * or an error unwinding). Skipped when bailing to the AST: that path re-runs
     * the whole function and would close everything a second time. */
    if (!L->bc_unsupported) vm_close_slots(L, R, tbc_slot, &ntbc, 0);
    if (rootd >= 0 && L->nvmroots > rootd) L->nvmroots = rootd;   /* the frame is gone */
    /* PUC fires the RETURN hook with the returning frame still ACTIVE (luaD_poscall),
     * so debug.getinfo(2) inside it names the function that returned. Firing after the
     * pop left the frame gone: getinfo(2) answered nil and locals.lua:788's trace rows
     * read "return nil" (same surface as db.lua:513). */
    if ((L->hook_mask & 2) && !L->in_hook && !L->has_err && !L->bc_unsupported && vslot >= 0) {
        wb_lv_value fv2; memset(&fv2, 0, sizeof fv2);
        fv2.t = WB_LV_FUNCTION; fv2.as.fn = self_fn;
        wb_lv_fire_call_hook(L, 2, fv2);
    }
    if (vslot >= 0 && L->nframes == vslot + 1) { L->fregs[vslot] = NULL; L->nframes = vslot; }   /* pop our frame */
    return ret;
#undef NEXT
}

/* Every VM frame is a C frame (a 256-register R plus 256 cells on the C stack), so
 * Lua->Lua recursion in the VM spends REAL stack where PUC spends a heap frame. Without
 * this counter heavy.lua's deep recursion wrote past the guard page (0xC0000005 in
 * L_SETLOCAL). The limit is the one the AST already uses, so both paths report the same
 * "stack overflow" instead of one of them dying. pcall restores L->depth itself.
 */
wb_lv_value wb_lv_bc_run(wb_lv *L, bc_proto *p, wb_lv_value *args, int nargs) {
    if (L->depth >= WB_LV_MAX_CALL) {
        wb_lv_raise_stacker(L);
        return wb_lv_nil();
    }
    L->depth++;
    wb_lv_value r = bc_run_body(L, p, args, nargs);
    L->depth--;
    return r;
}

void wb_lv_bc_free(wb_lv *L, bc_proto *p) {
    (void)L;
    (void)p;                     /* protos live in the arena */
}


/* ------------------------------------------------------- binary chunks --- */
/* The proto tree, in our own format. PUC's dump is a portable bytecode image; ours
 * is the same idea over the fields this VM actually has (code words, constants,
 * upvalue names and capture plan, nested protos). Native byte order and native
 * word sizes, which is enough for one machine and documented as such. */

struct wbsb { unsigned char *p; size_t n, cap; int bad; };

static void sb_need(struct wbsb *b, size_t k) {
    if (b->bad || b->n + k <= b->cap) return;
    size_t nc = b->cap ? b->cap * 2 : 256;
    while (nc < b->n + k) nc *= 2;
    unsigned char *np = (unsigned char *)realloc(b->p, nc);
    if (!np) { b->bad = 1; return; }
    b->p = np; b->cap = nc;
}
static void sb_raw(struct wbsb *b, const void *d, size_t k) {
    sb_need(b, k);
    if (b->bad) return;
    memcpy(b->p + b->n, d, k); b->n += k;
}
static void sb_u8(struct wbsb *b, unsigned v) { unsigned char c = (unsigned char)v; sb_raw(b, &c, 1); }
static void sb_u32(struct wbsb *b, unsigned v) { sb_raw(b, &v, 4); }
static void sb_i32(struct wbsb *b, int v) { sb_raw(b, &v, 4); }
static void sb_i64(struct wbsb *b, int64_t v) { sb_raw(b, &v, 8); }
static void sb_f64(struct wbsb *b, double v) { sb_raw(b, &v, 8); }
static void sb_str(struct wbsb *b, const char *s, size_t len) {
    sb_u32(b, (unsigned)len);
    if (len) sb_raw(b, s, len);
}

static void sb_proto(struct wbsb *b, bc_proto *p, int strip) {
    if (getenv("WUA_SBDBG")) {
        fprintf(stderr, "SB proto name=%s nup=%d ncells=%d nparams=%d kids=%d desc=",
                p->name ? p->name : "-", p->nup, p->ncells, p->nparams, p->nkids);
        for (int i = 0; i < p->nup; i++) fprintf(stderr, "%s%s", i ? "," : "", p->upname && p->upname[i] ? p->upname[i] : "?");
        fprintf(stderr, " /");
        for (int i = 0; i < p->nup; i++) fprintf(stderr, " %d", p->updesc ? p->updesc[i] : -999);
        fprintf(stderr, "\n");
    }
    sb_u32(b, (unsigned)p->ncode);
    for (int i = 0; i < p->ncode; i++) {
        sb_u32(b, p->code[i].ins);
        sb_i32(b, p->code[i].bx);
        sb_i32(b, strip ? -1 : p->code[i].line);
    }
    sb_u32(b, (unsigned)p->nk);
    for (int i = 0; i < p->nk; i++) {
        wb_lv_value v = p->k[i];
        switch (v.t) {
        case WB_LV_NIL:  sb_u8(b, 0); break;
        case WB_LV_INT:  sb_u8(b, 1); sb_i64(b, v.as.i); break;
        case WB_LV_NUM:  sb_u8(b, 2); sb_f64(b, v.as.n); break;
        case WB_LV_BOOL: sb_u8(b, 3); sb_u8(b, v.as.b != 0); break;
        default:         sb_u8(b, 4); sb_str(b, v.as.s ? v.as.s : "", v.as.s ? v.slen : 0); break;
        }
    }
    sb_i32(b, p->nparams); sb_i32(b, p->isvararg);
    sb_i32(b, p->defline); sb_i32(b, p->endline);
    sb_i32(b, p->maxregs); sb_i32(b, p->has_env);
    sb_i32(b, p->may_alloc); sb_i32(b, p->ncells);
    sb_u32(b, (unsigned)p->nup);
    for (int i = 0; i < p->nup; i++) {
        sb_str(b, p->upname && p->upname[i] ? p->upname[i] : "",
               p->upname && p->upname[i] ? strlen(p->upname[i]) : 0);
    }
    /* updesc is an INTERLEAVED pair array: desc[2u] = instack, desc[2u+1] = index
     * (L_CLOSURE reads exactly that). Serialising one int per upvalue dropped the
     * index of every capture after the first, so a grandchild captured the wrong
     * cell -- zz_nest: a(1)(2)(3) answered 5 instead of 6 (item 444). */
    for (int i = 0; i < 2 * p->nup; i++) sb_i32(b, p->updesc ? p->updesc[i] : 0);
    sb_u32(b, (unsigned)p->nrname);
    for (int i = 0; i < p->nrname; i++) {
        if (p->rname && p->rname[i]) { sb_u8(b, 1); sb_str(b, p->rname[i], strlen(p->rname[i])); }
        else sb_u8(b, 0);
    }
    sb_str(b, p->name ? p->name : "", p->name ? strlen(p->name) : 0);
    sb_str(b, p->src ? p->src : "", p->src ? strlen(p->src) : 0);
    sb_u32(b, (unsigned)p->nkids);
    for (int i = 0; i < p->nkids; i++) sb_proto(b, p->kids[i], strip);
}

int wb_lv_bc_serialize(wb_lv *L, bc_proto *p, unsigned char **out, size_t *outn) {
    (void)L;
    if (!p) return -1;
    struct wbsb b; memset(&b, 0, sizeof b);
    sb_proto(&b, p, 0);
    if (b.bad) { free(b.p); return -1; }
    *out = b.p; *outn = b.n;
    return 0;
}

int wb_lv_bc_serialize_strip(wb_lv *L, bc_proto *p, int strip, unsigned char **out, size_t *outn) {
    (void)L;
    if (!p) return -1;
    struct wbsb b; memset(&b, 0, sizeof b);
    sb_proto(&b, p, strip);
    if (b.bad) { free(b.p); return -1; }
    *out = b.p; *outn = b.n;
    return 0;
}

struct wbrb { const unsigned char *p; size_t n, off; int bad; };
static int rb_raw(struct wbrb *r, void *d, size_t k) {
    if (r->bad || r->off + k > r->n) { r->bad = 1; return 0; }
    memcpy(d, r->p + r->off, k); r->off += k; return 1;
}
static unsigned rb_u8(struct wbrb *r) { unsigned char c = 0; rb_raw(r, &c, 1); return c; }
static unsigned rb_u32(struct wbrb *r) { unsigned v = 0; rb_raw(r, &v, 4); return v; }
static int rb_i32(struct wbrb *r) { int v = 0; rb_raw(r, &v, 4); return v; }
static int64_t rb_i64(struct wbrb *r) { int64_t v = 0; rb_raw(r, &v, 8); return v; }
static double rb_f64(struct wbrb *r) { double v = 0; rb_raw(r, &v, 8); return v; }
static const char *rb_str(wb_lv *L, struct wbrb *r, size_t *lenout) {
    unsigned len = rb_u32(r);
    if (r->bad || r->off + len > r->n) { r->bad = 1; return NULL; }
    const char *s = wb_lv_intern(L, (const char *)r->p + r->off, len);
    r->off += len;
    if (lenout) *lenout = len;
    return s;
}

static bc_proto *rb_proto(wb_lv *L, struct wbrb *r) {
    bc_proto *p = (bc_proto *)WB_LV_ALLOC(bc_proto, L);
    if (!p) { r->bad = 1; return NULL; }
    memset(p, 0, sizeof *p);
    int ncode = (int)rb_u32(r);
    if (r->bad || ncode < 0 || ncode > (1 << 22)) { r->bad = 1; return NULL; }
    p->ncode = p->ccode = ncode;
    p->code = (bc_ins *)WB_LV_ALLOCN(bc_ins, ncode ? (size_t)ncode : 1, L);
    if (!p->code) { r->bad = 1; return NULL; }
    for (int i = 0; i < ncode; i++) {
        p->code[i].ins = rb_u32(r);
        p->code[i].bx = rb_i32(r);
        p->code[i].line = rb_i32(r);
        p->code[i].ic = -1;
    }
    int nk = (int)rb_u32(r);
    if (r->bad || nk < 0 || nk > (1 << 22)) { r->bad = 1; return NULL; }
    p->nk = p->ck = nk;
    p->k = (wb_lv_value *)WB_LV_ALLOCN(wb_lv_value, nk ? (size_t)nk : 1, L);
    if (!p->k) { r->bad = 1; return NULL; }
    for (int i = 0; i < nk; i++) {
        unsigned tag = rb_u8(r);
        wb_lv_value v = wb_lv_nil();
        switch (tag) {
        case 1: v.t = WB_LV_INT; v.as.i = rb_i64(r); break;
        case 2: v.t = WB_LV_NUM; v.as.n = rb_f64(r); break;
        case 3: v.t = WB_LV_BOOL; v.as.b = rb_u8(r) ? 1 : 0; break;
        case 4: { size_t ln = 0; const char *s = rb_str(L, r, &ln);
                  v = wb_lv_strl(s ? s : "", (unsigned)ln); break; }
        default: v = wb_lv_nil(); break;
        }
        p->k[i] = v;
    }
    p->nparams = rb_i32(r); p->isvararg = rb_i32(r);
    p->defline = rb_i32(r); p->endline = rb_i32(r);
    p->maxregs = rb_i32(r); p->has_env = rb_i32(r);
    p->may_alloc = rb_i32(r); p->ncells = rb_i32(r);
    int nup = (int)rb_u32(r);
    if (r->bad || nup < 0 || nup > 255) { r->bad = 1; return NULL; }
    p->nup = nup;
    p->upname = (const char **)WB_LV_ALLOCN(const char *, nup ? (size_t)nup : 1, L);
    p->updesc = (int *)WB_LV_ALLOCN(int, nup ? (size_t)(2 * nup) : 1, L);
    if (!p->upname || !p->updesc) { r->bad = 1; return NULL; }
    for (int i = 0; i < nup; i++) {
        size_t ln = 0; const char *s = rb_str(L, r, &ln);
        p->upname[i] = s ? s : "";
    }
    for (int i = 0; i < 2 * nup; i++) p->updesc[i] = rb_i32(r);
    int nr = (int)rb_u32(r);
    if (r->bad || nr < 0 || nr > (1 << 16)) { r->bad = 1; return NULL; }
    p->nrname = nr;
    p->rname = (const char **)WB_LV_ALLOCN(const char *, nr ? (size_t)nr : 1, L);
    if (!p->rname) { r->bad = 1; return NULL; }
    for (int i = 0; i < nr; i++) {
        if (rb_u8(r)) { size_t ln = 0; const char *s = rb_str(L, r, &ln); p->rname[i] = s ? s : NULL; }
        else p->rname[i] = NULL;
    }
    { size_t ln = 0; const char *s = rb_str(L, r, &ln);
      p->name = s ? (char *)s : NULL; }
    { size_t ln = 0; const char *s = rb_str(L, r, &ln);
      p->src = s ? s : NULL; }
    int nkids = (int)rb_u32(r);
    if (r->bad || nkids < 0 || nkids > (1 << 16)) { r->bad = 1; return NULL; }
    p->nkids = p->ckids = nkids;
    p->kids = (bc_proto **)WB_LV_ALLOCN(bc_proto *, nkids ? (size_t)nkids : 1, L);
    if (!p->kids) { r->bad = 1; return NULL; }
    for (int i = 0; i < nkids; i++) {
        p->kids[i] = rb_proto(L, r);
        if (r->bad) return NULL;
    }
    return p;
}

bc_proto *wb_lv_bc_deserialize(wb_lv *L, const unsigned char *buf, size_t len, size_t *off) {
    struct wbrb r; r.p = buf; r.n = len; r.off = off ? *off : 0; r.bad = 0;
    bc_proto *p = rb_proto(L, &r);
    if (off) *off = r.off;
    if (r.bad) return NULL;
    return p;
}
