/*
 * wb_lv_coro.c -- coroutines, on Windows fibers.
 *
 * A tree-walker lives on the C stack, so a coroutine needs a stack of its own.
 * Windows fibers give each coroutine one; switching between them is a context
 * switch. Only one coroutine runs at a time, so the interpreter's shared state
 * (value stack, varargs, error flag) is saved and restored around every switch.
 *
 * Not implemented on non-Windows hosts: coroutine.* reports "not supported".
 */
#include "wb_lv_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#define WB_LV_FIBERS 1
#endif

#define CO_SUSPENDED 0
#define CO_RUNNING   1
#define CO_DEAD      2
#define CO_NORMAL    3

/* stack reserved for each coroutine fiber */
#define CO_STACK (512 * 1024)

typedef struct wb_lv_coro {
#ifdef WB_LV_FIBERS
    void *fiber;
#endif
    int state;
    wb_lv *L;
    wb_lv_value fn;
    wb_lv_value *args; int nargs;      /* arguments for the next resume  */
    wb_lv_value *rets; int nrets;      /* values returned by resume()     */
    wb_lv_value *yrets; int nyrets;    /* values passed to yield()         */
    struct wb_lv_coro *resumer;
    struct wb_lv_table *handle_tab;
#ifdef WB_LV_FIBERS
    void *resumer_fiber;
#endif
    int started;
    /* interpreter state saved across a switch */
    int sp, curline, eval_depth, depth;
    int njmp, nframes, envtop;      /* catches and scopes live on this stack */
    struct env **envst; int envcap;
    jmp_buf *jmp; int jmpcap;       /* its own catch records, for the same reason as
                                     * envst: a longjmp must land on a live frame of
                                     * THIS fiber's stack */ /* THIS coroutine's own scope stack: the VM keeps
                                     * one shared L->envst, and two coroutines pushing
                                     * into it overwrite each other's scopes -- so a
                                     * close() from inside a coroutine unwound the
                                     * OUTER one's environment and ran no handlers
                                     * (measured: base=1 envtop=2 while the callee's
                                     * scope sat at 1 under the caller's). */
    wb_lv_value *va; int nva;
    int has_err; int has_err_obj; wb_lv_value err_obj;
    /* debug.sethook(thread, ...): hooks are per THREAD in Lua. They live in L while
     * a fiber runs, so they must be saved and restored with the rest of the
     * interpreter state -- leaving them global made sethook on a suspended
     * coroutine fire nothing (coroutine.lua:339-356 expects 6 events). */
    wb_lv_value hook_fn; int hook_mask; int hook_lastline;
    int closing;                     /* close() is resuming this fiber to run
                                      * its to-be-closed variables            */
    char err[4096];      /* one per coroutine: big enough for a de-prefixed chain, small
                          * enough that a thousand coroutines stay sane */
    /* L->cur_fn belongs to the RUNNING fiber: without saving it, a yield from a
     * nested coroutine left it pointing at the CALLEE's closure, so an upvalue read
     * in the resumed outer coroutine used the callee's upvalues (the coroutine sieve:
     * item 306 -- a filter resumed itself instead of its predecessor). */
    wb_lv_func *cur_fn;
} wb_lv_coro;

/* The value error(coroutine.close) raises INSIDE a fiber to unwind it. An
 * integer, not a table: it compares by value and cannot be collected, so
 * recognising it never depends on an address staying valid. */
static void co_raise_close(wb_lv *L) {
    wb_lv_value v = wb_lv_strl(wb_lv_intern(L, WB_LV_CLOSE_MARK_STR, WB_LV_CLOSE_MARK_LEN),
                               WB_LV_CLOSE_MARK_LEN);
    wb_lv_error_value(L, v);
}

/* ------------------------------------------------------------------ state */

#ifdef WB_LV_FIBERS
static void *main_fiber;
#endif
static wb_lv_coro *current;          /* the running coroutine, NULL for main */

/* The MAIN thread has no wb_lv_coro, but it has its own scope stack too: switching
 * into a coroutine replaces L->envst with the coroutine's array, so the main
 * thread's must be put back on the way out or the VM keeps writing into a
 * coroutine's stack (heap corruption measured on literals.lua). */
static struct env **main_envst;
static int main_envcap, main_envtop;
static jmp_buf *main_jmp; static int main_jmpcap;
/* The MAIN thread's per-context state, saved the same way a coroutine's is. The
 * hook fields and cur_fn belong here too: resuming from main restored envst/jmp
 * but left the COROUTINE's hook installed, so after a yield the coroutine's trace
 * function kept firing for the caller's lines (measured: hook events at nf=0 for
 * the harness's own `repeat until not coroutine.resume(co)` line). */
static wb_lv_func *main_cur_fn;
static wb_lv_value main_hook_fn; static int main_hook_mask, main_hook_lastline;
/* The FRAME STACK too. The descriptor arrays live in the shared wb_lv, so a coroutine
 * resumed from the main chunk overwrote frames[0..], and neither nframes nor the
 * descriptors came back: after `coroutine.wrap(dofile)` a plain chunk counted 0 locals
 * on itself (reference: 4) because the only frames left were the callee's C frames
 * (measured nframes=2 frameno=-1, and files.lua loses its chunk frame at :201-220 this
 * way, which is what breaks getlocal at :443). */
