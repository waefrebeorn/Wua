/*
 * wb_lv_bc.h -- register bytecode for Wua (docs/perf-research.md step 2).
 *
 * The AST evaluator stays as the conformance oracle; this is the execution path
 * that is meant to be fast. Design decisions, all from the measured profile in
 * docs/perf-research.md (287x-453x on name lookups and calls, 4.4x on work that
 * happens inside a C helper):
 *
 *   - REGISTERS, not an environment chain. A local is a slot in the frame
 *     array, so a read is one load. Lua has been register-based since 5.0 and a
 *     survey puts the register machine 20.39% ahead on execution time
 *     (arXiv:1611.00467).
 *   - The instruction is a packed 32-bit word: op in the low 8 bits, then three
 *     8-bit fields. Field B or C is widened to 16 bits when the opcode needs an
 *     index (constants, jumps), so an instruction is always one word.
 *   - Dispatch is computed goto (&&label): 15-20% in CPython, 25% in
 *     Bendersky's micro-VM. It is the last 20%, but it is nearly free here.
 *
 * The compiler REFUSES what it cannot compile yet (returns 0) rather than
 * guessing, and the caller falls back to the AST. That keeps a partial compiler
 * safe: a program either runs on the new path with identical output or does not
 * use it at all.
 */
#ifndef WB_LV_BC_H
#define WB_LV_BC_H

#include "wb_lv_internal.h"

typedef enum {
    BC_NOP = 0,
    BC_LOADK,      /* A = K[Bx]                    */
    BC_LOADINT,    /* A = Bx (small integer)       */
    BC_LOADNIL,    /* A = nil                      */
    BC_LOADBOOL,   /* A = B (1 = true)             */
    BC_MOVE,       /* A = B                        */
    BC_GETLOCAL,   /* A = R[B]                     */
    BC_SETLOCAL,   /* R[A] = R[B]                  */
    BC_GETGLOBAL,  /* A = _ENV[K[Bx]]              */
    BC_SETGLOBAL,  /* _ENV[K[Bx]] = R[A]           */
    BC_ADD, BC_SUB, BC_MUL, BC_DIV, BC_MOD, BC_POW,
    BC_IDIV,
    BC_BAND, BC_BOR, BC_BXOR, BC_SHL, BC_SHR,
    BC_CONCAT,
    BC_LEN,
    BC_UNM, BC_NOT, BC_BNOT,
    BC_EQ, BC_LT, BC_LE, BC_NE, BC_GT, BC_GE,
    BC_JMP,        /* pc += Bx                     */
    BC_JMPIF,      /* if R[A] truthy: pc += Bx      */
    BC_JMPIFNOT,   /* if R[A] falsy:  pc += Bx      */
    BC_FORPREP,    /* numeric for: R[A]=init R[A+1]=limit R[A+2]=step, jmp Bx */
    BC_FORLOOP,    /* R[A] += step; if <= limit: jmp Bx */
    BC_CALL,       /* R[A] = call R[A] (R[A+1..A+B] args) */
    BC_RETURN,     /* return R[A] (or none if A == 255)   */
    BC_CLOSE,
    BC_SETTOP,
    BC_NEWTABLE,   /* A = {}                       */
    BC_GETFIELD,   /* A = R[B][R[C]]               */
    BC_GETFIELDK,  /* A = R[B][K[Bx]]              */
    BC_SETFIELD,   /* R[B][R[C]] = R[A]            */
    BC_SETFIELDK,  /* R[B][K[Bx]] = R[A]           */
    BC_CLOSURE,    /* A = closure(bx-th nested proto) */
    BC_NEWCELL,    /* cells[Bx] = new cell = R[A]         */
    BC_GETCELL,    /* A = *cells[Bx]                      */
    BC_SETCELL,    /* *cells[Bx] = R[A]                   */
    BC_GETUPVAL,   /* A = *upvals[Bx]                     */
    BC_SETUPVAL,   /* *upvals[Bx] = R[A]                  */
    BC_VARARG,     /* A = vararg[Bx] (nil past the end)   */
    BC_VARARGS,    /* copy the frame's varargs to R[A..]  */
    BC_CALLVAR,    /* like CALL, with the frame's varargs appended */
    BC_RETVAR,     /* like RETURN, with the frame's varargs appended */
    BC_CALLALL,    /* A..: call R[A], keep ALL results at R[A..], count in last_n */
    BC_SETLIST,    /* R[A][Bx..] = R[B..B+last_n-1]  (constructor's expanding tail) */
    BC_REGCLOSE,   /* push R[A] as a to-be-closed variable of this frame */
    BC_ADDI,       /* A = R[B] + C, C a signed 8-bit immediate  */
    BC_SUBI,
    BC_TAILCALL,   /* A: callee register, B: argument count -- `return f(...)`, REUSING the frame.
                    * PUC's OP_TAILCALL moves the function down to ci->func and jumps back into the
                    * interpreter loop (lvm.c / ldo.c luaD_pretailcall); recursing in C instead is
                    * what made calls.lua:119 `deep(30000)` a stack overflow. */       /* A = R[B] - C                              */
    BC__COUNT
} wb_lv_op;