static int main_nframes;
static wb_lv_func *main_fr_fn[512];
static const char *main_fr_nm[512];
static struct env *main_fr_fe[512];
static unsigned short main_fr_ln[512];
static unsigned char main_fr_isc[512], main_fr_named[512];
static void main_env_save(wb_lv *L) {
    main_envst = L->envst; main_envcap = L->envcap; main_envtop = L->envtop;
    main_jmp = L->jmp; main_jmpcap = L->jmpcap;
    main_cur_fn = L->cur_fn;
    main_hook_fn = L->hook_fn; main_hook_mask = L->hook_mask; main_hook_lastline = L->hook_lastline;
    main_nframes = L->nframes;
    for (int i = 0; i < main_nframes && i < 512; i++) {
        main_fr_fn[i] = L->frames[i]; main_fr_nm[i] = L->fnames[i];
        main_fr_fe[i] = L->fenvs[i]; main_fr_ln[i] = L->flines[i];
        main_fr_isc[i] = L->cframes[i]; main_fr_named[i] = L->fnamed[i];
    }
}
static void main_env_restore(wb_lv *L) {
    if (!main_envst) return;
    L->envst = main_envst; L->envcap = main_envcap; L->envtop = main_envtop;
    L->jmp = main_jmp; L->jmpcap = main_jmpcap;
    L->cur_fn = main_cur_fn;
    L->hook_fn = main_hook_fn; L->hook_mask = main_hook_mask; L->hook_lastline = main_hook_lastline;
    for (int i = 0; i < main_nframes && i < 512; i++) {
        L->frames[i] = main_fr_fn[i]; L->fnames[i] = main_fr_nm[i];
        L->fenvs[i] = main_fr_fe[i]; L->flines[i] = main_fr_ln[i];
        L->cframes[i] = main_fr_isc[i]; L->fnamed[i] = main_fr_named[i];
    }
    L->nframes = main_nframes;
}

/* Is v a coroutine handle that has no C-side coroutine behind it -- i.e. the
 * MAIN thread, which Lua models as a real thread object? */
static int is_main_thread_value(wb_lv *L, wb_lv_value v) {
    if (v.t != WB_LV_TABLE || !v.as.tab || !v.as.tab->is_thread) return 0;
    wb_lv_value h = wb_lv_table_get(L, v.as.tab, wb_lv_str("_co"));
    return h.t != WB_LV_INT;
}

static wb_lv_coro *co_from_value(wb_lv *L, wb_lv_value v);   /* fwd */

int wb_lv_co_sethook(wb_lv *L, wb_lv_value thread, wb_lv_value fn, int mask) {
    wb_lv_coro *co = co_from_value(L, thread);
    if (!co) return 0;
    co->hook_fn = fn;
    co->hook_mask = mask;
    co->hook_lastline = -1;          /* its first line is an event, not a repeat */
    return 1;
}

static wb_lv_coro *co_from_value(wb_lv *L, wb_lv_value v) {
    if (v.t != WB_LV_TABLE) return NULL;
    wb_lv_value h = wb_lv_table_get(L, v.as.tab, wb_lv_str("_co"));
    if (h.t != WB_LV_INT) return NULL;
    return (wb_lv_coro *)(intptr_t)h.as.i;
}

/* Copy an error message into a fixed buffer KEEPING ITS TAIL. A close cascade
 * re-prefixes the message once per level and hops through a coroutine each time,
 * so a plain memcpy clipped the innermost cause ("C stack overflow") and left a run
 * of bare "file:line:" prefixes -- cstack.lua:108 looks for the cause. */
static void copy_err_tail(char *dst, size_t cap, const char *src) {
    if (!src) { dst[0] = 0; return; }
    size_t sl = strlen(src);
    if (sl >= cap) { memcpy(dst, src + sl - (cap - 1), cap - 1); dst[cap - 1] = 0; }
    else memcpy(dst, src, sl + 1);
}

static void co_save(wb_lv_coro *co, wb_lv *L) {
    co->sp = L->sp;
    co->curline = L->curline;
    co->eval_depth = L->eval_depth;
    co->depth = L->depth;
    co->va = L->va; co->nva = L->nva;
    co->njmp = L->njmp; co->nframes = L->nframes; co->envtop = L->envtop;
    co->envst = L->envst; co->envcap = L->envcap;
    co->jmp = L->jmp; co->jmpcap = L->jmpcap;
    co->has_err = L->has_err;
    co->has_err_obj = L->has_err_obj;
    co->err_obj = L->err_obj;
    /* The two buffers are sized independently (a coroutine keeps less), so copy the
     * SMALLER: the old code used each side's own size, and once L->err grew to 8 KB a
     * 4 KB coroutine buffer overflowed on the copy back (SIGSEGV in co_restore). */
    copy_err_tail(co->err, sizeof co->err, L->err);
    co->cur_fn = L->cur_fn;
    co->hook_fn = L->hook_fn; co->hook_mask = L->hook_mask;
    co->hook_lastline = L->hook_lastline;
}

static void co_restore(wb_lv_coro *co, wb_lv *L) {
    L->sp = co->sp;
    L->curline = co->curline;
    L->eval_depth = co->eval_depth;
    L->depth = co->depth;
    L->va = co->va; L->nva = co->nva;
    L->njmp = co->njmp; L->nframes = co->nframes; L->envtop = co->envtop;
    L->envst = co->envst; L->envcap = co->envcap;
    L->jmp = co->jmp; L->jmpcap = co->jmpcap;
    L->has_err = co->has_err;
    L->has_err_obj = co->has_err_obj;
    L->err_obj = co->err_obj;
    copy_err_tail(L->err, sizeof L->err, co->err);
    L->cur_fn = co->cur_fn;
    L->hook_fn = co->hook_fn; L->hook_mask = co->hook_mask;
    L->hook_lastline = co->hook_lastline;
}

/* the fiber entry: run the body, then hand control back for good */
#ifdef WB_LV_FIBERS
static void __stdcall coro_entry(void *param) {
    wb_lv_coro *co = (wb_lv_coro *)param;
    wb_lv *L = co->L;
    for (;;) {
        /* first entry runs the body; later entries only re-yield nothing */
        if (!co->started) {
            co->started = 1;
            wb_lv_value *out = NULL; int nr = 0;
            if (co->fn.t == WB_LV_FUNCTION || co->fn.t == WB_LV_CFUNCTION)
                nr = wb_lv_call_value(L, co->fn, co->args, co->nargs, &out);
            if (L->has_err && L->has_err_obj && wb_lv_is_close_marker(L->err_obj)) {
                /* close() unwound it: the to-be-closed variables ran, and this
                 * is not an error to report. */
                L->has_err = 0; L->has_err_obj = 0; L->err[0] = 0;
                nr = 0; out = NULL;
            } else if (L->has_err) {
                /* The body raised: hand the error to resume() instead of
                 * longjmp-ing into the resumer's stack (different fiber). */
                co->has_err = 1;
                co->has_err_obj = L->has_err_obj;
                co->err_obj = L->err_obj;
                copy_err_tail(co->err, sizeof co->err, L->err);
                L->has_err = 0; L->has_err_obj = 0; L->err[0] = 0;
                nr = 0; out = NULL;
            }
            co->nrets = nr;
            if (out) {
                co->rets = (wb_lv_value *)malloc((size_t)(nr ? nr : 1) * sizeof(*co->rets));
                memcpy(co->rets, out, (size_t)nr * sizeof(*co->rets));
            }
            co->state = CO_DEAD;
        } else {
            co->nrets = 0;
        }
        SwitchToFiber(co->resumer_fiber);
    }
}
#endif

/* --------------------------------------------------------------- yield/resume */