typedef struct {
    uint32_t ins;                 /* op | a<<8 | b<<16 | c<<24            */
    int32_t  bx;                  /* widened operand for K/JMP (unused for most) */
    int32_t  ic;                  /* inline-cache slot, or -1              */
    int32_t  line;                /* source line: error messages and hooks  */
} bc_ins;

/* A monomorphic inline cache: the last table a GETGLOBAL/GETFIELDK saw, the
 * table's version at the time, and the value it produced. A write to that table
 * (or a metatable change) bumps its version and the next access misses. This is
 * the technique Luau's portable interpreter uses to reach LuaJIT-interpreter
 * speed without a JIT (docs/lilypads.md P5). */
typedef struct {
    wb_lv_table *tab;
    unsigned     ver;
    wb_lv_value  v;
    int          filled;
} bc_ic;

typedef struct bc_proto {
    bc_ins   *code;
    int       ncode, ccode;
    wb_lv_value *k;               /* constants (strings interned, numbers) */
    int       nk, ck;
    int       nparams;
    int       defline, endline;   /* where `function` opens and `end` closes: getinfo's
                                   * linedefined/lastlinedefined for a compiled function
                                   * (they were hardcoded to 0, so the VM reported
                                   * 0/0 where PUC reports the real lines) */
    int       maxregs;
    int       isvararg;           /* the proto takes `...` */
    int       has_env;            /* the proto names a global, so PUC gives it one
                                   * upvalue called _ENV */
    const char **upname;          /* captured-variable names, in updesc order */
    int       may_alloc;          /* can this proto allocate (call/newtable/closure)?
                                   * If not, no GC can run inside the frame, so the
                                   * register window needs neither clearing nor rooting. */
    /* register -> local name, so an error can say `(local 't')` the way the AST
     * does: wb_lv_index names the variable from pending_name. */
    const char **rname; int nrname;
    struct bc_proto **kids;       /* nested protos, in BC_CLOSURE order  */
    int       nkids, ckids;
    /* upvalue capture plan: desc[i] is instack ? the parent frame's cell index
     * : the parent's upvalue index (PUC's encoding, negated). */
    int      *updesc; int nup;
    int       ncells;
    bc_ic    *ics;                /* inline caches, one per cached instruction */
    int       nics, cics;
    const char *src;
    char     *name;
    /* debug.getinfo(f,"L").activelines for a COMPILED function: filled from the AST body
     * on first demand and cached on the proto (a closure is created once per call of the
     * enclosing function, the walk is not). */
    ex       *body;
    int      *alv; int nalv;
    /* debug info ON THE CALL INSTRUCTION (PUC keeps it in the bytecode): the name and
     * kind of the callee, so a frame is named by its CALL SITE rather than by a single
     * global pair -- `assert(f() == 'x')` names f's frame with the argument's helper
     * otherwise (db.lua:91). Indexed by pc, NULL where the instruction is not a call. */
    const char **cname; const char **cwhat;
} bc_proto;

#define BC_OP(i)  ((int)((i)->ins & 0xFF))
#define BC_A(i)   ((int)(((i)->ins >> 8) & 0xFF))
#define BC_B(i)   ((int)(((i)->ins >> 16) & 0xFF))
#define BC_C(i)   ((int)(((i)->ins >> 24) & 0xFF))
#define BC_BX(i)  ((i)->bx)
#define BC_MK(op,a,b,c) ((uint32_t)(op) | ((uint32_t)(a)<<8) | ((uint32_t)(b)<<16) | ((uint32_t)(c)<<24))

/* Compile a function body. Returns 0 when the node tree uses something this
 * compiler does not handle yet -- the caller then runs the AST path. */
int wb_lv_bc_compile_up(wb_lv *L, ex *body, const char **params, int nparams,
                        const char **preset, int npreset,
                        const char *name, int isvararg, bc_proto **out);
int wb_lv_bc_compile(wb_lv *L, ex *body, const char **params, int nparams,
                     const char *name, int isvararg, bc_proto **out);

/* Run one compiled body with the given arguments. */
wb_lv_value wb_lv_bc_run(wb_lv *L, bc_proto *p, wb_lv_value *args, int nargs);

void wb_lv_bc_free(wb_lv *L, bc_proto *p);
#endif