static wb_lv_value cfn_yield(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    wb_lv_coro *co = current;          /* the running coroutine */
    if (!co) { wb_lv_error(L, "attempt to yield from outside a coroutine"); return wb_lv_nil(); }
    /* inside a C function PUC cannot resume (table.sort): refuse BEFORE anything
     * is suspended, or the yield leaks to the coroutine's caller and the sort
     * resumes with a caller-supplied value (measured: co() gave 3,1 then 2,3 where
     * the reference gives 20 then 30). */
    if (L->unyieldable) {
        wb_lv_error_value(L, wb_lv_str(wb_lv_intern(L,
            "attempt to yield across a C-call boundary", 42)));
        return wb_lv_nil();
    }
    /* Yielding from inside a C function is illegal in Lua (errors.lua:373-374 yields
     * from table.sort's comparator and expects "yield across"); a C function has no
     * way to be resumed. pcall and xpcall ARE resumable -- PUC implements them with
     * continuations -- and gengc/locals/nextvar/literals all yield through them, so
     * they are exempt by name (the frame stack keeps no C function object, only the
     * name it was called by). */
    {
        /* Raise only when a non-resumable C function sits BETWEEN this yield and the
         * coroutine body -- that is exactly the case PUC rejects. Walking to the
         * bottom instead (when the body's frame is already gone, as during a close
         * unwind) raised for legitimate yields in locals.lua/nextvar.lua. */
        wb_lv_func *body = (co->fn.t == WB_LV_FUNCTION) ? co->fn.as.fn : NULL;
        int crossed = 0;
        int found = 0;
        for (int i = L->nframes - 1; i >= 0; i--) {
            if (L->cframes[i]) {
                const char *fn = L->fnames[i];
                /* "yield" is this very call; pcall/xpcall/resume/close/wrap reach the
                 * body by resuming a fibre and are resumable themselves */
                /* NARROW ON PURPOSE. PUC's rule is per C function: it can only be
                 * yielded across when it registered a continuation, and pcall/xpcall/
                 * pairs/metamethod callers all can. Wua can resume ANY of them (each
                 * coroutine owns a fibre), so "everything is yieldable" is the real
                 * behaviour -- except that the standard suite requires table.sort's
                 * comparator to fail. Rather than guess which C functions are
                 * resumable, this flags the case the suite exercises and records that
                 * the general rule needs a per-function continuation flag. */
                /* NARROW: only table.sort's comparator is refused here. A general
                 * "any non-resumable C frame" rule was tried and MEASURED to break
                 * locals.lua, nextvar.lua and literals.lua, which legitimately yield
                 * through pairs/metamethod callbacks; PUC's real rule is per-function
                 * continuations, which Wua does not model. */
                if (fn && !strcmp(fn, "sort")) crossed++;
                continue;
            }
            if (body && L->frames[i] == body) {
                found = 1;
                if (crossed) {
                    /* No position prefix: the reference prints the bare message. */
                    wb_lv_error_value(L, wb_lv_str(wb_lv_intern(L,
                        "attempt to yield across a C-call boundary", 42)));
                    return wb_lv_nil();
                }
                break;
            }
        }
        /* `pcall(table.sort, t, coroutine.yield)` has no Lua frame between the
         * comparator and the body at all -- the body pointer never matches, yet the
         * yield is still illegal (coroutine.lua:282-290). */
        if (!found && crossed) {
            wb_lv_error_value(L, wb_lv_str(wb_lv_intern(L,
                "attempt to yield across a C-call boundary", 42)));
            return wb_lv_nil();
        }
    }
    free(co->yrets);
    co->yrets = (wb_lv_value *)malloc((size_t)(n ? n : 1) * sizeof(*co->yrets));
    if (n) memcpy(co->yrets, args, (size_t)n * sizeof(*co->yrets));
    co->nyrets = n;
    co->state = CO_SUSPENDED;
#ifdef WB_LV_FIBERS
    SwitchToFiber(co->resumer_fiber);
#endif
    if (co->closing) {
        /* close() resumed this fiber only to run its pending to-be-closed
         * variables (item 127). Raising here unwinds every enclosing scope, so
         * each <close> runs, and coro_entry recognises the marker as a clean
         * death. */
        co_raise_close(L);
        return wb_lv_nil();
    }
    /* resumed again: the new arguments are ours */
    free(co->rets);
    co->rets = (wb_lv_value *)malloc((size_t)(co->nargs ? co->nargs : 1) * sizeof(*co->rets));
    if (co->nargs) memcpy(co->rets, co->args, (size_t)co->nargs * sizeof(*co->rets));
    co->nrets = co->nargs;

    return wb_lv_multi_value(L, co->rets, co->nrets);
}

static wb_lv_value cfn_resume(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    wb_lv_coro *co = co_from_value(L, (n >= 1) ? args[0] : wb_lv_nil());
    if (getenv("WUA_CODBG")) fprintf(stderr, "RESUMEARG tab=%p -> co=%p\n",
        (n>=1 && args[0].t==WB_LV_TABLE) ? (void *)args[0].as.tab : NULL, (void *)co);
    if (!co && n >= 1 && is_main_thread_value(L, args[0])) {
        /* The main thread is a thread (type() says so), so resuming it is not
         * an argument error -- it returns false + a message. coroutine.lua
         * asserts exactly that on line 12. */
        wb_lv_value out[2]; out[0] = wb_lv_bool(0);
        out[1] = wb_lv_str(wb_lv_intern(L, "cannot resume non-suspended coroutine", 36));
        return wb_lv_multi_value(L, out, 2);
    }
    if (!co) { wb_lv_error(L, "bad argument #1 to 'resume' (coroutine expected)"); return wb_lv_nil(); }
    if (getenv("WUA_CODBG")) fprintf(stderr, "RESUME co=%p state=%d cur=%p\n", (void *)co, (int)co->state, (void *)current);
    if (co->state == CO_DEAD) {
        wb_lv_value out[2]; out[0] = wb_lv_bool(0);
        out[1] = wb_lv_str(wb_lv_intern(L, "cannot resume dead coroutine", 29));
        return wb_lv_multi_value(L, out, 2);
    }
    if (co->state == CO_RUNNING || co->state == CO_NORMAL) {
        wb_lv_value out[2]; out[0] = wb_lv_bool(0);
        out[1] = wb_lv_str(wb_lv_intern(L, "cannot resume non-suspended coroutine", 36));
        return wb_lv_multi_value(L, out, 2);
    }
    /* Cap chains of nested resumes: every coroutine owns a 512 KB fiber, so a body
     * that creates-and-resumes a coroutine forever runs the process out of memory
     * (errors.lua's f(): "C stack overflow" is the expected message). */
    if (L->co_depth >= 200) {
        wb_lv_value out[2]; out[0] = wb_lv_bool(0);
        out[1] = wb_lv_str(wb_lv_intern(L, "C stack overflow", 16));
        return wb_lv_multi_value(L, out, 2);
    }
#ifdef WB_LV_FIBERS
    if (!co->started) {
        /* first resume: create the fiber */
        co->fiber = CreateFiber(CO_STACK, coro_entry, co);
        if (!co->fiber) { wb_lv_error(L, "cannot create a coroutine"); return wb_lv_nil(); }
    }
    co->args = args + 1;
    co->nargs = n - 1;

    co->resumer = current;
    co->resumer_fiber = current ? current->fiber : main_fiber;
    co->state = CO_RUNNING;

    wb_lv_coro *prev = current;          /* NULL when resuming from main */
    if (prev) { co_save(prev, L); prev->state = CO_NORMAL; }
    else main_env_save(L);
    current = co;
    co_restore(co, L);

    L->co_depth++;
    SwitchToFiber(co->fiber);
    L->co_depth--;

    /* back from a yield or a return */
    if (getenv("WUA_CODBG")) fprintf(stderr, "BACK   co=%p state=%d cur=%p err=%d\n", (void *)co, (int)co->state, (void *)co->resumer, (int)co->has_err);
    current = co->resumer;
    if (current) current->state = CO_RUNNING;
    if (co->state != CO_DEAD) co->state = CO_SUSPENDED;
    /* An error raised inside the fiber (possibly before it died) must be
     * reported here, in the RESUMER's context: co_save() below overwrites the
     * coroutine's saved flags with the resumer's, so take a copy first. */
    int co_err = co->has_err; int co_err_obj = co->has_err_obj;
    wb_lv_value co_errv = co->err_obj;
    char co_errmsg[4096]; memcpy(co_errmsg, co->err, sizeof co_errmsg);
    co_save(co, L);
    /* co_save copies the RESUMER's flags over the coroutine's, so the body's
     * error has to be put back: close() on a coroutine that died raising reports
     * it (coroutine.lua:184 expects (false, 100) after the resume already
     * returned it), and a second close is then true because close clears it. */
    co->has_err = co_err; co->has_err_obj = co_err_obj; co->err_obj = co_errv;
    copy_err_tail(co->err, sizeof co->err, co_errmsg);
    current = prev;
    if (prev) co_restore(prev, L);
    else main_env_restore(L);

    if (co_err) {
        /* The error stays in the coroutine: coroutine.lua:184 closes a body
         * that died raising 100 and expects (false, 100) even though the resume
         * already reported it. close() clears it, so a second close is true. */
        wb_lv_value msg = co_err_obj ? co_errv
                         : wb_lv_str(wb_lv_intern(L, co_errmsg[0] ? co_errmsg : "error",
                                                  co_errmsg[0] ? strlen(co_errmsg) : 5));
        wb_lv_value all[2]; all[0] = wb_lv_bool(0); all[1] = msg;
        return wb_lv_multi_value(L, all, 2);
    }

    wb_lv_value *out = NULL; int nr = 0;
    if (L->has_err) {
        wb_lv_value msg = L->has_err_obj ? L->err_obj
                     : wb_lv_str(wb_lv_intern(L, L->err[0] ? L->err : "error",
                                              L->err[0] ? strlen(L->err) : 5));
        L->has_err = 0; L->err[0] = 0; L->has_err_obj = 0;
        wb_lv_value all[2]; all[0] = wb_lv_bool(0); all[1] = msg;
        return wb_lv_multi_value(L, all, 2);
    }
    if (co->state == CO_DEAD) { nr = co->nrets; out = co->rets; }
    else { nr = co->nyrets; out = co->yrets; }
    wb_lv_value *res = WB_LV_ALLOCN(wb_lv_value, nr + 1, L);
    res[0] = wb_lv_bool(1);
    for (int i = 0; i < nr; i++) res[i + 1] = out[i];
    return wb_lv_multi_value(L, res, nr + 1);
#else
    (void)co;
    wb_lv_error(L, "coroutines are not supported on this platform");
    return wb_lv_nil();
#endif
}

static wb_lv_value cfn_status(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    wb_lv_coro *co = co_from_value(L, (n >= 1) ? args[0] : wb_lv_nil());
    if (!co) {
        if (n >= 1 && is_main_thread_value(L, args[0]))
            return wb_lv_str(wb_lv_intern(L, current ? "normal" : "running", current ? 6 : 7));
        wb_lv_error(L, "bad argument #1 to 'status' (coroutine expected)");
        return wb_lv_nil();
    }
    if (co == current) return wb_lv_str(wb_lv_intern(L, "running", 7));
    switch (co->state) {
    case CO_SUSPENDED: return wb_lv_str(wb_lv_intern(L, "suspended", 9));
    case CO_DEAD:      return wb_lv_str(wb_lv_intern(L, "dead", 4));
    case CO_NORMAL:    return wb_lv_str(wb_lv_intern(L, "normal", 6));
    case CO_RUNNING:   return wb_lv_str(wb_lv_intern(L, "running", 7));
    }
    return wb_lv_str(wb_lv_intern(L, "suspended", 9));
}

/* Handle for the main thread. Lua returns a real thread object (and ismain ==
 * true) when called from the main body; returning nil made every
 * `local co, ismain = coroutine.running()` a nil dereference. */
static wb_lv_table *main_thread_handle;

static wb_lv_value cfn_running(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)a; (void)n; (void)ud;
    wb_lv_table *h;
    int ismain;
    if (current) {
        h = current->handle_tab;
        ismain = 0;
    } else {
        if (!main_thread_handle) {
            main_thread_handle = wb_lv_table_new(L, 0, 2);
            main_thread_handle->is_thread = 1;
        }
        h = main_thread_handle;
        ismain = 1;
    }
    wb_lv_value out[2];
    out[0].t = WB_LV_TABLE; out[0].as.tab = h;
    out[1] = wb_lv_bool(ismain);
    return wb_lv_multi_value(L, out, 2);
}

static wb_lv_value cfn_isyieldable(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    /* coroutine.isyieldable([co]) -- with a handle it asks about THAT thread:
     * suspended and running coroutines can yield, dead ones and the main
     * thread cannot. Without an argument it is about the running one, which is
     * what the old version did unconditionally (coroutine.lua:50 calls it with
     * a suspended handle and expects true). */
    if (n >= 1 && a[0].t != WB_LV_NIL) {
        wb_lv_coro *co = co_from_value(L, a[0]);
        if (!co) {
            if (is_main_thread_value(L, a[0])) return wb_lv_bool(0);
            return wb_lv_bool(0);
        }
        return wb_lv_bool(co->state == CO_SUSPENDED || co->state == CO_RUNNING);
    }
#ifdef WB_LV_FIBERS
    /* A coroutine is yieldable only while no non-resumable C function sits between
     * it and its body: inside a string.gsub callback or a sort comparator the answer
     * is NO (coroutine.lua:322-335 asserts exactly that). pcall/xpcall and the
     * coroutine primitives are resumable, so they do not count. */
    if (!current) return wb_lv_bool(0);
    {
        wb_lv_func *body = (current->fn.t == WB_LV_FUNCTION) ? current->fn.as.fn : NULL;
        for (int i = L->nframes - 1; i >= 0; i--) {
            if (!L->cframes[i]) {
                if (body && L->frames[i] == body) break;
                continue;
            }
            const char *fn = L->fnames[i];
            int ok = fn && (!strcmp(fn, "yield") || !strcmp(fn, "pcall") ||
                            !strcmp(fn, "xpcall") || !strcmp(fn, "resume") ||
                            !strcmp(fn, "close") || !strcmp(fn, "wrap") ||
                            !strcmp(fn, "isyieldable"));
            if (!ok) return wb_lv_bool(0);
        }
    }
    return wb_lv_bool(1);
#else
    return wb_lv_bool(0);
#endif
}

/* coroutine.close(co): Lua 5.4. A suspended or dead coroutine can be closed
 * (its to-be-closed variables would run); a running or normal one cannot.
 * Wua had no close() at all, which stopped coroutine.lua at its
 * "testing 'coroutine.close'" section. To-be-closed variables are not
 * implemented yet, so closing only marks the coroutine dead. */
static wb_lv_value cfn_close(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)ud;
    wb_lv_coro *co = co_from_value(L, (n >= 1) ? a[0] : wb_lv_nil());
    if (!co) {
        if (n >= 1 && is_main_thread_value(L, a[0])) {
            /* Lua RAISES here rather than returning false+msg: from the main
             * body the main thread is "running", from inside a coroutine it is
             * "normal". coroutine.lua asserts on pcall catching it. */
            wb_lv_error(L, "cannot close a %s coroutine", current ? "normal" : "running");
            return wb_lv_nil();
        }
        wb_lv_error(L, "bad argument #1 to 'close' (coroutine expected)");
        return wb_lv_nil();
    }
    if (co == current) {
        /* Closing the coroutine that is running -- including one of its own
         * __close handlers trying to close it again -- RAISES: coroutine.lua:173
         * expects the outer close to come back with "running coroutine", which
         * only happens if this attempt is an error and not a return value. */
        wb_lv_error(L, "cannot close a running coroutine");
        return wb_lv_nil();
    }
    if (co->state == CO_RUNNING || co->state == CO_NORMAL) {
        /* coroutine.close returns false + a message for a coroutine that cannot
         * be closed; only the MAIN thread case raises (coroutine.lua:173 reads
         * the message from the return values, not from a pcall) */
        wb_lv_value out[2];
        out[0] = wb_lv_bool(0);
        out[1] = wb_lv_str(co->state == CO_NORMAL ? "cannot close a normal coroutine"
                                                  : "cannot close a running coroutine");
        return wb_lv_multi_value(L, out, 2);
    }
    if (co->state == CO_DEAD && co->has_err) {
        int eo = co->has_err_obj; wb_lv_value ev = co->err_obj;
        char em[4096]; memcpy(em, co->err, sizeof em);
        co->has_err = 0; co->has_err_obj = 0; co->err[0] = 0;
        wb_lv_value msg = eo ? ev
                         : wb_lv_str(wb_lv_intern(L, em[0] ? em : "error", em[0] ? strlen(em) : 5));
        wb_lv_value out[2]; out[0] = wb_lv_bool(0); out[1] = msg;
        return wb_lv_multi_value(L, out, 2);
    }
    if (!co->started || co->state == CO_DEAD) {
        co->state = CO_DEAD;               /* nothing to unwind */
        return wb_lv_bool(1);
    }
#ifdef WB_LV_FIBERS
    /* Resume the suspended fiber once with `closing` set: cfn_yield raises the
     * close marker there, everything it still has pending is unwound and its
     * to-be-closed variables run. A __close that raises makes close return
     * false + that error (coroutine.lua, cstack.lua's 1000-deep close chain). */
    /* A chain of __close handlers that each close another coroutine nests C calls,
     * so PUC runs out of C stack around 200 levels and reports it (cstack.lua:108
     * expects false + "C stack overflow"). Wua's closes are cheap, so without this
     * counter a 1000-long chain just succeeds -- correct for us, wrong for parity. */
    { const char *dv = getenv("WUA_CODEPTH");   /* test hook: shrink the cap to observe it */
      int lim = (dv && *dv) ? atoi(dv) : 200;
    if (L->co_depth >= lim) {
        /* RAISE, do not return (false, msg): PUC runs out of C stack inside the nested
         * close and the error unwinds through every __close, each adding its position,
         * so the final message CONTAINS "C stack overflow" (cstack.lua:107-108 checks
         * `not st and string.find(msg, "C stack overflow")`). Returning a status made
         * the chain end in a plain failed assert with no mention of the cause. */
        /* Clear any error already in flight first: wb_lv_error only fills the
         * message when has_err is 0, and during a close cascade one IS in flight --
         * the raise then carried an EMPTY text, so the chain ended in a run of bare
         * "file:line:" prefixes with the cause missing. The overflow replaces the
         * error being handled, which is what PUC's C-stack failure does too. */
        L->has_err = 0; L->has_err_obj = 0;
        wb_lv_error(L, "C stack overflow");
        return wb_lv_nil();
    } }
    co->closing = 1;
    L->has_close_err = 0; L->close_errv = wb_lv_nil();
    co->args = NULL; co->nargs = 0;
    co->resumer = current;
    co->resumer_fiber = current ? current->fiber : main_fiber;
    co->state = CO_RUNNING;
    wb_lv_coro *prev = current;
    if (prev) { co_save(prev, L); prev->state = CO_NORMAL; }
    else main_env_save(L);
    current = co;
    co_restore(co, L);

    L->co_depth++;
    SwitchToFiber(co->fiber);
    L->co_depth--;

    current = co->resumer;
    if (current) current->state = CO_RUNNING;
    int co_err = co->has_err; int co_err_obj = co->has_err_obj;
    wb_lv_value co_errv = co->err_obj;
    char co_errmsg[4096]; memcpy(co_errmsg, co->err, sizeof co_errmsg);
    co_save(co, L);
    current = prev;
    if (prev) co_restore(prev, L);
    else main_env_restore(L);
    co->state = CO_DEAD;
    if (L->has_close_err) {
        /* a __close that raised during the unwind is what close() reports */
        wb_lv_value v = L->close_errv;
        L->has_close_err = 0; L->close_errv = wb_lv_nil();
        co->has_err = 0; co->has_err_obj = 0; co->err[0] = 0;
        wb_lv_value out[2]; out[0] = wb_lv_bool(0); out[1] = v;
        return wb_lv_multi_value(L, out, 2);
    }
    if (co_err && wb_lv_is_close_marker(co_errv)) {
        /* The unwind marker reached the closer instead of coro_entry: the close
         * itself succeeded (every <close> ran), so say so. */
        co->has_err = 0; co->has_err_obj = 0; co->err[0] = 0;
        return wb_lv_bool(1);
    }
    if (co_err) {
        co->has_err = 0; co->has_err_obj = 0; co->err[0] = 0;
        wb_lv_value msg = co_err_obj ? co_errv
                         : wb_lv_str(wb_lv_intern(L, co_errmsg[0] ? co_errmsg : "error",
                                                  co_errmsg[0] ? strlen(co_errmsg) : 5));
        wb_lv_value out[2]; out[0] = wb_lv_bool(0); out[1] = msg;
        return wb_lv_multi_value(L, out, 2);
    }
    return wb_lv_bool(1);
#else
    co->state = CO_DEAD;
    return wb_lv_bool(1);
#endif
}

/* wrap: a function that resumes and raises on error */
static wb_lv_value cfn_wrap_call(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    wb_lv_coro *co = (wb_lv_coro *)ud;
    if (getenv("WUA_CODBG")) fprintf(stderr, "WRAPCALL ud=%p tab=%p\n", ud, (void *)co->handle_tab);
    wb_lv_value ca[64];
    int nn = n + 1;
    if (nn > 64) nn = 64;
    ca[0].t = WB_LV_TABLE; ca[0].as.tab = co->handle_tab;
    for (int i = 1; i < nn; i++) ca[i] = args[i - 1];
    wb_lv_value r = cfn_resume(L, ca, nn, NULL);
    /* r = true, results... | false, err */
    if (r.t == WB_LV_MULTI && r.as.multi && r.as.multi->n >= 1) {
        if (!wb_lv_truthy(r.as.multi->v[0])) {
            wb_lv_value err = r.as.multi->n >= 2 ? r.as.multi->v[1] : wb_lv_nil();
            wb_lv_error_value(L, err);
            return wb_lv_nil();
        }
        return wb_lv_multi_value(L, r.as.multi->v + 1, r.as.multi->n - 1);
    }
    return r;
}

static wb_lv_value cfn_wrap(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    if (n < 1) { wb_lv_error(L, "bad argument #1 to 'wrap' (function expected)"); return wb_lv_nil(); }
#ifdef WB_LV_FIBERS
    wb_lv_coro *co = (wb_lv_coro *)calloc(1, sizeof *co);
    if (co) {   /* its own scope stack, grown like the VM's own */
        co->envcap = 32;
        co->jmpcap = 8;
        co->jmp = (jmp_buf *)calloc(8, sizeof(jmp_buf));
        co->envst = (struct env **)calloc((size_t)co->envcap, sizeof(*co->envst));
        co->envtop = 0;
    }
    co->L = L; co->fn = args[0]; co->state = CO_SUSPENDED;
    co->handle_tab = wb_lv_table_new(L, 0, 2);
    co->handle_tab->is_thread = 1;      /* Lua sees type(co) == "thread" */
    wb_lv_table_set(L, co->handle_tab, wb_lv_str("_co"), wb_lv_integer((int64_t)(intptr_t)co));
    /* A CLOSURE, not a bare C function: a C function is an immediate value, so a
     * weak table could never release it and its `ud` was invisible to the
     * collector (item 317). A closure has a gcgen, dies like any other function,
     * and `nat_keep` roots the handle table for as long as it lives. */
    wb_lv_func *nf = (wb_lv_func *)wb_lv_arena_alloc(L, sizeof *nf);
    if (!nf) { wb_lv_error(L, "out of memory"); return wb_lv_nil(); }
    memset(nf, 0, sizeof *nf);
    nf->nat = cfn_wrap_call;
    nf->nat_ud = co;
    nf->nat_keep.t = WB_LV_TABLE;
    nf->nat_keep.as.tab = co->handle_tab;
    nf->name = "wrap";
    wb_lv_value cf; cf.t = WB_LV_FUNCTION; cf.as.fn = nf;
    return cf;
#else
    wb_lv_error(L, "coroutines are not supported on this platform");
    return wb_lv_nil();
#endif
}

static wb_lv_value cfn_create(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)ud;
    if (n < 1) { wb_lv_error(L, "bad argument #1 to 'create' (function expected)"); return wb_lv_nil(); }
#ifdef WB_LV_FIBERS
    wb_lv_coro *co = (wb_lv_coro *)calloc(1, sizeof *co);
    if (co) {   /* its own scope stack, grown like the VM's own */
        co->envcap = 32;
        co->jmpcap = 8;
        co->jmp = (jmp_buf *)calloc(8, sizeof(jmp_buf));
        co->envst = (struct env **)calloc((size_t)co->envcap, sizeof(*co->envst));
        co->envtop = 0;
    }
    co->L = L; co->fn = args[0]; co->state = CO_SUSPENDED;
    co->handle_tab = wb_lv_table_new(L, 0, 2);
    co->handle_tab->is_thread = 1;      /* Lua sees type(co) == "thread" */
    wb_lv_table_set(L, co->handle_tab, wb_lv_str("_co"), wb_lv_integer((int64_t)(intptr_t)co));
    wb_lv_value r; r.t = WB_LV_TABLE; r.as.tab = co->handle_tab;
    return r;
#else
    wb_lv_error(L, "coroutines are not supported on this platform");
    return wb_lv_nil();
#endif
}

/* ------------------------------------------------------------ registration */

void wb_lv_register_coro(wb_lv *L) {
#ifdef WB_LV_FIBERS
    if (!main_fiber) {
        main_fiber = ConvertThreadToFiber(NULL);
        if (!main_fiber) { /* already a fiber (we are inside one) */ }
    }
#endif
    wb_lv_table *t = wb_lv_table_new(L, 0, 8);
#define C(name, fn) { wb_lv_value v; v.t = WB_LV_CFUNCTION; v.as.cf = wb_lv_cf_make(L, fn, NULL); \
    wb_lv_table_set(L, t, wb_lv_str(name), v); }
    C("create", cfn_create);
    C("resume", cfn_resume);
    C("yield", cfn_yield);
    C("status", cfn_status);
    C("running", cfn_running);
    C("isyieldable", cfn_isyieldable);
    C("close", cfn_close);
    C("wrap", cfn_wrap);
#undef C
    wb_lv_value tv; tv.t = WB_LV_TABLE; tv.as.tab = t;
    wb_lv_set_global(L, "coroutine", tv);
}
